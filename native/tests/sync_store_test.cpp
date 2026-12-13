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

#include <fstream>
#include <sys/stat.h>

static std::filesystem::path make_temp_dir(const char* tag) {
    auto p = std::filesystem::temp_directory_path() / ("holos_sync_lane_a_" + std::string(tag) + "_" + std::to_string(::getpid()));
    std::filesystem::remove_all(p);
    std::filesystem::create_directories(p);
    return p;
}

using holos::SyncStore;
using holos::sync_max_pull_response_bytes;

void test_s90_no_volatile_replay_ack_on_persist_failure() {
    const auto tmp = make_temp_dir("s90");
    {
        SyncStore store(tmp);
        Json init_batch{
            {"deviceId", "dev-1"},
            {"events", Json::array({
                {
                    {"eventId", "ev-init"},
                    {"entityType", "position"},
                    {"syncId", "pos:book1"},
                    {"editionGroupId", "book1"},
                    {"baseRevision", 0},
                    {"op", "upsert"},
                    {"payload", {{"spineIndex", 0}, {"blockIndex", 1}}},
                }
            })}
        };
        auto r0 = store.push_events("owner-a", init_batch.dump());
        require(r0.status == 200, "s90 initial push");

        const auto sync_dir = tmp / "owners" / "owner-a" / "sync";
        require(::chmod(sync_dir.c_str(), 0500) == 0, "s90 chmod 0500");

        Json fail_batch{
            {"deviceId", "dev-1"},
            {"events", Json::array({
                {
                    {"eventId", "ev-volatile"},
                    {"entityType", "position"},
                    {"syncId", "pos:book1"},
                    {"editionGroupId", "book1"},
                    {"baseRevision", 1},
                    {"op", "upsert"},
                    {"payload", {{"spineIndex", 0}, {"blockIndex", 2}}},
                }
            })}
        };
        auto r1 = store.push_events("owner-a", fail_batch.dump());
        require(r1.status == 503, "s90 persist failure must return 503");

        // Retry while still unwritable: must NOT return 200 duplicate from volatile memory!
        auto r2 = store.push_events("owner-a", fail_batch.dump());
        require(r2.status == 503, "s90 retry during persist failure must not acknowledge volatile event");

        // Restore write permission: retry must apply cleanly once
        require(::chmod(sync_dir.c_str(), 0700) == 0, "s90 restore chmod 0700");
        auto r3 = store.push_events("owner-a", fail_batch.dump());
        require(r3.status == 200, "s90 retry after recovery must succeed");
        auto j3 = Json::parse(r3.body_json);
        require(j3["results"][0]["status"] == "applied" && j3["results"][0]["serverSeq"] == 2,
                "s90 recovered retry must apply once at seq 2");
    }
    // Reopen and verify exactly 2 durable events
    {
        SyncStore reopened(tmp);
        auto st = reopened.status("owner-a");
        require(st.status == 200 && Json::parse(st.body_json)["latestSeq"] == 2, "s90 reopened latestSeq == 2");
    }
    std::filesystem::remove_all(tmp);
}

void test_s91_reject_corrupt_snapshot_without_overwriting_and_preserve_other_owners() {
    const auto tmp = make_temp_dir("s91");
    const std::string corrupt_bytes = "{corrupt-truncated-json";
    {
        SyncStore store(tmp);
        Json ok_batch{
            {"deviceId", "dev-1"},
            {"events", Json::array({
                {
                    {"eventId", "ev-bob-1"},
                    {"entityType", "position"},
                    {"syncId", "pos:b1"},
                    {"editionGroupId", "b1"},
                    {"baseRevision", 0},
                    {"op", "upsert"},
                    {"payload", {{"spineIndex", 0}, {"blockIndex", 0}}},
                }
            })}
        };
        require(store.push_events("bob", ok_batch.dump()).status == 200, "s91 bob initial push");
        require(store.push_events("alice", ok_batch.dump()).status == 200, "s91 alice initial push");
    }
    // Corrupt alice's snapshot on disk
    const auto alice_state = tmp / "owners" / "alice" / "sync" / "state.json";
    {
        std::ofstream ofs(alice_state, std::ios::binary | std::ios::trunc);
        ofs << corrupt_bytes;
    }
    {
        SyncStore reopened(tmp);
        auto st_a = reopened.status("alice");
        require(st_a.status == 503 && st_a.error_code == "sync_store_corrupt_snapshot", "s91 corrupt status rejected");
        auto pull_a = reopened.pull_events("alice", 0, 10);
        require(pull_a.status == 503 && pull_a.error_code == "sync_store_corrupt_snapshot", "s91 corrupt pull rejected");

        Json push_batch{
            {"deviceId", "dev-1"},
            {"events", Json::array({
                {
                    {"eventId", "ev-alice-2"},
                    {"entityType", "position"},
                    {"syncId", "pos:b1"},
                    {"editionGroupId", "b1"},
                    {"baseRevision", 0},
                    {"op", "upsert"},
                    {"payload", {{"spineIndex", 1}, {"blockIndex", 0}}},
                }
            })}
        };
        auto push_a = reopened.push_events("alice", push_batch.dump());
        require(push_a.status == 503 && push_a.error_code == "sync_store_corrupt_snapshot", "s91 corrupt push rejected");

        // Verify corrupt bytes were NOT overwritten on disk
        std::ifstream ifs(alice_state, std::ios::binary);
        std::string on_disk((std::istreambuf_iterator<char>(ifs)), std::istreambuf_iterator<char>());
        require(on_disk == corrupt_bytes, "s91 corrupt snapshot file must remain intact");

        // Unrelated owner bob continues unaffected
        auto st_b = reopened.status("bob");
        require(st_b.status == 200 && Json::parse(st_b.body_json)["latestSeq"] == 1, "s91 bob unaffected");
    }
    std::filesystem::remove_all(tmp);
}

