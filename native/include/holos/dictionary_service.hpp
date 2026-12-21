#pragma once

#include <cstddef>
#include <filesystem>
#include <map>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace holos {

inline constexpr std::size_t max_dictionary_text_code_points = 128;
inline constexpr std::size_t max_dictionary_context_code_points = 256;
inline constexpr std::size_t max_dictionary_request_bytes = 16 * 1024;
inline constexpr std::size_t max_dictionary_result_entries = 100;
inline constexpr std::size_t max_dictionary_response_bytes = 128 * 1024;
inline constexpr std::string_view dictionary_privacy_policy = "no_retention_local_only";

struct DictionarySourceInfo {
    std::string id;
    std::string name;
    std::string source_lang;
    std::string target_lang;
    std::string license;
    std::string attribution;
    std::string version;
    std::size_t entry_count = 0;
    std::vector<std::string> modes;
    bool local_only = true;
};

struct DictionaryLanguagePair {
    std::string source;
    std::string target;
    std::vector<std::string> modes;
};

struct DictionaryEntry {
    std::string headword;
    std::string stressed;
    std::string lemma;
    std::string pos;
    std::string definition;
    std::string translation;
    std::string example;
    std::string source_lang;
    std::string target_lang;
    std::string source_id;
    std::string source_name;
    std::string license;
};

struct DictionaryLookupRequest {
    std::string text;
    std::string source_lang = "auto";
    std::string target_lang;
    std::string mode = "lookup"; // "lookup" or "translate"
    bool allow_external_transfer = false;
    std::optional<std::string> approved_context;
    std::size_t offset = 0;
    std::optional<std::size_t> limit;
    std::string owner_scope;
};

struct DictionaryLookupResponse {
    std::string mode;
    // "found", "ambiguous", "not_found", "unsupported_language_pair", "response_too_large"
    std::string status;
    std::string query;
    std::string normalized_query;
    std::string source_lang;
    std::string target_lang;
    std::string source_id;
    std::string source_version;
    bool external_transfer = false;
    std::string privacy_policy = std::string(dictionary_privacy_policy);
    bool context_used = false;
    std::string translation;
    std::size_t total_matches = 0;
    std::size_t returned_matches = 0;
    // True when additional matches remain after the returned page
    // (returned_matches < total_matches - min(offset, total_matches)) for both Lookup and Translate.
    bool truncated = false;
    std::vector<DictionaryEntry> entries;
};

class DictionaryService {
public:
    explicit DictionaryService(const std::filesystem::path& source_path);

    const std::string& source_id() const noexcept { return source_id_; }
    const std::string& source_version() const noexcept { return source_version_; }
    const std::vector<std::string>& modes() const noexcept { return modes_; }
    const std::vector<DictionarySourceInfo>& sources() const noexcept { return sources_; }
    const std::vector<DictionaryLanguagePair>& language_pairs() const noexcept { return language_pairs_; }

    DictionaryLookupResponse lookup(const DictionaryLookupRequest& request) const;

    static std::string normalize_apostrophes(std::string_view raw);
    static std::string strip_stress_marks(std::string_view raw);
    static std::string normalize_for_lookup(std::string_view raw);
    static std::string detect_language(std::string_view raw);
    static std::size_t count_utf8_code_points(std::string_view text, bool& valid_utf8);

private:
    struct Pack {
        DictionarySourceInfo info;
        std::map<std::string, std::vector<DictionaryEntry>> index;
    };

    void load_pack_file(const std::filesystem::path& file_path, std::string& digest_input);
    void rebuild_metadata(const std::string& digest_input);

    std::vector<Pack> packs_;
    std::vector<std::string> modes_;
    std::vector<DictionarySourceInfo> sources_;
    std::vector<DictionaryLanguagePair> language_pairs_;
    std::string source_id_;
    std::string source_version_;
};

} // namespace holos
