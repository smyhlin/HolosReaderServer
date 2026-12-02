#include "holos/gateway.hpp"
#include "holos/owner_store.hpp"
#include "holos/sync_store.hpp"

#include <nlohmann/json.hpp>

#include <arpa/inet.h>
#include <csignal>
#include <filesystem>
#include <iostream>
#include <netinet/in.h>
#include <stdexcept>
#include <string>
#include <string_view>
#include <sys/socket.h>
#include <sys/stat.h>
#include <thread>
#include <unistd.h>

namespace {

using Json = nlohmann::json;

void require(bool condition, std::string_view message) {
    if (!condition) throw std::runtime_error(std::string("sync_store_test failed: ") + std::string(message));
}

struct DummyEngine : holos::Engine {
    std::string_view backend() const noexcept override { return "test-dummy"; }
    bool supports_prepared_text() const noexcept override { return true; }
    bool valid_prepared_text(std::string_view) const override { return true; }
    holos::EngineResult synthesize(std::string_view, float, holos::PcmSink&) override {
        return holos::EngineResult::completed;
    }
};

struct HttpReply {
    int status = 0;
    std::string body;
};

HttpReply http_request(std::uint16_t port, std::string_view method, std::string_view path,
                       std::string_view token = {}, std::string_view body = {}) {
    const int fd = ::socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0);
    require(fd >= 0, "socket");
    timeval tv{5, 0};
    ::setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_port = htons(port);
    require(::inet_pton(AF_INET, "127.0.0.1", &addr.sin_addr) == 1, "inet_pton");
    require(::connect(fd, reinterpret_cast<const sockaddr*>(&addr), sizeof(addr)) == 0, "connect");

    std::string req;
    req += std::string(method) + " " + std::string(path) + " HTTP/1.1\r\n";
    req += "Host: 127.0.0.1:" + std::to_string(port) + "\r\n";
    req += "Connection: close\r\n";
    if (!token.empty()) req += "Authorization: Bearer " + std::string(token) + "\r\n";
    if (!body.empty()) {
        req += "Content-Type: application/json\r\n";
        req += "Content-Length: " + std::to_string(body.size()) + "\r\n";
    }
    req += "\r\n";
    req += body;

    std::size_t off = 0;
    while (off < req.size()) {
        const ssize_t n = ::send(fd, req.data() + off, req.size() - off, MSG_NOSIGNAL);
        require(n > 0, "send");
        off += static_cast<std::size_t>(n);
    }

    std::string raw;
    char buf[4096];
    for (;;) {
        const ssize_t n = ::recv(fd, buf, sizeof(buf), 0);
        if (n <= 0) break;
        raw.append(buf, static_cast<std::size_t>(n));
    }
    ::close(fd);

    const auto sep = raw.find("\r\n\r\n");
    require(sep != std::string::npos, "http response separator missing");
    const auto sp1 = raw.find(' ');
    require(sp1 != std::string::npos && sp1 + 4 <= raw.size(), "http status line malformed");
    HttpReply reply;
    reply.status = std::stoi(raw.substr(sp1 + 1, 3));
    reply.body = raw.substr(sep + 4);
    return reply;
}

