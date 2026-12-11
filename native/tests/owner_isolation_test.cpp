#include "holos/gateway.hpp"
#include "holos/owner_store.hpp"
#include "holos/voice_enrollment.hpp"

#include <nlohmann/json.hpp>
#include <arpa/inet.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <unistd.h>

#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <memory>
#include <mutex>
#include <stdexcept>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

using namespace std::chrono_literals;
using Json = nlohmann::json;

namespace {

constexpr std::string_view token_a = "OWNER_A_TOKEN_0123456789abcdef0123456789";
constexpr std::string_view token_a_rotated = "OWNER_A_NEW_TOKEN_9876543210fedcba987654";
constexpr std::string_view token_b = "OWNER_B_TOKEN_abcdef0123456789abcdef0123";
constexpr std::string_view token_op = "OPERATOR_TOKEN_11223344556677889900aabbcc";
constexpr std::string_view token_single = "SINGLE_OWNER_TOKEN_00112233445566778899aa";

void require(bool condition, std::string_view reason) {
    if (!condition) throw std::runtime_error("FAILED: " + std::string(reason));
}

struct TempDir {
    std::filesystem::path path;
    TempDir() {
        auto pattern = (std::filesystem::temp_directory_path() / "holos-c11-test-XXXXXX").string();
        if (!::mkdtemp(pattern.data())) throw std::runtime_error("mkdtemp failed");
        path = pattern;
        ::chmod(path.c_str(), 0700);
    }
    ~TempDir() {
        std::error_code ec;
        std::filesystem::remove_all(path, ec);
    }
};

// Deterministic engine whose output PCM amplitude/length encodes both voice_id and text hash
// so cross-owner audio can be verified byte-for-byte.
class TaggedEngine final : public holos::Engine {
    std::string voice_id_;
    std::string recipe_id_;
    std::int16_t tag_;
public:
    TaggedEngine(std::string voice_id, std::string recipe_id, std::int16_t tag = 100)
        : voice_id_(std::move(voice_id)), recipe_id_(std::move(recipe_id)), tag_(tag) {}
    std::string_view voice() const noexcept override { return voice_id_; }
    std::string_view recipe() const noexcept override { return recipe_id_; }
    std::string_view model_id() const noexcept override { return "holos-tts"; }
    std::string_view backend() const noexcept override { return "onnx-test"; }
    bool supports_prepared_text() const noexcept override { return true; }
    bool valid_prepared_text(std::string_view) const override { return true; }
    holos::EngineResult synthesize(std::string_view text, float, holos::PcmSink& sink) override {
        return emit(text, sink);
    }
    holos::EngineResult synthesize_prepared(std::string_view text, float, holos::PcmSink& sink) override {
        return emit(text, sink);
    }
private:
    holos::EngineResult emit(std::string_view text, holos::PcmSink& sink) {
        std::size_t count = 32 + (text.size() % 64);
        std::vector<std::int16_t> pcm(count, tag_);
        for (std::size_t i = 0; i < text.size() && i < count; ++i) {
            pcm[i] = static_cast<std::int16_t>(tag_ + static_cast<unsigned char>(text[i]));
        }
        return sink.send(pcm) ? holos::EngineResult::completed : holos::EngineResult::cancelled;
    }
};

struct HttpResponse {
    int status = 0;
    std::string headers;
    std::string body;
};

HttpResponse http_request(std::uint16_t port, std::string_view method, std::string_view path,
                          std::string_view auth_token = {}, std::string_view body = {},
                          std::string_view content_type = "application/json",
                          std::string_view extra_headers = {}) {
    int fd = ::socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0);
    require(fd >= 0, "socket");
    timeval tv{5, 0};
    ::setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    ::setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    addr.sin_port = htons(port);
    if (::connect(fd, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) != 0) {
        ::close(fd);
        throw std::runtime_error("connect failed");
    }

    std::string req;
    req.append(method).append(" ").append(path).append(" HTTP/1.1\r\n");
    req.append("Host: 127.0.0.1:").append(std::to_string(port)).append("\r\n");
    if (!auth_token.empty()) {
        req.append("Authorization: Bearer ").append(auth_token).append("\r\n");
    }
    if (!extra_headers.empty()) {
        req.append(extra_headers);
    }
    if (!body.empty()) {
        req.append("Content-Type: ").append(content_type).append("\r\n");
        req.append("Content-Length: ").append(std::to_string(body.size())).append("\r\n");
    }
    req.append("Connection: close\r\n\r\n");
    req.append(body);

    std::size_t sent = 0;
    while (sent < req.size()) {
        auto n = ::send(fd, req.data() + sent, req.size() - sent, MSG_NOSIGNAL);
        if (n <= 0) {
            ::close(fd);
            throw std::runtime_error("send failed");
        }
        sent += static_cast<std::size_t>(n);
    }

    std::string raw;
    std::array<char, 8192> buf{};
    for (;;) {
        auto n = ::recv(fd, buf.data(), buf.size(), 0);
        if (n == 0) break;
        if (n < 0) {
            if (errno == ECONNRESET) break;
            ::close(fd);
            throw std::runtime_error("recv failed");
        }
        raw.append(buf.data(), static_cast<std::size_t>(n));
    }
    ::close(fd);

    const auto sep = raw.find("\r\n\r\n");
    require(sep != std::string::npos, "http response separator");
    HttpResponse resp;
    resp.headers = raw.substr(0, sep);
    resp.body = raw.substr(sep + 4);
    const auto sp1 = resp.headers.find(' ');
    require(sp1 != std::string::npos, "http status line");
    resp.status = std::stoi(resp.headers.substr(sp1 + 1, 3));
    return resp;
}

std::string make_synthetic_wav(std::uint8_t seed) {
    // Valid RIFF mono PCM16 24kHz 1s minimal bytes (extractor is mocked in unit test,
    // but bytes are distinct per seed so SHA-256 fingerprint differs).
    std::string wav(64, static_cast<char>(seed));
    std::memcpy(wav.data(), "RIFF", 4);
    return wav;
}

