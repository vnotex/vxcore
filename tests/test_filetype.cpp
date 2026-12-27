#include <filesystem>
#include <fstream>
#include <iostream>
#include <nlohmann/json.hpp>

#include "test_utils.h"
#include "vxcore/vxcore.h"

// Test default file types are correctly initialized
int test_filetype_defaults() {
  std::cout << "  Running test_filetype_defaults..." << std::endl;
  vxcore_set_test_mode(1);

  VxCoreContextHandle ctx = nullptr;
  VxCoreError err = vxcore_context_create(nullptr, &ctx);
  ASSERT_EQ(err, VXCORE_OK);
  ASSERT_NOT_NULL(ctx);

  for (const auto *name :
       {"Markdown", "Text", "MindMap", "Typst", "TODO", "RichText", "AsciiDoc", "Momo", "Others"}) {
    char *json_str = nullptr;
    err = vxcore_filetype_get_by_name(ctx, name, &json_str);
    ASSERT_EQ(err, VXCORE_OK);
    ASSERT_NOT_NULL(json_str);

    const auto entry = nlohmann::json::parse(json_str);
    vxcore_string_free(json_str);
    ASSERT_EQ(entry["name"], name);
    ASSERT_TRUE(entry["isNewable"]);
    ASSERT_EQ(entry["isSearchable"], std::string(name) != "Others");
  }

  vxcore_context_destroy(ctx);
  std::cout << "  ✓ test_filetype_defaults passed" << std::endl;
  return 0;
}

int test_filetype_typst_routing() {
  vxcore_set_test_mode(1);
  VxCoreContextHandle ctx = nullptr;
  ASSERT_EQ(vxcore_context_create(nullptr, &ctx), VXCORE_OK);
  ASSERT_NOT_NULL(ctx);

  for (const auto *suffix : {"typst", "TYPST"}) {
    char *json = nullptr;
    ASSERT_EQ(vxcore_filetype_get_by_suffix(ctx, suffix, &json), VXCORE_OK);
    ASSERT_NOT_NULL(json);
    const auto type = nlohmann::json::parse(json);
    vxcore_string_free(json);
    ASSERT_EQ(type["name"], "Typst");
    ASSERT_EQ(type["displayName"], "Typst");
    ASSERT_EQ(type["suffixes"], nlohmann::json::array({"typst"}));
    ASSERT_TRUE(type["isNewable"]);
    ASSERT_TRUE(type["isSearchable"]);
  }
  for (const auto *name : {"Typst", "typst", "TYPST", "tYpSt"}) {
    char *json = nullptr;
    ASSERT_EQ(vxcore_filetype_get_by_name(ctx, name, &json), VXCORE_OK);
    ASSERT_NOT_NULL(json);
    const auto type = nlohmann::json::parse(json);
    vxcore_string_free(json);
    ASSERT_EQ(type["name"], "Typst");
    ASSERT_TRUE(type["isNewable"]);
    ASSERT_TRUE(type["isSearchable"]);
  }
  for (const auto *suffix : {"typ", "TYP"}) {
    char *json = nullptr;
    ASSERT_EQ(vxcore_filetype_get_by_suffix(ctx, suffix, &json), VXCORE_OK);
    ASSERT_NOT_NULL(json);
    const auto type = nlohmann::json::parse(json);
    vxcore_string_free(json);
    ASSERT_NE(type["name"], "Typst");
  }

  vxcore_context_destroy(ctx);
  return 0;
}

int test_filetype_todo_routing() {
  vxcore_set_test_mode(1);
  VxCoreContextHandle ctx = nullptr;
  ASSERT_EQ(vxcore_context_create(nullptr, &ctx), VXCORE_OK);
  ASSERT_NOT_NULL(ctx);

  for (const auto *suffix : {"todo", "TODO", "ToDo"}) {
    char *json = nullptr;
    ASSERT_EQ(vxcore_filetype_get_by_suffix(ctx, suffix, &json), VXCORE_OK);
    ASSERT_NOT_NULL(json);
    const auto type = nlohmann::json::parse(json);
    vxcore_string_free(json);
    ASSERT_EQ(type["name"], "TODO");
    ASSERT_EQ(type["displayName"], "TODO");
    ASSERT_EQ(type["suffixes"], nlohmann::json::array({"todo"}));
    ASSERT_TRUE(type["isNewable"]);
    ASSERT_TRUE(type["isSearchable"]);
  }
  for (const auto *name : {"TODO", "todo", "tOdO"}) {
    char *json = nullptr;
    ASSERT_EQ(vxcore_filetype_get_by_name(ctx, name, &json), VXCORE_OK);
    ASSERT_NOT_NULL(json);
    const auto type = nlohmann::json::parse(json);
    vxcore_string_free(json);
    ASSERT_EQ(type["name"], "TODO");
  }
  for (const auto *suffix : {"tod", "TOD"}) {
    char *json = nullptr;
    ASSERT_EQ(vxcore_filetype_get_by_suffix(ctx, suffix, &json), VXCORE_OK);
    ASSERT_NOT_NULL(json);
    const auto type = nlohmann::json::parse(json);
    vxcore_string_free(json);
    ASSERT_EQ(type["name"], "Others");
  }
  vxcore_context_destroy(ctx);
  return 0;
}