void test_store_owner_isolation_conflicts_and_restart() {
    const auto tmp = std::filesystem::temp_directory_path() / ("holos_sync_test_" + std::to_string(::getpid()));
    std::filesystem::remove_all(tmp);

    {
        holos::SyncStore store(tmp);

        Json push_a1{
            {"deviceId", "dev-a"},
            {"deviceLabel", "API30"},
            {"events", Json::array({
                {
                    {"eventId", "ev-a-1"},
                    {"entityType", "annotation"},
                    {"syncId", "note-uuid-1"},
                    {"bookSha256", std::string(64, 'a')},
                    {"editionGroupId", "work:repeated-href"},
                    {"baseRevision", 0},
                    {"op", "upsert"},
                    {"clientUpdatedAtMs", 1700000000000LL},
                    {"payload", {{"noteText", "Initial note"}, {"quote", "Repeated interlude body"}}},
                }
            })}
        };
        auto r1 = store.push_events("owner-a", push_a1.dump());
        require(r1.status == 200, "r1 status");
        auto j1 = Json::parse(r1.body_json);
        require(j1["latestSeq"] == 1, "r1 latestSeq");
        require(j1["results"][0]["status"] == "applied", "r1 applied");
        require(j1["results"][0]["revision"] == 1, "r1 rev");

        // Verify C11 OwnerScopedStore layout & permissions (0700 dir, 0600 file).
        const auto sync_dir = tmp / "owners" / "owner-a" / "sync";
        const auto state_file = sync_dir / "state.json";
        struct stat st_dir{}, st_file{};
        require(::lstat(sync_dir.c_str(), &st_dir) == 0 && (st_dir.st_mode & 0777) == 0700, "dir 0700");
        require(::lstat(state_file.c_str(), &st_file) == 0 && (st_file.st_mode & 0777) == 0600, "file 0600");

        // Owner-b must see 0 events and 0 entities.
        auto b_pull = store.pull_events("owner-b", 0, 50);
        require(b_pull.status == 200, "owner-b pull");
        auto jb = Json::parse(b_pull.body_json);
        require(jb["latestSeq"] == 0 && jb["events"].empty(), "owner-b isolated");

        // Idempotent retry of ev-a-1 must return duplicate without advancing seq or rev.
        auto r1_retry = store.push_events("owner-a", push_a1.dump());
        require(r1_retry.status == 200, "r1 retry");
        auto j1_retry = Json::parse(r1_retry.body_json);
        require(j1_retry["latestSeq"] == 1, "r1 retry latestSeq");
        require(j1_retry["results"][0]["status"] == "duplicate", "r1 retry duplicate");
        require(j1_retry["results"][0]["serverSeq"] == 1 && j1_retry["results"][0]["revision"] == 1, "r1 retry seq/rev");

        // Device B deletes the note (baseRevision=1 -> rev=2, tombstone).
        Json push_b_del{
            {"deviceId", "dev-b"},
            {"deviceLabel", "API34"},
            {"events", Json::array({
                {
                    {"eventId", "ev-b-del"},
                    {"entityType", "annotation"},
                    {"syncId", "note-uuid-1"},
                    {"bookSha256", std::string(64, 'a')},
                    {"editionGroupId", "work:repeated-href"},
                    {"baseRevision", 1},
                    {"op", "delete"},
                    {"clientUpdatedAtMs", 1700000001000LL},
                    {"payload", Json::object()},
                }
            })}
        };
        auto r2 = store.push_events("owner-a", push_b_del.dump());
        require(r2.status == 200, "r2 delete");
        auto j2 = Json::parse(r2.body_json);
        require(j2["latestSeq"] == 2 && j2["results"][0]["status"] == "applied" && j2["results"][0]["revision"] == 2, "r2 applied");

        // Device A edits offline with stale baseRevision=1 AND +24h skewed wall-clock:
        // must return conflict (NO wall-clock auto-win, tombstone preserved).
        Json push_a_skew{
            {"deviceId", "dev-a"},
            {"deviceLabel", "API30"},
            {"events", Json::array({
                {
                    {"eventId", "ev-a-stale-edit"},
                    {"entityType", "annotation"},
                    {"syncId", "note-uuid-1"},
                    {"bookSha256", std::string(64, 'a')},
                    {"editionGroupId", "work:repeated-href"},
                    {"baseRevision", 1},
                    {"op", "upsert"},
                    {"clientUpdatedAtMs", 1700086400000LL},
                    {"payload", {{"noteText", "Offline edit with +24h clock skew"}}},
                }
            })}
        };
        auto r3 = store.push_events("owner-a", push_a_skew.dump());
        require(r3.status == 200, "r3 conflict");
        auto j3 = Json::parse(r3.body_json);
        require(j3["latestSeq"] == 2, "r3 latestSeq unchanged");
        require(j3["results"][0]["status"] == "conflict", "r3 conflict status");
        require(j3["results"][0]["revision"] == 2, "r3 conflict rev");
        require(j3["results"][0]["serverEntity"]["deleted"] == true, "r3 tombstone preserved");
    }

    // Reopen SyncStore (simulates server restart) and verify persistence & idempotency.
    {
        holos::SyncStore reopened(tmp);
        auto st = reopened.status("owner-a");
        require(st.status == 200, "reopened status");
        auto js = Json::parse(st.body_json);
        require(js["latestSeq"] == 2, "reopened seq");
        require(js["entityCounts"]["tombstones"] == 1 && js["entityCounts"]["annotations"] == 0, "reopened counts");

        auto pull = reopened.pull_events("owner-a", 0, 10);
        require(pull.status == 200, "reopened pull");
        auto jp = Json::parse(pull.body_json);
        require(jp["events"].size() == 2 && jp["events"][1]["op"] == "delete" && jp["events"][1]["revision"] == 2, "reopened events");

        // Replaying ev-a-1 after restart must still return duplicate.
        Json replay_a1{
            {"deviceId", "dev-a"},
            {"events", Json::array({
                {
                    {"eventId", "ev-a-1"},
                    {"entityType", "annotation"},
                    {"syncId", "note-uuid-1"},
                    {"editionGroupId", "work:repeated-href"},
                    {"baseRevision", 0},
                    {"op", "upsert"},
                    {"payload", {{"noteText", "Initial note"}}},
                }
            })}
        };
        auto rr = reopened.push_events("owner-a", replay_a1.dump());
        require(rr.status == 200, "replay status");
        auto jr = Json::parse(rr.body_json);
        require(jr["latestSeq"] == 2 && jr["results"][0]["status"] == "duplicate", "replay duplicate");
    }

    std::filesystem::remove_all(tmp);
}