holos::SpeakerEmbedding synthetic_extractor(std::string_view wav) {
    holos::F32 vec(256, 0.0f);
    const float base = wav.size() > 10 ? static_cast<float>(static_cast<unsigned char>(wav[10])) + 1.0f : 1.0f;
    double sum_sq = 0.0;
    for (std::size_t i = 0; i < 256; ++i) {
        vec[i] = (i % 2 == 0) ? (base / 16.0f) : (1.0f / (static_cast<float>(i) + 2.0f));
        sum_sq += static_cast<double>(vec[i]) * static_cast<double>(vec[i]);
    }
    const float inv_norm = static_cast<float>(1.0 / std::sqrt(sum_sq));
    for (float& v : vec) v *= inv_norm;
    return holos::SpeakerEmbedding(std::span<const float>(vec));
}

Json wait_job_ready(std::uint16_t port, std::string_view job_id, std::string_view tok) {
    const auto deadline = std::chrono::steady_clock::now() + 5s;
    while (std::chrono::steady_clock::now() < deadline) {
        auto r = http_request(port, "GET", "/v1/jobs/" + std::string(job_id), tok);
        require(r.status == 200, "poll job status 200");
        auto j = Json::parse(r.body);
        if (j.at("state") == "ready") return j;
        require(j.at("state") == "queued" || j.at("state") == "rendering", "job not failed");
        std::this_thread::sleep_for(5ms);
    }
    throw std::runtime_error("job ready timeout");
}

void write_file(const std::filesystem::path& p, std::string_view content) {
    auto tmp = p;
    tmp += ".tmp";
    {
        std::ofstream out(tmp, std::ios::binary | std::ios::trunc);
        require(static_cast<bool>(out), "open temp owners file");
        out.write(content.data(), static_cast<std::streamsize>(content.size()));
    }
    std::filesystem::rename(tmp, p);
}

void test_owner_scoped_store_contract() {
    TempDir root_dir;
    holos::OwnerStoreRoot store_root(root_dir.path);

    holos::OwnerIdentity owner_a{"owner-a", "Alex", holos::OwnerRole::owner, {}};
    holos::OwnerIdentity owner_b{"owner-b", "Alex", holos::OwnerRole::owner, {}}; // identical display name

    auto sync_a = store_root.for_owner(owner_a, "sync");
    auto sync_b = store_root.for_owner(owner_b, "sync");
    auto search_a = store_root.for_owner(owner_a, "search");

    require(sync_a.directory() != sync_b.directory(), "distinct dirs despite identical display name");
    require(sync_a.directory() != search_a.directory(), "distinct domain dirs");

    // Same key in both owners' sync stores stays completely isolated
    sync_a.write_blob_atomic("book-1", R"({"owner":"a","pos":42})");
    sync_b.write_blob_atomic("book-1", R"({"owner":"b","pos":99})");
    require(*sync_a.read_blob("book-1") == R"({"owner":"a","pos":42})", "owner A blob intact");
    require(*sync_b.read_blob("book-1") == R"({"owner":"b","pos":99})", "owner B blob intact");
    require(!search_a.read_blob("book-1").has_value(), "domain isolation");

    require(sync_a.generation() == 0 && sync_b.generation() == 0, "initial store generation 0");
    require(sync_a.bump_generation() == 1, "owner A generation bumped to 1");
    require(sync_b.generation() == 0, "owner B generation unaffected");

    // Path traversal rejection
    bool threw = false;
    try { (void)store_root.for_owner_id("../escape", "sync"); } catch (...) { threw = true; }
    require(threw, "path traversal owner_id rejected");
    threw = false;
    try { (void)sync_a.read_blob("../secret"); } catch (...) { threw = true; }
    require(threw, "path traversal store key rejected");

    // Verify 0700 permissions on created directories
    struct stat st{};
    require(::stat(sync_a.directory().c_str(), &st) == 0 && (st.st_mode & 0077) == 0, "0700 owner store dir");
    std::cout << "[PASS] owner_scoped_store_contract\n";
}

void test_redaction_helper() {
    const std::string raw =
        "Authorization: Bearer " + std::string(token_a) +
        " basic=Basic dXNlcjpzZWNyZXQ= raw=" + std::string(token_b);
    auto scrubbed = holos::redact_secrets(raw, {std::string(token_a), std::string(token_b)});
    require(scrubbed.find(token_a) == std::string::npos, "token_a redacted");
    require(scrubbed.find(token_b) == std::string::npos, "token_b redacted");
    require(scrubbed.find("dXNlcjpzZWNyZXQ=") == std::string::npos, "basic credential redacted");
    require(scrubbed.find("[REDACTED]") != std::string::npos, "redacted marker present");
    std::cout << "[PASS] redaction_helper\n";
}