int test_filetype_richtext_routing() {
  vxcore_set_test_mode(1);
  VxCoreContextHandle ctx = nullptr;
  ASSERT_EQ(vxcore_context_create(nullptr, &ctx), VXCORE_OK);
  ASSERT_NOT_NULL(ctx);

  for (const auto *suffix : {"vhtml", "VHTML", "vHtMl"}) {
    char *json = nullptr;
    ASSERT_EQ(vxcore_filetype_get_by_suffix(ctx, suffix, &json), VXCORE_OK);
    ASSERT_NOT_NULL(json);
    const auto type = nlohmann::json::parse(json);
    vxcore_string_free(json);
    ASSERT_EQ(type["name"], "RichText");
    ASSERT_EQ(type["displayName"], "Rich Text");
    ASSERT_EQ(type["suffixes"], nlohmann::json::array({"vhtml"}));
    ASSERT_TRUE(type["isNewable"]);
    ASSERT_TRUE(type["isSearchable"]);
  }
  for (const auto *name : {"RichText", "richtext", "RICHTEXT", "rIcHtExT"}) {
    char *json = nullptr;
    ASSERT_EQ(vxcore_filetype_get_by_name(ctx, name, &json), VXCORE_OK);
    ASSERT_NOT_NULL(json);
    const auto type = nlohmann::json::parse(json);
    vxcore_string_free(json);
    ASSERT_EQ(type["name"], "RichText");
  }
  for (const auto *suffix : {"html", "HTML", "htm"}) {
    char *json = nullptr;
    ASSERT_EQ(vxcore_filetype_get_by_suffix(ctx, suffix, &json), VXCORE_OK);
    ASSERT_NOT_NULL(json);
    const auto type = nlohmann::json::parse(json);
    vxcore_string_free(json);
    ASSERT_EQ(type["name"], "Text");
  }
  for (const auto *suffix : {"vhtm", "VHTM"}) {
    char *json = nullptr;
    ASSERT_EQ(vxcore_filetype_get_by_suffix(ctx, suffix, &json), VXCORE_OK);
    ASSERT_NOT_NULL(json);
    const auto type = nlohmann::json::parse(json);
    vxcore_string_free(json);
    ASSERT_EQ(type["name"], "Others");
  }
  vxcore_context_destroy(ctx);
  return 0;
}

int test_filetype_asciidoc_routing() {
  vxcore_set_test_mode(1);
  VxCoreContextHandle ctx = nullptr;
  ASSERT_EQ(vxcore_context_create(nullptr, &ctx), VXCORE_OK);
  ASSERT_NOT_NULL(ctx);
  char *raw = nullptr;
  ASSERT_EQ(vxcore_filetype_get_by_name(ctx, "aScIiDoC", &raw), VXCORE_OK);
  ASSERT_NOT_NULL(raw);
  const auto type = nlohmann::json::parse(raw);
  vxcore_string_free(raw);
  ASSERT_EQ(type["name"], "AsciiDoc");
  ASSERT_EQ(type["displayName"], "AsciiDoc");
  ASSERT_EQ(type["suffixes"], nlohmann::json::array({"adoc", "asciidoc", "asc"}));
  ASSERT_TRUE(type["isNewable"]);
  ASSERT_TRUE(type["isSearchable"]);
  for (const auto *suffix : {"adoc", "AdOc", "asciidoc", "ASCIIDOC", "asc", "AsC"}) {
    raw = nullptr;
    ASSERT_EQ(vxcore_filetype_get_by_suffix(ctx, suffix, &raw), VXCORE_OK);
    ASSERT_NOT_NULL(raw);
    ASSERT_EQ(nlohmann::json::parse(raw), type);
    vxcore_string_free(raw);
  }
  vxcore_context_destroy(ctx);
  return 0;
}

int test_filetype_momo_routing() {
  vxcore_set_test_mode(1);
  VxCoreContextHandle ctx = nullptr;
  ASSERT_EQ(vxcore_context_create(nullptr, &ctx), VXCORE_OK);
  ASSERT_NOT_NULL(ctx);
  char *raw = nullptr;
  ASSERT_EQ(vxcore_filetype_get_by_name(ctx, "mOmO", &raw), VXCORE_OK);
  ASSERT_NOT_NULL(raw);
  const auto type = nlohmann::json::parse(raw);
  vxcore_string_free(raw);
  ASSERT_EQ(type["name"], "Momo");
  ASSERT_EQ(type["displayName"], "Momo");
  ASSERT_EQ(type["suffixes"], nlohmann::json::array({"momo"}));
  ASSERT_TRUE(type["isNewable"]);
  ASSERT_TRUE(type["isSearchable"]);
  for (const auto *suffix : {"momo", "MOMO", "MoMo"}) {
    raw = nullptr;
    ASSERT_EQ(vxcore_filetype_get_by_suffix(ctx, suffix, &raw), VXCORE_OK);
    ASSERT_NOT_NULL(raw);
    ASSERT_EQ(nlohmann::json::parse(raw), type);
    vxcore_string_free(raw);
  }
  vxcore_context_destroy(ctx);
  return 0;
}