void test_s93_reopen_acknowledged_history_over_4mib() {
    const auto tmp = make_temp_dir("s93");
    const std::string big_note(6144, 'x');
    {
        SyncStore store(tmp);
        // Push 420 notes in batches of 30 (> 5.2 MiB persisted snapshot, well over 4 MiB)
        for (int batch = 0; batch < 14; ++batch) {
            Json events = Json::array();
            for (int j = 0; j < 30; ++j) {
                const int idx = batch * 30 + j + 1;
                events.push_back({
                    {"eventId", "ev-note-" + std::to_string(idx)},
                    {"entityType", "annotation"},
                    {"syncId", "note:" + std::to_string(idx)},
                    {"editionGroupId", "book-large"},
                    {"baseRevision", 0},
                    {"op", "upsert"},
                    {"payload", {{"note", big_note}, {"idx", idx}}},
                });
            }
            Json req{{"deviceId", "dev-1"}, {"events", std::move(events)}};
            auto res = store.push_events("heavy", req.dump());
            require(res.status == 200, "s93 batch push " + std::to_string(batch));
        }
        const auto sz = std::filesystem::file_size(tmp / "owners" / "heavy" / "sync" / "state.json");
        require(sz > 4u * 1024u * 1024u, "s93 snapshot must exceed 4 MiB boundary");
    }
    // Reopen and verify all 300 events remain readable and writable
    {
        SyncStore reopened(tmp);
        auto st = reopened.status("heavy");
        require(st.status == 200 && Json::parse(st.body_json)["latestSeq"] == 420, "s93 reopened at seq 420");
        Json next_req{
            {"deviceId", "dev-1"},
            {"events", Json::array({
                {
                    {"eventId", "ev-note-421"},
                    {"entityType", "annotation"},
                    {"syncId", "note:421"},
                    {"editionGroupId", "book-large"},
                    {"baseRevision", 0},
                    {"op", "upsert"},
                    {"payload", {{"note", "after-restart"}}},
                }
            })}
        };
        auto r421 = reopened.push_events("heavy", next_req.dump());
        require(r421.status == 200 && Json::parse(r421.body_json)["latestSeq"] == 421, "s93 push after reopen");
    }
    std::filesystem::remove_all(tmp);
}

void test_s75_preserve_conflict_receipt_on_idempotent_retry() {
    const auto tmp = make_temp_dir("s75");
    Json first_conflict_result;
    {
        SyncStore store(tmp);
        Json ev1{
            {"deviceId", "dev-a"},
            {"events", Json::array({
                {
                    {"eventId", "ev-1"},
                    {"entityType", "annotation"},
                    {"syncId", "note:1"},
                    {"editionGroupId", "book-c"},
                    {"baseRevision", 0},
                    {"op", "upsert"},
                    {"payload", {{"note", "from A"}}},
                }
            })}
        };
        require(store.push_events("owner-c", ev1.dump()).status == 200, "s75 ev-1 applied");

        Json stale{
            {"deviceId", "dev-b"},
            {"events", Json::array({
                {
                    {"eventId", "ev-conflict-1"},
                    {"entityType", "annotation"},
                    {"syncId", "note:1"},
                    {"editionGroupId", "book-c"},
                    {"baseRevision", 0},
                    {"op", "upsert"},
                    {"payload", {{"note", "stale from B"}}},
                }
            })}
        };
        auto r1 = store.push_events("owner-c", stale.dump());
        require(r1.status == 200, "s75 first conflict HTTP 200");
        first_conflict_result = Json::parse(r1.body_json)["results"][0];
        require(first_conflict_result["status"] == "conflict", "s75 first result is conflict");

        // Retry same eventId immediately (simulating lost HTTP response): MUST stay conflict!
        auto r2 = store.push_events("owner-c", stale.dump());
        require(r2.status == 200, "s75 immediate replay HTTP 200");
        auto replay2 = Json::parse(r2.body_json)["results"][0];
        require(replay2 == first_conflict_result, "s75 immediate replay must preserve exact conflict receipt");

        // Control: retrying an applied eventId returns duplicate
        auto dup_ok = store.push_events("owner-c", ev1.dump());
        require(Json::parse(dup_ok.body_json)["results"][0]["status"] == "duplicate", "s75 applied replay is duplicate");
    }
    // Reopen and verify conflict receipt is STILL preserved after restart!
    {
        SyncStore reopened(tmp);
        Json stale{
            {"deviceId", "dev-b"},
            {"events", Json::array({
                {
                    {"eventId", "ev-conflict-1"},
                    {"entityType", "annotation"},
                    {"syncId", "note:1"},
                    {"editionGroupId", "book-c"},
                    {"baseRevision", 0},
                    {"op", "upsert"},
                    {"payload", {{"note", "stale from B"}}},
                }
            })}
        };
        auto r3 = reopened.push_events("owner-c", stale.dump());
        require(r3.status == 200, "s75 post-restart replay HTTP 200");
        require(Json::parse(r3.body_json)["results"][0] == first_conflict_result,
                "s75 post-restart replay must preserve conflict receipt");
    }
    std::filesystem::remove_all(tmp);
}

