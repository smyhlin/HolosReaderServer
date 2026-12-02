#undef NDEBUG
#include "holos/annotation_export.hpp"
#include "holos/gateway.hpp"
#include "holos/library_search.hpp"
#include "holos/runtime.hpp"

#include "json.hpp"

#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <unistd.h>

#include <cassert>
#include <csignal>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <memory>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

namespace {

using Json = nlohmann::json;

struct TempDir {
    std::filesystem::path path;
    explicit TempDir(std::string_view prefix) {
        const auto base = std::filesystem::temp_directory_path();
        const auto uniq = std::to_string(::getpid()) + "_" +
            std::to_string(std::chrono::steady_clock::now().time_since_epoch().count());
        path = base / (std::string(prefix) + "_" + uniq);
        std::filesystem::create_directories(path);
    }
    ~TempDir() {
        std::error_code ec;
        std::filesystem::remove_all(path, ec);
    }
};

class DummyEngine final : public holos::Engine {
public:
    std::string_view backend() const noexcept override { return "test-dummy"; }
    holos::EngineResult synthesize(std::string_view, float, holos::PcmSink& sink) override {
        const std::vector<std::int16_t> samples(240, 1000);
        return sink.send(samples) ? holos::EngineResult::completed : holos::EngineResult::cancelled;
    }
};

struct HttpResponse {
    int status = 0;
    std::string headers;
    std::string body;
};

HttpResponse http_request(
    std::uint16_t port,
    std::string_view method,
    std::string_view path,
    std::string_view token = {},
    std::string_view body = {},
    std::string_view content_type = "application/json") {
    const int fd = ::socket(AF_INET, SOCK_STREAM, 0);
    assert(fd >= 0);
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_port = htons(port);
    assert(::inet_pton(AF_INET, "127.0.0.1", &addr.sin_addr) == 1);
    assert(::connect(fd, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) == 0);

    std::string req;
    req += std::string(method) + " " + std::string(path) + " HTTP/1.1\r\n";
    req += "Host: 127.0.0.1:" + std::to_string(port) + "\r\n";
    if (!token.empty()) {
        req += "Authorization: Bearer " + std::string(token) + "\r\n";
    }
    if (!body.empty()) {
        req += "Content-Type: " + std::string(content_type) + "\r\n";
        req += "Content-Length: " + std::to_string(body.size()) + "\r\n";
    }
    req += "Connection: close\r\n\r\n";
    req.append(body.data(), body.size());

    std::size_t sent = 0;
    while (sent < req.size()) {
        const ssize_t n = ::send(fd, req.data() + sent, req.size() - sent, 0);
        assert(n > 0);
        sent += static_cast<std::size_t>(n);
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
    assert(sep != std::string::npos);
    HttpResponse resp;
    resp.headers = raw.substr(0, sep);
    resp.body = raw.substr(sep + 4);
    const auto sp1 = resp.headers.find(' ');
    assert(sp1 != std::string::npos);
    resp.status = std::stoi(resp.headers.substr(sp1 + 1, 3));
    return resp;
}

holos::AnnotationRecord make_annotation(
    std::string id,
    std::string book_id,
    std::string edition_id,
    std::string book_title,
    int chapter_idx,
    std::string chapter_title,
    int block_id,
    std::string quote,
    std::string note,
    std::string anchor_status = "working",
    bool deleted = false) {
    holos::AnnotationRecord r;
    r.id = std::move(id);
    r.book_id = std::move(book_id);
    r.edition_id = std::move(edition_id);
    r.book_title = std::move(book_title);
    r.book_authors = {"Леся Українка"};
    r.book_language = "uk";
    r.locator.chapter_href = "Text/ch" + std::to_string(chapter_idx) + ".xhtml";
    r.locator.chapter_index = chapter_idx;
    r.locator.chapter_id = "ch-" + std::to_string(chapter_idx);
    r.locator.chapter_title = std::move(chapter_title);
    r.locator.block_id = block_id;
    r.locator.utf16_start = 4;
    r.locator.utf16_end = 28;
    r.locator.cfi = "epubcfi(/6/" + std::to_string((chapter_idx + 1) * 2) + "!/4/" + std::to_string(block_id) + ")";
    r.locator.progression = 0.25;
    r.locator.anchor_status = std::move(anchor_status);
    r.quote = std::move(quote);
    r.note = std::move(note);
    r.color = "#FFE082";
    r.tags = {"poetry", "ukrainian"};
    r.created_at = "2026-12-01T10:00:00Z";
    r.updated_at = "2026-12-01T10:05:00Z";
    r.deleted = deleted;
    return r;
}

void test_annotation_export_unit() {
    std::vector<holos::AnnotationRecord> records;
    // Working anchor with Ukrainian Unicode + multiline Markdown quote and note
    records.push_back(make_annotation(
        "ann-1", "book-forest", "ed-1", "Лісова пісня", 1, "Пролог", 3,
        "Ні! Я жива! Я буду вічно жити!\nЯ в серці маю те, що не вмирає.",
        "Перший рядок нотатки\n- Пункт 1: **сильна цитата**\n- Пункт 2: café & м’яч",
        "working", false));
    // Unresolved anchor in same book, different edition
    records.push_back(make_annotation(
        "ann-2", "book-forest", "ed-2", "Лісова пісня (Видання 2)", 2, "Дія I", 7,
        "Той, що греблі рве",
        "Якір потребує перевірки після оновлення видання.",
        "unresolved", false));
    // Deleted annotation in ed-1
    records.push_back(make_annotation(
        "ann-3", "book-forest", "ed-1", "Лісова пісня", 1, "Пролог", 9,
        "Видалена цитата",
        "Не повинна потрапити за замовчуванням",
        "working", true));
    // Different book
    records.push_back(make_annotation(
        "ann-4", "book-kobzar", "ed-k1", "Кобзар", 0, "Заповіт", 1,
        "Як умру, то поховайте",
        "Нотатка до Кобзаря",
        "working", false));

    // 1. Selected book + edition (ed-1): should include ann-1, exclude ann-2 (ed-2), ann-3 (deleted), ann-4 (other book)
    {
        holos::AnnotationExportOptions opts;
        opts.format = holos::AnnotationExportFormat::markdown;
        opts.owner_id = "owner-alpha";
        opts.book_id = "book-forest";
        opts.edition_id = "ed-1";
        opts.exported_at = "2026-12-02T01:00:00Z";
        const auto res = holos::render_annotations_export(records, opts);
        assert(res.local_export_only);
        assert(res.annotation_count == 1);
        assert(res.working_anchor_count == 1);
        assert(res.unresolved_anchor_count == 0);
        assert(res.content_type == "text/markdown; charset=utf-8");
        assert(res.suggested_extension == ".md");
        assert(res.sha256_hex.size() == 64);
        assert(res.body.find("schema: holos-annotations-export-v1") != std::string::npos);
        assert(res.body.find("book_id: \"book-forest\"") != std::string::npos);
        assert(res.body.find("edition_id: \"ed-1\"") != std::string::npos);
        assert(res.body.find("> Ні! Я жива! Я буду вічно жити!\n> Я в серці маю те, що не вмирає.\n") != std::string::npos);
        assert(res.body.find("- Пункт 1: **сильна цитата**\n") != std::string::npos);
        assert(res.body.find("ann-2") == std::string::npos);
        assert(res.body.find("ann-3") == std::string::npos);
        assert(res.body.find("ann-4") == std::string::npos);
    }

    // 2. Round-trip working + unresolved anchors in Markdown & JSON
    {
        holos::AnnotationExportOptions opts;
        opts.format = holos::AnnotationExportFormat::markdown;
        opts.book_id = "book-forest";
        opts.include_unresolved = true;
        opts.exported_at = "2026-12-02T01:00:00Z";
        const auto md = holos::render_annotations_export(records, opts);
        assert(md.annotation_count == 2);
        assert(md.working_anchor_count == 1);
        assert(md.unresolved_anchor_count == 1);
        assert(md.body.find("[UNRESOLVED ANCHOR]") != std::string::npos);
        assert(md.body.find("anchor=unresolved") != std::string::npos);

        opts.format = holos::AnnotationExportFormat::json;
        const auto js = holos::render_annotations_export(records, opts);
        const auto parsed = Json::parse(js.body);
        assert(parsed["localExportOnly"] == true);
        assert(parsed["count"] == 2);
        assert(parsed["workingAnchors"] == 1);
        assert(parsed["unresolvedAnchors"] == 1);
        assert(parsed["annotations"].size() == 2);
        assert(parsed["annotations"][0]["locator"]["anchorStatus"] == "working");
        assert(parsed["annotations"][1]["locator"]["anchorStatus"] == "unresolved");

        // Excluding unresolved drops ann-2
        opts.include_unresolved = false;
        const auto working_only = holos::render_annotations_export(records, opts);
        assert(working_only.annotation_count == 1);
        assert(working_only.unresolved_anchor_count == 0);
    }

    // 3. Selected annotation subset (ann-4 only) + include_deleted check
    {
        holos::AnnotationExportOptions opts;
        opts.format = holos::AnnotationExportFormat::markdown;
        opts.annotation_ids = {"ann-4"};
        const auto res = holos::render_annotations_export(records, opts);
        assert(res.annotation_count == 1);
        assert(res.body.find("Кобзар") != std::string::npos);
        assert(res.body.find("ann-1") == std::string::npos);

        // Deleted annotation included only when requested
        holos::AnnotationExportOptions del_opts;
        del_opts.book_id = "book-forest";
        del_opts.edition_id = "ed-1";
        del_opts.include_deleted = true;
        const auto with_del = holos::render_annotations_export(records, del_opts);
        assert(with_del.annotation_count == 2);
        assert(with_del.body.find("[DELETED]") != std::string::npos);
    }

    // 4. Empty export result across all 4 formats
    for (const auto fmt : {
             holos::AnnotationExportFormat::markdown,
             holos::AnnotationExportFormat::json,
             holos::AnnotationExportFormat::text,
             holos::AnnotationExportFormat::html}) {
        holos::AnnotationExportOptions opts;
        opts.format = fmt;
        opts.book_id = "nonexistent-book";
        opts.exported_at = "2026-12-02T01:00:00Z";
        const auto res = holos::render_annotations_export(records, opts);
        assert(res.annotation_count == 0);
        assert(res.working_anchor_count == 0);
        assert(res.unresolved_anchor_count == 0);
        assert(!res.body.empty());
        assert(res.sha256_hex.size() == 64);
    }
    std::cout << "[PASS] test_annotation_export_unit\n";
}

void test_ukrainian_normalization_and_search() {
    // Apostrophe variants (' U+0027, ’ U+2019, ʼ U+02BC) normalize identically
    const auto a1 = holos::normalize_search_text("М'яч і солов'ї", true);
    const auto a2 = holos::normalize_search_text("м’яч і солов’ї", true);
    const auto a3 = holos::normalize_search_text("Мʼяч і соловʼї", true);
    assert(a1 == a2);
    assert(a2 == a3);

    // Combining stress mark U+0301 stripped when accent_insensitive=true, kept when false
    const auto s_ins = holos::normalize_search_text("Приві\u0301т", true);
    const auto s_plain = holos::normalize_search_text("привіт", true);
    assert(s_ins == s_plain);
    const auto s_sens_accented = holos::normalize_search_text("Приві\u0301т", false);
    const auto s_sens_plain = holos::normalize_search_text("привіт", false);
    assert(s_sens_accented != s_sens_plain);

    // Latin diacritics folded when accent_insensitive=true
    assert(holos::normalize_search_text("Café résumé", true) == "cafe resume");
    assert(holos::normalize_search_text("Café", false) != "cafe");

    std::cout << "[PASS] test_ukrainian_normalization_and_search\n";
}

void test_search_store_lifecycle_timing_and_isolation() {
    TempDir tmp("holos_c13_store");

    // 1. Test book search with annotation indexing DISABLED (#29)
    {
        holos::LibrarySearchStore store(tmp.path / "no_ann_idx", /*annotation_indexing_enabled=*/false);
        assert(!store.annotation_indexing_enabled());

        holos::SearchBookRecord b;
        b.book_id = "book-uk-1";
        b.edition_id = "ed-1";
        b.title = "Українська проза";
        b.language = "uk";
        b.chapters = {{
            .index = 0,
            .id = "ch0",
            .title = "Розділ 1",
            .href = "Text/ch0.xhtml",
            .blocks = {
                {.block_id = 1, .text = "Солов\u2019ї співали біля річки, коли Приві\u0301т лунав у café.", .cfi = "epubcfi(/6/2!/4/1)", .progression = 0.1},
                {.block_id = 2, .text = "Інший абзац про космос та алгоритми.", .cfi = "epubcfi(/6/2!/4/2)", .progression = 0.2},
            },
        }};
        const auto m = store.upsert_book("owner-a", b);
        assert(m.index_mode == "initial");
        assert(m.book_count == 1);
        assert(m.block_count == 2);

        // Save an annotation with a unique term "квант-унікальний"
        store.upsert_annotation("owner-a", make_annotation(
            "ann-no-idx", "book-uk-1", "ed-1", "Українська проза", 0, "Розділ 1", 1,
            "Солов'ї співали", "квант-унікальний коментар"));

        // Book search works with apostrophe + accent-insensitive + mixed-language query
        holos::SearchQueryRequest q;
        q.query = "солов'ї привіт cafe";
        q.accent_insensitive = true;
        const auto resp = store.search("owner-a", q);
        assert(resp.total_hits == 1);
        assert(resp.hits[0].kind == "book");
        assert(resp.hits[0].edition_id == "ed-1");
        assert(resp.hits[0].block_id == 1);
        assert(resp.hits[0].cfi == "epubcfi(/6/2!/4/1)");

        // Accent-sensitive search requires exact stress/accent
        q.accent_insensitive = false;
        const auto strict_miss = store.search("owner-a", q);
        assert(strict_miss.total_hits == 0);

        // Annotation is NOT indexed when disabled, though export still works
        holos::SearchQueryRequest qa;
        qa.query = "унікальний";
        assert(store.search("owner-a", qa).total_hits == 0);
        holos::AnnotationExportOptions eopts;
        assert(store.export_annotations("owner-a", eopts).annotation_count == 1);
    }

    // 2. Full store: synthetic large library initial vs incremental timing, pagination,
    //    updated/deleted annotations, re-imported edition, restart persistence, and Owner A vs B isolation
    const auto main_store_dir = tmp.path / "main_store";
    double initial_batch_ms = 0.0;
    double incremental_update_ms = 0.0;
    std::size_t memory_bytes = 0;

    {
        holos::LibrarySearchStore store(main_store_dir, /*annotation_indexing_enabled=*/true);

        // Build synthetic library: 25 books * 10 chapters * 20 blocks = 5,000 blocks
        std::vector<holos::SearchBookRecord> batch;
        batch.reserve(25);
        for (int bi = 0; bi < 25; ++bi) {
            holos::SearchBookRecord rec;
            rec.book_id = "synth-book-" + std::to_string(bi);
            rec.edition_id = "ed-v1";
            rec.title = "Synthetic Book " + std::to_string(bi);
            rec.language = (bi % 2 == 0) ? "uk" : "en";
            for (int ci = 0; ci < 10; ++ci) {
                holos::SearchBookChapter ch;
                ch.index = ci;
                ch.id = "ch-" + std::to_string(ci);
                ch.title = "Chapter " + std::to_string(ci);
                ch.href = "Text/ch" + std::to_string(ci) + ".xhtml";
                for (int bk = 0; bk < 20; ++bk) {
                    holos::SearchBookBlock blk;
                    blk.block_id = bk;
                    blk.cfi = "epubcfi(/6/" + std::to_string(ci * 2 + 2) + "!/4/" + std::to_string(bk) + ")";
                    blk.progression = static_cast<double>(ci * 20 + bk) / 200.0;
                    if (bi == 0 && ci == 0 && bk == 0) {
                        blk.text = "Зоряна навігація: зоряна навігація в Карпатах — точний збіг фрази.";
                    } else if (bi < 5 && ci == 0 && bk == 1) {
                        blk.text = "У цьому блоці згадується навігація, а пізніше зоряна карта.";
                    } else {
                        blk.text = "Текст книги " + std::to_string(bi) + " розділ " + std::to_string(ci) +
                                   " блок " + std::to_string(bk) + " для синтетичного тестування індексу.";
                    }
                    ch.blocks.push_back(std::move(blk));
                }
                rec.chapters.push_back(std::move(ch));
            }
            batch.push_back(std::move(rec));
        }

        const auto init_res = store.upsert_books_batch("owner-a", batch);
        assert(init_res.index_mode == "initial");
        assert(init_res.book_count == 25);
        assert(init_res.block_count == 5000);
        assert(init_res.index_memory_bytes > 0);
        initial_batch_ms = init_res.indexing_ms;
        memory_bytes = init_res.index_memory_bytes;

        // Incremental single-book re-import with new edition_id & updated text
        holos::SearchBookRecord updated_b24 = batch[24];
        updated_b24.edition_id = "ed-v2";
        updated_b24.chapters[0].blocks[0].text = "Нове видання містить унікальне слово телескоп-архів.";
        const auto inc_res = store.upsert_book("owner-a", updated_b24);
        assert(inc_res.index_mode == "incremental");
        assert(inc_res.edition_id == "ed-v2");
        incremental_update_ms = inc_res.indexing_ms;
        assert(incremental_update_ms < initial_batch_ms);

        // Verify re-imported edition hit has new edition_id and old stale text is gone
        {
            holos::SearchQueryRequest q;
            q.query = "телескоп";
            const auto r = store.search("owner-a", q);
            assert(r.total_hits == 1);
            assert(r.hits[0].book_id == "synth-book-24");
            assert(r.hits[0].edition_id == "ed-v2");
        }

        // Verify ranking order (phrase + higher TF block ranks #1) and pagination
        {
            holos::SearchQueryRequest q;
            q.query = "зоряна навігація";
            q.limit = 2;
            q.offset = 0;
            const auto p1 = store.search("owner-a", q);
            assert(p1.total_hits == 6);
            assert(p1.hits.size() == 2);
            assert(p1.has_more);
            assert(p1.hits[0].book_id == "synth-book-0");
            assert(p1.hits[0].block_id == 0);
            assert(p1.hits[0].score > p1.hits[1].score);

            q.offset = 2;
            const auto p2 = store.search("owner-a", q);
            assert(p2.hits.size() == 2);
            assert(p2.has_more);
            assert(p2.hits[0].id != p1.hits[0].id);

            q.offset = 4;
            const auto p3 = store.search("owner-a", q);
            assert(p3.hits.size() == 2);
            assert(!p3.has_more);
        }

        // Annotation upsert, update (stale term removed), and delete (removed from search & default export)
        store.upsert_annotation("owner-a", make_annotation(
            "ann-live", "synth-book-0", "ed-v1", "Synthetic Book 0", 0, "Chapter 0", 0,
            "Старий термін альбатрос", "Початкова нотатка"));
        store.upsert_annotation("owner-a", make_annotation(
            "ann-to-del", "synth-book-0", "ed-v1", "Synthetic Book 0", 0, "Chapter 0", 1,
            "Цитата для видалення фламінго", "Буде видалено"));

        assert(store.search("owner-a", {.query = "альбатрос", .scope = holos::SearchScope::annotations}).total_hits == 1);
        assert(store.search("owner-a", {.query = "фламінго", .scope = holos::SearchScope::annotations}).total_hits == 1);

        // Update ann-live: "альбатрос" -> "пелікан"
        store.upsert_annotation("owner-a", make_annotation(
            "ann-live", "synth-book-0", "ed-v1", "Synthetic Book 0", 0, "Chapter 0", 0,
            "Оновлений термін пелікан", "Оновлена нотатка"));
        assert(store.search("owner-a", {.query = "альбатрос", .scope = holos::SearchScope::annotations}).total_hits == 0);
        assert(store.search("owner-a", {.query = "пелікан", .scope = holos::SearchScope::annotations}).total_hits == 1);

        // Delete ann-to-del
        const auto del_res = store.delete_annotation("owner-a", "ann-to-del");
        assert(del_res.has_value() && del_res->removed);
        assert(store.search("owner-a", {.query = "фламінго", .scope = holos::SearchScope::annotations}).total_hits == 0);

        // Owner B has completely isolated data
        holos::SearchBookRecord b_owner_b;
        b_owner_b.book_id = "secret-book-b";
        b_owner_b.edition_id = "ed-b1";
        b_owner_b.title = "Owner B Confidential";
        b_owner_b.chapters = {{
            .index = 0, .id = "ch0", .title = "Ch 0", .href = "ch0.xhtml",
            .blocks = {{.block_id = 0, .text = "Секретний ключ оріон належить лише власнику Б."}},
        }};
        store.upsert_book("owner-b", b_owner_b);
        store.upsert_annotation("owner-b", make_annotation(
            "ann-b1", "secret-book-b", "ed-b1", "Owner B Confidential", 0, "Ch 0", 0,
            "Секретний оріон", "Нотатка Б"));

        // Owner A cannot see Owner B, and Owner B cannot see Owner A
        assert(store.search("owner-a", {.query = "оріон"}).total_hits == 0);
        assert(store.search("owner-b", {.query = "пелікан"}).total_hits == 0);
        assert(store.search("owner-b", {.query = "зоряна навігація"}).total_hits == 0);
        assert(store.search("owner-b", {.query = "оріон"}).total_hits == 2); // 1 book + 1 annotation
        assert(!store.delete_annotation("owner-a", "ann-b1").has_value());
        assert(!store.remove_book("owner-a", "secret-book-b").has_value());
    }

    // 3. Restart persistence: reopen LibrarySearchStore from disk and verify state survived
    {
        holos::LibrarySearchStore reopened(main_store_dir, /*annotation_indexing_enabled=*/true);
        const auto st_a = reopened.stats("owner-a");
        assert(st_a.book_count == 25);
        assert(st_a.block_count == 5000);
        assert(st_a.active_annotation_count == 1);
        assert(st_a.generation >= 5);

        // Updated annotation still hits, stale & deleted annotations still absent
        assert(reopened.search("owner-a", {.query = "пелікан"}).total_hits == 1);
        assert(reopened.search("owner-a", {.query = "альбатрос"}).total_hits == 0);
        assert(reopened.search("owner-a", {.query = "фламінго"}).total_hits == 0);
        assert(reopened.search("owner-a", {.query = "телескоп"}).total_hits == 1);

        // Owner B data still isolated after restart
        assert(reopened.search("owner-b", {.query = "оріон"}).total_hits == 2);
        assert(reopened.search("owner-a", {.query = "оріон"}).total_hits == 0);
        assert(reopened.export_annotations("owner-a", {}).annotation_count == 1);
        assert(reopened.export_annotations("owner-b", {}).annotation_count == 1);
    }

    std::cout << "[PASS] test_search_store_lifecycle_timing_and_isolation "
              << "(initial_5000_blocks_ms=" << initial_batch_ms
              << ", incremental_book_ms=" << incremental_update_ms
              << ", memory_bytes=" << memory_bytes << ")\n";
}

void test_gateway_http_owner_isolation_and_routes() {
    TempDir tmp("holos_c13_http");
    const std::string token_a = "owner-a-secret-token-1234567890abcdef";
    const std::string token_b = "owner-b-secret-token-fedcba0987654321";
    const std::string token_revoked = "revoked-owner-token-0000000000000000";

    // Write C11-compatible owners.json file and load via load_owners_file()
    const auto owners_path = tmp.path / "owners.json";
    {
        std::ofstream out(owners_path);
        out << Json{
            {"version", 1},
            {"owners", Json::array({
                {{"id", "owner-a"}, {"displayName", "Alice"}, {"role", "owner"}, {"token", token_a}},
                {{"id", "owner-b"}, {"displayName", "Bob"}, {"role", "owner"}, {"token", token_b}},
                {{"id", "owner-revoked"}, {"displayName", "Revoked"}, {"role", "owner"}, {"revoked", true}, {"token", token_revoked}},
            })},
        }.dump(2);
    }

    holos::AudioAddonEngines addons;
    addons.owners = holos::OwnerRegistry::from_file(owners_path);
    addons.search_store = std::make_shared<holos::LibrarySearchStore>(tmp.path / "store", true);

    auto engine = std::make_shared<DummyEngine>();
    holos::Gateway gw("127.0.0.1", 0, "", engine, {}, {}, std::move(addons));
    const std::uint16_t port = gw.port();
    std::thread server_thread([&] { gw.serve(); });

    // 1. Anonymous and revoked tokens rejected with 401
    assert(http_request(port, "GET", "/v1/search/stats").status == 401);
    assert(http_request(port, "GET", "/v1/search/stats", token_revoked).status == 401);

    // 2. /v1/capabilities advertises search & annotationExport with caller's ownerScope
    {
        const auto cap_a = http_request(port, "GET", "/v1/capabilities", token_a);
        assert(cap_a.status == 200);
        const auto j = Json::parse(cap_a.body);
        assert(j["search"]["ownerScope"] == "owner-a");
        assert(j["search"]["annotationIndexing"] == true);
        assert(j["annotationExport"]["ownerScope"] == "owner-a");
        assert(j["annotationExport"]["localExportOnly"] == true);
    }

    // 3. Owner A indexes a book + two annotations (working + unresolved)
    {
        const Json book_a{
            {"editionId", "ed-a1"},
            {"title", "Книга Аліси"},
            {"language", "uk"},
            {"chapters", Json::array({
                {
                    {"index", 0}, {"id", "c0"}, {"title", "Вступ"}, {"href", "Text/c0.xhtml"},
                    {"blocks", Json::array({
                        {{"blockId", 1}, {"text", "Аліса досліджує солов\u2019їний гай та гірські стежки."}, {"cfi", "epubcfi(/6/2!/4/1)"}, {"progression", 0.1}},
                    })},
                },
            })},
        };
        const auto put_b = http_request(port, "PUT", "/v1/search/books/book-a", token_a, book_a.dump());
        assert(put_b.status == 200);
        assert(Json::parse(put_b.body)["ownerId"] == "owner-a");

        const Json ann_1{
            {"bookId", "book-a"}, {"editionId", "ed-a1"}, {"bookTitle", "Книга Аліси"},
            {"locator", {{"chapterIndex", 0}, {"chapterTitle", "Вступ"}, {"blockId", 1}, {"utf16Start", 0}, {"utf16End", 20}, {"anchorStatus", "working"}}},
            {"quote", "солов'їний гай\nдругий рядок"},
            {"note", "Приватна нотатка Аліси"},
        };
        assert(http_request(port, "PUT", "/v1/annotations/ann-a1", token_a, ann_1.dump()).status == 200);

        const Json ann_2{
            {"bookId", "book-a"}, {"editionId", "ed-a1"}, {"bookTitle", "Книга Аліси"},
            {"locator", {{"chapterIndex", 0}, {"chapterTitle", "Вступ"}, {"blockId", 2}, {"anchorStatus", "unresolved"}}},
            {"quote", "нерозв'язаний якір"},
            {"note", "Потребує уваги"},
        };
        assert(http_request(port, "PUT", "/v1/annotations/ann-a2", token_a, ann_2.dump()).status == 200);
    }

    // 4. Owner B indexes its own book
    {
        const Json book_b{
            {"editionId", "ed-b1"},
            {"title", "Книга Боба"},
            {"language", "uk"},
            {"chapters", Json::array({
                {
                    {"index", 0}, {"id", "c0"}, {"title", "Глава 1"}, {"href", "Text/c0.xhtml"},
                    {"blocks", Json::array({
                        {{"blockId", 1}, {"text", "Боб вивчає квантову криптографію."}, {"cfi", "epubcfi(/6/2!/4/1)"}, {"progression", 0.5}},
                    })},
                },
            })},
        };
        assert(http_request(port, "PUT", "/v1/search/books/book-b", token_b, book_b.dump()).status == 200);
    }

    // 5. Cross-owner search & export isolation
    {
        const auto qa = http_request(port, "POST", "/v1/search/query", token_a, Json{{"query", "солов'їний"}}.dump());
        assert(qa.status == 200);
        const auto ja = Json::parse(qa.body);
        assert(ja["ownerId"] == "owner-a");
        assert(ja["totalHits"] == 2); // book + annotation

        // Owner B sees 0 hits for Owner A's terms
        const auto qb_miss = http_request(port, "POST", "/v1/search/query", token_b, Json{{"query", "солов'їний"}}.dump());
        assert(qb_miss.status == 200);
        assert(Json::parse(qb_miss.body)["totalHits"] == 0);

        // Owner A sees 0 hits for Owner B's terms
        const auto qa_miss = http_request(port, "POST", "/v1/search/query", token_a, Json{{"query", "криптографію"}}.dump());
        assert(qa_miss.status == 200);
        assert(Json::parse(qa_miss.body)["totalHits"] == 0);

        // Cross-owner delete returns 404 and leaves Owner A's data untouched
        assert(http_request(port, "DELETE", "/v1/annotations/ann-a1", token_b).status == 404);
        assert(http_request(port, "DELETE", "/v1/search/books/book-a", token_b).status == 404);

        // Owner A Markdown export includes both working + unresolved anchors
        const auto exp_a = http_request(port, "POST", "/v1/annotations/export", token_a,
            Json{{"format", "markdown"}, {"bookId", "book-a"}}.dump());
        assert(exp_a.status == 200);
        assert(exp_a.headers.find("X-Holos-Local-Export: true") != std::string::npos);
        assert(exp_a.headers.find("X-Holos-Annotation-Count: 2") != std::string::npos);
        assert(exp_a.headers.find("X-Holos-Working-Anchors: 1") != std::string::npos);
        assert(exp_a.headers.find("X-Holos-Unresolved-Anchors: 1") != std::string::npos);
        assert(exp_a.body.find("> солов'їний гай\n> другий рядок\n") != std::string::npos);
        assert(exp_a.body.find("[UNRESOLVED ANCHOR]") != std::string::npos);

        // Owner B export is empty (cannot see Owner A's annotations)
        const auto exp_b = http_request(port, "POST", "/v1/annotations/export", token_b,
            Json{{"format", "markdown"}}.dump());
        assert(exp_b.status == 200);
        assert(exp_b.headers.find("X-Holos-Annotation-Count: 0") != std::string::npos);
        assert(exp_b.body.find("Аліси") == std::string::npos);
    }

    gw.stop();
    server_thread.join();
    std::cout << "[PASS] test_gateway_http_owner_isolation_and_routes\n";
}

} // namespace

int main() {
    ::signal(SIGPIPE, SIG_IGN);
    test_annotation_export_unit();
    test_ukrainian_normalization_and_search();
    test_search_store_lifecycle_timing_and_isolation();
    test_gateway_http_owner_isolation_and_routes();
    std::cout << "ALL C13 EXPORT & SEARCH TESTS PASSED\n";
    return 0;
}