// Test GetBySuffix returns Markdown for "md"
int test_filetype_get_by_suffix_md() {
  std::cout << "  Running test_filetype_get_by_suffix_md..." << std::endl;
  vxcore_set_test_mode(1);

  VxCoreContextHandle ctx = nullptr;
  VxCoreError err = vxcore_context_create(nullptr, &ctx);
  ASSERT_EQ(err, VXCORE_OK);

  char *json_str = nullptr;
  err = vxcore_filetype_get_by_suffix(ctx, "md", &json_str);
  ASSERT_EQ(err, VXCORE_OK);
  ASSERT_NOT_NULL(json_str);

  nlohmann::json j = nlohmann::json::parse(json_str);
  ASSERT_EQ(j["name"], "Markdown");

  vxcore_string_free(json_str);
  vxcore_context_destroy(ctx);
  std::cout << "  ✓ test_filetype_get_by_suffix_md passed" << std::endl;
  return 0;
}

// Test GetBySuffix returns Others for unknown suffix
int test_filetype_get_by_suffix_unknown() {
  std::cout << "  Running test_filetype_get_by_suffix_unknown..." << std::endl;
  vxcore_set_test_mode(1);

  VxCoreContextHandle ctx = nullptr;
  VxCoreError err = vxcore_context_create(nullptr, &ctx);
  ASSERT_EQ(err, VXCORE_OK);

  char *json_str = nullptr;
  err = vxcore_filetype_get_by_suffix(ctx, "xyz", &json_str);
  ASSERT_EQ(err, VXCORE_OK);
  ASSERT_NOT_NULL(json_str);

  nlohmann::json j = nlohmann::json::parse(json_str);
  ASSERT_EQ(j["name"], "Others");

  vxcore_string_free(json_str);
  vxcore_context_destroy(ctx);
  std::cout << "  ✓ test_filetype_get_by_suffix_unknown passed" << std::endl;
  return 0;
}

// Test case-insensitive suffix lookup
int test_filetype_case_insensitive() {
  std::cout << "  Running test_filetype_case_insensitive..." << std::endl;
  vxcore_set_test_mode(1);

  VxCoreContextHandle ctx = nullptr;
  VxCoreError err = vxcore_context_create(nullptr, &ctx);
  ASSERT_EQ(err, VXCORE_OK);

  char *json1 = nullptr, *json2 = nullptr, *json3 = nullptr;
  err = vxcore_filetype_get_by_suffix(ctx, "md", &json1);
  ASSERT_EQ(err, VXCORE_OK);
  err = vxcore_filetype_get_by_suffix(ctx, "MD", &json2);
  ASSERT_EQ(err, VXCORE_OK);
  err = vxcore_filetype_get_by_suffix(ctx, "Md", &json3);
  ASSERT_EQ(err, VXCORE_OK);

  nlohmann::json j1 = nlohmann::json::parse(json1);
  nlohmann::json j2 = nlohmann::json::parse(json2);
  nlohmann::json j3 = nlohmann::json::parse(json3);

  ASSERT_EQ(j1["name"], j2["name"]);
  ASSERT_EQ(j2["name"], j3["name"]);
  ASSERT_EQ(j1["name"], "Markdown");

  vxcore_string_free(json1);
  vxcore_string_free(json2);
  vxcore_string_free(json3);
  vxcore_context_destroy(ctx);
  std::cout << "  ✓ test_filetype_case_insensitive passed" << std::endl;
  return 0;
}

// Test PDF has isNewable=false
int test_filetype_pdf_not_newable() {
  std::cout << "  Running test_filetype_pdf_not_newable..." << std::endl;
  vxcore_set_test_mode(1);

  VxCoreContextHandle ctx = nullptr;
  VxCoreError err = vxcore_context_create(nullptr, &ctx);
  ASSERT_EQ(err, VXCORE_OK);

  // Get PDF type
  char *pdf_json = nullptr;
  err = vxcore_filetype_get_by_suffix(ctx, "pdf", &pdf_json);
  ASSERT_EQ(err, VXCORE_OK);
  ASSERT_NOT_NULL(pdf_json);

  nlohmann::json pdf = nlohmann::json::parse(pdf_json);
  ASSERT_EQ(pdf["name"], "PDF");
  ASSERT_FALSE(pdf["isNewable"]);
  vxcore_string_free(pdf_json);

  vxcore_context_destroy(ctx);
  std::cout << "  ✓ test_filetype_pdf_not_newable passed" << std::endl;
  return 0;
}