void test_multi_owner_isolation_and_lifecycle() {
    TempDir voice_dir;
    TempDir cfg_dir;
    const auto owners_file = cfg_dir.path / "owners.json";

    auto make_owners_json = [](std::string_view tok_a, std::string_view tok_b, bool revoke_b = false) {
        Json doc{
            {"version", 1},
            {"owners", Json::array({
                {{"id", "owner-a"}, {"displayName", "Alex"}, {"role", "owner"}, {"tokens", {tok_a}}, {"maxPrivateVoices", 4}, {"maxActiveJobs", 3}},
                {{"id", "owner-b"}, {"displayName", "Alex"}, {"role", "owner"}, {"tokens", {tok_b}}, {"revoked", revoke_b}, {"maxPrivateVoices", 4}, {"maxActiveJobs", 3}},
                {{"id", "ops-admin"}, {"displayName", "Operator"}, {"role", "operator"}, {"tokens", {token_op}}}
            })}
        };
        return doc.dump(2);
    };
    write_file(owners_file, make_owners_json(token_a, token_b));

    auto make_gateway = [&](std::shared_ptr<holos::VoiceEnrollment>& ve_out,
                            std::shared_ptr<holos::OwnerRegistry>& reg_out) {
        auto live = std::make_shared<TaggedEngine>("holos-uk", "holos-fp32-speaker84-r4", 10);
        auto alt_live = std::make_shared<TaggedEngine>("holos-uk-speaker43", "holos-fp32-speaker43-r4", 20);
        auto off = std::make_shared<TaggedEngine>("holos-uk", "holos-fp32-speaker84-r4", 10);
        auto alt_off = std::make_shared<TaggedEngine>("holos-uk-speaker43", "holos-fp32-speaker43-r4", 20);

        holos::AdaptiveEngines adaptive;
        adaptive.live.push_back(alt_live);
        adaptive.offline.push_back(alt_off);

        holos::AudioAddonEngines addons;
        reg_out = holos::OwnerRegistry::from_file(owners_file);
        addons.owners = reg_out;
        ve_out = std::make_shared<holos::VoiceEnrollment>(voice_dir.path, synthetic_extractor);
        addons.voice_enrollment = ve_out;
        addons.private_voice = [](const holos::PrivateVoice& pv, bool, bool flash) -> std::shared_ptr<holos::Engine> {
            if (flash) return {};
            const std::int16_t tag = static_cast<std::int16_t>(200 + (static_cast<unsigned char>(pv.id.back()) % 50));
            return std::make_shared<TaggedEngine>(pv.id, pv.recipe + "-fp32-r4", tag);
        };
        addons.timing_diagnostics = true;
        return std::make_unique<holos::Gateway>("127.0.0.1", 0, "", live, off, std::move(adaptive), std::move(addons));
    };

    std::string voice_a_id, voice_a_recipe;
    std::string voice_b_id, voice_b_recipe;
    constexpr std::string_view shared_enroll_key = "11111111111111111111111111111111";
    constexpr std::string_view shared_job_key = "22222222222222222222222222222222";
    constexpr std::string_view unique_job_a = "aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa";

    {
        std::shared_ptr<holos::VoiceEnrollment> ve;
        std::shared_ptr<holos::OwnerRegistry> reg;
        auto gw = make_gateway(ve, reg);
        std::thread srv([&] { gw->serve(); });
        const auto port = gw->port();

        auto stop_srv = [&] {
            gw->stop();
            srv.join();
        };

        try {
            // 1. Isolation matrix: anonymous client
            require(http_request(port, "GET", "/healthz").status == 200, "anon /healthz 200");
            require(http_request(port, "GET", "/v1/capabilities").status == 401, "anon /v1/capabilities 401");
            require(http_request(port, "GET", "/v1/private-voices").status == 401, "anon /v1/private-voices 401");
            require(http_request(port, "GET", "/v1/diagnostics/timings").status == 401, "anon diagnostics 401");
            require(http_request(port, "GET", "/v1/jobs/" + std::string(shared_job_key)).status == 401, "anon jobs 401");

            // 2. Role isolation on diagnostics
            require(http_request(port, "GET", "/v1/diagnostics/timings", token_a).status == 403, "owner A diagnostics 403");
            require(http_request(port, "GET", "/v1/diagnostics/models", token_b).status == 403, "owner B diagnostics 403");
            require(http_request(port, "GET", "/v1/diagnostics/timings", token_op).status == 200, "operator timings 200");
            require(http_request(port, "GET", "/v1/diagnostics/models", token_op).status == 200, "operator models 200");

            // 3. Private voice enrollment with SAME key for Owner A and Owner B (identical displayName "Alex")
            const auto wav_a = make_synthetic_wav(0x11);
            const auto wav_b = make_synthetic_wav(0x77);
            auto en_a = http_request(port, "PUT", "/v1/voice-enrollments/" + std::string(shared_enroll_key),
                                     token_a, wav_a, "audio/wav");
            require(en_a.status == 200, "owner A enroll 200");
            voice_a_id = Json::parse(en_a.body).at("id").get<std::string>();

            auto en_b = http_request(port, "PUT", "/v1/voice-enrollments/" + std::string(shared_enroll_key),
                                     token_b, wav_b, "audio/wav");
            require(en_b.status == 200, "owner B enroll with same key 200");
            voice_b_id = Json::parse(en_b.body).at("id").get<std::string>();
            require(voice_a_id != voice_b_id, "distinct private voice IDs for same key across owners");

            // Catalog visibility & capabilities per owner + operator
            auto cap_a = Json::parse(http_request(port, "GET", "/v1/capabilities", token_a, {}, "", "X-Holos-Voice-Enrollment: 1\r\n").body);
            auto cap_b = Json::parse(http_request(port, "GET", "/v1/capabilities", token_b, {}, "", "X-Holos-Voice-Enrollment: 1\r\n").body);
            auto cap_op = Json::parse(http_request(port, "GET", "/v1/capabilities", token_op, {}, "", "X-Holos-Voice-Enrollment: 1\r\n").body);

            require(cap_a.at("voiceEnrollment").at("ownerScope") == "multi-owner-v1", "multi-owner-v1 scope");
            require(cap_a.at("voiceEnrollment").at("ownerId") == "owner-a", "ownerId A");
            require(cap_b.at("voiceEnrollment").at("ownerId") == "owner-b", "ownerId B");
            require(cap_a.at("voiceEnrollment").at("catalogGeneration") == 1, "owner A catalogGeneration 1");
            require(cap_b.at("voiceEnrollment").at("catalogGeneration") == 1, "owner B catalogGeneration 1");
            require(cap_op.at("voiceEnrollment").at("catalogGeneration") == 0, "operator catalogGeneration 0");

            auto find_voice_recipe = [](const Json& cap, std::string_view vid) -> std::string {
                for (const auto& entry : cap.at("adaptiveVoices").at("live")) {
                    if (entry.at("voice") == vid) return entry.at("recipe").get<std::string>();
                }
                return {};
            };
            voice_a_recipe = find_voice_recipe(cap_a, voice_a_id);
            voice_b_recipe = find_voice_recipe(cap_b, voice_b_id);
            require(!voice_a_recipe.empty(), "owner A sees own private voice in capabilities");
            require(find_voice_recipe(cap_a, voice_b_id).empty(), "owner A does NOT see owner B voice");
            require(!voice_b_recipe.empty(), "owner B sees own private voice in capabilities");
            require(find_voice_recipe(cap_b, voice_a_id).empty(), "owner B does NOT see owner A voice");
            require(find_voice_recipe(cap_op, voice_a_id).empty() && find_voice_recipe(cap_op, voice_b_id).empty(),
                    "operator does NOT see owner A or B private voices");

            // Private voice listing
            auto list_a = Json::parse(http_request(port, "GET", "/v1/private-voices", token_a).body).at("voices");
            auto list_b = Json::parse(http_request(port, "GET", "/v1/private-voices", token_b).body).at("voices");
            auto list_op = Json::parse(http_request(port, "GET", "/v1/private-voices", token_op).body).at("voices");
            require(list_a.size() == 1 && list_a[0].at("id") == voice_a_id, "list_a contains only voice A");
            require(list_b.size() == 1 && list_b[0].at("id") == voice_b_id, "list_b contains only voice B");
            require(list_op.empty(), "operator private voice list is empty");

            // 4. Live synthesis isolation using private voices
            auto make_synth_body = [](std::string_view vid, std::string_view rec, std::string_view txt) {
                return Json{
                    {"text", txt},
                    {"textMode", "reader-prepared-v1"},
                    {"adaptiveVoiceVersion", 1},
                    {"voice", vid},
                    {"recipe", rec}
                }.dump();
            };
            require(http_request(port, "POST", "/v1/synthesize", token_a,
                                 make_synth_body(voice_a_id, voice_a_recipe, "Owner A private text")).status == 200,
                    "owner A synth with own voice 200");
            require(http_request(port, "POST", "/v1/synthesize", token_b,
                                 make_synth_body(voice_a_id, voice_a_recipe, "Steal voice A")).status == 422,
                    "owner B synth with owner A voice 422");
            require(http_request(port, "POST", "/v1/synthesize", token_op,
                                 make_synth_body(voice_a_id, voice_a_recipe, "Op steal voice A")).status == 422,
                    "operator synth with owner A voice 422");

            // Failed cross-owner delete has zero side effect on Owner A
            require(http_request(port, "DELETE", "/v1/private-voices/" + voice_a_id, token_b).status == 404,
                    "owner B delete owner A voice 404");
            require(http_request(port, "DELETE", "/v1/private-voices/" + voice_a_id, token_op).status == 404,
                    "operator delete owner A voice 404");
            require(Json::parse(http_request(port, "GET", "/v1/private-voices", token_a).body).at("voices").size() == 1,
                    "owner A voice unaffected after failed cross-owner deletes");

            // 5. Overlapping client job key with DIFFERENT chapter text for Owner A and Owner B
            const std::string off_recipe = cap_a.at("offline").at("recipe").get<std::string>();
            auto make_job_body = [&](std::string_view txt) {
                return Json{
                    {"config", {{"recipe", off_recipe}, {"speed", 1.0}}},
                    {"chapters", Json::array({
                        {{"id", 1}, {"blocks", Json::array({{{"id", 1}, {"text", txt}}})}}
                    })}
                }.dump();
            };
            const std::string body_a = make_job_body("Secret chapter alpha for owner A");
            const std::string body_b = make_job_body("Different chapter beta for owner B with extra length");

            auto put_a = http_request(port, "PUT", "/v1/jobs/" + std::string(shared_job_key), token_a, body_a);
            auto put_b = http_request(port, "PUT", "/v1/jobs/" + std::string(shared_job_key), token_b, body_b);
            require(put_a.status == 202 && put_b.status == 202, "both owners accepted same job key");
            const auto sha_a = Json::parse(put_a.body).at("requestSha256").get<std::string>();
            const auto sha_b = Json::parse(put_b.body).at("requestSha256").get<std::string>();
            require(sha_a != sha_b, "distinct requestSha256 per owner");

            // Retry with identical bytes returns each owner's own receipt
            auto retry_a = http_request(port, "PUT", "/v1/jobs/" + std::string(shared_job_key), token_a, body_a);
            auto retry_b = http_request(port, "PUT", "/v1/jobs/" + std::string(shared_job_key), token_b, body_b);
            require(retry_a.status == 202 && Json::parse(retry_a.body).at("requestSha256") == sha_a, "retry A matches A");
            require(retry_b.status == 202 && Json::parse(retry_b.body).at("requestSha256") == sha_b, "retry B matches B");
            // Retry with mismatched bytes returns 409 for that owner without affecting the other
            require(http_request(port, "PUT", "/v1/jobs/" + std::string(shared_job_key), token_a, body_b).status == 409,
                    "owner A conflict on mismatched retry");

            wait_job_ready(port, shared_job_key, token_a);
            wait_job_ready(port, shared_job_key, token_b);

            auto wav_dl_a = http_request(port, "GET", "/v1/jobs/" + std::string(shared_job_key) + "/chapters/1/chapter.wav", token_a);
            auto wav_dl_b = http_request(port, "GET", "/v1/jobs/" + std::string(shared_job_key) + "/chapters/1/chapter.wav", token_b);
            require(wav_dl_a.status == 200 && wav_dl_b.status == 200, "both owners download own wav");
            require(wav_dl_a.body != wav_dl_b.body, "each owner receives distinct audio for shared job key");

            // Unique job for Owner A: failed lookup/artifact/delete by Owner B and Operator have zero side effect
            auto put_unique = http_request(port, "PUT", "/v1/jobs/" + std::string(unique_job_a), token_a, body_a);
            require(put_unique.status == 202, "owner A unique job 202");
            wait_job_ready(port, unique_job_a, token_a);

            require(http_request(port, "GET", "/v1/jobs/" + std::string(unique_job_a), token_b).status == 404,
                    "owner B cannot see owner A unique job");
            require(http_request(port, "GET", "/v1/jobs/" + std::string(unique_job_a) + "/chapters/1/chapter.wav", token_b).status == 404,
                    "owner B cannot download owner A artifact");
            require(http_request(port, "DELETE", "/v1/jobs/" + std::string(unique_job_a), token_b).status == 404,
                    "owner B cannot delete owner A job");
            require(http_request(port, "GET", "/v1/jobs/" + std::string(unique_job_a), token_op).status == 404,
                    "operator cannot see owner A unique job");
            require(http_request(port, "DELETE", "/v1/jobs/" + std::string(unique_job_a), token_op).status == 404,
                    "operator cannot delete owner A job");
            // Verify Owner A's job is still intact and downloadable
            require(http_request(port, "GET", "/v1/jobs/" + std::string(unique_job_a), token_a).status == 200,
                    "owner A job intact after failed lookups");
            require(http_request(port, "GET", "/v1/jobs/" + std::string(unique_job_a) + "/chapters/1/chapter.wav", token_a).status == 200,
                    "owner A artifact still downloadable");

            // 6. Concurrent ordinary saves by Owner A and Owner B
            require(http_request(port, "DELETE", "/v1/jobs/" + std::string(shared_job_key), token_a).status == 202, "cleanup A");
            require(http_request(port, "DELETE", "/v1/jobs/" + std::string(unique_job_a), token_a).status == 202, "cleanup A2");
            require(http_request(port, "DELETE", "/v1/jobs/" + std::string(shared_job_key), token_b).status == 202, "cleanup B");

            std::atomic_bool conc_ok{true};
            std::thread t_a([&] {
                try {
                    for (int i = 0; i < 2; ++i) {
                        std::string k = "3333333333333333333333333333333" + std::to_string(i);
                        auto r = http_request(port, "PUT", "/v1/jobs/" + k, token_a, make_job_body("Concurrent A " + std::to_string(i)));
                        if (r.status != 202) conc_ok = false;
                        wait_job_ready(port, k, token_a);
                    }
                } catch (...) { conc_ok = false; }
            });
            std::thread t_b([&] {
                try {
                    for (int i = 0; i < 2; ++i) {
                        std::string k = "3333333333333333333333333333333" + std::to_string(i);
                        auto r = http_request(port, "PUT", "/v1/jobs/" + k, token_b, make_job_body("Concurrent B long " + std::to_string(i)));
                        if (r.status != 202) conc_ok = false;
                        wait_job_ready(port, k, token_b);
                    }
                } catch (...) { conc_ok = false; }
            });
            t_a.join();
            t_b.join();
            require(conc_ok.load(), "concurrent ordinary saves succeeded for both owners");

            // 7. Diagnostics contain ZERO secrets, voice IDs, or book text
            auto diag_t = http_request(port, "GET", "/v1/diagnostics/timings", token_op);
            auto diag_m = http_request(port, "GET", "/v1/diagnostics/models", token_op);
            require(diag_t.status == 200 && diag_m.status == 200, "operator diagnostics ok");
            for (std::string_view forbidden : {token_a, token_b, token_op, std::string_view(voice_a_id),
                                               std::string_view(voice_b_id), std::string_view("Secret chapter alpha")}) {
                require(diag_t.body.find(forbidden) == std::string::npos, "timings diagnostics redacts secrets/content");
                require(diag_m.body.find(forbidden) == std::string::npos, "models diagnostics redacts secrets/content");
            }

            // 8. Live credential rotation for Owner A and revocation for Owner B via owners.json
            write_file(owners_file, make_owners_json(token_a_rotated, token_b, true));
            require(http_request(port, "GET", "/v1/private-voices", token_a).status == 401,
                    "old owner A token rejected after rotation");
            auto after_rot = http_request(port, "GET", "/v1/private-voices", token_a_rotated);
            require(after_rot.status == 200 && Json::parse(after_rot.body).at("voices").size() == 1,
                    "new owner A token accesses existing private voice");
            require(http_request(port, "GET", "/v1/private-voices", token_b).status == 401,
                    "revoked owner B rejected");
        } catch (...) {
            stop_srv();
            throw;
        }
        stop_srv();
    }

    // 9. Server restart persistence: restore both owners and verify private voices & catalogGeneration survived
    write_file(owners_file, make_owners_json(token_a_rotated, token_b, false));
    {
        std::shared_ptr<holos::VoiceEnrollment> ve;
        std::shared_ptr<holos::OwnerRegistry> reg;
        auto gw = make_gateway(ve, reg);
        std::thread srv([&] { gw->serve(); });
        const auto port = gw->port();
        auto stop_srv = [&] {
            gw->stop();
            srv.join();
        };
        try {
            auto list_a = Json::parse(http_request(port, "GET", "/v1/private-voices", token_a_rotated).body).at("voices");
            auto list_b = Json::parse(http_request(port, "GET", "/v1/private-voices", token_b).body).at("voices");
            require(list_a.size() == 1 && list_a[0].at("id") == voice_a_id, "owner A voice persisted across restart");
            require(list_b.size() == 1 && list_b[0].at("id") == voice_b_id, "owner B voice persisted across restart");

            auto cap_a = Json::parse(http_request(port, "GET", "/v1/capabilities", token_a_rotated, {}, "", "X-Holos-Voice-Enrollment: 1\r\n").body);
            auto cap_b = Json::parse(http_request(port, "GET", "/v1/capabilities", token_b, {}, "", "X-Holos-Voice-Enrollment: 1\r\n").body);
            require(cap_a.at("voiceEnrollment").at("catalogGeneration") == 1, "owner A generation persisted");
            require(cap_b.at("voiceEnrollment").at("catalogGeneration") == 1, "owner B generation persisted");

            // Owner A deletes own voice -> increments ONLY Owner A's catalogGeneration
            require(http_request(port, "DELETE", "/v1/private-voices/" + voice_a_id, token_a_rotated).status == 200,
                    "owner A deletes own voice");
            auto cap_a2 = Json::parse(http_request(port, "GET", "/v1/capabilities", token_a_rotated, {}, "", "X-Holos-Voice-Enrollment: 1\r\n").body);
            auto cap_b2 = Json::parse(http_request(port, "GET", "/v1/capabilities", token_b, {}, "", "X-Holos-Voice-Enrollment: 1\r\n").body);
            require(cap_a2.at("voiceEnrollment").at("catalogGeneration") == 2, "owner A generation bumped to 2");
            require(cap_b2.at("voiceEnrollment").at("catalogGeneration") == 1, "owner B generation unchanged at 1");
        } catch (...) {
            stop_srv();
            throw;
        }
        stop_srv();
    }
    std::cout << "[PASS] multi_owner_isolation_and_lifecycle\n";
}

