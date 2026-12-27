#include "filetype_config.h"

#include <algorithm>
#include <set>

#include "utils/string_utils.h"

namespace vxcore {

// FileTypeEntry implementation

std::string FileTypeEntry::GetDisplayName(const std::string &locale) const {
  if (locale.empty() || metadata.empty()) {
    return display_name;
  }

  try {
    auto metadata_json = nlohmann::json::parse(metadata);
    std::string key = "displayName_" + locale;
    if (metadata_json.contains(key) && metadata_json[key].is_string()) {
      return metadata_json[key].get<std::string>();
    }
  } catch (...) {
    // Parse error - return default
  }

  return display_name;
}

FileTypeEntry FileTypeEntry::FromJson(const nlohmann::json &json) {
  FileTypeEntry entry;

  if (json.contains("name") && json["name"].is_string()) {
    entry.name = json["name"].get<std::string>();
  }

  if (json.contains("suffixes") && json["suffixes"].is_array()) {
    entry.suffixes.clear();
    for (const auto &suffix : json["suffixes"]) {
      if (suffix.is_string()) {
        entry.suffixes.push_back(suffix.get<std::string>());
      }
    }
  }

  if (json.contains("isNewable") && json["isNewable"].is_boolean()) {
    entry.is_newable = json["isNewable"].get<bool>();
  }
  if (json.contains("isSearchable") && json["isSearchable"].is_boolean()) {
    entry.is_searchable = json["isSearchable"].get<bool>();
  } else {
    // Migration for configs written before isSearchable existed.
    const std::string lower_name = ToLowerString(entry.name);
    entry.is_searchable = lower_name == "markdown" || lower_name == "text" ||
                          lower_name == "mindmap" || lower_name == "typst" ||
                          lower_name == "todo" || lower_name == "richtext" ||
                          lower_name == "asciidoc" || lower_name == "momo";
  }

  if (json.contains("displayName") && json["displayName"].is_string()) {
    entry.display_name = json["displayName"].get<std::string>();
  }

  if (json.contains("metadata") && json["metadata"].is_object()) {
    entry.metadata = json["metadata"].dump();
  }

  return entry;
}

nlohmann::json FileTypeEntry::ToJson() const {
  nlohmann::json json = nlohmann::json::object();
  json["name"] = name;
  json["suffixes"] = suffixes;
  json["isNewable"] = is_newable;
  json["isSearchable"] = is_searchable;
  json["displayName"] = display_name;

  if (!metadata.empty()) {
    try {
      json["metadata"] = nlohmann::json::parse(metadata);
    } catch (...) {
      // Invalid JSON in metadata - skip it
    }
  }

  return json;
}

// FileTypesConfig implementation

FileTypesConfig::FileTypesConfig() {
  types.push_back(
      FileTypeEntry("Markdown", {"md", "mkd", "rmd", "markdown"}, true, "Markdown", true));
  types.push_back(
      FileTypeEntry("Text",
                    {// Plain text / logs.
                     "txt", "text", "log",
                     // C / C++.
                     "c", "h", "cc", "cpp", "cxx", "hpp", "hh", "hxx", "inl",
                     // Other compiled languages.
                     "cs", "java", "kt", "kts", "go", "rs", "swift", "scala", "groovy", "gradle",
                     "dart", "m", "mm", "vb", "asm", "s",
                     // Scripting languages.
                     "py", "pyw", "rb", "php", "pl", "pm", "lua", "r", "jl", "tcl",
                     // Shell / batch.
                     "sh", "bash", "zsh", "fish", "bat", "cmd", "ps1", "psm1",
                     // Web / markup.
                     "html", "htm", "xml", "xhtml", "svg", "css", "scss", "sass", "less", "js",
                     "mjs", "cjs", "jsx", "ts", "tsx", "vue", "svelte",
                     // Data / config.
                     "json", "json5", "yaml", "yml", "toml", "ini", "cfg", "conf", "properties",
                     "env", "csv", "tsv",
                     // Docs / other text.
                     "rst", "tex", "bib", "org", "sql", "diff", "patch", "cmake", "mk", "makefile",
                     "dockerfile", "gitignore", "gitattributes", "editorconfig"},
                    true, "Text", true));
  types.push_back(FileTypeEntry("PDF", {"pdf"}, false, "Portable Document Format", false));
  types.push_back(FileTypeEntry("MindMap", {"mmm", "emind"}, true, "Mind Map", true));
  types.push_back(FileTypeEntry("Typst", {"typst"}, true, "Typst", true));
  types.push_back(FileTypeEntry("TODO", {"todo"}, true, "TODO", true));
  types.push_back(FileTypeEntry("RichText", {"vhtml"}, true, "Rich Text", true));
  types.push_back(FileTypeEntry("AsciiDoc", {"adoc", "asciidoc", "asc"}, true, "AsciiDoc", true));
  types.push_back(FileTypeEntry("Momo", {"momo"}, true, "Momo", true));
  types.push_back(FileTypeEntry("Others", {}, true, "Others", false));
}

namespace {

// During migration an explicit assignment to Others counts as an owner, but
// the ordinary GetBySuffix fallback to Others does not.
const FileTypeEntry *FindSuffixOwner(const std::vector<FileTypeEntry> &types,
                                     const std::string &lower_suffix) {
  for (const auto &type : types) {
    for (const auto &type_suffix : type.suffixes) {
      if (ToLowerString(type_suffix) == lower_suffix) {
        return &type;
      }
    }
  }
  return nullptr;
}

}  // namespace

const FileTypeEntry *FileTypesConfig::GetBySuffix(const std::string &suffix) const {
  if (const auto *entry = FindSuffixOwner(types, ToLowerString(suffix))) {
    return entry;
  }
  // Return Others type if not found
  return GetByName("Others");
}

const FileTypeEntry *FileTypesConfig::GetByName(const std::string &name) const {
  std::string lower_name = ToLowerString(name);
  for (const auto &type : types) {
    if (ToLowerString(type.name) == lower_name) {
      return &type;
    }
  }
  return nullptr;
}

SetTypesResult FileTypesConfig::SetTypes(std::vector<FileTypeEntry> new_types) {
  std::set<std::string> seen_names;

  for (size_t i = 0; i < new_types.size(); ++i) {
    const auto &entry = new_types[i];

    // Validate: name must not be empty
    if (entry.name.empty()) {
      return SetTypesResult::Error("Entry at index " + std::to_string(i) + " has empty name");
    }

    // Validate: name must be unique (case-insensitive)
    std::string lower_name = ToLowerString(entry.name);
    if (seen_names.count(lower_name) > 0) {
      return SetTypesResult::Error("Duplicate name: " + entry.name);
    }
    seen_names.insert(lower_name);
  }

  // Validation passed - apply changes
  types = std::move(new_types);
  return SetTypesResult::Ok();
}

FileTypesConfig FileTypesConfig::FromJson(const nlohmann::json &json) {
  FileTypesConfig config;
  const auto version = json.find("schemaVersion");
  std::uint64_t input_version = 0;
  if (version != json.end() && version->is_number_integer() &&
      (version->is_number_unsigned() || version->get<std::int64_t>() > 0)) {
    input_version = version->get<std::uint64_t>();
  }
  config.schema_version = std::max(input_version, config.schema_version);

  if (json.contains("fileTypes") && json["fileTypes"].is_array()) {
    const auto &saved = json["fileTypes"];
    std::vector<FileTypeEntry> defaults;
    if (!saved.empty() && input_version < config.schema_version) {
      defaults.swap(config.types);
    }
    config.types.clear();
    config.types.reserve(saved.size() + (config.schema_version - input_version));
    for (const auto &entry_json : saved) {
      config.types.push_back(FileTypeEntry::FromJson(entry_json));
    }
    // Append only types introduced since this registry was saved. A missing
    // type after its introduction, an empty registry, or an existing row (even
    // one with no suffixes) is an explicit user choice.
    if (!defaults.empty()) {
      for (auto &entry : defaults) {
        const bool introduced = (input_version < 1 && entry.name == "Typst") ||
                                (input_version < 2 && entry.name == "TODO") ||
                                (input_version < 3 && entry.name == "RichText") ||
                                (input_version < 4 && entry.name == "AsciiDoc") ||
                                (input_version < 5 && entry.name == "Momo");
        if (!introduced || config.GetByName(entry.name)) {
          continue;
        }
        auto &suffixes = entry.suffixes;
        suffixes.erase(std::remove_if(suffixes.begin(), suffixes.end(),
                                      [&config](const std::string &suffix) {
                                        return FindSuffixOwner(config.types, suffix) != nullptr;
                                      }),
                       suffixes.end());
        config.types.push_back(std::move(entry));
      }
    }
  }

  return config;
}

nlohmann::json FileTypesConfig::ToJson() const {
  nlohmann::json json = nlohmann::json::object();
  nlohmann::json types_array = nlohmann::json::array();

  for (const auto &type : types) {
    types_array.push_back(type.ToJson());
  }

  json["fileTypes"] = types_array;
  json["schemaVersion"] = schema_version;
  return json;
}

}  // namespace vxcore
