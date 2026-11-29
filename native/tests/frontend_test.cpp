#include "frontend.hpp"

#include <array>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <stdexcept>
#include <string>

using namespace holos::frontend;

static void require(bool condition, const char* msg) {
    if (!condition) {
        throw std::runtime_error(msg);
    }
}

static std::string unescape(std::string_view text) {
    std::string out;
    for (size_t i = 0; i < text.size(); ++i) {
        if (text[i] != '\\') {
            out.push_back(text[i]);
            continue;
        }
        ++i;
        require(i < text.size(), "broken fixture escape");
        switch (text[i]) {
        case 'n': out.push_back('\n'); break;
        case 'r': out.push_back('\r'); break;
        case 't': out.push_back('\t'); break;
        case '\\': out.push_back('\\'); break;
        default: throw std::runtime_error("unknown fixture escape");
        }
    }
    return out;
}

int main(int argc, char** argv) {
    try {
        require(argc == 2 || argc == 5, "usage: frontend_test ipa.tsv [stress.tsv inputs expected]");
        std::ifstream fixture(argv[1]);
        require(bool(fixture), "missing IPA fixtures");
        std::string line;
        std::getline(fixture, line);
        size_t tested = 0;
        while (std::getline(fixture, line)) {
            const size_t tab = line.find('\t');
            require(tab != std::string::npos, "malformed test fixture");
            const auto source = unescape(line.substr(0, tab)), expected = unescape(line.substr(tab + 1));
            const auto actual = ipa(source);
            if (actual != expected) {
                std::cerr << "IPA fixture mismatch: " << source << "; expected " << expected
                          << "; actual " << actual << '\n';
                return 1;
            }
            ++tested;
        }
        require(tested == 299, "IPA fixtures incomplete");
        require(spell_literal_digits("Код 012. А９Б") == "Код нуль оди́н два. А де́в’ять Б",
                "digit pronunciation or boundaries");
        const std::string prepared = "Четвертого квітня. Було дванадцять!";
        require(spell_literal_digits(prepared) == prepared, "already verbalized text changed");
        require(spell_literal_digits("3,14?") == "три,оди́н чоти́ри?", "punctuation changed");
        require(contains_ukrainian(spell_literal_digits("12")), "numeric-only span would be dropped");
        const auto spans = speech_spans("Перша фраза. Друга фраза!\r\n\r\nТретя.");
        require((spans == std::vector<std::pair<std::string, bool>>{
                             {"Перша фраза.", false}, {"Друга фраза!", true}, {"Третя.", true}}),
                "span segmentation mismatch");
        require(speech_spans("Один\r\nрядок.").size() == 1, "CRLF split incorrectly");
        std::string long_word;
        for (int n = 0; n < 220; ++n) {
            long_word += "а";
        }
        const auto contextual = speech_spans("Пані Г. сказала: «Місто прокинулося!» Мандрівники пішли далі.",180,true);
        require(contextual.size()==2 && contextual.front().first.find("сказала")!=std::string::npos,
                "Prepared span split a Ukrainian initial or joined two complete sentences");
        const auto phrase = std::string("Вона довго дивилася в темне вікно і думала про теплий вечір, ") +
                            "а потім повернулася до великого столу, щоб продовжити розмову.";
        require(speech_spans(phrase).size()>1 && speech_spans(phrase,180,true).size()==1,
                "Prepared contextual phrase was split at the legacy length");
        const auto long_spans = speech_spans(long_word);
        require(long_spans.size() == 3 && long_spans[0].first.size() == 200
                    && long_spans[2].first.size() == 40, "scalar limit not honored");
        require(contains_ukrainian("English, і!") && !contains_ukrainian("English!"),
                "language eligibility mismatch");
        const std::unordered_map<char32_t, std::int64_t> ids{{U'z', 12}, {U'ɔ', 77}, {U' ', 25}};
        require(encode_with_boundaries("zɔ 🙂", ids) == std::vector<std::int64_t>{0, 12, 77, 25, 0},
                "boundaries or unknown token semantics differ");
        std::cout << tested << " upstream IPA fixtures and segmentation/tokenizer passed\n";
        if (argc == 5) {
            StressDictionary dictionary(argv[2]);
            std::ifstream inputs(argv[3]), results(argv[4]);
            require(bool(inputs) && bool(results), "missing stress fixture");
            std::string text, expected;
            size_t checked = 0;
            while (std::getline(inputs, text)) {
                require(bool(std::getline(results, expected)), "missing stress output fixture");
                const auto actual = dictionary.apply(text);
                if (actual != expected) {
                    std::cerr << "Stress fixture mismatch: " << text << "; expected " << expected
                              << "; actual " << actual << '\n';
                    return 1;
                }
                ++checked;
            }
            require(checked == 505 && !std::getline(results, expected), "stress fixtures incomplete");
            std::cout << checked << " full-dictionary stress fixtures passed\n";
        }
    } catch (const std::exception& error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