void test_s74_byte_bounded_pull_pages_and_max_single_event() {
    const auto tmp = make_temp_dir("s74");
    const std::string note_6k(6144, 'a');
    const std::string note_30k(30000, 'b');
    {
        SyncStore store(tmp);
        for (int batch = 0; batch < 5; ++batch) {
            Json events = Json::array();
            for (int j = 0; j < 20; ++j) {
                const int idx = batch * 20 + j + 1;
                events.push_back({
                    {"eventId", "ev-p-" + std::to_string(idx)},
                    {"entityType", "annotation"},
                    {"syncId", "n:" + std::to_string(idx)},
                    {"editionGroupId", "book-p"},
                    {"baseRevision", 0},
                    {"op", "upsert"},
                    {"payload", {{"note", note_6k}}},
                });
            }
            require(store.push_events("paged", Json{{"deviceId", "d1"}, {"events", std::move(events)}}.dump()).status == 200,
                    "s74 seed 100 notes");
        }
        // Also seed 1 near-maximum-size single event (30 KiB payload)
        Json max_ev{
            {"deviceId", "d1"},
            {"events", Json::array({
                {
                    {"eventId", "ev-p-101"},
                    {"entityType", "annotation"},
                    {"syncId", "n:101"},
                    {"editionGroupId", "book-p"},
                    {"baseRevision", 0},
                    {"op", "upsert"},
                    {"payload", {{"note", note_30k}}},
                }
            })}
        };
        require(store.push_events("paged", max_ev.dump()).status == 200, "s74 seed max single event");

        std::uint64_t cursor = 0;
        std::size_t total_received = 0;
        std::size_t page_count = 0;
        bool has_more = true;
        while (has_more) {
            auto pull = store.pull_events("paged", cursor, 100);
            require(pull.status == 200, "s74 pull status 200");
            require(pull.body_json.size() <= sync_max_pull_response_bytes,
                    "s74 pull page must stay within byte budget (got " + std::to_string(pull.body_json.size()) + ")");
            require(pull.body_json.size() <= 524288u, "s74 pull page must fit Reader 512 KiB ceiling");
            auto jp = Json::parse(pull.body_json);
            const auto& evs = jp["events"];
            require(!evs.empty(), "s74 each page must make forward progress");
            for (const auto& e : evs) {
                const auto seq = e.value("serverSeq", std::uint64_t{0});
                require(seq == cursor + 1, "s74 strictly sequential delivery without skips or duplicates");
                cursor = seq;
                ++total_received;
            }
            has_more = jp.value("hasMore", false);
            ++page_count;
            require(page_count <= 20, "s74 bounded pagination loop");
        }
        require(total_received == 101 && cursor == 101, "s74 all 101 events received");
        require(page_count >= 2, "s74 650+ KiB history split across multiple byte-bounded pages");
    }
    std::filesystem::remove_all(tmp);
}