void test_single_owner_compatibility_and_migration() {
    TempDir voice_dir;
    std::string legacy_voice_id;
    constexpr std::string_view key_legacy = "44444444444444444444444444444444";

    // 1. Default single-operator Gateway (no owners_registry): backward-compatible behavior
    {
        auto live = std::make_shared<TaggedEngine>("holos-uk", "holos-fp32-speaker84-r4", 10);
        auto alt = std::make_shared<TaggedEngine>("holos-uk-speaker43", "holos-fp32-speaker43-r4", 20);
        holos::AdaptiveEngines adaptive;
        adaptive.live.push_back(alt);
        adaptive.offline.push_back(alt);
        holos::AudioAddonEngines addons;
        addons.voice_enrollment = std::make_shared<holos::VoiceEnrollment>(voice_dir.path, synthetic_extractor);
        addons.private_voice = [](const holos::PrivateVoice& pv, bool, bool flash) -> std::shared_ptr<holos::Engine> {
            return flash ? nullptr : std::make_shared<TaggedEngine>(pv.id, pv.recipe + "-fp32-r4", 210);
        };
        addons.timing_diagnostics = true;

        holos::Gateway gw("127.0.0.1", 0, token_single, live, live, std::move(adaptive), std::move(addons));
        std::thread srv([&] { gw.serve(); });
        const auto port = gw.port();
        try {
            // Single owner retains full diagnostics + deployment-owner-v1 scope
            require(http_request(port, "GET", "/v1/diagnostics/timings", token_single).status == 200,
                    "single owner diagnostics 200");
            auto cap = Json::parse(http_request(port, "GET", "/v1/capabilities", token_single, {}, "", "X-Holos-Voice-Enrollment: 1\r\n").body);
            require(cap.at("voiceEnrollment").at("ownerScope") == "deployment-owner-v1",
                    "single owner preserves deployment-owner-v1");
            auto en = http_request(port, "PUT", "/v1/voice-enrollments/" + std::string(key_legacy),
                                   token_single, make_synthetic_wav(0x33), "audio/wav");
            require(en.status == 200, "single owner enroll 200");
            legacy_voice_id = Json::parse(en.body).at("id").get<std::string>();
            require(std::filesystem::exists(voice_dir.path / (std::string(key_legacy) + ".json")),
                    "legacy flat file created in single-owner mode");
        } catch (...) {
            gw.stop();
            srv.join();
            throw;
        }
        gw.stop();
        srv.join();
    }

    // 2. Migrate legacy single-owner store to "owner-a"
    const auto rep1 = holos::migrate_single_owner_voice_store(voice_dir.path, "owner-a");
    require(rep1.migrated_records == 1 && rep1.skipped_already_migrated == 0, "migrated 1 legacy record");
    require(!std::filesystem::exists(voice_dir.path / (std::string(key_legacy) + ".json")),
            "legacy flat file moved");
    require(std::filesystem::exists(voice_dir.path / "owners" / "owner-a" / (std::string(key_legacy) + ".json")),
            "migrated file in owners/owner-a");
    // Idempotent re-run
    const auto rep2 = holos::migrate_single_owner_voice_store(voice_dir.path, "owner-a");
    require(rep2.migrated_records == 0, "idempotent migration re-run");

    // 3. Reopen VoiceEnrollment and confirm migrated voice belongs ONLY to owner-a
    holos::VoiceEnrollment ve(voice_dir.path, synthetic_extractor);
    auto list_a = ve.list("owner-a");
    auto list_b = ve.list("owner-b");
    auto list_default = ve.list(holos::default_single_owner_id);
    require(list_a.size() == 1 && list_a[0].id == legacy_voice_id, "owner-a inherited migrated voice");
    require(list_b.empty(), "owner-b does not see migrated voice");
    require(list_default.empty(), "default owner no longer owns migrated voice");
    std::cout << "[PASS] single_owner_compatibility_and_migration\n";
}