// Test GetDisplayName returns default display name
int test_filetype_display_name_default() {
  std::cout << "  Running test_filetype_display_name_default..." << std::endl;
  vxcore_set_test_mode(1);

  VxCoreContextHandle ctx = nullptr;
  VxCoreError err = vxcore_context_create(nullptr, &ctx);
  ASSERT_EQ(err, VXCORE_OK);

  char *json_str = nullptr;
  err = vxcore_filetype_get_by_suffix(ctx, "md", &json_str);
  ASSERT_EQ(err, VXCORE_OK);

  nlohmann::json j = nlohmann::json::parse(json_str);
  ASSERT_EQ(j["displayName"], "Markdown");

  vxcore_string_free(json_str);
  vxcore_context_destroy(ctx);
  std::cout << "  ✓ test_filetype_display_name_default passed" << std::endl;
  return 0;
}

// Test metadata field is optional and can contain locale-specific names
int test_filetype_display_name_locale() {
  std::cout << "  Running test_filetype_display_name_locale..." << std::endl;
  vxcore_set_test_mode(1);

  VxCoreContextHandle ctx = nullptr;
  VxCoreError err = vxcore_context_create(nullptr, &ctx);
  ASSERT_EQ(err, VXCORE_OK);

  char *json_str = nullptr;
  err = vxcore_filetype_get_by_suffix(ctx, "md", &json_str);
  ASSERT_EQ(err, VXCORE_OK);

  nlohmann::json j = nlohmann::json::parse(json_str);

  // Metadata field is optional (only present if not empty)
  // If present, it must be a valid JSON object
  if (j.contains("metadata")) {
    ASSERT_TRUE(j["metadata"].is_object());
  }

  vxcore_string_free(json_str);
  vxcore_context_destroy(ctx);
  std::cout << "  ✓ test_filetype_display_name_locale passed" << std::endl;
  return 0;
}

// Test C API: vxcore_filetype_list returns complete entry objects
int test_filetype_c_api_list() {
  std::cout << "  Running test_filetype_c_api_list..." << std::endl;
  vxcore_set_test_mode(1);

  VxCoreContextHandle ctx = nullptr;
  VxCoreError err = vxcore_context_create(nullptr, &ctx);
  ASSERT_EQ(err, VXCORE_OK);
  ASSERT_NOT_NULL(ctx);

  char *json = nullptr;
  err = vxcore_filetype_list(ctx, &json);
  ASSERT_EQ(err, VXCORE_OK);
  ASSERT_NOT_NULL(json);

  // Parse and verify
  nlohmann::json types_array = nlohmann::json::parse(json);
  ASSERT_TRUE(types_array.is_array());
  ASSERT_FALSE(types_array.empty());

  for (const auto &entry : types_array) {
    ASSERT_TRUE(entry.contains("name"));
    ASSERT_TRUE(entry.contains("suffixes"));
    ASSERT_TRUE(entry.contains("isNewable"));
    ASSERT_TRUE(entry.contains("isSearchable"));
    ASSERT_TRUE(entry.contains("displayName"));
  }

  vxcore_string_free(json);
  vxcore_context_destroy(ctx);

  std::cout << "  ✓ test_filetype_c_api_list passed" << std::endl;
  return 0;
}

// Test C API: vxcore_filetype_get_by_suffix works
int test_filetype_c_api_suffix() {
  std::cout << "  Running test_filetype_c_api_suffix..." << std::endl;
  vxcore_set_test_mode(1);

  VxCoreContextHandle ctx = nullptr;
  VxCoreError err = vxcore_context_create(nullptr, &ctx);
  ASSERT_EQ(err, VXCORE_OK);

  // Test known suffix
  char *json1 = nullptr;
  err = vxcore_filetype_get_by_suffix(ctx, "md", &json1);
  ASSERT_EQ(err, VXCORE_OK);
  ASSERT_NOT_NULL(json1);

  nlohmann::json entry1 = nlohmann::json::parse(json1);
  ASSERT_EQ(entry1["name"], "Markdown");
  vxcore_string_free(json1);

  // Test PDF (not newable)
  char *json2 = nullptr;
  err = vxcore_filetype_get_by_suffix(ctx, "pdf", &json2);
  ASSERT_EQ(err, VXCORE_OK);
  ASSERT_NOT_NULL(json2);

  nlohmann::json entry2 = nlohmann::json::parse(json2);
  ASSERT_EQ(entry2["name"], "PDF");
  ASSERT_FALSE(entry2["isNewable"]);
  vxcore_string_free(json2);

  // Test unknown suffix returns Others
  char *json3 = nullptr;
  err = vxcore_filetype_get_by_suffix(ctx, "xyz", &json3);
  ASSERT_EQ(err, VXCORE_OK);
  ASSERT_NOT_NULL(json3);

  nlohmann::json entry3 = nlohmann::json::parse(json3);
  ASSERT_EQ(entry3["name"], "Others");
  vxcore_string_free(json3);

  vxcore_context_destroy(ctx);

  std::cout << "  ✓ test_filetype_c_api_suffix passed" << std::endl;
  return 0;
}