void test_s122_generation_marker_failure_after_commit() {
    const auto tmp = make_temp_dir("s122");
    {
        SyncStore store(tmp);
        Json seed{
            {"deviceId", "dev-a"},
            {"events", Json::array({
                {
                    {"eventId", "ev-122-seed"},
                    {"entityType", "position"},
                    {"syncId", "pos:book-122"},
                    {"editionGroupId", "book-122"},
                    {"baseRevision", 0},
                    {"op", "upsert"},
                    {"payload", {{"spineIndex", 0}, {"blockIndex", 1}}},
                }
            })}
        };
        require(store.push_events("owner-a", seed.dump()).status == 200, "s122 seed push");

        // Pre-publication failure: make sync dir unwritable before state.json rename.
        const auto sync_dir = tmp / "owners" / "owner-a" / "sync";
        require(::chmod(sync_dir.c_str(), 0500) == 0, "s122 chmod 0500");
        Json pre_fail{
            {"deviceId", "dev-a"},
            {"events", Json::array({
                {
                    {"eventId", "ev-122-pre-fail"},
                    {"entityType", "position"},
                    {"syncId", "pos:book-122"},
                    {"editionGroupId", "book-122"},
                    {"baseRevision", 1},
                    {"op", "upsert"},
                    {"payload", {{"spineIndex", 0}, {"blockIndex", 2}}},
                }
            })}
        };
        require(store.push_events("owner-a", pre_fail.dump()).status == 503, "s122 pre-publication write failure returns 503");
        require(::chmod(sync_dir.c_str(), 0700) == 0, "s122 restore chmod 0700");

        // Post-publication marker failure: replace .generation with a 0700 directory so bump_generation() throws
        // AFTER state.json has already been atomically published (#122).
        const auto gen_path = sync_dir / ".generation";
        std::filesystem::remove_all(gen_path);
        std::filesystem::create_directories(gen_path);
        require(::chmod(gen_path.c_str(), 0700) == 0, "s122 chmod fault .generation dir");

        Json dev_a_push{
            {"deviceId", "dev-a"},
            {"events", Json::array({
                {
                    {"eventId", "ev-122-a"},
                    {"entityType", "position"},
                    {"syncId", "pos:book-122"},
                    {"editionGroupId", "book-122"},
                    {"baseRevision", 1},
                    {"op", "upsert"},
                    {"payload", {{"spineIndex", 1}, {"blockIndex", 4}}},
                }
            })}
        };
        auto ra = store.push_events("owner-a", dev_a_push.dump());
        require(ra.status == 200, "s122 push must succeed once state.json commits despite .generation failure");
        auto ja = Json::parse(ra.body_json);
        require(ja["latestSeq"] == 2 && ja["results"][0]["status"] == "applied" &&
                ja["results"][0]["serverSeq"] == 2 && ja["results"][0]["revision"] == 2,
                "s122 push applied at seq 2 rev 2");

        // Live status and pull must immediately reflect seq 2 / gen 2.
        auto st = store.status("owner-a");
        require(st.status == 200, "s122 live status");
        auto jst = Json::parse(st.body_json);
        require(jst["latestSeq"] == 2 && jst["generation"] == 2, "s122 live status matches committed state");

        auto pull = store.pull_events("owner-a", 0, 10);
        require(pull.status == 200, "s122 live pull");
        auto jp = Json::parse(pull.body_json);
        require(jp["latestSeq"] == 2 && jp["events"].size() == 2 &&
                jp["events"][1]["eventId"] == "ev-122-a" && jp["events"][1]["serverSeq"] == 2,
                "s122 live pull exposes committed event");

        // Retrying ev-122-a during recovery must return duplicate (not re-apply).
        auto retry_a = store.push_events("owner-a", dev_a_push.dump());
        require(retry_a.status == 200, "s122 retry during fault");
        auto jra = Json::parse(retry_a.body_json);
        require(jra["results"][0]["status"] == "duplicate" && jra["results"][0]["serverSeq"] == 2,
                "s122 retry preserves duplicate receipt");

        // Device B pushing from stale baseRevision=1 must get conflict (cannot reuse seq 2 or overwrite A).
        Json dev_b_stale{
            {"deviceId", "dev-b"},
            {"events", Json::array({
                {
                    {"eventId", "ev-122-b"},
                    {"entityType", "position"},
                    {"syncId", "pos:book-122"},
                    {"editionGroupId", "book-122"},
                    {"baseRevision", 1},
                    {"op", "upsert"},
                    {"payload", {{"spineIndex", 2}, {"blockIndex", 9}}},
                }
            })}
        };
        auto rb = store.push_events("owner-a", dev_b_stale.dump());
        require(rb.status == 200, "s122 stale device B returns 200 conflict");
        auto jrb = Json::parse(rb.body_json);
        require(jrb["latestSeq"] == 2 && jrb["results"][0]["status"] == "conflict" &&
                jrb["results"][0]["revision"] == 2 &&
                jrb["results"][0]["serverEntity"]["payload"]["blockIndex"] == 4,
                "s122 device B must conflict against A without overwriting");

        // Unrelated owner-b remains isolated.
        require(Json::parse(store.status("owner-b").body_json)["latestSeq"] == 0, "s122 owner-b isolated");

        // Remove fault dir so storage recovers.
        std::filesystem::remove_all(gen_path);
        auto retry_a_rec = store.push_events("owner-a", dev_a_push.dump());
        require(Json::parse(retry_a_rec.body_json)["results"][0]["status"] == "duplicate",
                "s122 retry after marker recovery remains duplicate");
    }

    // Restart: reopen must agree on seq 2, duplicate ev-122-a, and conflict ev-122-b.
    {
        SyncStore reopened(tmp);
        auto st = Json::parse(reopened.status("owner-a").body_json);
        require(st["latestSeq"] == 2 && st["generation"] == 2, "s122 reopened status agrees");
        Json dev_a_retry{
            {"deviceId", "dev-a"},
            {"events", Json::array({
                {
                    {"eventId", "ev-122-a"},
                    {"entityType", "position"},
                    {"syncId", "pos:book-122"},
                    {"editionGroupId", "book-122"},
                    {"baseRevision", 1},
                    {"op", "upsert"},
                    {"payload", {{"spineIndex", 1}, {"blockIndex", 4}}},
                }
            })}
        };
        auto rr = Json::parse(reopened.push_events("owner-a", dev_a_retry.dump()).body_json);
        require(rr["results"][0]["status"] == "duplicate" && rr["results"][0]["serverSeq"] == 2,
                "s122 post-restart retry is duplicate");
        Json dev_b_retry{
            {"deviceId", "dev-b"},
            {"events", Json::array({
                {
                    {"eventId", "ev-122-b"},
                    {"entityType", "position"},
                    {"syncId", "pos:book-122"},
                    {"editionGroupId", "book-122"},
                    {"baseRevision", 1},
                    {"op", "upsert"},
                    {"payload", {{"spineIndex", 2}, {"blockIndex", 9}}},
                }
            })}
        };
        auto rbc = Json::parse(reopened.push_events("owner-a", dev_b_retry.dump()).body_json);
        require(rbc["results"][0]["status"] == "conflict" && rbc["results"][0]["revision"] == 2,
                "s122 post-restart conflict receipt preserved");
    }
    std::filesystem::remove_all(tmp);
}