void test_s132_capabilities_private_voice_snapshot_race() {
    TempDir voice_dir;
    TempDir cfg_dir;
    const auto owners_file = cfg_dir.path / "owners.json";
    Json doc{
        {"version", 1},
        {"owners", Json::array({
            {{"id", "owner-a"}, {"displayName", "Alice"}, {"role", "owner"}, {"tokens", {token_a}}, {"maxPrivateVoices", 4}, {"maxActiveJobs", 3}},
            {{"id", "owner-b"}, {"displayName", "Bob"}, {"role", "owner"}, {"tokens", {token_b}}, {"maxPrivateVoices", 4}, {"maxActiveJobs", 3}}
        })}
    };
    write_file(owners_file, doc.dump(2));

    auto live = std::make_shared<TaggedEngine>("holos-uk", "holos-fp32-speaker84-r4", 10);
    auto alt_live = std::make_shared<TaggedEngine>("holos-uk-speaker43", "holos-fp32-speaker43-r4", 20);
    auto off = std::make_shared<TaggedEngine>("holos-uk", "holos-fp32-speaker84-r4", 10);
    auto alt_off = std::make_shared<TaggedEngine>("holos-uk-speaker43", "holos-fp32-speaker43-r4", 20);
    holos::AdaptiveEngines adaptive;
    adaptive.live.push_back(alt_live);
    adaptive.offline.push_back(alt_off);

    std::mutex barrier_mu;
    std::condition_variable barrier_cv;
    bool arm_barrier = false;
    bool paused_in_factory = false;
    bool release_barrier = false;
    std::string barrier_voice_id;

    holos::AudioAddonEngines addons;
    addons.owners = holos::OwnerRegistry::from_file(owners_file);
    addons.voice_enrollment = std::make_shared<holos::VoiceEnrollment>(voice_dir.path, synthetic_extractor);
    addons.private_voice = [&](const holos::PrivateVoice& pv, bool offline, bool flash) -> std::shared_ptr<holos::Engine> {
        if (flash) return {};
        {
            std::unique_lock lk(barrier_mu);
            if (arm_barrier && !offline && (barrier_voice_id.empty() || pv.id == barrier_voice_id)) {
                paused_in_factory = true;
                arm_barrier = false;
                barrier_cv.notify_all();
                barrier_cv.wait(lk, [&] { return release_barrier; });
            }
        }
        return std::make_shared<TaggedEngine>(pv.id, pv.recipe + "-fp32-r4", 210);
    };

    holos::Gateway gw("127.0.0.1", 0, "", live, off, std::move(adaptive), std::move(addons));
    std::thread srv([&] { gw.serve(); });
    const auto port = gw.port();
    auto stop_srv = [&] {
        {
            std::lock_guard lk(barrier_mu);
            release_barrier = true;
            barrier_cv.notify_all();
        }
        gw.stop();
        srv.join();
    };

    try {
        auto has_voice = [](const Json& list, std::string_view id) {
            for (const auto& entry : list) {
                if (entry.at("voice") == id) return true;
            }
            return false;
        };

        const auto en_a1 = http_request(port, "PUT", "/v1/voice-enrollments/10101010101010101010101010101010",
                                        token_a, make_synthetic_wav(0x11), "audio/wav");
        require(en_a1.status == 200, "s132 enroll a1 200");
        const auto vid_a1 = Json::parse(en_a1.body).at("id").get<std::string>();
        const auto en_b1 = http_request(port, "PUT", "/v1/voice-enrollments/20202020202020202020202020202020",
                                        token_b, make_synthetic_wav(0x22), "audio/wav");
        require(en_b1.status == 200, "s132 enroll b1 200");
        const auto vid_b1 = Json::parse(en_b1.body).at("id").get<std::string>();

        const auto caps_before = Json::parse(
            http_request(port, "GET", "/v1/capabilities", token_a, "", "application/json",
                         "X-Holos-Voice-Enrollment: 1\r\n").body);
        require(caps_before.at("voiceEnrollment").at("catalogGeneration") == 1, "s132 initial gen 1");
        require(has_voice(caps_before.at("adaptiveVoices").at("live"), vid_a1) &&
                has_voice(caps_before.at("adaptiveVoices").at("offline"), vid_a1),
                "s132 initial live/offline contain vid_a1");

        // 1. Deletion overlapping capabilities refresh.
        {
            std::lock_guard lk(barrier_mu);
            arm_barrier = true;
            paused_in_factory = false;
            release_barrier = false;
            barrier_voice_id = vid_a1;
        }
        HttpResponse overlapping_resp;
        std::thread req_t([&] {
            overlapping_resp = http_request(
                port, "GET", "/v1/capabilities", token_a, "", "application/json",
                "X-Holos-Voice-Enrollment: 1\r\n");
        });
        {
            std::unique_lock lk(barrier_mu);
            require(barrier_cv.wait_for(lk, std::chrono::seconds(5), [&] { return paused_in_factory; }),
                    "s132 capabilities entered private_voice barrier");
        }
        const auto del_resp = http_request(port, "DELETE", "/v1/private-voices/" + vid_a1, token_a);
        require(del_resp.status == 200, "s132 delete a1 during overlap 200");
        {
            std::lock_guard lk(barrier_mu);
            release_barrier = true;
            barrier_cv.notify_all();
        }
        req_t.join();
        require(overlapping_resp.status == 200, "s132 overlapping capabilities 200");
        const auto overlap_j = Json::parse(overlapping_resp.body);
        require(overlap_j.at("voiceEnrollment").at("catalogGeneration") == 1,
                "s132 overlapping deletion keeps generation 1 matching snapshot");
        require(has_voice(overlap_j.at("adaptiveVoices").at("live"), vid_a1) &&
                has_voice(overlap_j.at("adaptiveVoices").at("offline"), vid_a1),
                "s132 overlapping deletion snapshot still includes vid_a1 consistently");

        const auto caps_after_del = Json::parse(
            http_request(port, "GET", "/v1/capabilities", token_a, "", "application/json",
                         "X-Holos-Voice-Enrollment: 1\r\n").body);
        require(caps_after_del.at("voiceEnrollment").at("catalogGeneration") == 2, "s132 post-delete gen 2");
        require(!has_voice(caps_after_del.at("adaptiveVoices").at("live"), vid_a1) &&
                !has_voice(caps_after_del.at("adaptiveVoices").at("offline"), vid_a1),
                "s132 post-delete catalogs omit vid_a1");

        const auto caps_b = Json::parse(
            http_request(port, "GET", "/v1/capabilities", token_b, "", "application/json",
                         "X-Holos-Voice-Enrollment: 1\r\n").body);
        require(caps_b.at("voiceEnrollment").at("catalogGeneration") == 1 &&
                has_voice(caps_b.at("adaptiveVoices").at("live"), vid_b1),
                "s132 owner-b isolated");

        // 2. Inverse case: enrollment overlapping capabilities refresh.
        const auto en_a2 = http_request(port, "PUT", "/v1/voice-enrollments/30303030303030303030303030303030",
                                        token_a, make_synthetic_wav(0x33), "audio/wav");
        require(en_a2.status == 200, "s132 enroll a2 200");
        const auto vid_a2 = Json::parse(en_a2.body).at("id").get<std::string>();
        std::string recipe_a2;
        {
            const auto c2 = Json::parse(
                http_request(port, "GET", "/v1/capabilities", token_a, "", "application/json",
                             "X-Holos-Voice-Enrollment: 1\r\n").body);
            for (const auto& entry : c2.at("adaptiveVoices").at("offline")) {
                if (entry.at("voice") == vid_a2) recipe_a2 = entry.at("recipe").get<std::string>();
            }
            require(!recipe_a2.empty(), "s132 found vid_a2 offline recipe");
        }
        {
            std::lock_guard lk(barrier_mu);
            arm_barrier = true;
            paused_in_factory = false;
            release_barrier = false;
            barrier_voice_id = vid_a2;
        }
        HttpResponse overlap_enroll_resp;
        std::thread req_en_t([&] {
            overlap_enroll_resp = http_request(
                port, "GET", "/v1/capabilities", token_a, "", "application/json",
                "X-Holos-Voice-Enrollment: 1\r\n");
        });
        {
            std::unique_lock lk(barrier_mu);
            require(barrier_cv.wait_for(lk, std::chrono::seconds(5), [&] { return paused_in_factory; }),
                    "s132 capabilities entered barrier before concurrent enroll");
        }
        const auto en_a3 = http_request(port, "PUT", "/v1/voice-enrollments/40404040404040404040404040404040",
                                        token_a, make_synthetic_wav(0x44), "audio/wav");
        require(en_a3.status == 200, "s132 enroll a3 during overlap 200");
        const auto vid_a3 = Json::parse(en_a3.body).at("id").get<std::string>();
        {
            std::lock_guard lk(barrier_mu);
            release_barrier = true;
            barrier_cv.notify_all();
        }
        req_en_t.join();
        require(overlap_enroll_resp.status == 200, "s132 overlap enroll capabilities 200");
        const auto ov_en_j = Json::parse(overlap_enroll_resp.body);
        require(ov_en_j.at("voiceEnrollment").at("catalogGeneration") == 3,
                "s132 overlapping enroll keeps gen 3 matching snapshot without vid_a3");
        require(has_voice(ov_en_j.at("adaptiveVoices").at("live"), vid_a2) &&
                !has_voice(ov_en_j.at("adaptiveVoices").at("live"), vid_a3) &&
                has_voice(ov_en_j.at("adaptiveVoices").at("offline"), vid_a2) &&
                !has_voice(ov_en_j.at("adaptiveVoices").at("offline"), vid_a3),
                "s132 overlapping enroll snapshot omits vid_a3 in both live and offline");

        const auto caps_after_en = Json::parse(
            http_request(port, "GET", "/v1/capabilities", token_a, "", "application/json",
                         "X-Holos-Voice-Enrollment: 1\r\n").body);
        require(caps_after_en.at("voiceEnrollment").at("catalogGeneration") == 4, "s132 post-enroll gen 4");
        require(has_voice(caps_after_en.at("adaptiveVoices").at("live"), vid_a3) &&
                has_voice(caps_after_en.at("adaptiveVoices").at("offline"), vid_a3),
                "s132 post-enroll catalogs include vid_a3");

        // 3. Admitted job before deletion still completes while post-delete Play rejects with 422.
        const auto offline_cat_recipe = caps_after_en.at("adaptiveVoices").at("offlineRecipe").get<std::string>();
        const std::string job_key = "55555555555555555555555555555555";
        const std::string job_body = Json{
            {"config", {{"recipe", offline_cat_recipe}, {"speed", 1.0}, {"textMode", "reader-prepared-v1"}, {"adaptiveVoiceVersion", 1}}},
            {"chapters", Json::array({{
                {"id", 1},
                {"blocks", Json::array({{
                    {"id", 1},
                    {"segments", Json::array({{{"text", "Привіт"}, {"voice", vid_a2}, {"recipe", recipe_a2}}})}
                }})}
            }})}
        }.dump();
        require(http_request(port, "PUT", "/v1/jobs/" + job_key, token_a, job_body).status == 202,
                "s132 submit pre-delete job 202");
        require(http_request(port, "DELETE", "/v1/private-voices/" + vid_a2, token_a).status == 200,
                "s132 delete a2 after job admission");
        std::string job_state;
        for (int i = 0; i < 100; ++i) {
            const auto st = Json::parse(http_request(port, "GET", "/v1/jobs/" + job_key, token_a).body);
            job_state = st.at("state").get<std::string>();
            if (job_state == "ready" || job_state == "failed") break;
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }
        require(job_state == "ready", "s132 job admitted before deletion still finishes ready");
        const auto post_del_play = http_request(
            port, "POST", "/v1/synthesize", token_a,
            Json{{"text", "Привіт"}, {"textMode", "reader-prepared-v1"}, {"adaptiveVoiceVersion", 1},
                 {"voice", vid_a2}, {"recipe", recipe_a2}}.dump());
        require(post_del_play.status == 422 &&
                post_del_play.body.find("private_voice_unavailable") != std::string::npos,
                "s132 post-delete Play rejects unavailable voice");
        std::cout << "[PASS] s132_capabilities_private_voice_snapshot_race\n";
    } catch (...) {
        stop_srv();
        throw;
    }
    stop_srv();
}

} // namespace