// Test C API: vxcore_filetype_get_by_name works
int test_filetype_c_api_name() {
  std::cout << "  Running test_filetype_c_api_name..." << std::endl;
  vxcore_set_test_mode(1);

  VxCoreContextHandle ctx = nullptr;
  VxCoreError err = vxcore_context_create(nullptr, &ctx);
  ASSERT_EQ(err, VXCORE_OK);

  char *json = nullptr;
  err = vxcore_filetype_get_by_name(ctx, "Markdown", &json);
  ASSERT_EQ(err, VXCORE_OK);
  ASSERT_NOT_NULL(json);

  nlohmann::json entry = nlohmann::json::parse(json);
  ASSERT_EQ(entry["name"], "Markdown");

  vxcore_string_free(json);
  vxcore_context_destroy(ctx);

  std::cout << "  ✓ test_filetype_c_api_name passed" << std::endl;
  return 0;
}

// Test C API: Unknown name returns VXCORE_ERR_NOT_FOUND
int test_filetype_c_api_name_not_found() {
  std::cout << "  Running test_filetype_c_api_name_not_found..." << std::endl;
  vxcore_set_test_mode(1);

  VxCoreContextHandle ctx = nullptr;
  VxCoreError err = vxcore_context_create(nullptr, &ctx);
  ASSERT_EQ(err, VXCORE_OK);

  char *json = nullptr;
  err = vxcore_filetype_get_by_name(ctx, "UnknownType", &json);
  ASSERT_EQ(err, VXCORE_ERR_NOT_FOUND);
  ASSERT_NULL(json);

  vxcore_context_destroy(ctx);

  std::cout << "  ✓ test_filetype_c_api_name_not_found passed" << std::endl;
  return 0;
}

// Test GetByName is case-insensitive
int test_filetype_name_case_insensitive() {
  std::cout << "  Running test_filetype_name_case_insensitive..." << std::endl;
  vxcore_set_test_mode(1);

  VxCoreContextHandle ctx = nullptr;
  VxCoreError err = vxcore_context_create(nullptr, &ctx);
  ASSERT_EQ(err, VXCORE_OK);

  char *json1 = nullptr, *json2 = nullptr, *json3 = nullptr;
  err = vxcore_filetype_get_by_name(ctx, "Markdown", &json1);
  ASSERT_EQ(err, VXCORE_OK);
  err = vxcore_filetype_get_by_name(ctx, "markdown", &json2);
  ASSERT_EQ(err, VXCORE_OK);
  err = vxcore_filetype_get_by_name(ctx, "MARKDOWN", &json3);
  ASSERT_EQ(err, VXCORE_OK);

  nlohmann::json j1 = nlohmann::json::parse(json1);
  nlohmann::json j2 = nlohmann::json::parse(json2);
  nlohmann::json j3 = nlohmann::json::parse(json3);

  ASSERT_EQ(j1["name"], "Markdown");
  ASSERT_EQ(j2["name"], "Markdown");
  ASSERT_EQ(j3["name"], "Markdown");

  vxcore_string_free(json1);
  vxcore_string_free(json2);
  vxcore_string_free(json3);
  vxcore_context_destroy(ctx);

  std::cout << "  ✓ test_filetype_name_case_insensitive passed" << std::endl;
  return 0;
}

// Test vxcore_filetype_set: add a new type
int test_filetype_set_add_type() {
  std::cout << "  Running test_filetype_set_add_type..." << std::endl;
  vxcore_set_test_mode(1);

  VxCoreContextHandle ctx = nullptr;
  VxCoreError err = vxcore_context_create(nullptr, &ctx);
  ASSERT_EQ(err, VXCORE_OK);

  // Get current types and add a new one
  char *list_json = nullptr;
  err = vxcore_filetype_list(ctx, &list_json);
  ASSERT_EQ(err, VXCORE_OK);

  nlohmann::json types = nlohmann::json::parse(list_json);
  vxcore_string_free(list_json);
  const auto original = types.dump();

  // Add new type. Use suffixes that no built-in type claims so the lookup
  // below unambiguously resolves to this newly added type.
  nlohmann::json new_type;
  new_type["name"] = "CustomCode";
  new_type["suffixes"] = nlohmann::json::array({"cc1", "cc2", "cc3"});
  new_type["isNewable"] = true;
  new_type["isSearchable"] = true;
  new_type["displayName"] = "Custom Code Files";
  types.push_back(new_type);

  // Set the new list
  std::string new_json = types.dump();
  err = vxcore_filetype_set(ctx, new_json.c_str());
  ASSERT_EQ(err, VXCORE_OK);

  // Verify it was added
  char *updated_json = nullptr;
  err = vxcore_filetype_list(ctx, &updated_json);
  ASSERT_EQ(err, VXCORE_OK);

  nlohmann::json updated = nlohmann::json::parse(updated_json);
  vxcore_string_free(updated_json);
  ASSERT_EQ(updated, types);

  // Verify lookup works
  char *lookup_json = nullptr;
  err = vxcore_filetype_get_by_suffix(ctx, "cc2", &lookup_json);
  ASSERT_EQ(err, VXCORE_OK);

  nlohmann::json lookup = nlohmann::json::parse(lookup_json);
  vxcore_string_free(lookup_json);
  ASSERT_EQ(lookup["name"], "CustomCode");
  ASSERT_TRUE(lookup["isSearchable"]);

  ASSERT_EQ(vxcore_filetype_set(ctx, original.c_str()), VXCORE_OK);

  vxcore_context_destroy(ctx);
  std::cout << "  ✓ test_filetype_set_add_type passed" << std::endl;
  return 0;
}

