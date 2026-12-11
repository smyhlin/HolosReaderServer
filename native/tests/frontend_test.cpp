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
        // Outer punctuation parity with Reader UkrainianIpa.kt (#223/#228)
        require(ipa("(ей),") == "(ei̯),", "parenthesized diphthong failed coda rule");
        require(ipa("(бі́),") == "(ˈbʲi),", "parenthesized stressed rank misplaced stress");
        require(ipa("(е́с)") == "(ˈɛs)", "parenthesized rank failed outer punct strip");
        // Apostrophe variant IPA parity with Reader UkrainianIpa.kt (#228 / Server #37)
        require(ipa("П'ять м’ятних обʼєктів на подвір'ї.") ==
                "pjɐtʲ mjɐtnɪx ɔbjektʲiu̯ nɐ pɔdʲʋʲirji.",
                "typographic apostrophe variants must keep preceding consonant hard");
        require(ipa(spell_literal_digits("5 9")) == "pjɐtʲ ˈdɛʋjɐtʲ",
                "spell_literal_digits apostrophes must not palatalize preceding consonant");

        // Clause-aware boundary planner & combining-mark exclusion
        const std::string long_unstressed =
            "Коли туман розсіявся довкола нього, він стояв уже на зовсім іншій ділянці мапи, "
            "де повітря було настільки густим від пилу та диму, що його буквально відчувалося на язику.";
        const std::string long_stressed =
            "Коли́ тума́н розсі́явся довко́ла ньо́го, він стоя́в уже́ на зо́всім і́ншій діля́нці ма́пи, "
            "де пові́тря було́ насті́льки густи́м від пи́лу та ди́му, що його́ буква́льно відчува́лося на язику́.";
        const auto p180_u = plan_speech_spans(long_unstressed, 180, true);
        const auto p180_s = plan_speech_spans(long_stressed, 180, true);
        require(p180_u.size() == 1 && p180_s.size() == 1,
                "180 soft-point sentence with combining stress must not split");
        const auto p100_u = plan_speech_spans(long_unstressed, 100, true);
        const auto p100_s = plan_speech_spans(long_stressed, 100, true);
        require(p100_u.size() == p100_s.size() && p100_u.size() == 2,
                "100 soft-point stressed and unstressed must split identically at clause");
        require(p100_u[1].break_before == SpanBreak::Clause &&
                p100_u[1].text.find("на язику.") != std::string::npos &&
                p100_s[1].text.find("на язику́.") != std::string::npos,
                "clause split must preserve 'на язику.' intact");

        // Forced split without punctuation must not strand preposition 'на'
        const std::string no_punct =
            "Слова йдуть без жодного розділового знака дуже довго поки нарешті ми не виходимо на язику";
        const auto forced = plan_speech_spans(no_punct, 84, true);
        require(forced.size() == 2 && forced[1].break_before == SpanBreak::Forced &&
                forced[0].text.rfind(" на") != forced[0].text.size() - 3,
                "forced split must not strand dangling preposition");

        // Also verify 'під ним:' stays together at 180
        const std::string fortress =
            "Попереду на тлі обрію здіймалася велетенська сталева фортеця — її мури наїжачилися "
            "облоговими машинами, а стяги шалено лопотіли на вітрі, що тхнув попелом і чимось іще "
            "гіршим під ним: запахом, який обіцяв, що бій уже розпочався.";
        const auto f180 = plan_speech_spans(fortress, 180, true);
        require(f180.size() == 2 && f180[1].break_before == SpanBreak::Clause &&
                f180[1].text.find("під ним:") != std::string::npos,
                "fortress clause split must not break 'під ним:'");

        // StressDictionary authored grave protection & 4-apostrophe-variant lookup parity (#228 / Server #37)
        {
            const auto tmp_dict = std::filesystem::temp_directory_path() / "holos_d12_stress_parity_test.tsv";
            {
                std::ofstream out(tmp_dict, std::ios::binary | std::ios::trunc);
                out << "замок\t-\n"
                    << "коло\t2\n"
                    << "п'ять\t3\n"
                    << "привіт\t5\n"
                    << "слово\t3\n";
            }
            struct Cleanup {
                std::filesystem::path p;
                ~Cleanup() { std::error_code ec; std::filesystem::remove(p, ec); }
            } cleanup{tmp_dict};
            StressDictionary mini_dict(tmp_dict);
            require(mini_dict.apply("коло") == "ко́ло", "dictionary must stress unstressed entry");
            require(mini_dict.apply("коло̀") == "коло̀", "authored combining grave must stay protected");
            require(mini_dict.apply("при́віт") == "при́віт", "authored combining acute must stay protected");
            require(mini_dict.apply("замок") == "замок", "ambiguous '-' entry must remain unstressed");
            require(mini_dict.apply("п'ять") == "п'я́ть", "ASCII apostrophe lookup failed");
            require(mini_dict.apply("п’ять") == "п’я́ть", "U+2019 apostrophe lookup must preserve surface char");
            require(mini_dict.apply("пʼять") == "пʼя́ть", "U+02BC apostrophe lookup must preserve surface char");
            require(mini_dict.apply("п`ять") == "п`я́ть", "backtick apostrophe lookup must preserve surface char");
            require(mini_dict.apply("`слово`") == "`сло́во`", "markdown backticks must stay outside word");
        }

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
