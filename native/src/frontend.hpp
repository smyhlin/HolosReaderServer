#pragma once

#include <cstdint>
#include <filesystem>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>

namespace holos::frontend {

[[nodiscard]] bool has_literal_digits(std::string_view text);
[[nodiscard]] std::string spell_literal_digits(std::string_view text);
[[nodiscard]] std::string ipa(std::string_view text);
[[nodiscard]] bool contains_ukrainian(std::string_view text);
enum class SpanBreak { None, Forced, Clause, Sentence };

struct SpeechSpan {
    std::string text;
    SpanBreak break_before{SpanBreak::None};
    std::size_t utf16_start{0};
    std::size_t utf16_end{0};
};

[[nodiscard]] std::vector<SpeechSpan> plan_speech_spans(
    std::string_view text, std::size_t limit = 100, bool prepared = false);
[[nodiscard]] std::vector<std::pair<std::string, bool>> speech_spans(
    std::string_view text, std::size_t limit = 100, bool prepared = false);
[[nodiscard]] std::vector<std::int64_t> encode_with_boundaries(
    std::string_view phonemes, const std::unordered_map<char32_t, std::int64_t>& ids);

// Load the optional, checksum-pinned stress.native.tsv extracted at provisioning.
// No Python runtime, no dictionary changes and no logging of source text.
class StressDictionary final {
public:
    explicit StressDictionary(const std::filesystem::path& file);
    [[nodiscard]] std::string apply(std::string_view text) const;

private:
    std::string data_;
    std::vector<std::uint32_t> offsets_;
    [[nodiscard]] std::pair<std::string_view, std::string_view> entry(std::uint32_t offset) const;
    [[nodiscard]] std::string_view positions(std::string_view key) const;
};

}  // namespace holos::frontend