// Test vxcore_filetype_set: duplicate names should fail
int test_filetype_set_duplicate_name() {
  std::cout << "  Running test_filetype_set_duplicate_name..." << std::endl;
  vxcore_set_test_mode(1);

  VxCoreContextHandle ctx = nullptr;
  VxCoreError err = vxcore_context_create(nullptr, &ctx);
  ASSERT_EQ(err, VXCORE_OK);

  // Create array with duplicate names (case-insensitive)
  nlohmann::json types = nlohmann::json::array();
  types.push_back(
      {{"name", "Type1"}, {"suffixes", {"a"}}, {"isNewable", true}, {"displayName", "Type 1"}});
  types.push_back(
      {{"name", "type1"}, {"suffixes", {"b"}}, {"isNewable", true}, {"displayName", "Type 1 Dup"}});

  std::string json_str = types.dump();
  err = vxcore_filetype_set(ctx, json_str.c_str());
  ASSERT_EQ(err, VXCORE_ERR_INVALID_PARAM);

  vxcore_context_destroy(ctx);
  std::cout << "  ✓ test_filetype_set_duplicate_name passed" << std::endl;
  return 0;
}

// Test vxcore_filetype_set: empty name should fail
int test_filetype_set_empty_name() {
  std::cout << "  Running test_filetype_set_empty_name..." << std::endl;
  vxcore_set_test_mode(1);

  VxCoreContextHandle ctx = nullptr;
  VxCoreError err = vxcore_context_create(nullptr, &ctx);
  ASSERT_EQ(err, VXCORE_OK);

  nlohmann::json types = nlohmann::json::array();
  types.push_back(
      {{"name", ""}, {"suffixes", {"x"}}, {"isNewable", true}, {"displayName", "Empty"}});

  std::string json_str = types.dump();
  err = vxcore_filetype_set(ctx, json_str.c_str());
  ASSERT_EQ(err, VXCORE_ERR_INVALID_PARAM);

  vxcore_context_destroy(ctx);
  std::cout << "  ✓ test_filetype_set_empty_name passed" << std::endl;
  return 0;
}

// Test vxcore_filetype_set: invalid JSON should fail
int test_filetype_set_invalid_json() {
  std::cout << "  Running test_filetype_set_invalid_json..." << std::endl;
  vxcore_set_test_mode(1);

  VxCoreContextHandle ctx = nullptr;
  VxCoreError err = vxcore_context_create(nullptr, &ctx);
  ASSERT_EQ(err, VXCORE_OK);

  err = vxcore_filetype_set(ctx, "not valid json");
  ASSERT_EQ(err, VXCORE_ERR_JSON_PARSE);

  // Also test non-array JSON
  err = vxcore_filetype_set(ctx, "{\"name\": \"test\"}");
  ASSERT_EQ(err, VXCORE_ERR_INVALID_PARAM);

  vxcore_context_destroy(ctx);
  std::cout << "  ✓ test_filetype_set_invalid_json passed" << std::endl;
  return 0;
}

// Test vxcore_filetype_set: remove types by omission
int test_filetype_set_remove_type() {
  std::cout << "  Running test_filetype_set_remove_type..." << std::endl;
  vxcore_set_test_mode(1);

  VxCoreContextHandle ctx = nullptr;
  VxCoreError err = vxcore_context_create(nullptr, &ctx);
  ASSERT_EQ(err, VXCORE_OK);

  char *original_json = nullptr;
  ASSERT_EQ(vxcore_filetype_list(ctx, &original_json), VXCORE_OK);
  ASSERT_NOT_NULL(original_json);
  const std::string original(original_json);
  vxcore_string_free(original_json);

  // Set only 2 types (removing the defaults)
  nlohmann::json types = nlohmann::json::array();
  types.push_back({{"name", "Markdown"},
                   {"suffixes", {"md"}},
                   {"isNewable", true},
                   {"displayName", "Markdown"}});
  types.push_back({{"name", "Others"},
                   {"suffixes", nlohmann::json::array()},
                   {"isNewable", true},
                   {"displayName", "Others"}});

  std::string json_str = types.dump();
  err = vxcore_filetype_set(ctx, json_str.c_str());
  ASSERT_EQ(err, VXCORE_OK);

  // Verify only 2 remain
  char *list_json = nullptr;
  err = vxcore_filetype_list(ctx, &list_json);
  ASSERT_EQ(err, VXCORE_OK);

  nlohmann::json result = nlohmann::json::parse(list_json);
  vxcore_string_free(list_json);
  ASSERT_EQ(result.size(), 2);
  ASSERT_EQ(result[0]["name"], "Markdown");
  ASSERT_EQ(result[1]["name"], "Others");
  ASSERT_TRUE(result[0]["isSearchable"]);   // Legacy Markdown entry migrates to searchable.
  ASSERT_FALSE(result[1]["isSearchable"]);  // Legacy Others entry remains excluded.

  ASSERT_EQ(vxcore_filetype_set(ctx, original.c_str()), VXCORE_OK);

  vxcore_context_destroy(ctx);
  std::cout << "  ✓ test_filetype_set_remove_type passed" << std::endl;
  return 0;
}