void test_s123_history_rotation_boundary_and_capacity_exhaustion() {
    static_assert(holos::sync_max_snapshot_bytes == 64u * 1024u * 1024u, "production 64 MiB snapshot ceiling");
    const std::size_t boundary_cap = 128u * 1024u;
    const auto tmp = make_temp_dir("s123");

    // 1. Seed a valid v1 snapshot right below boundary_cap (~96 bytes remaining) with a multi-revision
    // annotation history and one small current annotation, matching the #123 reproduction pattern.
    std::uint64_t seeded_rev = 0;
    {
        SyncStore seeder(tmp, boundary_cap * 4, boundary_cap * 16);
        const std::string filler(2800, 'x');
        for (int i = 1; i <= 40; ++i) {
            Json batch{
                {"deviceId", "dev-seed"},
                {"events", Json::array({
                    {
                        {"eventId", "ev-seed-" + std::to_string(i)},
                        {"entityType", "annotation"},
                        {"syncId", "note-boundary"},
                        {"editionGroupId", "work-boundary"},
                        {"baseRevision", i - 1},
                        {"op", "upsert"},
                        {"payload", {{"noteText", i == 40 ? std::string("Short current note") : filler}, {"step", i}}},
                    }
                })}
            };
            auto r = seeder.push_events("owner-a", batch.dump());
            require(r.status == 200, "s123 seed push");
            seeded_rev = static_cast<std::uint64_t>(i);
            const auto sz = std::filesystem::file_size(tmp / "owners" / "owner-a" / "sync" / "state.json");
            if (sz + 3200 >= boundary_cap) break;
        }
        // Pad the latest note payload slightly so state.json sits within 128 bytes of boundary_cap.
        const auto state_path = tmp / "owners" / "owner-a" / "sync" / "state.json";
        const auto cur_sz = std::filesystem::file_size(state_path);
        require(cur_sz < boundary_cap && cur_sz + 3500 >= boundary_cap, "s123 seeded near ceiling");
    }

    // Test rotation, edit, tombstone, duplicate replay (including archived eventId), pull, restart, isolation.
    std::string archived_ev_id = "ev-seed-1";
    {
        SyncStore store(tmp, boundary_cap, boundary_cap * 8);
        auto pre_pull = store.pull_events("owner-a", seeded_rev - 1, 10);
        require(pre_pull.status == 200 && Json::parse(pre_pull.body_json)["latestSeq"] == seeded_rev,
                "s123 pull at boundary succeeds");

        // Replay latest applied eventId before rotation.
        Json replay_last{
            {"deviceId", "dev-seed"},
            {"events", Json::array({
                {
                    {"eventId", "ev-seed-" + std::to_string(seeded_rev)},
                    {"entityType", "annotation"},
                    {"syncId", "note-boundary"},
                    {"editionGroupId", "work-boundary"},
                    {"baseRevision", seeded_rev - 1},
                    {"op", "upsert"},
                    {"payload", {{"noteText", "Short current note"}}},
                }
            })}
        };
        auto rl = store.push_events("owner-a", replay_last.dump());
        require(rl.status == 200 && Json::parse(rl.body_json)["results"][0]["status"] == "duplicate",
                "s123 replay latest event returns duplicate");

        // Push enough new small edits so state.json crosses boundary_cap and rotates cold history.
        std::uint64_t rev = seeded_rev;
        for (int k = 1; k <= 10; ++k) {
            Json edit{
                {"deviceId", "dev-a"},
                {"events", Json::array({
                    {
                        {"eventId", "ev-edit-" + std::to_string(k)},
                        {"entityType", "annotation"},
                        {"syncId", "note-boundary"},
                        {"editionGroupId", "work-boundary"},
                        {"baseRevision", rev},
                        {"op", "upsert"},
                        {"payload", {{"noteText", "Edited short note " + std::to_string(k)}}},
                    }
                })}
            };
            auto re = store.push_events("owner-a", edit.dump());
            require(re.status == 200 && Json::parse(re.body_json)["results"][0]["status"] == "applied",
                    "s123 near-limit edit must rotate and succeed");
            ++rev;
        }

        // Submit tombstone deletion on the same note.
        Json del{
            {"deviceId", "dev-a"},
            {"events", Json::array({
                {
                    {"eventId", "ev-del-final"},
                    {"entityType", "annotation"},
                    {"syncId", "note-boundary"},
                    {"editionGroupId", "work-boundary"},
                    {"baseRevision", rev},
                    {"op", "delete"},
                    {"payload", Json::object()},
                }
            })}
        };
        auto rd = store.push_events("owner-a", del.dump());
        require(rd.status == 200 && Json::parse(rd.body_json)["results"][0]["status"] == "applied",
                "s123 tombstone delete succeeds");
        ++rev;

        // Verify cold segment files exist with 0700 dir / 0600 files and state.json is <= boundary_cap.
        const auto sync_dir = tmp / "owners" / "owner-a" / "sync";
        const auto seg_dir = sync_dir / "segments";
        require(std::filesystem::exists(seg_dir), "s123 segments dir created");
        struct stat st_seg_dir{};
        require(::lstat(seg_dir.c_str(), &st_seg_dir) == 0 && (st_seg_dir.st_mode & 0777) == 0700, "s123 seg dir 0700");
        require(std::filesystem::file_size(sync_dir / "state.json") <= boundary_cap, "s123 active state bounded");

        auto st = Json::parse(store.status("owner-a").body_json);
        require(st["latestSeq"] == rev && st["archivedSegments"].get<std::size_t>() >= 1 &&
                st["entityCounts"]["tombstones"] == 1,
                "s123 status reflects archived segments and tombstone");

        // Replay an already-archived eventId -> must still return duplicate!
        Json replay_old{
            {"deviceId", "dev-seed"},
            {"events", Json::array({
                {
                    {"eventId", archived_ev_id},
                    {"entityType", "annotation"},
                    {"syncId", "note-boundary"},
                    {"editionGroupId", "work-boundary"},
                    {"baseRevision", 0},
                    {"op", "upsert"},
                    {"payload", {{"noteText", "ignored"}}},
                }
            })}
        };
        auto ro = store.push_events("owner-a", replay_old.dump());
        require(ro.status == 200 && Json::parse(ro.body_json)["results"][0]["status"] == "duplicate" &&
                Json::parse(ro.body_json)["results"][0]["serverSeq"] == 1,
                "s123 archived eventId replay returns duplicate with seq 1");

        // Pull all events from 0 across archived segments + active state.json without gaps.
        std::uint64_t cursor = 0;
        while (true) {
            auto p = store.pull_events("owner-a", cursor, 10, boundary_cap);
            require(p.status == 200, "s123 pull across segments");
            auto jp = Json::parse(p.body_json);
            for (const auto& ev : jp["events"]) {
                require(ev["serverSeq"].get<std::uint64_t>() == cursor + 1, "s123 sequential pull");
                ++cursor;
            }
            if (!jp["hasMore"].get<bool>()) break;
        }
        require(cursor == rev, "s123 pulled all committed events through tombstone");

        // Owner isolation check.
        require(Json::parse(store.status("owner-b").body_json)["latestSeq"] == 0, "s123 owner-b isolated");
    }

    // 2. Restart and verify archived pull, archived duplicate replay, and Gateway 507 capacity exhaustion.
    {
        auto engine = std::make_shared<DummyEngine>();
        const std::string token_a = "s123-owner-a-token-0123456789abcdef";
        const std::string token_b = "s123-owner-b-token-fedcba9876543210";
        const Json owners_cfg{
            {"version", 1},
            {"owners", Json::array({
                {{"id", "owner-a"}, {"displayName", "A"}, {"role", "owner"}, {"tokens", Json::array({token_a})}},
                {{"id", "owner-b"}, {"displayName", "B"}, {"role", "owner"}, {"tokens", Json::array({token_b})}},
            })}
        };
        holos::AudioAddonEngines addons;
        addons.owners = holos::OwnerRegistry::from_json(owners_cfg.dump());
        // Tight owner cap (boundary_cap * 2) triggers genuine capacity exhaustion on large push while keeping pull 200.
        addons.sync_store = std::make_shared<SyncStore>(tmp, boundary_cap, boundary_cap * 2);
        holos::Gateway gw("127.0.0.1", 0, "", engine, {}, {}, std::move(addons));
        std::thread srv([&] { gw.serve(); });
        const auto port = gw.port();

        auto st = http_request(port, "GET", "/v1/sync/status", token_a);
        require(st.status == 200, "s123 reopened HTTP status 200");
        const auto st_json = Json::parse(st.body);
        const auto current_seq = st_json["latestSeq"].get<std::uint64_t>();
        require(st_json["archivedSegments"].get<std::size_t>() >= 1, "s123 reopened archived segments preserved");

        // Anchor check against seq 1 (inside cold segment) must return seq 1.
        auto anchor = http_request(port, "GET", "/v1/sync/events?since=0&limit=1", token_a);
        require(anchor.status == 200 && Json::parse(anchor.body)["events"][0]["eventId"] == archived_ev_id,
                "s123 anchor verification on cold segment succeeds");

        // Replay archived eventId over HTTP after restart.
        Json replay_old{
            {"deviceId", "dev-seed"},
            {"events", Json::array({
                {
                    {"eventId", archived_ev_id},
                    {"entityType", "annotation"},
                    {"syncId", "note-boundary"},
                    {"editionGroupId", "work-boundary"},
                    {"baseRevision", 0},
                    {"op", "upsert"},
                    {"payload", {{"noteText", "ignored"}}},
                }
            })}
        };
        auto ro = http_request(port, "POST", "/v1/sync/events", token_a, replay_old.dump());
        require(ro.status == 200 && Json::parse(ro.body)["results"][0]["status"] == "duplicate",
                "s123 reopened HTTP archived replay returns duplicate");

        // Exhaust total owner storage -> returns HTTP 507 sync_storage_full (distinct from 503 busy).
        std::uint64_t seq_cursor = current_seq;
        int full_status = 0;
        std::string full_body;
        const std::string big_note(20000, 'z');
        for (int attempt = 1; attempt <= 20; ++attempt) {
            Json grow{
                {"deviceId", "dev-a"},
                {"events", Json::array({
                    {
                        {"eventId", "ev-grow-" + std::to_string(attempt)},
                        {"entityType", "annotation"},
                        {"syncId", "note-grow-" + std::to_string(attempt)},
                        {"editionGroupId", "work-boundary"},
                        {"baseRevision", 0},
                        {"op", "upsert"},
                        {"payload", {{"noteText", big_note}}},
                    }
                })}
            };
            auto res = http_request(port, "POST", "/v1/sync/events", token_a, grow.dump());
            if (res.status == 507) {
                full_status = res.status;
                full_body = res.body;
                break;
            }
            require(res.status == 200, "s123 pre-full push must be 200");
            ++seq_cursor;
        }
        require(full_status == 507 && Json::parse(full_body)["error"] == "sync_storage_full",
                "s123 capacity exhaustion returns 507 sync_storage_full");

        // Pull and status stay 200 while full; unrelated owner-b remains writable.
        auto pull_while_full = http_request(port, "GET", "/v1/sync/events?since=" + std::to_string(seq_cursor - 1) + "&limit=10", token_a);
        require(pull_while_full.status == 200 && Json::parse(pull_while_full.body)["events"].size() == 1,
                "s123 pull stays available at capacity exhaustion");

        Json bob_write{
            {"deviceId", "dev-bob"},
            {"events", Json::array({
                {
                    {"eventId", "ev-bob-1"},
                    {"entityType", "position"},
                    {"syncId", "pos:bob"},
                    {"editionGroupId", "bob-book"},
                    {"baseRevision", 0},
                    {"op", "upsert"},
                    {"payload", {{"spineIndex", 0}, {"blockIndex", 1}}},
                }
            })}
        };
        auto bob_res = http_request(port, "POST", "/v1/sync/events", token_b, bob_write.dump());
        require(bob_res.status == 200, "s123 unrelated owner-b remains writable");

        gw.stop();
        srv.join();
    }
    std::filesystem::remove_all(tmp);
}