void test_s83_voice_enrollment_idempotent_on_generation_fault() {
    const auto dir = std::filesystem::temp_directory_path() / ("holos-s83-" + std::to_string(::getpid()));
    std::filesystem::remove_all(dir);
    std::filesystem::create_directories(dir);
    ::chmod(dir.c_str(), 0700);


    std::atomic<int> extract_calls{0};
    auto make_extractor = [&]() {
        return [&](std::string_view) -> holos::SpeakerEmbedding {
            extract_calls.fetch_add(1);
            std::vector<float> v(256, 0.0f);
            v[0] = 1.0f;
            return holos::SpeakerEmbedding(std::move(v));
        };
    };

    const std::string key = "0123456789abcdef0123456789abcdef";
    const std::string fp = "aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa";
    std::string voice_id;
    std::uint64_t gen_after_enroll = 0;
    {
        holos::VoiceEnrollment store(dir, make_extractor());
        // Inject fault: replace `.generation` with a directory so write_generation fails after write_record.
        std::filesystem::create_directories(dir / ".generation");
        ::chmod((dir / ".generation").c_str(), 0700);
        const auto v1 = store.enroll(key, fp, "wav", [] { return false; });
        voice_id = v1.id;
        gen_after_enroll = store.catalog_generation();
        if (gen_after_enroll < 1) throw std::runtime_error("s83 generation must advance on enroll");
        if (extract_calls.load() != 1) throw std::runtime_error("s83 extractor called once");
        // Retry same key while running: must return identical ID without re-extracting.
        const auto v2 = store.enroll(key, fp, "wav", [] { return false; });
        if (v2.id != voice_id) throw std::runtime_error("s83 live retry must return same voice id");
        if (extract_calls.load() != 1) throw std::runtime_error("s83 live retry must not re-extract");
    }
    // Remove fault directory (so `.generation` is absent on disk) and reopen: generation must recover from <key>.json!
    std::filesystem::remove_all(dir / ".generation");
    {
        holos::VoiceEnrollment reopened(dir, make_extractor());
        if (reopened.catalog_generation() != gen_after_enroll)
            throw std::runtime_error("s83 reopened generation mismatch");
        const auto v3 = reopened.enroll(key, fp, "wav", [] { return false; });
        if (v3.id != voice_id || extract_calls.load() != 1)
            throw std::runtime_error("s83 reopened retry must be idempotent");
        // Inject fault again for erase: tombstone must commit and advance generation even if `.generation` write fails.
        std::filesystem::create_directories(dir / ".generation");
        ::chmod((dir / ".generation").c_str(), 0700);
        if (!reopened.erase(voice_id)) throw std::runtime_error("s83 erase failed");
        if (reopened.catalog_generation() <= gen_after_enroll)
            throw std::runtime_error("s83 erase must advance generation");
    }
    std::filesystem::remove_all(dir / ".generation");
    // Reopen after erase: tombstone must NOT resurrect.
    {
        holos::VoiceEnrollment after_erase(dir, make_extractor());
        if (!after_erase.list().empty()) throw std::runtime_error("s83 tombstone resurrected after reopen");
        if (after_erase.catalog_generation() <= gen_after_enroll)
            throw std::runtime_error("s83 generation regressed after erase reopen");
    }
    std::filesystem::remove_all(dir);
}

int main() {
    test_s83_voice_enrollment_idempotent_on_generation_fault();
    try {
        test_owner_scoped_store_contract();
        test_redaction_helper();
        test_multi_owner_isolation_and_lifecycle();
        test_single_owner_compatibility_and_migration();
        test_s132_capabilities_private_voice_snapshot_race();
        std::cout << "All owner_isolation_contract checks passed.\n";
        return 0;
    } catch (const std::exception& e) {
        std::cerr << e.what() << "\n";
        return 1;
    }
}