int test_filetype_saved_registry_migrations() {
  using nlohmann::json;
  vxcore_set_test_mode(1);
  VxCoreContextHandle ctx = nullptr;
  ASSERT_EQ(vxcore_context_create(nullptr, &ctx), VXCORE_OK);
  char *raw = nullptr;
  ASSERT_EQ(vxcore_context_get_config(ctx, &raw), VXCORE_OK);
  ASSERT_NOT_NULL(raw);
  const auto original = json::parse(raw);
  vxcore_string_free(raw);
  raw = nullptr;
  ASSERT_EQ(vxcore_context_get_config_path(ctx, &raw), VXCORE_OK);
  ASSERT_NOT_NULL(raw);
  const auto config_path = std::filesystem::u8path(raw);
  vxcore_string_free(raw);
  vxcore_context_destroy(ctx);
  ctx = nullptr;

  const json rows = json::array(
      {{{"name", "Text"},
        {"suffixes", {"TxT"}},
        {"displayName", "My notes"},
        {"isNewable", false},
        {"isSearchable", false},
        {"metadata", {{"displayName_ja_JP", "ノート"}, {"custom", {3, false, "value"}}}}},
       {{"name", "Others"},
        {"suffixes", json::array()},
        {"displayName", "Other files"},
        {"isNewable", true},
        {"isSearchable", false}}});
  json registries = json::array({json{{"fileTypes", rows}}});
  for (const auto &version : json::array({nullptr, false, "invalid", -1, 0, 1, 2, 3, 4, 5, 17})) {
    registries.push_back({{"fileTypes", rows}, {"schemaVersion", version}});
  }
  for (const auto &registry : registries) {
    auto input = original;
    input["fileTypes"] = registry;
    {
      std::ofstream file(config_path, std::ios::binary | std::ios::trunc);
      ASSERT_TRUE(file.is_open());
      file << input.dump(2);
      file.close();
      ASSERT_TRUE(file.good());
    }
    ASSERT_EQ(vxcore_context_create(nullptr, &ctx), VXCORE_OK);
    ASSERT_NOT_NULL(ctx);
    raw = nullptr;
    ASSERT_EQ(vxcore_context_get_config(ctx, &raw), VXCORE_OK);
    ASSERT_NOT_NULL(raw);
    const auto loaded = json::parse(raw)["fileTypes"];
    vxcore_string_free(raw);
    const auto version = registry.value("schemaVersion", json(0));
    const int input_version =
        version.is_number_integer() && version.get<int>() > 0 ? version.get<int>() : 0;
    auto expected_rows = rows;
    if (input_version == 0) {
      expected_rows.push_back({{"name", "Typst"},
                               {"suffixes", {"typst"}},
                               {"displayName", "Typst"},
                               {"isNewable", true},
                               {"isSearchable", true}});
    }
    if (input_version < 2) {
      expected_rows.push_back({{"name", "TODO"},
                               {"suffixes", {"todo"}},
                               {"displayName", "TODO"},
                               {"isNewable", true},
                               {"isSearchable", true}});
    }
    if (input_version < 3) {
      expected_rows.push_back({{"name", "RichText"},
                               {"suffixes", {"vhtml"}},
                               {"displayName", "Rich Text"},
                               {"isNewable", true},
                               {"isSearchable", true}});
    }
    if (input_version < 4) {
      expected_rows.push_back({{"name", "AsciiDoc"},
                               {"suffixes", {"adoc", "asciidoc", "asc"}},
                               {"displayName", "AsciiDoc"},
                               {"isNewable", true},
                               {"isSearchable", true}});
    }
    if (input_version < 5) {
      expected_rows.push_back({{"name", "Momo"},
                               {"suffixes", {"momo"}},
                               {"displayName", "Momo"},
                               {"isNewable", true},
                               {"isSearchable", true}});
    }
    ASSERT_EQ(loaded["fileTypes"], expected_rows);
    ASSERT_EQ(loaded["schemaVersion"], input_version > 5 ? input_version : 5);

    // A disk restart must retain the upgraded schema before and after deletion.
    ASSERT_EQ(vxcore_filetype_set(ctx, expected_rows.dump().c_str()), VXCORE_OK);
    vxcore_context_destroy(ctx);
    ctx = nullptr;
    ASSERT_EQ(vxcore_context_create(nullptr, &ctx), VXCORE_OK);
    raw = nullptr;
    ASSERT_EQ(vxcore_context_get_config(ctx, &raw), VXCORE_OK);
    ASSERT_NOT_NULL(raw);
    ASSERT_EQ(json::parse(raw)["fileTypes"], loaded);
    vxcore_string_free(raw);

    json retained = json::array();
    for (const auto &row : expected_rows) {
      if (row["name"] != "TODO" && row["name"] != "RichText" && row["name"] != "AsciiDoc" &&
          row["name"] != "Momo") {
        retained.push_back(row);
      }
    }
    ASSERT_EQ(vxcore_filetype_set(ctx, retained.dump().c_str()), VXCORE_OK);
    for (int restart = 0; restart < 2; ++restart) {
      vxcore_context_destroy(ctx);
      ctx = nullptr;
      ASSERT_EQ(vxcore_context_create(nullptr, &ctx), VXCORE_OK);
      raw = nullptr;
      ASSERT_EQ(vxcore_context_get_config(ctx, &raw), VXCORE_OK);
      ASSERT_NOT_NULL(raw);
      const auto saved = json::parse(raw)["fileTypes"];
      vxcore_string_free(raw);
      ASSERT_EQ(saved["fileTypes"], retained);
      ASSERT_EQ(saved["schemaVersion"], loaded["schemaVersion"]);
      raw = nullptr;
      ASSERT_EQ(vxcore_filetype_get_by_name(ctx, "TODO", &raw), VXCORE_ERR_NOT_FOUND);
      ASSERT_NULL(raw);
      ASSERT_EQ(vxcore_filetype_get_by_suffix(ctx, "ToDo", &raw), VXCORE_OK);
      ASSERT_NOT_NULL(raw);
      ASSERT_EQ(json::parse(raw)["name"], "Others");
      vxcore_string_free(raw);
      raw = nullptr;
      ASSERT_EQ(vxcore_filetype_get_by_name(ctx, "RichText", &raw), VXCORE_ERR_NOT_FOUND);
      ASSERT_NULL(raw);
      ASSERT_EQ(vxcore_filetype_get_by_suffix(ctx, "vHtMl", &raw), VXCORE_OK);
      ASSERT_NOT_NULL(raw);
      ASSERT_EQ(json::parse(raw)["name"], "Others");
      vxcore_string_free(raw);
      raw = nullptr;
      ASSERT_EQ(vxcore_filetype_get_by_name(ctx, "AsciiDoc", &raw), VXCORE_ERR_NOT_FOUND);
      ASSERT_NULL(raw);
      for (const auto *suffix : {"AdOc", "ASCIIDOC", "asc"}) {
        raw = nullptr;
        ASSERT_EQ(vxcore_filetype_get_by_suffix(ctx, suffix, &raw), VXCORE_OK);
        ASSERT_NOT_NULL(raw);
        ASSERT_EQ(json::parse(raw)["name"], "Others");
        vxcore_string_free(raw);
      }
      raw = nullptr;
      ASSERT_EQ(vxcore_filetype_get_by_name(ctx, "Momo", &raw), VXCORE_ERR_NOT_FOUND);
      ASSERT_NULL(raw);
      ASSERT_EQ(vxcore_filetype_get_by_suffix(ctx, "MoMo", &raw), VXCORE_OK);
      ASSERT_NOT_NULL(raw);
      ASSERT_EQ(json::parse(raw)["name"], "Others");
      vxcore_string_free(raw);
      ASSERT_EQ(vxcore_filetype_set(ctx, retained.dump().c_str()), VXCORE_OK);
    }
    vxcore_context_destroy(ctx);
    ctx = nullptr;
  }
  std::ofstream restore(config_path, std::ios::binary | std::ios::trunc);
  ASSERT_TRUE(restore.is_open());
  restore << original.dump(2);
  restore.close();
  ASSERT_TRUE(restore.good());
  return 0;
}