void test_gateway_http_contract() {
    auto engine = std::make_shared<DummyEngine>();
    const std::string token = "c12-sync-test-token-0123456789abcdef";

    // 1. Default gateway without sync_store -> /v1/capabilities omits sync, /v1/sync/status -> 422.
    {
        holos::Gateway gw("127.0.0.1", 0, token, engine);
        std::thread srv([&] { gw.serve(); });
        const auto port = gw.port();

        auto cap = http_request(port, "GET", "/v1/capabilities", token);
        require(cap.status == 200, "cap off status");
        auto jcap = Json::parse(cap.body);
        require(!jcap.contains("sync"), "cap off omits sync");

        auto st = http_request(port, "GET", "/v1/sync/status", token);
        require(st.status == 422, "sync off 422");

        gw.stop();
        srv.join();
    }

    // 2. Gateway with opt-in sync_store -> auth enforced, capabilities advertise sync, push/pull work.
    const auto tmp = std::filesystem::temp_directory_path() / ("holos_sync_gw_" + std::to_string(::getpid()));
    std::filesystem::remove_all(tmp);
    {
        holos::AudioAddonEngines addons;
        addons.sync_store = std::make_shared<holos::SyncStore>(tmp);
        holos::Gateway gw("127.0.0.1", 0, token, engine, {}, {}, std::move(addons));
        std::thread srv([&] { gw.serve(); });
        const auto port = gw.port();

        auto unauth = http_request(port, "GET", "/v1/sync/status");
        require(unauth.status == 401, "unauth 401");

        auto cap = http_request(port, "GET", "/v1/capabilities", token);
        require(cap.status == 200, "cap on status");
        auto jcap = Json::parse(cap.body);
        require(jcap.contains("sync") && jcap["sync"]["endpoint"] == "/v1/sync", "cap on sync");
        require(jcap["sync"]["ownerScope"] == "deployment-owner-v1", "cap on ownerScope");

        Json batch{
            {"deviceId", "dev-http-a"},
            {"deviceLabel", "HTTP Test"},
            {"events", Json::array({
                {
                    {"eventId", "ev-http-1"},
                    {"entityType", "position"},
                    {"syncId", "pos:work-1"},
                    {"editionGroupId", "work-1"},
                    {"baseRevision", 0},
                    {"op", "upsert"},
                    {"clientUpdatedAtMs", 1700000000000LL},
                    {"payload", {{"spineIndex", 2}, {"blockIndex", 5}}},
                }
            })}
        };
        auto push = http_request(port, "POST", "/v1/sync/events", token, batch.dump());
        require(push.status == 200, "http push status");
        auto jpush = Json::parse(push.body);
        require(jpush["latestSeq"] == 1 && jpush["results"][0]["status"] == "applied", "http push applied");

        auto pull = http_request(port, "GET", "/v1/sync/events?since=0&limit=10", token);
        require(pull.status == 200, "http pull status");
        auto jpull = Json::parse(pull.body);
        require(jpull["events"].size() == 1 && jpull["events"][0]["syncId"] == "pos:work-1", "http pull event");

        gw.stop();
        srv.join();
    }
    std::filesystem::remove_all(tmp);
}

} // namespace

