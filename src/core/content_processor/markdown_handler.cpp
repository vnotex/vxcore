#include "core/content_processor/markdown_handler.h"

#include <cmark.h>
#include <yaml.h>

#include <algorithm>
#include <cstring>
#include <memory>
#include <set>
#include <string>
#include <string_view>
#include <unordered_set>
#include <utility>
#include <vector>

#include "utils/file_utils.h"

namespace vxcore {

namespace {

// Each hierarchy level needs its own full identity in the explorer. Bound the
// prefix expansion for untrusted Markdown and YAML alike.
bool IndexableTag(std::string_view name) {
  constexpr int max_levels = 32;
  return std::count(name.begin(), name.end(), '/') < max_levels;
}

std::string_view Scalar(const yaml_node_t *node) {
  if (node->type != YAML_SCALAR_NODE) {
    return {};
  }
  return {reinterpret_cast<const char *>(node->data.scalar.value), node->data.scalar.length};
}

void ReadFrontMatterTags(const char *literal, std::vector<std::string> &tags) {
  yaml_parser_t parser;
  if (!yaml_parser_initialize(&parser)) {
    return;
  }
  yaml_parser_set_input_string(&parser, reinterpret_cast<const unsigned char *>(literal),
                               std::strlen(literal));
  yaml_document_t document;
  if (!yaml_parser_load(&parser, &document)) {
    yaml_parser_delete(&parser);
    return;
  }
  // A document marker with trailing content can occur inside cmark's fences.
  // Reject multiple documents and syntax errors after the first mapping.
  yaml_document_t next;
  const bool loaded = yaml_parser_load(&parser, &next);
  yaml_parser_delete(&parser);
  const bool single_document = loaded && !yaml_document_get_root_node(&next);
  if (loaded) {
    yaml_document_delete(&next);
  }
  if (!single_document) {
    yaml_document_delete(&document);
    return;
  }
  std::unique_ptr<yaml_document_t, decltype(&yaml_document_delete)> doc(&document,
                                                                        yaml_document_delete);
  const auto *root = yaml_document_get_root_node(doc.get());
  if (!root || root->type != YAML_MAPPING_NODE) {
    return;
  }

  const yaml_node_t *value = nullptr;
  const auto &pairs = root->data.mapping.pairs;
  for (auto pair = pairs.start; pair != pairs.top; ++pair) {
    if (Scalar(yaml_document_get_node(doc.get(), pair->key)) == "tags") {
      if (value) {
        return;  // Ambiguous duplicate key.
      }
      value = yaml_document_get_node(doc.get(), pair->value);
    }
  }
  if (!value) {
    return;
  }

  // Borrow scalar data only while the YAML document is alive.
  std::unordered_set<std::string_view> seen;
  const auto append = [&](const yaml_node_t *node) {
    auto name = Scalar(node);
    const auto start = name.find_first_not_of(" \t\r\n");
    if (start == std::string_view::npos) {
      return;
    }
    name = name.substr(start, name.find_last_not_of(" \t\r\n") - start + 1);
    if (name.front() == '#') {
      name.remove_prefix(1);
    }
    if (name.empty() || name.find_first_of("\r\n\0", 0, 3) != std::string_view::npos ||
        name.front() == '/' || name.back() == '/' || name.find("//") != std::string_view::npos) {
      return;
    }
    if (IndexableTag(name) && seen.insert(name).second) {
      tags.emplace_back(name);
    }
  };
  if (value->type == YAML_SEQUENCE_NODE) {
    const auto &items = value->data.sequence.items;
    for (auto item = items.start; item != items.top; ++item) {
      append(yaml_document_get_node(doc.get(), *item));
    }
  } else {
    append(value);
  }
}

}  // namespace

MarkdownTags MarkdownHandler::DiscoverTags(const std::string &content) const {
  MarkdownTags result;
  if (content.compare(0, 3, "---") != 0 && content.find('#') == std::string::npos &&
      content.compare(0, 6, "\xEF\xBB\xBF---") != 0) {
    return result;
  }
  std::unique_ptr<cmark_node, decltype(&cmark_node_free)> document(
      cmark_parse_document(content.data(), content.size(), CMARK_OPT_VIEWER | CMARK_OPT_HASHTAGS),
      cmark_node_free);
  if (!document) {
    return result;
  }

  std::unordered_set<std::string_view> seen;
  std::unique_ptr<cmark_iter, decltype(&cmark_iter_free)> iter(cmark_iter_new(document.get()),
                                                               cmark_iter_free);
  cmark_event_type event;
  while ((event = cmark_iter_next(iter.get())) != CMARK_EVENT_DONE) {
    if (event != CMARK_EVENT_ENTER) {
      continue;
    }
    auto *node = cmark_iter_get_node(iter.get());
    const auto type = cmark_node_get_type(node);
    if (type == CMARK_NODE_FRONTMATTER) {
      ReadFrontMatterTags(cmark_node_get_literal(node), result.front_matter);
    } else if (type == CMARK_NODE_TEXT && cmark_node_is_hashtag(node)) {
      const std::string_view name(cmark_node_get_literal(node) + 1);
      if (IndexableTag(name) && seen.insert(name).second) {
        result.inline_tags.emplace_back(name);
      }
    }
  }
  return result;
}

std::vector<NoteLinkSpan> MarkdownHandler::DiscoverNoteLinks(const std::string &content) const {
  std::vector<NoteLinkSpan> results;
  if (content.empty()) {
    return results;
  }

  std::unique_ptr<cmark_node, decltype(&cmark_node_free)> document(
      cmark_parse_document(content.data(), content.size(), CMARK_OPT_DEFAULT), cmark_node_free);
  if (!document) {
    return results;
  }

  // cmark normalizes line endings internally. Its source columns are byte
  // columns, so map them against the untouched snapshot, not the cleaned URL.
  struct SourceLine {
    size_t start;
    size_t end;
  };
  std::vector<SourceLine> lines;
  size_t start = 0;
  for (size_t pos = 0; pos < content.size(); ++pos) {
    if (content[pos] != '\r' && content[pos] != '\n') {
      continue;
    }
    lines.push_back({start, pos});
    if (content[pos] == '\r' && pos + 1 < content.size() && content[pos + 1] == '\n') {
      ++pos;
    }
    start = pos + 1;
  }
  lines.push_back({start, content.size()});

  const auto byte_offset = [&lines](int line, int column) -> size_t {
    if (line <= 0 || static_cast<size_t>(line) > lines.size() || column <= 0) {
      return std::string::npos;
    }
    const auto &source_line = lines[static_cast<size_t>(line) - 1];
    const size_t offset = static_cast<size_t>(column) - 1;
    if (offset >= source_line.end - source_line.start) {
      return std::string::npos;
    }
    return source_line.start + offset;
  };
  const auto set_span = [&byte_offset](int start_line, int start_column, int end_line,
                                       int end_column, size_t &from, size_t &to) {
    const size_t first = byte_offset(start_line, start_column);
    const size_t last = byte_offset(end_line, end_column);
    if (first != std::string::npos && last != std::string::npos && first <= last) {
      from = first;
      to = last + 1;
    }
  };

  std::unique_ptr<cmark_iter, decltype(&cmark_iter_free)> iter(cmark_iter_new(document.get()),
                                                               cmark_iter_free);
  cmark_event_type event;
  while ((event = cmark_iter_next(iter.get())) != CMARK_EVENT_DONE) {
    if (event != CMARK_EVENT_ENTER) {
      continue;
    }
    cmark_node *node = cmark_iter_get_node(iter.get());
    const auto type = cmark_node_get_type(node);
    if (type != CMARK_NODE_LINK && type != CMARK_NODE_IMAGE) {
      continue;
    }
    NoteLinkSpan link;
    link.url = cmark_node_get_url(node);
    link.is_image = type == CMARK_NODE_IMAGE;
    link.line_number = cmark_node_get_start_line(node);
    set_span(link.line_number, cmark_node_get_start_column(node), cmark_node_get_end_line(node),
             cmark_node_get_end_column(node), link.source_start, link.source_end);

    // Identity comes from the reference record chosen by CommonMark's own
    // lookup. Never collect independent definitions or match them by URL text.
    const int reference_line = cmark_node_get_reference_url_start_line(node);
    link.is_reference = reference_line != 0;
    if (link.is_reference) {
      set_span(reference_line, cmark_node_get_reference_url_start_column(node),
               cmark_node_get_reference_url_end_line(node),
               cmark_node_get_reference_url_end_column(node), link.destination_start,
               link.destination_end);
    } else {
      set_span(cmark_node_get_url_start_line(node), cmark_node_get_url_start_column(node),
               cmark_node_get_url_end_line(node), cmark_node_get_url_end_column(node),
               link.destination_start, link.destination_end);
    }
    results.push_back(std::move(link));
  }
  return results;
}

std::vector<LinkInfo> MarkdownHandler::DiscoverAssetLinks(
    const std::string &content,
    const std::string &assets_folder_prefix) const {
  std::vector<LinkInfo> results;
  if (content.empty() || assets_folder_prefix.empty()) {
    return results;
  }

  cmark_node *document =
      cmark_parse_document(content.c_str(), content.size(), CMARK_OPT_DEFAULT);
  if (!document) {
    return results;
  }

  // Collect matching URLs from AST (cmark skips code blocks/inline code).
  struct AstLink {
    std::string url;
    bool is_image;
  };
  std::vector<AstLink> ast_links;

  cmark_iter *iter = cmark_iter_new(document);
  cmark_event_type ev;
  while ((ev = cmark_iter_next(iter)) != CMARK_EVENT_DONE) {
    if (ev != CMARK_EVENT_ENTER) {
      continue;
    }
    cmark_node *node = cmark_iter_get_node(iter);
    cmark_node_type type = cmark_node_get_type(node);
    if (type != CMARK_NODE_LINK && type != CMARK_NODE_IMAGE) {
      continue;
    }
    const char *url = cmark_node_get_url(node);
    if (!url) {
      continue;
    }
    std::string url_str(url);
    if (url_str.rfind(assets_folder_prefix, 0) == 0) {
      ast_links.push_back({url_str, type == CMARK_NODE_IMAGE});
    }
  }
  cmark_iter_free(iter);
  cmark_node_free(document);

  // Find byte offsets by scanning the original content for each URL.
  // URLs appear in order, so we advance search_start to avoid duplicates.
  size_t search_start = 0;
  for (const auto &link : ast_links) {
    while (search_start < content.size()) {
      size_t pos = content.find(link.url, search_start);
      if (pos == std::string::npos) {
        break;
      }
      // Verify this URL is inside markdown link syntax: preceded by '('
      // and followed by ')' or space/quote (for title).
      bool valid = false;
      if (pos > 0 && content[pos - 1] == '(') {
        size_t end = pos + link.url.size();
        if (end <= content.size()) {
          if (end == content.size() || content[end] == ')' ||
              content[end] == ' ' || content[end] == '"' ||
              content[end] == '\'') {
            valid = true;
          }
        }
      }
      if (valid) {
        LinkInfo info;
        info.url = link.url;
        info.url_start_offset = pos;
        info.url_end_offset = pos + link.url.size();
        info.is_image = link.is_image;
        results.push_back(info);
        search_start = pos + link.url.size();
        break;
      }
      search_start = pos + 1;
    }
  }

  return results;
}

std::string MarkdownHandler::RewriteAssetLinks(
    const std::string &content,
    const std::string &old_assets_path,
    const std::string &new_assets_path) const {
  if (content.empty()) {
    return content;
  }

  auto links = DiscoverAssetLinks(content, old_assets_path);
  if (links.empty()) {
    return content;
  }

  // Sort by offset descending so replacements don't shift earlier positions.
  std::sort(links.begin(), links.end(),
            [](const LinkInfo &a, const LinkInfo &b) {
              return a.url_start_offset > b.url_start_offset;
            });

  std::string result = content;
  for (const auto &link : links) {
    // Build new URL by replacing old_assets_path with new_assets_path.
    std::string new_url = link.url;
    size_t prefix_pos = new_url.find(old_assets_path);
    if (prefix_pos != std::string::npos) {
      new_url.replace(prefix_pos, old_assets_path.size(), new_assets_path);
    }
    result.replace(link.url_start_offset,
                   link.url_end_offset - link.url_start_offset, new_url);
  }

  return result;
}

std::vector<std::string> MarkdownHandler::DiscoverRelativeLinks(
    const std::string &content,
    const std::string &assets_folder_prefix) const {
  std::vector<std::string> results;
  if (content.empty()) {
    return results;
  }

  cmark_node *document =
      cmark_parse_document(content.c_str(), content.size(), CMARK_OPT_DEFAULT);
  if (!document) {
    return results;
  }

  std::string asset_prefix = assets_folder_prefix.empty()
                                 ? ""
                                 : assets_folder_prefix + "/";

  std::set<std::string> seen;

  cmark_iter *iter = cmark_iter_new(document);
  cmark_event_type ev;
  while ((ev = cmark_iter_next(iter)) != CMARK_EVENT_DONE) {
    if (ev != CMARK_EVENT_ENTER) {
      continue;
    }
    cmark_node *node = cmark_iter_get_node(iter);
    cmark_node_type type = cmark_node_get_type(node);
    if (type != CMARK_NODE_LINK && type != CMARK_NODE_IMAGE) {
      continue;
    }
    const char *url = cmark_node_get_url(node);
    if (!url) {
      continue;
    }
    std::string url_str(url);

    // Skip empty or "."
    if (url_str.empty() || url_str == ".") {
      continue;
    }

    // Skip URLs with "://"
    if (url_str.find("://") != std::string::npos) {
      continue;
    }

    // Skip absolute paths
    if (url_str[0] == '/') {
      continue;
    }

    // Strip fragment (#)
    auto hash_pos = url_str.find('#');
    if (hash_pos != std::string::npos) {
      url_str = url_str.substr(0, hash_pos);
    }

    // Strip query (?)
    auto query_pos = url_str.find('?');
    if (query_pos != std::string::npos) {
      url_str = url_str.substr(0, query_pos);
    }

    // Skip if empty after stripping
    if (url_str.empty()) {
      continue;
    }

    // Normalize via CleanPath
    std::string normalized = CleanPath(url_str);

    // CleanPath("") returns "." — skip
    if (normalized == ".") {
      continue;
    }

    // Skip if starts with "../"
    if (normalized.rfind("../", 0) == 0) {
      continue;
    }

    // Skip if starts with assets_folder_prefix + "/"
    if (!asset_prefix.empty() && normalized.rfind(asset_prefix, 0) == 0) {
      continue;
    }

    // Deduplicate
    if (seen.insert(normalized).second) {
      results.push_back(normalized);
    }
  }
  cmark_iter_free(iter);
  cmark_node_free(document);

  return results;
}

}  // namespace vxcore