int main() {
  std::cout << "Running filetype tests..." << std::endl;

  vxcore_set_test_mode(1);
  vxcore_clear_test_directory();

  RUN_TEST(test_filetype_defaults);
  RUN_TEST(test_filetype_typst_routing);
  RUN_TEST(test_filetype_todo_routing);
  RUN_TEST(test_filetype_richtext_routing);
  RUN_TEST(test_filetype_asciidoc_routing);
  RUN_TEST(test_filetype_momo_routing);
  RUN_TEST(test_filetype_get_by_suffix_md);
  RUN_TEST(test_filetype_get_by_suffix_unknown);
  RUN_TEST(test_filetype_case_insensitive);
  RUN_TEST(test_filetype_pdf_not_newable);
  RUN_TEST(test_filetype_display_name_default);
  RUN_TEST(test_filetype_display_name_locale);
  RUN_TEST(test_filetype_c_api_list);
  RUN_TEST(test_filetype_c_api_suffix);
  RUN_TEST(test_filetype_c_api_name);
  RUN_TEST(test_filetype_c_api_name_not_found);
  RUN_TEST(test_filetype_name_case_insensitive);
  RUN_TEST(test_filetype_set_add_type);
  RUN_TEST(test_filetype_set_duplicate_name);
  RUN_TEST(test_filetype_set_empty_name);
  RUN_TEST(test_filetype_set_invalid_json);
  RUN_TEST(test_filetype_set_remove_type);
  RUN_TEST(test_filetype_saved_registry_migrations);

  std::cout << "✓ All filetype tests passed" << std::endl;
  return 0;
}