void test_s154_pull_final_page_exact_byte_budget() {
    auto run_case = [](int delta_from_budget, std::size_t expected_first_page_events, bool expected_first_has_more) {
        const auto tmp = make_temp_dir("s154");
        {
            auto store_ptr = std::make_shared<SyncStore>(tmp);
            SyncStore& store = *store_ptr;
            const std::string note_31500(31500, 'a');
            auto make_batch = [](int idx, const std::string& note) {
                return Json{
                    {"deviceId", "reader"},
                    {"events", Json::array({
                        {
                            {"eventId", "e" + std::to_string(idx)},
                            {"syncId", "s" + std::to_string(idx)},
                            {"op", "upsert"},
                            {"baseRevision", 0},
                            {"editionGroupId", "work:test|author"},
                            {"clientUpdatedAtMs", 1234567890123LL},
                            {"entityType", "annotation"},
                            {"payload", {{"noteText", note}}},
                        }
                    })}
                };
            };

            for (int i = 0; i < 12; ++i) {
                require(store.push_events(holos::default_sync_owner_id, make_batch(i, note_31500).dump()).status == 200,
                        "s154 seed first 12 events");
            }
            // Measure exact serialized size of the 12 events + empty 13th event dynamically
            // so serverReceivedAtMs width never makes the boundary brittle.
            auto probe12 = store.pull_events(holos::default_sync_owner_id, 0, 100);
            require(probe12.status == 200, "s154 probe12");
            // Push a temporary probe in a sibling dir to measure event 13 overhead with empty noteText,
            // or compute from event 11's serialized JSON (same schema, 2-digit serverSeq=13 vs 12,
            // same length eventId/syncId "e12"/"s12" vs "e11"/"s11").
            const auto jp12 = Json::parse(probe12.body_json);
            const auto& ev11 = jp12["events"].at(11);
            Json ev12_empty = ev11;
            ev12_empty["serverSeq"] = 13;
            ev12_empty["eventId"] = "e12";
            ev12_empty["syncId"] = "s12";
            ev12_empty["payload"]["noteText"] = "";
            // Envelope for 13 events with latestSeq=13 (same 2-digit width as 12) and hasMore=false:
            // probe12.body_json already has latestSeq=12 (2 digits) and hasMore=false.
            const std::size_t base_13_bytes = probe12.body_json.size() + 1u + ev12_empty.dump().size();
            require(base_13_bytes < sync_max_pull_response_bytes, "s154 base_13_bytes < budget");
            const std::size_t pad_len =
                static_cast<std::size_t>(static_cast<std::int64_t>(sync_max_pull_response_bytes - base_13_bytes) + delta_from_budget);

            require(store.push_events(holos::default_sync_owner_id, make_batch(12, std::string(pad_len, 'a')).dump()).status == 200,
                    "s154 seed 13th boundary event");

            // Native SyncStore check
            auto status_res = store.status(holos::default_sync_owner_id);
            require(status_res.status == 200, "s154 status 200");
            const auto advertised_max = Json::parse(status_res.body_json).value("maxPullResponseBytes", std::size_t{0});
            require(advertised_max == sync_max_pull_response_bytes, "s154 advertised maxPullResponseBytes");

            auto p1 = store.pull_events(holos::default_sync_owner_id, 0, 100);
            require(p1.status == 200, "s154 native pull page 1");
            require(p1.body_json.size() <= advertised_max,
                    "s154 native page 1 exceeds budget: " + std::to_string(p1.body_json.size()));
            auto jp1 = Json::parse(p1.body_json);
            require(jp1["events"].size() == expected_first_page_events, "s154 native page 1 event count");
            require(jp1.value("hasMore", false) == expected_first_has_more, "s154 native page 1 hasMore");
            if (delta_from_budget == 0) {
                require(p1.body_json.size() == advertised_max, "s154 exact 393216 final page fits");
            }

            // HTTP transport check via Gateway
            auto engine = std::make_shared<DummyEngine>();
            const std::string token = "s154-token-0123456789abcdef0123456789abcdef";
            holos::AudioAddonEngines addons;
            addons.sync_store = store_ptr;
            holos::Gateway gw("127.0.0.1", 0, token, engine, {}, {}, std::move(addons));
            std::thread srv([&]() { gw.serve(); });
            const auto port = gw.port();

            auto http_status = http_request(port, "GET", "/v1/sync/status", token);
            require(http_status.status == 200, "s154 HTTP status 200");
            const auto http_max = Json::parse(http_status.body).value("maxPullResponseBytes", std::size_t{0});
            require(http_max == sync_max_pull_response_bytes, "s154 HTTP advertised maxPullResponseBytes");

            std::uint64_t cursor = 0;
            std::size_t total_events = 0;
            bool has_more = true;
            std::size_t page = 0;
            while (has_more) {
                auto resp = http_request(
                    port, "GET", "/v1/sync/events?since=" + std::to_string(cursor) + "&limit=100", token);
                require(resp.status == 200, "s154 HTTP pull 200");
                require(resp.body.size() <= http_max,
                        "s154 HTTP uncompressed body exceeds advertised max: " + std::to_string(resp.body.size()));
                auto j = Json::parse(resp.body);
                if (page == 0) {
                    require(j["events"].size() == expected_first_page_events, "s154 HTTP page 1 event count");
                    require(j.value("hasMore", false) == expected_first_has_more, "s154 HTTP page 1 hasMore");
                } else {
                    require(j["events"].size() == 1, "s154 HTTP page 2 returns only event 13");
                    require(!j.value("hasMore", true), "s154 HTTP page 2 hasMore=false");
                }
                for (const auto& ev : j["events"]) {
                    const auto seq = ev.value("serverSeq", std::uint64_t{0});
                    require(seq == cursor + 1, "s154 strict sequential delivery");
                    cursor = seq;
                    ++total_events;
                }
                has_more = j.value("hasMore", false);
                ++page;
            }
            require(total_events == 13 && cursor == 13, "s154 final cursor reaches 13");

            gw.stop();
            srv.join();
        }
        std::filesystem::remove_all(tmp);
    };

    run_case(0, 13, false);   // 393,216 bytes -> fits on 1 page
    run_case(1, 12, true);    // 393,217 bytes -> 12 events + hasMore=true, then event 13
    run_case(2, 12, true);    // 393,218 bytes -> 12 events + hasMore=true, then event 13
}

int main() {
    ::signal(SIGPIPE, SIG_IGN);
    test_store_owner_isolation_conflicts_and_restart();
    test_gateway_http_contract();
    test_gateway_multi_owner_sync_isolation();
    test_s90_no_volatile_replay_ack_on_persist_failure();
    test_s91_reject_corrupt_snapshot_without_overwriting_and_preserve_other_owners();
    test_s93_reopen_acknowledged_history_over_4mib();
    test_s75_preserve_conflict_receipt_on_idempotent_retry();
    test_s74_byte_bounded_pull_pages_and_max_single_event();
    test_s122_generation_marker_failure_after_commit();
    test_s123_history_rotation_boundary_and_capacity_exhaustion();
    test_s154_pull_final_page_exact_byte_budget();
    std::cout << "sync_store_test: PASS\n";
    return 0;
}