void test_gateway_multi_owner_sync_isolation() {
    auto engine = std::make_shared<DummyEngine>();
    const std::string tok_alice = "c12-multi-alice-token-0123456789abcdef";
    const std::string tok_bob   = "c12-multi-bob-token-fedcba9876543210";
    const Json owners_cfg{
        {"version", 1},
        {"owners", Json::array({
            {{"id", "alice"}, {"displayName", "Alice"}, {"role", "owner"}, {"tokens", Json::array({tok_alice})}},
            {{"id", "bob"},   {"displayName", "Bob"},   {"role", "owner"}, {"tokens", Json::array({tok_bob})}},
        })}
    };
    auto owners = holos::OwnerRegistry::from_json(owners_cfg.dump());
    const auto tmp = std::filesystem::temp_directory_path() / ("holos_sync_multi_" + std::to_string(::getpid()));
    std::filesystem::remove_all(tmp);
    {
        holos::AudioAddonEngines addons;
        addons.owners = owners;
        addons.sync_store = std::make_shared<holos::SyncStore>(tmp);
        holos::Gateway gw("127.0.0.1", 0, "", engine, {}, {}, std::move(addons));
        std::thread srv([&] { gw.serve(); });
        const auto port = gw.port();

        auto cap_a = http_request(port, "GET", "/v1/capabilities", tok_alice);
        require(cap_a.status == 200, "multi cap alice");
        auto jca = Json::parse(cap_a.body);
        require(jca["sync"]["ownerScope"] == "multi-owner-v1", "multi ownerScope");
        require(jca["sync"]["ownerId"] == "alice", "multi ownerId alice");

        Json batch{
            {"deviceId", "dev-alice"},
            {"events", Json::array({
                {
                    {"eventId", "ev-alice-1"},
                    {"entityType", "position"},
                    {"syncId", "pos:work-shared"},
                    {"editionGroupId", "work-shared"},
                    {"baseRevision", 0},
                    {"op", "upsert"},
                    {"payload", {{"spineIndex", 1}, {"blockIndex", 3}}},
                }
            })}
        };
        auto push_a = http_request(port, "POST", "/v1/sync/events", tok_alice, batch.dump());
        require(push_a.status == 200 && Json::parse(push_a.body)["latestSeq"] == 1, "alice push");

        auto st_b = http_request(port, "GET", "/v1/sync/status", tok_bob);
        require(st_b.status == 200, "bob sync status");
        auto jsb = Json::parse(st_b.body);
        require(jsb["ownerId"] == "bob" && jsb["latestSeq"] == 0, "bob status ownerId isolated");

        auto pull_b = http_request(port, "GET", "/v1/sync/events?since=0&limit=10", tok_bob);
        require(pull_b.status == 200, "bob pull status");
        auto jpb = Json::parse(pull_b.body);
        require(jpb["latestSeq"] == 0 && jpb["events"].empty(), "bob isolated from alice");

        gw.stop();
        srv.join();
    }
    std::filesystem::remove_all(tmp);
}

int main() {
    ::signal(SIGPIPE, SIG_IGN);
    test_store_owner_isolation_conflicts_and_restart();
    test_gateway_http_contract();
    test_gateway_multi_owner_sync_isolation();
    std::cout << "sync_store_test: PASS\n";
    return 0;
}
