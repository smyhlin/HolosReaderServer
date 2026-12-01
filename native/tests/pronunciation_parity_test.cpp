#include "frontend.hpp"
#include "holos/gateway.hpp"
#include <nlohmann/json.hpp>

#include <arpa/inet.h>
#include <sys/socket.h>
#include <unistd.h>

#include <array>
#include <fstream>
#include <iostream>
#include <mutex>
#include <stdexcept>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

namespace {
constexpr std::string_view kToken = "ABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789";

void require(bool condition, const std::string& msg) {
    if (!condition) {
        throw std::runtime_error(msg);
    }
}

class RecordingEngine final : public holos::Engine {
public:
    std::mutex mu;
    std::string last_text;
    bool last_was_prepared = false;
    int calls = 0;

    std::string_view backend() const noexcept override { return "onnx-parity-test"; }
    bool supports_prepared_text() const noexcept override { return true; }
    bool valid_prepared_text(std::string_view text) const override {
        return !holos::frontend::has_literal_digits(text);
    }

    holos::EngineResult synthesize(std::string_view text, float, holos::PcmSink& sink) override {
        {
            std::lock_guard lock(mu);
            last_text = std::string(text);
            last_was_prepared = false;
            ++calls;
        }
        return sink.send(std::array<std::int16_t, 2>{1, -1})
            ? holos::EngineResult::completed
            : holos::EngineResult::cancelled;
    }

    holos::EngineResult synthesize_prepared(std::string_view text, float, holos::PcmSink& sink) override {
        {
            std::lock_guard lock(mu);
            last_text = std::string(text);
            last_was_prepared = true;
            ++calls;
        }
        return sink.send(std::array<std::int16_t, 2>{2, -2})
            ? holos::EngineResult::completed
            : holos::EngineResult::cancelled;
    }
};

std::string http_post_synthesize(std::uint16_t port, const nlohmann::json& body_json) {
    const std::string body = body_json.dump();
    std::string req = "POST /v1/synthesize HTTP/1.1\r\n"
                      "Host: localhost\r\n"
                      "Authorization: Bearer " + std::string(kToken) + "\r\n"
                      "Content-Type: application/json\r\n"
                      "Content-Length: " + std::to_string(body.size()) + "\r\n"
                      "Connection: close\r\n\r\n" + body;

    int fd = ::socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0);
    require(fd >= 0, "socket failed");
    timeval tv{5, 0};
    ::setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    addr.sin_port = htons(port);
    if (::connect(fd, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) != 0) {
        ::close(fd);
        throw std::runtime_error("connect failed");
    }
    std::string_view rem = req;
    while (!rem.empty()) {
        auto n = ::send(fd, rem.data(), rem.size(), MSG_NOSIGNAL);
        if (n <= 0) {
            ::close(fd);
            throw std::runtime_error("send failed");
        }
        rem.remove_prefix(static_cast<std::size_t>(n));
    }
    std::string resp;
    std::array<char, 4096> buf{};
    for (;;) {
        auto n = ::recv(fd, buf.data(), buf.size(), 0);
        if (n == 0 || (n < 0 && errno == ECONNRESET)) break;
        if (n < 0) {
            ::close(fd);
            throw std::runtime_error("recv failed");
        }
        resp.append(buf.data(), static_cast<std::size_t>(n));
    }
    ::close(fd);
    return resp;
}

int status_code(std::string_view resp) {
    const auto sp1 = resp.find(' ');
    require(sp1 != std::string_view::npos && resp.size() >= sp1 + 4, "malformed HTTP response");
    return std::stoi(std::string(resp.substr(sp1 + 1, 3)));
}

std::string response_body(std::string_view resp) {
    const auto sep = resp.find("\r\n\r\n");
    require(sep != std::string_view::npos, "missing HTTP header terminator");
    return std::string(resp.substr(sep + 4));
}

}  // namespace

int main(int argc, char** argv) {
    try {
        require(argc == 2, "usage: pronunciation_parity_test <uk-pronunciation-corpus-v1.json>");
        std::ifstream file(argv[1]);
        require(bool(file), std::string("failed to open corpus: ") + argv[1]);
        nlohmann::json corpus;
        file >> corpus;

        require(corpus.at("schemaVersion") == "uk-pronunciation-corpus-v1", "schemaVersion mismatch");
        require(corpus.at("preparedTextMode") == "reader-prepared-v1", "preparedTextMode mismatch");
        require(corpus.at("license") == "CC0-1.0", "license mismatch");

        auto engine = std::make_shared<RecordingEngine>();
        holos::Gateway gateway("127.0.0.1", 0, kToken, engine);
        std::thread worker([&] { gateway.serve(); });
        struct Stop {
            holos::Gateway& g;
            std::thread& t;
            ~Stop() { g.stop(); t.join(); }
        } stop{gateway, worker};

        const auto port = gateway.port();
        std::size_t norm_count = 0;
        for (const auto& entry : corpus.at("normalizationCases")) {
            const auto id = entry.at("id").get<std::string>();
            const auto input = entry.at("input").get<std::string>();
            const auto expected_prepared = entry.at("expectedPrepared").get<std::string>();
            const auto expected_ipa = entry.at("expectedIpa").get<std::string>();
            const auto& sc = entry.at("serverContract");
            const bool raw_has_digits = sc.at("rawHasDigits").get<bool>();
            const auto raw_spelled = sc.at("rawSpelledFallback").get<std::string>();

            require(holos::frontend::has_literal_digits(input) == raw_has_digits,
                    "rawHasDigits mismatch [" + id + "]");
            require(!holos::frontend::has_literal_digits(expected_prepared),
                    "expectedPrepared contains digits [" + id + "]");

            // 1. Prepared contract rejects raw digit-bearing text with 422 invalid_prepared_text.
            if (raw_has_digits) {
                const int calls_before = engine->calls;
                const auto resp = http_post_synthesize(port, {
                    {"text", input},
                    {"textMode", "reader-prepared-v1"},
                });
                require(status_code(resp) == 422, "raw digit input must return 422 in prepared mode [" + id + "]");
                require(response_body(resp).find("invalid_prepared_text") != std::string::npos,
                        "expected invalid_prepared_text body [" + id + "]");
                require(engine->calls == calls_before, "422 must not invoke engine [" + id + "]");
            }

            // 2. Prepared contract accepts expectedPrepared verbatim (skips double lexical normalization).
            {
                const auto resp = http_post_synthesize(port, {
                    {"text", expected_prepared},
                    {"textMode", "reader-prepared-v1"},
                });
                require(status_code(resp) == 200, "prepared text must return 200 [" + id + "]");
                std::lock_guard lock(engine->mu);
                require(engine->last_was_prepared, "must route to synthesize_prepared [" + id + "]");
                require(engine->last_text == expected_prepared,
                        "prepared text mutated before engine [" + id + "]");
            }

            // 3. Raw contract accepts raw input and uses spell_literal_digits fallback (no double-norm on prepared).
            {
                const auto resp = http_post_synthesize(port, {{"text", input}});
                require(status_code(resp) == 200, "raw input must return 200 [" + id + "]");
                std::lock_guard lock(engine->mu);
                require(!engine->last_was_prepared, "raw mode must route to synthesize [" + id + "]");
                require(engine->last_text == input, "raw text mutated before engine [" + id + "]");
            }
            require(holos::frontend::spell_literal_digits(input) == raw_spelled,
                    "raw spell_literal_digits mismatch [" + id + "]");
            require(holos::frontend::spell_literal_digits(expected_prepared) == expected_prepared,
                    "prepared text altered by spell_literal_digits [" + id + "]");

            // 4. IPA parity with Reader UkrainianIpa.transcribe(expectedPrepared, monosyllabicAllophones=false).
            const auto actual_ipa = holos::frontend::ipa(expected_prepared);
            require(actual_ipa == expected_ipa,
                    "IPA parity mismatch [" + id + "]: expected '" + expected_ipa + "' actual '" + actual_ipa + "'");
            ++norm_count;
        }

        // 5. Stress and override cases: prepared acceptance + IPA parity.
        std::size_t stress_count = 0;
        for (const auto& entry : corpus.at("stressAndOverrideCases")) {
            const auto id = entry.at("id").get<std::string>();
            const auto prepared = entry.at("expectedPreparedWithStress").get<std::string>();
            const auto expected_ipa = entry.at("expectedIpa").get<std::string>();
            require(!holos::frontend::has_literal_digits(prepared), "stressed prepared has digits [" + id + "]");
            const auto resp = http_post_synthesize(port, {
                {"text", prepared},
                {"textMode", "reader-prepared-v1"},
            });
            require(status_code(resp) == 200, "stressed prepared must return 200 [" + id + "]");
            {
                std::lock_guard lock(engine->mu);
                require(engine->last_was_prepared && engine->last_text == prepared,
                        "stressed prepared altered [" + id + "]");
            }
            const auto actual_ipa = holos::frontend::ipa(prepared);
            require(actual_ipa == expected_ipa,
                    "stress IPA parity mismatch [" + id + "]: expected '" + expected_ipa + "' actual '" + actual_ipa + "'");
            ++stress_count;
        }

        // 6. Passage context survival in prepared vs raw span planning.
        std::size_t passage_count = 0;
        for (const auto& entry : corpus.at("passageContextCases")) {
            const auto id = entry.at("id").get<std::string>();
            const auto input = entry.at("input").get<std::string>();
            const auto prep_limit = entry.at("preparedLimit").get<std::size_t>();
            const auto expected_spans = entry.at("expectedPreparedSpanCount").get<std::size_t>();
            const auto first_contains = entry.at("expectedFirstSpanContains").get<std::string>();
            const auto raw_limit = entry.at("rawLimit").get<std::size_t>();

            const auto prep_spans = holos::frontend::plan_speech_spans(input, prep_limit, true);
            require(prep_spans.size() == expected_spans,
                    "prepared span count mismatch [" + id + "]: got " + std::to_string(prep_spans.size()));
            require(prep_spans.front().text.find(first_contains) != std::string::npos,
                    "prepared first span lost passage context [" + id + "]");
            if (entry.value("expectRawSplitsFurther", false)) {
                const auto raw_spans = holos::frontend::plan_speech_spans(input, raw_limit, false);
                require(raw_spans.size() > expected_spans,
                        "expected raw legacy span planner to split further [" + id + "]");
            }
            ++passage_count;
        }

        // 7. Negative controls: tokens, URLs, non-rank letters.
        std::size_t neg_count = 0;
        for (const auto& entry : corpus.at("negativeControlCases").at("prose")) {
            const auto id = entry.at("id").get<std::string>();
            const auto input = entry.at("input").get<std::string>();
            const auto expected_prepared = entry.at("expectedPrepared").get<std::string>();
            const auto expected_ipa = entry.at("expectedIpa").get<std::string>();
            const bool raw_has_digits = entry.at("rawHasDigits").get<bool>();

            require(holos::frontend::has_literal_digits(input) == raw_has_digits,
                    "negative rawHasDigits mismatch [" + id + "]");
            if (raw_has_digits) {
                const auto resp = http_post_synthesize(port, {
                    {"text", input},
                    {"textMode", "reader-prepared-v1"},
                });
                require(status_code(resp) == 422, "negative raw digit input must return 422 [" + id + "]");
            }
            const auto resp = http_post_synthesize(port, {
                {"text", expected_prepared},
                {"textMode", "reader-prepared-v1"},
            });
            require(status_code(resp) == 200, "negative prepared must return 200 [" + id + "]");
            const auto actual_ipa = holos::frontend::ipa(expected_prepared);
            require(actual_ipa == expected_ipa,
                    "negative IPA parity mismatch [" + id + "]: expected '" + expected_ipa + "' actual '" + actual_ipa + "'");
            ++neg_count;
        }

        std::cout << "Shared Ukrainian pronunciation parity corpus passed: "
                  << norm_count << " normalization, "
                  << stress_count << " stress/override, "
                  << passage_count << " passage-context, "
                  << neg_count << " negative-control rows\n";
        return 0;
    } catch (const std::exception& err) {
        std::cerr << "pronunciation_parity_test failed: " << err.what() << '\n';
        return 1;
    }
}
