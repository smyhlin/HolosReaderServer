#undef NDEBUG
#include "holos/annotation_export.hpp"
#include "holos/gateway.hpp"
#include "holos/library_search.hpp"
#include "holos/runtime.hpp"
#include "holos/sync_store.hpp"

#include "json.hpp"
#include <unicode/unistr.h>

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
#include <iterator>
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

std::string utf16_slice_utf8(std::string_view utf8, std::int32_t offset_u16, std::int32_t length_u16) {
    const icu::UnicodeString us = icu::UnicodeString::fromUTF8(
        icu::StringPiece(utf8.data(), static_cast<std::int32_t>(utf8.size())));
    assert(offset_u16 >= 0);
    assert(length_u16 >= 0);
    assert(offset_u16 + length_u16 <= us.length());
    std::string out;
    us.tempSubStringBetween(offset_u16, offset_u16 + length_u16).toUTF8String(out);
    return out;
}

void test_s135_empty_export_selection_stays_empty() {
    TempDir tmp("holos_s135_export");
    const std::string tok = "s135-token-0123456789abcdef01234567";
    holos::AudioAddonEngines addons;
    addons.search_store = std::make_shared<holos::LibrarySearchStore>(tmp.path / "store", true);
    auto engine = std::make_shared<DummyEngine>();
    holos::Gateway gw("127.0.0.1", 0, tok, engine, {}, {}, std::move(addons));
    std::thread server([&] { gw.serve(); });

    for (int i = 1; i <= 4; ++i) {
        const Json ann{
            {"bookId", "book-s135"},
            {"editionId", "ed-1"},
            {"bookTitle", "Export Scope Book"},
            {"locator", {{"chapterIndex", 0}, {"chapterHref", "ch0.xhtml"}, {"blockId", i}, {"utf16Start", 0}, {"utf16End", 5}}},
            {"quote", "Quote " + std::to_string(i)},
            {"note", "Note " + std::to_string(i)},
        };
        assert(http_request(gw.port(), "PUT", "/v1/annotations/ann-" + std::to_string(i), tok, ann.dump()).status == 200);
    }

    // 1. Omitted annotationIds keeps full scope (4) across all formats; explicit [] stays empty (0) across all formats.
    for (const char* fmt : {"markdown", "json", "text", "html"}) {
        const auto full = http_request(gw.port(), "POST", "/v1/annotations/export", tok,
            Json{{"format", fmt}}.dump());
        assert(full.status == 200);
        assert(full.headers.find("X-Holos-Annotation-Count: 4") != std::string::npos);

        const auto empty_sel = http_request(gw.port(), "POST", "/v1/annotations/export", tok,
            Json{{"format", fmt}, {"annotationIds", Json::array()}}.dump());
        assert(empty_sel.status == 200);
        assert(empty_sel.headers.find("X-Holos-Annotation-Count: 0") != std::string::npos);
        assert(empty_sel.body.find("ann-1") == std::string::npos);
        if (std::string_view(fmt) == "json") {
            const auto j = Json::parse(empty_sel.body);
            assert(j["count"] == 0);
            assert(j["annotations"].empty());
        }
    }

    // 2. Nonempty selection + unknown ID + combined filters.
    const auto one = http_request(gw.port(), "POST", "/v1/annotations/export", tok,
        Json{{"format", "json"}, {"annotationIds", Json::array({"ann-2"})}, {"bookId", "book-s135"}}.dump());
    assert(one.status == 200);
    assert(one.headers.find("X-Holos-Annotation-Count: 1") != std::string::npos);
    assert(Json::parse(one.body)["annotations"][0]["id"] == "ann-2");

    const auto unknown = http_request(gw.port(), "POST", "/v1/annotations/export", tok,
        Json{{"format", "json"}, {"annotationIds", Json::array({"ann-missing"})}}.dump());
    assert(unknown.status == 200);
    assert(unknown.headers.find("X-Holos-Annotation-Count: 0") != std::string::npos);
    assert(Json::parse(unknown.body)["count"] == 0);

    gw.stop();
    server.join();
    std::cout << "[PASS] test_s135_empty_export_selection_stays_empty\n";
}

void test_s134_unplaced_and_missing_locators_stay_unresolved() {
    TempDir tmp("holos_s134_locators");
    const std::string tok = "s134-token-0123456789abcdef01234567";
    const auto store_dir = tmp.path / "store";

    {
        holos::AudioAddonEngines addons;
        addons.search_store = std::make_shared<holos::LibrarySearchStore>(store_dir, true);
        auto engine = std::make_shared<DummyEngine>();
        holos::Gateway gw("127.0.0.1", 0, tok, engine, {}, {}, std::move(addons));
        std::thread server([&] { gw.serve(); });

        // 1. Missing locator entirely
        assert(http_request(gw.port(), "PUT", "/v1/annotations/ann-missing", tok, Json{
            {"bookId", "book-134"}, {"note", "unplaced missinglocnote"}
        }.dump()).status == 200);

        // 2. Empty locator {}
        assert(http_request(gw.port(), "PUT", "/v1/annotations/ann-empty", tok, Json{
            {"bookId", "book-134"}, {"locator", Json::object()}, {"note", "unplaced emptylocnote"}
        }.dump()).status == 200);

        // 3. Explicit unplaced (-1, -1) preserving original href/cfi evidence
        assert(http_request(gw.port(), "PUT", "/v1/annotations/ann-unplaced", tok, Json{
            {"bookId", "book-134"},
            {"locator", {{"chapterIndex", -1}, {"blockId", -1}, {"chapterHref", "Text/ch4.xhtml"},
                         {"cfi", "epubcfi(/6/10!/4/2)"}, {"utf16Start", 0}, {"utf16End", 0}}},
            {"note", "unplaced negcoordnote"}
        }.dump()).status == 200);

        // 4. Explicit unresolved status even with valid coords
        assert(http_request(gw.port(), "PUT", "/v1/annotations/ann-exp-unres", tok, Json{
            {"bookId", "book-134"},
            {"locator", {{"chapterIndex", 0}, {"blockId", 0}, {"chapterHref", "Text/ch0.xhtml"},
                         {"utf16Start", 0}, {"utf16End", 5}, {"anchorStatus", "unresolved"}}},
            {"note", "explicit unresolvednote"}
        }.dump()).status == 200);

        // 5. Placed at chapter 0, block 0 with range 0..10
        assert(http_request(gw.port(), "PUT", "/v1/annotations/ann-ch0-range", tok, Json{
            {"bookId", "book-134"},
            {"locator", {{"chapterIndex", 0}, {"blockId", 0}, {"chapterHref", "Text/ch0.xhtml"},
                         {"utf16Start", 0}, {"utf16End", 10}}},
            {"note", "placed ch0rangenote"}
        }.dump()).status == 200);

        // 6. Legitimate point anchor at chapter 0, block 0 with href evidence
        assert(http_request(gw.port(), "PUT", "/v1/annotations/ann-ch0-point", tok, Json{
            {"bookId", "book-134"},
            {"locator", {{"chapterIndex", 0}, {"blockId", 0}, {"chapterHref", "Text/ch0.xhtml"},
                         {"utf16Start", 0}, {"utf16End", 0}}},
            {"note", "placed ch0pointnote"}
        }.dump()).status == 200);

        const auto list = http_request(gw.port(), "GET", "/v1/annotations?bookId=book-134", tok);
        assert(list.status == 200);
        const auto list_j = Json::parse(list.body);
        assert(list_j["annotations"].size() == 6);
        for (const auto& a : list_j["annotations"]) {
            const std::string id = a["id"];
            if (id == "ann-ch0-range" || id == "ann-ch0-point") {
                assert(a["locator"]["anchorStatus"] == "working");
                assert(a["locator"]["chapterIndex"] == 0);
                assert(a["locator"]["blockId"] == 0);
            } else {
                assert(a["locator"]["anchorStatus"] == "unresolved");
                if (id == "ann-unplaced") {
                    assert(a["locator"]["chapterIndex"] == -1);
                    assert(a["locator"]["blockId"] == -1);
                    assert(a["locator"]["chapterHref"] == "Text/ch4.xhtml");
                    assert(a["locator"]["cfi"] == "epubcfi(/6/10!/4/2)");
                }
            }
        }

        // Export with includeUnresolved=false excludes the 4 unresolved notes and keeps only the 2 working ch0 notes.
        const auto exp_work = http_request(gw.port(), "GET",
            "/v1/annotations/export?format=json&includeUnresolved=false", tok);
        assert(exp_work.status == 200);
        const auto ew_j = Json::parse(exp_work.body);
        assert(ew_j["count"] == 2);
        assert(ew_j["workingAnchors"] == 2);
        assert(ew_j["unresolvedAnchors"] == 0);

        // All unresolved notes remain searchable by text and report anchorStatus="unresolved".
        for (const char* q : {"missinglocnote", "emptylocnote", "negcoordnote", "unresolvednote"}) {
            const auto sr = http_request(gw.port(), "POST", "/v1/search/query", tok,
                Json{{"query", q}, {"scope", "annotations"}}.dump());
            assert(sr.status == 200);
            const auto sj = Json::parse(sr.body);
            assert(sj["totalHits"] == 1);
            assert(sj["hits"][0]["anchorStatus"] == "unresolved");
        }

        gw.stop();
        server.join();
    }

    // Legacy persisted record on disk with unusable locator + stale anchorStatus="working"
    // must normalize to "unresolved" on reload.
    {
        const auto ann_path = store_dir / "owners" / "deployment-owner-v1" / "search" / "annotations.json";
        std::ifstream in(ann_path);
        Json persisted = Json::parse(in);
        in.close();
        persisted["annotations"].push_back(Json{
            {"id", "ann-legacy-bad"},
            {"bookId", "book-134"},
            {"editionId", "book-134"},
            {"locator", {{"chapterIndex", -1}, {"blockId", -1}, {"utf16Start", 0}, {"utf16End", 0}, {"anchorStatus", "working"}}},
            {"quote", ""},
            {"note", "legacybadlocnote"},
            {"deleted", false},
        });
        std::ofstream out(ann_path, std::ios::trunc);
        out << persisted.dump(2) << "\n";
    }
    {
        holos::LibrarySearchStore reopened(store_dir, true);
        const auto anns = reopened.list_annotations("deployment-owner-v1", "book-134");
        bool saw_legacy = false;
        for (const auto& a : anns) {
            if (a.id == "ann-legacy-bad") {
                saw_legacy = true;
                assert(a.locator.anchor_status == "unresolved");
            }
        }
        assert(saw_legacy);
        const auto sr = reopened.search("deployment-owner-v1", {.query = "legacybadlocnote", .scope = holos::SearchScope::annotations});
        assert(sr.total_hits == 1);
        assert(sr.hits[0].anchor_status == "unresolved");
        const auto exp = reopened.export_annotations("deployment-owner-v1", {.format = holos::AnnotationExportFormat::json, .include_unresolved = false});
        assert(exp.annotation_count == 2);
    }

    std::cout << "[PASS] test_s134_unplaced_and_missing_locators_stay_unresolved\n";
}

void test_s129_search_snippets_aligned_with_match_ranges() {
    TempDir tmp("holos_s129_snippets");
    const std::string tok = "s129-token-0123456789abcdef01234567";
    holos::AudioAddonEngines addons;
    addons.search_store = std::make_shared<holos::LibrarySearchStore>(tmp.path / "store", true);
    auto engine = std::make_shared<DummyEngine>();
    holos::Gateway gw("127.0.0.1", 0, tok, engine, {}, {}, std::move(addons));
    std::thread server([&] { gw.serve(); });

    std::string phrase = "firstmarker";
    for (int i = 0; i < 20; ++i) phrase += " middleword";
    phrase += " lastmarker"; // 242 UTF-16 units
    assert(phrase.size() == 242);

    // 600 UTF-16 units prefix with non-BMP emoji near potential clipping boundaries + long tail.
    std::string prefix;
    while (prefix.size() < 596) prefix += "alpha ";
    prefix.resize(596, 'x');
    prefix += "\xF0\x9F\x98\x80"; // 2 UTF-16 units (596..598)
    prefix += "  "; // 600 UTF-16 units total
    const std::string block_text = prefix + phrase + " " + std::string(100, 'z');

    assert(http_request(gw.port(), "PUT", "/v1/search/books/book-129", tok, Json{
        {"editionId", "ed-129"},
        {"title", "Snippet Test Book"},
        {"chapters", Json::array({
            {{"index", 0}, {"id", "c0"}, {"title", "Ch 0"}, {"href", "ch0.xhtml"},
             {"blocks", Json::array({{{"blockId", 7}, {"text", block_text}}})}}
        })}
    }.dump()).status == 200);

    // Annotation with long phrase + non-BMP emoji near clipping boundary, preserving original locator.
    std::string ann_prefix(570, 'p');
    ann_prefix += "\xF0\x9F\x9A\x80\xF0\x9F\x9A\x80 "; // 4 UTF-16 units + 1 space = 575 UTF-16 units
    ann_prefix += std::string(24, 'q') + " "; // 575 + 25 = 600 UTF-16 units
    const std::string ann_note = ann_prefix + phrase + " tailnote";
    assert(http_request(gw.port(), "PUT", "/v1/annotations/ann-129", tok, Json{
        {"bookId", "book-129"},
        {"editionId", "ed-129"},
        {"locator", {{"chapterIndex", 2}, {"blockId", 19}, {"chapterHref", "ch2.xhtml"}, {"utf16Start", 11}, {"utf16End", 22}}},
        {"quote", ""},
        {"note", ann_note},
    }.dump()).status == 200);

    // 1. Long phrase exceeding 160-unit window: opening match must stay visible and report truncated highlight.
    {
        const auto res = http_request(gw.port(), "POST", "/v1/search/query", tok,
            Json{{"query", phrase}}.dump());
        assert(res.status == 200);
        const auto j = Json::parse(res.body);
        assert(j["totalHits"] == 2);
        for (const auto& h : j["hits"]) {
            assert(h["matchOffsetUtf16"] == 600);
            assert(h["matchLengthUtf16"] == 242);
            assert(h["snippetMatchTruncated"] == true);
            const std::string snip = h["snippet"];
            const std::int32_t off = h["snippetMatchOffsetUtf16"];
            const std::int32_t len = h["snippetMatchLengthUtf16"];
            assert(snip.find("firstmarker") != std::string::npos);
            const std::string visible_match = utf16_slice_utf8(snip, off, len);
            assert(visible_match.rfind("firstmarker", 0) == 0);
            if (h["kind"] == "annotation") {
                assert(h["chapterIndex"] == 2);
                assert(h["blockId"] == 19);
                assert(h["utf16Start"] == 11);
                assert(h["utf16End"] == 22);
            }
        }
    }

    // 2. Short term late in long block: snippet-relative highlight slices exact "lastmarker".
    {
        const auto res = http_request(gw.port(), "POST", "/v1/search/query", tok,
            Json{{"query", "lastmarker"}}.dump());
        assert(res.status == 200);
        const auto j = Json::parse(res.body);
        assert(j["totalHits"] == 2);
        for (const auto& h : j["hits"]) {
            assert(h["matchOffsetUtf16"] == 832);
            assert(h["matchLengthUtf16"] == 10);
            assert(h["snippetMatchTruncated"] == false);
            const std::string visible_match = utf16_slice_utf8(
                h["snippet"].get<std::string>(),
                h["snippetMatchOffsetUtf16"].get<std::int32_t>(),
                h["snippetMatchLengthUtf16"].get<std::int32_t>());
            assert(visible_match == "lastmarker");
        }
    }

    // 3. Non-BMP surrogate pairs straddling exact clipping boundary never split UTF-8 or offset alignment.
    {
        std::string emoji_prefix;
        for (int i = 0; i < 60; ++i) emoji_prefix += "\xF0\x9F\x98\x80"; // 120 UTF-16 units
        const std::string emoji_block = emoji_prefix + " targetboundary " + emoji_prefix;
        assert(http_request(gw.port(), "PUT", "/v1/search/books/book-129-bmp", tok, Json{
            {"editionId", "ed-bmp"},
            {"title", "BMP Boundary"},
            {"chapters", Json::array({
                {{"index", 0}, {"id", "c0"}, {"title", "Ch 0"}, {"href", "ch0.xhtml"},
                 {"blocks", Json::array({{{"blockId", 0}, {"text", emoji_block}}})}}
            })}
        }.dump()).status == 200);
        const auto res = http_request(gw.port(), "POST", "/v1/search/query", tok,
            Json{{"query", "targetboundary"}, {"bookId", "book-129-bmp"}}.dump());
        assert(res.status == 200);
        const auto j = Json::parse(res.body);
        assert(j["totalHits"] == 1);
        const auto& h = j["hits"][0];
        const std::string visible = utf16_slice_utf8(
            h["snippet"].get<std::string>(),
            h["snippetMatchOffsetUtf16"].get<std::int32_t>(),
            h["snippetMatchLengthUtf16"].get<std::int32_t>());
        assert(visible == "targetboundary");
    }

    gw.stop();
    server.join();
    std::cout << "[PASS] test_s129_search_snippets_aligned_with_match_ranges\n";
}

void test_s130_search_store_write_failure_and_generation_consistency() {
    TempDir tmp("holos_s130_tx");
    const std::string tok = "s130-token-0123456789abcdef01234567";
    const auto store_dir = tmp.path / "store";
    const auto owner_dir = store_dir / "owners" / "deployment-owner-v1" / "search";

    // 1. Seed Book A + Note A, then fault books.json pending file on replace -> HTTP 503 & live untouched.
    {
        holos::AudioAddonEngines addons;
        addons.search_store = std::make_shared<holos::LibrarySearchStore>(store_dir, true);
        auto engine = std::make_shared<DummyEngine>();
        holos::Gateway gw("127.0.0.1", 0, tok, engine, {}, {}, std::move(addons));
        std::thread server([&] { gw.serve(); });

        assert(http_request(gw.port(), "PUT", "/v1/search/books/book-a", tok, Json{
            {"editionId", "ed-1"}, {"title", "Book A"},
            {"chapters", Json::array({{{"index", 0}, {"id", "c0"}, {"title", "C0"}, {"href", "c0.xhtml"},
                {"blocks", Json::array({{{"blockId", 0}, {"text", "Original alpha text."}}})}}})}
        }.dump()).status == 200);
        assert(http_request(gw.port(), "PUT", "/v1/annotations/ann-a", tok, Json{
            {"bookId", "book-a"},
            {"locator", {{"chapterIndex", 0}, {"blockId", 0}, {"chapterHref", "c0.xhtml"}, {"utf16Start", 0}, {"utf16End", 5}}},
            {"note", "Keep this note alive"},
        }.dump()).status == 200);

        // Inject fault confined to books.json.pending.<pid>
        const auto pending_book = owner_dir / ("books.json.pending." + std::to_string(::getpid()));
        std::filesystem::create_directory(pending_book);

        const auto fail_put = http_request(gw.port(), "PUT", "/v1/search/books/book-a", tok, Json{
            {"editionId", "ed-2"}, {"title", "Book A Replaced"},
            {"chapters", Json::array({{{"index", 0}, {"id", "c0"}, {"title", "C0"}, {"href", "c0.xhtml"},
                {"blocks", Json::array({{{"blockId", 0}, {"text", "Failed replacement beta."}}})}}})}
        }.dump());
        assert(fail_put.status == 503);
        assert(Json::parse(fail_put.body)["error"] == "search_store_write_open_failed");

        const auto fail_batch = http_request(gw.port(), "POST", "/v1/search/books/batch", tok, Json{
            {"books", Json::array({Json{{"bookId", "book-c"}, {"title", "C"}, {"chapters", Json::array()}}})}
        }.dump());
        assert(fail_batch.status == 503);

        // Live search still has original alpha and zero beta, generation unchanged (2).
        const auto st_live = Json::parse(http_request(gw.port(), "GET", "/v1/search/stats", tok).body);
        assert(st_live["generation"] == 2);
        assert(Json::parse(http_request(gw.port(), "POST", "/v1/search/query", tok, Json{{"query", "alpha"}}.dump()).body)["totalHits"] == 1);
        assert(Json::parse(http_request(gw.port(), "POST", "/v1/search/query", tok, Json{{"query", "beta"}}.dump()).body)["totalHits"] == 0);

        std::filesystem::remove(pending_book);

        // Fault annotations.json pending file on delete -> HTTP 503 and live annotation untouched.
        const auto pending_ann = owner_dir / ("annotations.json.pending." + std::to_string(::getpid()));
        std::filesystem::create_directory(pending_ann);
        const auto fail_del = http_request(gw.port(), "DELETE", "/v1/annotations/ann-a", tok);
        assert(fail_del.status == 503);
        assert(Json::parse(http_request(gw.port(), "POST", "/v1/search/query", tok, Json{{"query", "alive"}, {"scope", "annotations"}}.dump()).body)["totalHits"] == 1);
        assert(http_request(gw.port(), "GET", "/v1/annotations/export?format=json", tok).headers.find("X-Holos-Annotation-Count: 1") != std::string::npos);
        std::filesystem::remove(pending_ann);

        // Clear fault and add unrelated Book B -> failed Book A replacement must NOT leak onto disk!
        assert(http_request(gw.port(), "PUT", "/v1/search/books/book-b", tok, Json{
            {"editionId", "ed-b"}, {"title", "Book B"},
            {"chapters", Json::array({{{"index", 0}, {"id", "c0"}, {"title", "C0"}, {"href", "c0.xhtml"},
                {"blocks", Json::array({{{"blockId", 0}, {"text", "Unrelated gamma text."}}})}}})}
        }.dump()).status == 200);

        // Fault .generation marker on Book A update -> write commits (200), generation advances to 4.
        const auto pending_gen = owner_dir / (".generation.pending." + std::to_string(::getpid()));
        std::filesystem::create_directory(pending_gen);
        const auto ok_after_marker_fault = http_request(gw.port(), "PUT", "/v1/search/books/book-a", tok, Json{
            {"editionId", "ed-3"}, {"title", "Book A Committed"},
            {"chapters", Json::array({{{"index", 0}, {"id", "c0"}, {"title", "C0"}, {"href", "c0.xhtml"},
                {"blocks", Json::array({{{"blockId", 0}, {"text", "Committed delta text."}}})}}})}
        }.dump());
        assert(ok_after_marker_fault.status == 200);
        assert(Json::parse(ok_after_marker_fault.body)["generation"] == 4);
        std::filesystem::remove(pending_gen);

        gw.stop();
        server.join();
    }

    // Reopen fresh LibrarySearchStore: must see Committed delta (NOT alpha or failed beta), gamma, and generation == 4.
    {
        holos::LibrarySearchStore reopened(store_dir, true);
        const auto st = reopened.stats("deployment-owner-v1");
        assert(st.generation == 4);
        assert(reopened.search("deployment-owner-v1", {.query = "delta"}).total_hits == 1);
        assert(reopened.search("deployment-owner-v1", {.query = "gamma"}).total_hits == 1);
        assert(reopened.search("deployment-owner-v1", {.query = "beta"}).total_hits == 0);
        assert(reopened.search("deployment-owner-v1", {.query = "alpha"}).total_hits == 0);

        // Next write advances cleanly to generation 5 without reusing 4.
        const auto m5 = reopened.upsert_annotation("deployment-owner-v1", make_annotation(
            "ann-5", "book-b", "ed-b", "Book B", 0, "C0", 0, "Unrelated", "Fifth gen note"));
        assert(m5.generation == 5);
    }

    std::cout << "[PASS] test_s130_search_store_write_failure_and_generation_consistency\n";
}

void test_s128_synced_reader_annotations_available_to_search_and_export() {
    TempDir tmp("holos_s128_sync_search");
    const std::string tok_a = "s128-owner-a-token-0123456789abcdef";
    const std::string tok_b = "s128-owner-b-token-fedcba9876543210";
    const auto owners_path = tmp.path / "owners.json";
    {
        std::ofstream out(owners_path);
        out << Json{
            {"version", 1},
            {"owners", Json::array({
                {{"id", "owner-a"}, {"displayName", "Alice"}, {"role", "owner"}, {"token", tok_a}},
                {{"id", "owner-b"}, {"displayName", "Bob"}, {"role", "owner"}, {"token", tok_b}},
            })},
        }.dump(2);
    }

    const auto sync_dir = tmp.path / "sync";
    const auto search_dir = tmp.path / "search";
    const std::string book_sha(64, 'a');

    // 1. Pre-populate SyncStore with an existing committed Reader-shaped annotation BEFORE SearchStore exists.
    {
        holos::SyncStore pre_sync(sync_dir);
        const std::string loc_json = Json{
            {"v", 1}, {"pub", "reader-book-1"}, {"sha", book_sha},
            {"si", 1}, {"href", "Text/ch1.xhtml"}, {"occ", 0}, {"bi", 4},
            {"unit", "utf16_code_unit"}, {"s", 2}, {"e", 18}
        }.dump();
        const auto res = pre_sync.push_events("owner-a", Json{
            {"deviceId", "dev-1"}, {"deviceLabel", "Pixel"},
            {"events", Json::array({
                {{"eventId", "ev-pre-1"}, {"entityType", "annotation"}, {"syncId", "sync-ann-1"},
                 {"bookSha256", book_sha}, {"editionGroupId", "work:Solaris|Stanislaw Lem"},
                 {"baseRevision", 0}, {"op", "upsert"}, {"clientUpdatedAtMs", 1700000000000LL},
                 {"payload", {{"kind", "note"}, {"colorHex", "#FFE082"}, {"noteText", "preexisting nebulanote"},
                              {"quote", "ocean intelligence"}, {"spineIndex", 1}, {"blockIndex", 4},
                              {"startOffset", 2}, {"endOffset", 18}, {"locatorJson", loc_json}}}}
            })}
        }.dump());
        assert(res.status == 200);
    }

    // 2. Start Gateway with both SyncStore and LibrarySearchStore (annotation_indexing_enabled=true).
    {
        holos::AudioAddonEngines addons;
        addons.owners = holos::OwnerRegistry::from_file(owners_path);
        addons.sync_store = std::make_shared<holos::SyncStore>(sync_dir);
        addons.search_store = std::make_shared<holos::LibrarySearchStore>(search_dir, true);
        auto engine = std::make_shared<DummyEngine>();
        holos::Gateway gw("127.0.0.1", 0, "", engine, {}, {}, std::move(addons));
        std::thread server([&] { gw.serve(); });

        // Pre-existing sync log note is immediately searchable, listable, and exportable for owner-a (metadata-only book).
        {
            const auto sr = http_request(gw.port(), "POST", "/v1/search/query", tok_a,
                Json{{"query", "nebulanote"}, {"scope", "annotations"}}.dump());
            assert(sr.status == 200);
            const auto sj = Json::parse(sr.body);
            assert(sj["totalHits"] == 1);
            assert(sj["hits"][0]["id"] == "sync-ann-1");
            assert(sj["hits"][0]["bookId"] == "reader-book-1");
            assert(sj["hits"][0]["editionId"] == book_sha);
            assert(sj["hits"][0]["bookTitle"] == "Solaris");
            assert(sj["hits"][0]["anchorStatus"] == "working");

            // Owner B cannot see Owner A's synced note.
            const auto sb = http_request(gw.port(), "POST", "/v1/search/query", tok_b,
                Json{{"query", "nebulanote"}, {"scope", "annotations"}}.dump());
            assert(sb.status == 200 && Json::parse(sb.body)["totalHits"] == 0);
        }

        // Operator-imported note with distinct ID coexists cleanly.
        assert(http_request(gw.port(), "PUT", "/v1/annotations/op-note-1", tok_a, Json{
            {"bookId", "reader-book-1"}, {"editionId", book_sha}, {"bookTitle", "Solaris"},
            {"locator", {{"chapterIndex", 0}, {"blockId", 0}, {"chapterHref", "Text/ch0.xhtml"}, {"utf16Start", 0}, {"utf16End", 5}}},
            {"note", "operatorimportednote"},
        }.dump()).status == 200);

        // Also test temporary indexing failure recovery: block search annotations.json pending file during sync POST!
        const auto owner_search_dir = search_dir / "owners" / "owner-a" / "search";
        const auto pending_ann = owner_search_dir / ("annotations.json.pending." + std::to_string(::getpid()));
        std::filesystem::create_directory(pending_ann);

        // Sync edit to sync-ann-1 (rev 1 -> 2) AND add unplaced sync-ann-2 while search indexing is faulted.
        const std::string unplaced_loc = Json{
            {"v", 1}, {"pub", "reader-book-1"}, {"sha", book_sha},
            {"si", 3}, {"href", "Text/ch3.xhtml"}, {"occ", 0}, {"bi", 9},
            {"unit", "utf16_code_unit"}, {"s", 0}, {"e", 4}
        }.dump();
        const auto push_edit = http_request(gw.port(), "POST", "/v1/sync/events", tok_a, Json{
            {"deviceId", "dev-1"}, {"deviceLabel", "Pixel"},
            {"events", Json::array({
                {{"eventId", "ev-edit-1"}, {"entityType", "annotation"}, {"syncId", "sync-ann-1"},
                 {"bookSha256", book_sha}, {"editionGroupId", "work:Solaris|Stanislaw Lem"},
                 {"baseRevision", 1}, {"op", "upsert"}, {"clientUpdatedAtMs", 1700000005000LL},
                 {"payload", {{"kind", "note"}, {"colorHex", "#FFE082"}, {"noteText", "edited quasarword"},
                              {"quote", "ocean intelligence"}, {"spineIndex", 1}, {"blockIndex", 4},
                              {"startOffset", 2}, {"endOffset", 18}}}},
                {{"eventId", "ev-unplaced-2"}, {"entityType", "annotation"}, {"syncId", "sync-ann-2"},
                 {"bookSha256", book_sha}, {"editionGroupId", "work:Solaris|Stanislaw Lem"},
                 {"baseRevision", 0}, {"op", "upsert"}, {"clientUpdatedAtMs", 1700000006000LL},
                 {"payload", {{"kind", "note"}, {"colorHex", "#FFF59D"}, {"noteText", "unplaced pulsarword"},
                              {"quote", "lost anchor quote"}, {"spineIndex", -1}, {"blockIndex", -1},
                              {"startOffset", 0}, {"endOffset", 4}, {"locatorJson", unplaced_loc}}}}
            })}
        }.dump());
        // Sync commit MUST succeed (200) even when search indexing fails temporarily!
        assert(push_edit.status == 200);
        std::filesystem::remove(pending_ann);

        // Next search/export recovers from the missed indexing and serves the updated + unplaced notes!
        assert(Json::parse(http_request(gw.port(), "POST", "/v1/search/query", tok_a,
            Json{{"query", "nebulanote"}, {"scope", "annotations"}}.dump()).body)["totalHits"] == 0);
        assert(Json::parse(http_request(gw.port(), "POST", "/v1/search/query", tok_a,
            Json{{"query", "quasarword"}, {"scope", "annotations"}}.dump()).body)["totalHits"] == 1);
        const auto sr_unp = Json::parse(http_request(gw.port(), "POST", "/v1/search/query", tok_a,
            Json{{"query", "pulsarword"}, {"scope", "annotations"}}.dump()).body);
        assert(sr_unp["totalHits"] == 1);
        assert(sr_unp["hits"][0]["anchorStatus"] == "unresolved");
        assert(sr_unp["hits"][0]["chapterIndex"] == -1);
        assert(sr_unp["hits"][0]["chapterHref"] == "Text/ch3.xhtml");

        // Duplicate push & stale conflict must NOT overwrite or duplicate search/export.
        const auto dup_and_conf = http_request(gw.port(), "POST", "/v1/sync/events", tok_a, Json{
            {"deviceId", "dev-2"}, {"deviceLabel", "Tablet"},
            {"events", Json::array({
                {{"eventId", "ev-edit-1"}, {"entityType", "annotation"}, {"syncId", "sync-ann-1"},
                 {"bookSha256", book_sha}, {"editionGroupId", "work:Solaris|Stanislaw Lem"},
                 {"baseRevision", 1}, {"op", "upsert"}, {"clientUpdatedAtMs", 1700000005000LL},
                 {"payload", {{"kind", "note"}, {"colorHex", "#FFE082"}, {"noteText", "edited quasarword"},
                              {"quote", "ocean intelligence"}, {"spineIndex", 1}, {"blockIndex", 4},
                              {"startOffset", 2}, {"endOffset", 18}}}},
                {{"eventId", "ev-conflict-1"}, {"entityType", "annotation"}, {"syncId", "sync-ann-1"},
                 {"bookSha256", book_sha}, {"editionGroupId", "work:Solaris|Stanislaw Lem"},
                 {"baseRevision", 0}, {"op", "upsert"}, {"clientUpdatedAtMs", 1700000009000LL},
                 {"payload", {{"kind", "note"}, {"colorHex", "#FFE082"}, {"noteText", "staleconflictword"},
                              {"quote", "stale"}, {"spineIndex", 1}, {"blockIndex", 4},
                              {"startOffset", 2}, {"endOffset", 18}}}}
            })}
        }.dump());
        assert(dup_and_conf.status == 200);
        assert(Json::parse(http_request(gw.port(), "POST", "/v1/search/query", tok_a,
            Json{{"query", "staleconflictword"}, {"scope", "annotations"}}.dump()).body)["totalHits"] == 0);

        // Tombstone delete of sync-ann-1 removes it from search & default export while keeping op-note-1 and sync-ann-2.
        const auto del_push = http_request(gw.port(), "POST", "/v1/sync/events", tok_a, Json{
            {"deviceId", "dev-1"}, {"deviceLabel", "Pixel"},
            {"events", Json::array({
                {{"eventId", "ev-del-1"}, {"entityType", "annotation"}, {"syncId", "sync-ann-1"},
                 {"bookSha256", book_sha}, {"editionGroupId", "work:Solaris|Stanislaw Lem"},
                 {"baseRevision", 2}, {"op", "delete"}, {"clientUpdatedAtMs", 1700000010000LL}}
            })}
        }.dump());
        assert(del_push.status == 200);
        assert(Json::parse(http_request(gw.port(), "POST", "/v1/search/query", tok_a,
            Json{{"query", "quasarword"}, {"scope", "annotations"}}.dump()).body)["totalHits"] == 0);

        const auto exp_all = http_request(gw.port(), "POST", "/v1/annotations/export", tok_a,
            Json{{"format", "json"}}.dump());
        assert(exp_all.status == 200);
        const auto ea_j = Json::parse(exp_all.body);
        assert(ea_j["count"] == 2); // op-note-1 (working) + sync-ann-2 (unresolved)
        assert(ea_j["workingAnchors"] == 1);
        assert(ea_j["unresolvedAnchors"] == 1);

        // Restart preserves synced state without duplicates.
        gw.stop();
        server.join();
    }

    // 3. Reopen with annotation_indexing_enabled=false: export/list still see synced notes, search returns 0.
    {
        holos::AudioAddonEngines addons;
        addons.owners = holos::OwnerRegistry::from_file(owners_path);
        addons.sync_store = std::make_shared<holos::SyncStore>(sync_dir);
        addons.search_store = std::make_shared<holos::LibrarySearchStore>(tmp.path / "search_no_idx", /*annotation_indexing_enabled=*/false);
        auto engine = std::make_shared<DummyEngine>();
        holos::Gateway gw("127.0.0.1", 0, "", engine, {}, {}, std::move(addons));
        std::thread server([&] { gw.serve(); });

        assert(Json::parse(http_request(gw.port(), "POST", "/v1/search/query", tok_a,
            Json{{"query", "pulsarword"}, {"scope", "annotations"}}.dump()).body)["totalHits"] == 0);
        const auto exp = http_request(gw.port(), "POST", "/v1/annotations/export", tok_a,
            Json{{"format", "json"}}.dump());
        assert(exp.status == 200);
        assert(Json::parse(exp.body)["count"] == 1);
        assert(Json::parse(exp.body)["annotations"][0]["id"] == "sync-ann-2");

        gw.stop();
        server.join();
    }

    std::cout << "[PASS] test_s128_synced_reader_annotations_available_to_search_and_export\n";
}

Json sync_annotation_event(
    std::string_view event_id, std::string_view annotation_id, std::string_view group,
    std::string_view note, int revision = 0, std::string_view op = "upsert") {
    Json event{
        {"eventId", event_id}, {"entityType", "annotation"}, {"syncId", annotation_id},
        {"bookSha256", std::string(64, 'a')}, {"editionGroupId", group},
        {"baseRevision", revision}, {"op", op}, {"clientUpdatedAtMs", 1700000000000LL},
    };
    if (op == "upsert") {
        event["payload"] = {{"noteText", note}, {"spineIndex", 1}, {"blockIndex", 2},
                            {"startOffset", 0}, {"endOffset", 4}};
    }
    return event;
}

std::string sync_batch(Json events) {
    return Json{{"deviceId", "projection-test-reader"}, {"events", std::move(events)}}.dump();
}

const Json* find_annotation(const Json& rows, std::string_view id) {
    for (const auto& row : rows) {
        if (row["id"] == id) return &row;
    }
    return nullptr;
}

void test_s138_sync_work_group_metadata() {
    TempDir tmp("holos_s138_work_group");
    constexpr std::string_view token = "s138-projection-test-token-0123456789abcdef";
    const auto sync_dir = tmp.path / "sync";
    const std::string title_prefix = std::string(115, 'a') + "|";
    const std::string author_prefix = std::string(104, 'b') + "😀";
    const std::string bounded_title = "work2:300:" + std::string(223, 'a') + "|😀#0123456789abcdef";
    const std::string bounded_author =
        "work2:116:" + title_prefix + "|200:" + author_prefix + "#0123456789abcdef";

    struct MetadataCase {
        std::string_view id;
        std::string_view group;
        std::string_view title;
        std::string_view author;
    };
    const MetadataCase cases[] = {
        {"cyrillic", "work2:9:книга|том|5:автор", "книга|том", "автор"},
        {"legacy", "work:книга том|автор", "книга том", "автор"},
        {"ascii", "work2:11:book|volume|3:ann", "book|volume", "ann"},
        {"shortened", "work2:6:кни|га|5:автор", "кни|га", "автор"},
        {"supplementary", "work2:5:я😀|ї|4:а|𐐨", "я😀|ї", "а|𐐨"},
        {"empty-author", "work2:4:a|😀|0:", "a|😀", ""},
        {"literal-suffix", "work2:3:a|b|17:#0123456789abcdef", "a|b", "#0123456789abcdef"},
        {"bounded-title", bounded_title, std::string_view(bounded_title).substr(10, 228), ""},
        {"bounded-author", bounded_author, title_prefix, author_prefix},
        {"short-author", "work2:4:a|😀|8:автор", "work2:4:a|😀|8:автор", ""},
        {"long-author", "work2:4:a|😀|1:автор", "work2:4:a|😀|1:автор", ""},
        {"split-title", "work2:2:я😀|ї|0:", "work2:2:я😀|ї|0:", ""},
        {"split-author", "work2:3:a|b|1:𐐨", "work2:3:a|b|1:𐐨", ""},
        {"overflow", "work2:184467440737095516160:книга|том|5:автор",
                     "work2:184467440737095516160:книга|том|5:автор", ""},
        {"path", "path:books/книга.epub", "path:books/книга.epub", ""},
    };

    // The first Reader event is already durable before the search store or HTTP gateway exists.
    {
        holos::SyncStore preexisting(sync_dir);
        const auto& sample = cases[0];
        assert(preexisting.push_events(holos::default_sync_owner_id,
            sync_batch(Json::array({sync_annotation_event(sample.id, sample.id, sample.group, "cyrillic")}))).status == 200);
    }
    holos::AudioAddonEngines addons;
    addons.sync_store = std::make_shared<holos::SyncStore>(sync_dir);
    addons.search_store = std::make_shared<holos::LibrarySearchStore>(tmp.path / "search", true);
    holos::Gateway gw("127.0.0.1", 0, std::string(token), std::make_shared<DummyEngine>(), {}, {}, std::move(addons));
    std::thread server([&] { gw.serve(); });

    const auto pulled = http_request(gw.port(), "GET", "/v1/sync/events?since=0", token);
    assert(pulled.status == 200);
    assert(Json::parse(pulled.body)["events"][0]["editionGroupId"] == cases[0].group);
    const auto preexisting = http_request(gw.port(), "GET", "/v1/annotations", token);
    assert(preexisting.status == 200);
    assert(Json::parse(preexisting.body)["annotations"][0]["bookTitle"] == cases[0].title);

    Json events = Json::array();
    for (const auto& sample : cases) {
        if (sample.id == cases[0].id) continue;
        events.push_back(sync_annotation_event(sample.id, sample.id, sample.group, "remaining"));
    }
    const auto pushed = http_request(gw.port(), "POST", "/v1/sync/events", token, sync_batch(std::move(events)));
    assert(pushed.status == 200);
    const auto receipts = Json::parse(pushed.body)["results"];
    assert(receipts.size() == std::size(cases) - 1);
    for (const auto& receipt : receipts) assert(receipt["status"] == "applied");

    for (const auto endpoint : {"/v1/annotations", "/v1/annotations/export?format=json"}) {
        const auto resp = http_request(gw.port(), "GET", endpoint, token);
        assert(resp.status == 200);
        const auto rows = Json::parse(resp.body)["annotations"];
        assert(rows.size() == std::size(cases));
        for (const auto& sample : cases) {
            const auto* row = find_annotation(rows, sample.id);
            assert(row && (*row)["bookTitle"] == sample.title);
            assert((*row)["bookAuthors"] == (sample.author.empty() ? Json::array() : Json::array({sample.author})));
            assert((*row)["editionId"] == std::string(64, 'a'));
        }
    }
    const auto searchable = http_request(gw.port(), "POST", "/v1/search/query", token,
        Json{{"query", "remaining"}, {"scope", "annotations"}}.dump());
    assert(searchable.status == 200);
    const auto hits = Json::parse(searchable.body);
    assert(hits["totalHits"] == std::size(cases) - 1);
    for (const auto& sample : cases) {
        if (sample.id == cases[0].id) continue;
        const auto* hit = find_annotation(hits["hits"], sample.id);
        assert(hit && (*hit)["bookTitle"] == sample.title);
    }

    gw.stop();
    server.join();
    std::cout << "[PASS] test_s138_sync_work_group_metadata\n";
}

void test_s139_projection_reconciles_restored_history() {
    TempDir tmp("holos_s139_projection_restore");
    const std::string tok_a = "s139-owner-a-token-0123456789abcdef";
    const std::string tok_b = "s139-owner-b-token-fedcba9876543210";
    const auto owners_path = tmp.path / "owners.json";
    const auto sync_dir = tmp.path / "sync";
    const auto backup_dir = tmp.path / "backup";
    const auto branch_dir = tmp.path / "branch";
    const auto search_dir = tmp.path / "search";
    const auto owner_search_dir = search_dir / "owners" / "owner-a" / "search";
    const auto ann_file = owner_search_dir / "annotations.json";
    constexpr std::size_t snapshot_limit = 32 * 1024;
    {
        std::ofstream out(owners_path);
        out << Json{
            {"version", 1},
            {"owners", Json::array({
                {{"id", "owner-a"}, {"displayName", "Alice"}, {"role", "owner"}, {"token", tok_a}},
                {{"id", "owner-b"}, {"displayName", "Bob"}, {"role", "owner"}, {"token", tok_b}},
            })},
        }.dump();
    }

    const auto serve = [&](const std::filesystem::path& journal, const auto& check) {
        auto search = std::make_shared<holos::LibrarySearchStore>(search_dir, true);
        holos::AudioAddonEngines addons;
        addons.owners = holos::OwnerRegistry::from_file(owners_path);
        addons.sync_store = std::make_shared<holos::SyncStore>(journal, snapshot_limit);
        addons.search_store = search;
        holos::Gateway gw("127.0.0.1", 0, "", std::make_shared<DummyEngine>(), {}, {}, std::move(addons));
        std::thread server([&] { gw.serve(); });
        check(gw.port(), *search);
        gw.stop();
        server.join();
    };
    const auto ok_json = [](HttpResponse resp) {
        assert(resp.status == 200);
        return Json::parse(resp.body);
    };
    const auto push = [&](std::uint16_t port, Json events, const std::string& token) {
        const auto receipt = ok_json(http_request(port, "POST", "/v1/sync/events", token, sync_batch(std::move(events))));
        for (const auto& result : receipt["results"]) assert(result["status"] == "applied");
        return receipt["latestSeq"].get<std::uint64_t>();
    };
    const auto event = [](std::string_view ev, std::string_view id, std::string_view note,
                          int revision = 0, std::string_view op = "upsert") {
        return sync_annotation_event(ev, id, "work:stable|author", note, revision, op);
    };
    const auto list = [&](std::uint16_t port, const std::string& token, bool deleted = false) {
        return ok_json(http_request(port, "GET", deleted ? "/v1/annotations?includeDeleted=true" : "/v1/annotations", token))["annotations"];
    };
    const auto export_rows = [&](std::uint16_t port, const std::string& token) {
        return ok_json(http_request(port, "GET", "/v1/annotations/export?format=json&includeUnresolved=true", token))["annotations"];
    };
    const auto search_hits = [&](std::uint16_t port, std::string_view word, const std::string& token) {
        return ok_json(http_request(port, "POST", "/v1/search/query", token,
            Json{{"query", word}, {"scope", "annotations"}}.dump()))["totalHits"].get<std::size_t>();
    };
    const auto put = [&](std::uint16_t port, std::string_view id, std::string_view note) {
        const auto response = http_request(port, "PUT", "/v1/annotations/" + std::string(id), tok_a,
            Json{{"bookId", "imports"}, {"bookTitle", "Imported"}, {"note", note}}.dump());
        assert(response.status == 200);
    };
    const auto assert_note = [](const Json& rows, std::string_view id, std::string_view note) {
        const auto* row = find_annotation(rows, id);
        assert(row && (*row)["note"] == note);
    };

    serve(sync_dir, [&](std::uint16_t port, auto&) {
        assert(push(port, Json::array({event("b-1", "retained", "otherownerword")}), tok_b) == 1);
        assert(push(port, Json::array({
            event("a-1", "retained", "atbackupword"),
            event("a-2", "live-at-backup", "resurrectword"),
            event("a-3", "deleted-at-backup", "deadword"),
            event("a-4", "deleted-at-backup", "", 1, "delete"),
            event("a-5", "shared-id", "syncshadowword"),
        }), tok_a) == 5);
        put(port, "operator", "importedword");
        assert_note(export_rows(port, tok_a), "retained", "atbackupword");
    });
    std::filesystem::copy(sync_dir, backup_dir, std::filesystem::copy_options::recursive);
    std::filesystem::copy(backup_dir, branch_dir, std::filesystem::copy_options::recursive);

    serve(sync_dir, [&](std::uint16_t port, auto&) {
        assert(push(port, Json::array({
            event("a-6", "retained", "supersededword", 1),
            event("a-7", "live-at-backup", "", 1, "delete"),
            event("a-8", "abandoned", "abandonedword"),
            event("a-9", "abandoned-tombstone", "abandoneddeadword"),
            event("a-10", "abandoned-tombstone", "", 1, "delete"),
        }), tok_a) == 10);
        assert_note(export_rows(port, tok_a), "retained", "supersededword");
    });

    // Simulate an upgrade with the old sequence-only search file and an intact sync journal.
    {
        auto legacy = Json::parse(std::ifstream(ann_file));
        legacy["syncedSeq"] = legacy["syncCheckpoint"]["seq"];
        legacy.erase("syncCheckpoint");
        for (auto& row : legacy["annotations"]) row.erase("syncDerived");
        std::ofstream(ann_file) << legacy.dump();
    }
    serve(sync_dir, [&](std::uint16_t port, auto&) {
        assert_note(list(port, tok_a), "operator", "importedword");
        assert_note(list(port, tok_a), "retained", "supersededword");
        // A PUT over a projected ID makes it an operator row, even when sync still uses that ID.
        put(port, "shared-id", "collisionimportword");
        assert(search_hits(port, "collisionimportword", tok_a) == 1);
        assert(search_hits(port, "syncshadowword", tok_a) == 0);
    });

    const auto before = Json::parse(std::ifstream(ann_file));
    const auto pending_ann = owner_search_dir / ("annotations.json.pending." + std::to_string(::getpid()));
    std::filesystem::create_directory(pending_ann);
    serve(backup_dir, [&](std::uint16_t port, auto& store) {
        const auto pull = ok_json(http_request(port, "GET", "/v1/sync/events?since=0", tok_a));
        assert(pull["latestSeq"] == 5);
        const auto failed = http_request(port, "GET", "/v1/annotations/export?format=json", tok_a);
        assert(failed.status == 503);
        assert(Json::parse(std::ifstream(ann_file)) == before);
        assert(store.search("owner-a", {.query = "supersededword"}).total_hits == 1);
        assert(store.search("owner-a", {.query = "atbackupword"}).total_hits == 0);
        assert_note(list(port, tok_b), "retained", "otherownerword");
        std::filesystem::remove(pending_ann);

        const auto rows = list(port, tok_a, true);
        assert_note(rows, "retained", "atbackupword");
        assert_note(rows, "live-at-backup", "resurrectword");
        assert_note(rows, "operator", "importedword");
        assert_note(rows, "shared-id", "collisionimportword");
        const auto* deleted = find_annotation(rows, "deleted-at-backup");
        assert(deleted && (*deleted)["deleted"] == true);
        assert(!find_annotation(rows, "abandoned"));
        assert(!find_annotation(rows, "abandoned-tombstone"));
        const auto exported = export_rows(port, tok_a);
        assert(exported.size() == 4);
        assert_note(exported, "retained", "atbackupword");
        assert(search_hits(port, "resurrectword", tok_a) == 1);
        assert(search_hits(port, "abandonedword", tok_a) == 0);
        assert(search_hits(port, "supersededword", tok_a) == 0);
        assert(search_hits(port, "otherownerword", tok_a) == 0);
        assert(search_hits(port, "otherownerword", tok_b) == 1);

        // An edit on the restored history must project at sequence 6, below the old watermark of 10.
        assert(push(port, Json::array({event("restored-6", "retained", "restorededitword", 1)}), tok_a) == 6);
        assert_note(export_rows(port, tok_a), "retained", "restorededitword");
        assert(search_hits(port, "restorededitword", tok_a) == 1);
    });

    // Another valid journal ends at the same sequence with the same client timestamp but a different event.
    {
        holos::SyncStore branch(branch_dir, snapshot_limit);
        const auto receipt = branch.push_events("owner-a",
            sync_batch(Json::array({event("forked-6", "branch-only", "forkedword")})));
        assert(receipt.status == 200);
        assert(Json::parse(receipt.body_json)["latestSeq"] == 6);
    }
    serve(branch_dir, [&](std::uint16_t port, auto&) {
        assert_note(list(port, tok_a), "retained", "atbackupword");
        assert_note(export_rows(port, tok_a), "branch-only", "forkedword");
        assert(search_hits(port, "restorededitword", tok_a) == 0);
        assert(search_hits(port, "forkedword", tok_a) == 1);
        assert(search_hits(port, "collisionimportword", tok_a) == 1);
        // Retain note text on an incrementally applied tombstone. An unnecessary rebuild
        // would lose that cached text because the delete event itself has no note.
        assert(push(port, Json::array({event("forked-7", "log-tombstone", "tombstonenoteword")}), tok_a) == 7);
        assert(push(port, Json::array({event("forked-8", "log-tombstone", "", 1, "delete")}), tok_a) == 8);
        assert_note(list(port, tok_a, true), "log-tombstone", "tombstonenoteword");
    });

    // Rotate the saved sequence-8 anchor out of state.json without touching the annotation projection.
    {
        holos::SyncStore branch(branch_dir, snapshot_limit);
        Json events = Json::array();
        const std::string padding(1500, 'x');
        for (int i = 0; i < 40; ++i) {
            events.push_back({
                {"eventId", "bookmark-" + std::to_string(i)}, {"entityType", "bookmark"},
                {"syncId", "bookmark"}, {"editionGroupId", "work:stable|author"},
                {"baseRevision", i}, {"op", "upsert"}, {"payload", {{"label", padding}}},
            });
        }
        const auto receipt = branch.push_events("owner-a", sync_batch(std::move(events)));
        assert(receipt.status == 200);
        assert(Json::parse(receipt.body_json)["latestSeq"] == 48);
        const auto state = Json::parse(std::ifstream(branch_dir / "owners" / "owner-a" / "sync" / "state.json"));
        bool checkpoint_archived = false;
        for (const auto& seg : state["segments"]) {
            if (seg["firstSeq"].get<int>() <= 8 && seg["lastSeq"].get<int>() >= 8) checkpoint_archived = true;
        }
        assert(checkpoint_archived);
    }
    serve(branch_dir, [&](std::uint16_t port, auto&) {
        assert_note(list(port, tok_a, true), "log-tombstone", "tombstonenoteword");
        assert_note(export_rows(port, tok_a), "branch-only", "forkedword");
        assert(search_hits(port, "tombstonenoteword", tok_a) == 0);
        assert(search_hits(port, "otherownerword", tok_b) == 1);
    });

    std::cout << "[PASS] test_s139_projection_reconciles_restored_history\n";
}

void with_search_gateway(const std::filesystem::path& root, const auto& check) {
    const std::string token = "search-reader-test-token-0123456789abcdef";
    holos::AudioAddonEngines addons;
    addons.sync_store = std::make_shared<holos::SyncStore>(root / "sync");
    addons.search_store = std::make_shared<holos::LibrarySearchStore>(root / "search");
    holos::Gateway gw("127.0.0.1", 0, token, std::make_shared<DummyEngine>(), {}, {}, std::move(addons));
    std::thread server([&] { gw.serve(); });
    check([&](std::string_view method, std::string_view path, std::string_view body = {}, int status = 200) {
        const auto response = http_request(gw.port(), method, path, token, body);
        assert(response.status == status);
        return Json::parse(response.body);
    });
    gw.stop();
    server.join();
}

void test_s140_sync_catalog_order() {
    const std::string sha(64, 'a');
    const std::string unrelated_sha(64, 'b');
    const Json book{
        {"bookId", "indexed-copy"}, {"editionId", sha}, {"title", "Indexed Title"},
        {"authors", Json::array({"Indexed Author"})}, {"language", "en"},
        {"chapters", Json::array({{{"index", 1}, {"blocks", Json::array({
            {{"blockId", 2}, {"text", "A text passage"}}
        })}}})}
    };
    auto note = sync_annotation_event("note-plain", "ann-plain", "work:книга том|автор", "A synced note.");
    note["payload"]["quote"] = "Text";
    auto unrelated = sync_annotation_event("note-other", "ann-other", "work:книга том|автор", "A synced note.");
    unrelated["bookSha256"] = unrelated_sha;
    const auto events = sync_batch(Json::array({note, unrelated}));
    const auto verify = [&](const auto& request) {
        const auto rows = request("GET", "/v1/annotations")["annotations"];
        assert(rows.size() == 3);
        const auto* other = find_annotation(rows, "ann-other");
        const auto* direct = find_annotation(rows, "direct");
        assert(other && (*other)["bookId"] == unrelated_sha);
        assert(direct && (*direct)["bookId"] == "operator" && (*direct)["bookTitle"] == "Direct");
        assert(request("GET", "/v1/annotations?bookId=" + sha)["annotations"].empty());
        for (const auto path : {"/v1/annotations?bookId=indexed-copy",
                                "/v1/annotations/export?format=json&includeUnresolved=true&bookId=indexed-copy"}) {
            const auto scoped = request("GET", path)["annotations"];
            assert(scoped.size() == 1);
            const auto& row = scoped[0];
            assert(row["id"] == "ann-plain" && row["bookId"] == "indexed-copy" && row["editionId"] == sha);
            assert(row["bookTitle"] == "Indexed Title" && row["bookAuthors"] == book["authors"]);
            assert(row["bookLanguage"] == "en" && row["note"] == "A synced note." && row["quote"] == "Text");
            const auto& loc = row["locator"];
            assert(loc["chapterIndex"] == 1 && loc["blockId"] == 2);
            assert(loc["utf16Start"] == 0 && loc["utf16End"] == 4);
        }
        const auto result = request("POST", "/v1/search/query",
            R"({"scope":"annotations","query":"synced","bookId":"indexed-copy"})");
        assert(result["totalHits"] == 1);
        const auto& hit = result["hits"][0];
        assert(hit["id"] == "ann-plain" && hit["bookId"] == "indexed-copy" && hit["editionId"] == sha);
        assert(hit["bookTitle"] == "Indexed Title" && hit["chapterIndex"] == 1 && hit["blockId"] == 2);
        assert(request("GET", "/v1/search/query?scope=annotations&q=synced&bookId=" + sha)["totalHits"] == 0);
    };
    for (std::string_view order : {"book-first", "sync-first", "sync-first-batch"}) {
        TempDir tmp("holos_s140_order");
        with_search_gateway(tmp.path, [&](const auto& request) {
            request("PUT", "/v1/annotations/direct",
                Json{{"bookId", "operator"}, {"editionId", sha}, {"bookTitle", "Direct"}, {"note", "synced"}}.dump());
            request("PUT", "/v1/search/books/unrelated", Json{{"editionId", std::string(64, 'c')}}.dump());
            if (order == "book-first") request("PUT", "/v1/search/books/indexed-copy", book.dump());
            const auto pushed = request("POST", "/v1/sync/events", events);
            assert(pushed["results"].size() == 2);
            for (const auto& result : pushed["results"]) assert(result["status"] == "applied");
            if (order != "book-first") {
                const auto before = request("GET", "/v1/annotations?bookId=" + sha)["annotations"];
                assert(before.size() == 1 && before[0]["id"] == "ann-plain");
                if (order == "sync-first-batch") {
                    request("POST", "/v1/search/books/batch",
                        Json{{"books", Json::array({book, Json{{"bookId", "other"}}})}}.dump());
                } else {
                    request("PUT", "/v1/search/books/indexed-copy", book.dump());
                }
            }
            verify(request);
        });
        with_search_gateway(tmp.path, [&](const auto& request) {
            verify(request);
            if (order != "sync-first") return;
            // A duplicate edition, replacement and removal must not leave a stale catalog link.
            Json copy{{"editionId", sha}, {"title", "Alternate"}};
            request("PUT", "/v1/search/books/alternate", copy.dump());
            const auto first = request("GET", "/v1/annotations?bookId=alternate")["annotations"];
            assert(first.size() == 1 && first[0]["id"] == "ann-plain" && first[0]["bookTitle"] == "Alternate");
            copy["editionId"] = std::string(64, 'd');
            request("PUT", "/v1/search/books/alternate", copy.dump());
            verify(request);
            request("DELETE", "/v1/search/books/indexed-copy");
            const auto fallback = request("GET", "/v1/annotations?bookId=" + sha)["annotations"];
            assert(fallback.size() == 1 && fallback[0]["id"] == "ann-plain");
            request("PUT", "/v1/search/books/indexed-copy", book.dump());
        });
        holos::LibrarySearchStore unindexed(tmp.path / "search", false);
        const auto rows = unindexed.list_annotations(holos::default_search_owner_id, "indexed-copy");
        assert(rows.size() == 1 && rows[0].id == "ann-plain");
        assert(unindexed.search(holos::default_search_owner_id, {.query = "synced"}).total_hits == 0);
    }
    std::cout << "[PASS] test_s140_sync_catalog_order\n";
}

void test_s146_search_coordinates() {
    TempDir tmp("holos_s146_positions");
    constexpr auto path = "/v1/search/books/demo";
    constexpr auto query = "/v1/search/query?scope=books&q=river";
    std::uint64_t saved_generation = 0;
    const auto verify_pages = [&](const auto& request) {
        for (int page = 0; page < 2; ++page) {
            const auto result = request("GET", std::string(query) + "&limit=1&offset=" + std::to_string(page));
            assert(result["generation"] == saved_generation);
            assert(result["totalHits"] == 2 && result["hits"].size() == 1 && result["hasMore"] == (page == 0));
            const auto& hit = result["hits"][0];
            const int index = page == 0 ? 12 : INT32_MAX;
            assert(hit["id"] == "demo:" + std::to_string(index) + ":91");
            assert(hit["chapterIndex"] == index && hit["blockId"] == 91 && hit["matchOffsetUtf16"] == 0);
            assert(hit["snippet"] == (page == 0 ? "river north" : "river south"));
        }
    };
    with_search_gateway(tmp.path, [&](const auto& request) {
        request("PUT", path, R"({"chapters":[{"blocks":[{"text":"river east"},{"text":"river west"}]}]})");
        const auto implicit = request("GET", query)["hits"];
        assert(implicit.size() == 2 && implicit[0]["id"] == "demo:0:0" && implicit[1]["id"] == "demo:0:1");
        assert(implicit[0]["blockId"] == 0 && implicit[1]["blockId"] == 1);

        const auto saved = request("PUT", path, R"({"chapters":[
            {"index":2147483647,"blocks":[{"blockId":91,"text":"river south"}]},
            {"index":12,"blocks":[{"blockId":91,"text":"river north"}]}]})");
        for (const auto body : {
                R"({"chapters":[{"blocks":[{"blockId":7,"text":"a"},{"blockId":7,"text":"b"}]}]})",
                R"({"chapters":[{"blocks":[{"blockId":1,"text":"a"},{"text":"b"}]}]})",
                R"({"chapters":[{"index":1,"blocks":[{"text":"a"}]},{"blocks":[{"text":"b"}]}]})",
                R"({"chapters":[{"index":-1}]})",
                R"({"chapters":[{"index":4294967296}]})",
                R"({"chapters":[{"blocks":[{"blockId":-1,"text":"a"}]}]})",
                R"({"chapters":[{"blocks":[{"blockId":4294967297,"text":"a"}]}]})"}) {
            request("PUT", path, body, 400);
        }
        request("POST", "/v1/search/books/batch", R"({"books":[
            {"bookId":"demo","chapters":[{"blocks":[{"text":"replacement"}]}]},
            {"bookId":"new","chapters":[{"blocks":[{"text":"a"},{"blockId":0,"text":"b"}]}]}]})", 400);
        request("POST", "/v1/search/books/batch", R"({"books":[{"bookId":"demo"},{"bookId":"demo"}]})", 400);
        const auto stats = request("GET", "/v1/search/stats");
        assert(stats["generation"] == saved["generation"] && stats["bookCount"] == 1);
        saved_generation = saved["generation"];
        verify_pages(request);
    });
    with_search_gateway(tmp.path, verify_pages);

    // Legacy snapshots stored omitted positions as zero. Don't displace later sparse IDs.
    const auto file = tmp.path / "search" / "owners" / "deployment-owner-v1" / "search" / "books.json";
    std::ofstream(file) << R"({"version":1,"books":[{"bookId":"demo","chapters":[
        {"index":0,"blocks":[{"blockId":0,"text":"river east"},{"blockId":0,"text":"river west"},
                              {"blockId":1,"text":"river north"}]},
        {"index":0,"blocks":[{"blockId":0,"text":"river south"}]}]}]})";
    holos::LibrarySearchStore legacy(tmp.path / "search");
    const auto result = legacy.search(holos::default_search_owner_id, {.query = "river"});
    assert(result.hits.size() == 4);
    assert(result.hits[0].id == "demo:0:0" && result.hits[0].snippet == "river east");
    assert(result.hits[1].id == "demo:0:1" && result.hits[1].snippet == "river north");
    assert(result.hits[2].id == "demo:0:2" && result.hits[2].snippet == "river west");
    assert(result.hits[3].id == "demo:1:0" && result.hits[3].snippet == "river south");
    std::cout << "[PASS] test_s146_search_coordinates\n";
}

void test_s161_indic_spacing_marks_in_search_tokens() {
    TempDir tmp("s161");
    with_search_gateway(tmp.path, [&](const auto& request) {
        const std::string book_body =
            R"({"title":"Language fixture","language":"hi","chapters":[{"index":0,"blocks":[)"
            R"({"blockId":1,"text":"कमला"},)"
            R"({"blockId":2,"text":"कमल"},)"
            R"({"blockId":3,"text":"दिन"},)"
            R"({"blockId":4,"text":"द न"},)"
            R"({"blockId":5,"text":"Alpha"},)"
            R"({"blockId":6,"text":"Alphas"})"
            R"(]}]})";
        request("PUT", "/v1/search/books/language-fixture", book_body);

        // Also index annotations with the same Hindi texts to verify annotation tokenizer.
        auto put_ann = [&](const std::string& id, const std::string& text) {
            Json ann{
                {"id", id},
                {"bookId", "language-fixture"},
                {"editionId", "language-fixture"},
                {"bookTitle", "Language fixture"},
                {"locator", {{"chapterIndex", 0}, {"blockId", 1}, {"utf16Start", 0}, {"utf16End", 2}}},
                {"note", text},
                {"quote", ""},
            };
            request("PUT", "/v1/annotations/" + id, ann.dump());
        };
        put_ann("ann-kamala", "कमला");
        put_ann("ann-kamal", "कमल");
        put_ann("ann-din", "दिन");
        put_ann("ann-da-na", "द न");

        for (bool accent_insensitive : {false, true}) {
            // Trailing vowel sign U+093E: कमला must match only block 1 with UTF-16 [0, 4)
            const auto r_kamala = request("POST", "/v1/search/query", Json{
                {"query", "कमला"},
                {"scope", "book"},
                {"accentInsensitive", accent_insensitive},
                {"bookId", "language-fixture"},
            }.dump());
            assert(r_kamala["hits"].size() == 1);
            assert(r_kamala["hits"][0]["blockId"] == 1);
            assert(r_kamala["hits"][0]["matchOffsetUtf16"] == 0);
            assert(r_kamala["hits"][0]["matchLengthUtf16"] == 4);
            assert(r_kamala["hits"][0]["snippet"] == "कमला");

            // Medial vowel sign U+093F: दिन must match only block 3 with UTF-16 [0, 3)
            const auto r_din = request("POST", "/v1/search/query", Json{
                {"query", "दिन"},
                {"scope", "book"},
                {"accentInsensitive", accent_insensitive},
                {"bookId", "language-fixture"},
            }.dump());
            assert(r_din["hits"].size() == 1);
            assert(r_din["hits"][0]["blockId"] == 3);
            assert(r_din["hits"][0]["matchOffsetUtf16"] == 0);
            assert(r_din["hits"][0]["matchLengthUtf16"] == 3);
            assert(r_din["hits"][0]["snippet"] == "दिन");

            // ASCII control: Alpha matches only block 5 with [0, 5)
            const auto r_alpha = request("POST", "/v1/search/query", Json{
                {"query", "Alpha"},
                {"scope", "book"},
                {"accentInsensitive", accent_insensitive},
                {"bookId", "language-fixture"},
            }.dump());
            assert(r_alpha["hits"].size() == 1);
            assert(r_alpha["hits"][0]["blockId"] == 5);
            assert(r_alpha["hits"][0]["matchOffsetUtf16"] == 0);
            assert(r_alpha["hits"][0]["matchLengthUtf16"] == 5);

            // Annotation scope must also keep spacing marks attached.
            const auto a_kamala = request("POST", "/v1/search/query", Json{
                {"query", "कमला"},
                {"scope", "annotations"},
                {"accentInsensitive", accent_insensitive},
                {"bookId", "language-fixture"},
            }.dump());
            assert(a_kamala["hits"].size() == 1);
            assert(a_kamala["hits"][0]["id"] == "ann-kamala");
            assert(a_kamala["hits"][0]["matchOffsetUtf16"] == 0);
            assert(a_kamala["hits"][0]["matchLengthUtf16"] == 4);

            const auto a_din = request("POST", "/v1/search/query", Json{
                {"query", "दिन"},
                {"scope", "annotations"},
                {"accentInsensitive", accent_insensitive},
                {"bookId", "language-fixture"},
            }.dump());
            assert(a_din["hits"].size() == 1);
            assert(a_din["hits"][0]["id"] == "ann-din");
            assert(a_din["hits"][0]["matchOffsetUtf16"] == 0);
            assert(a_din["hits"][0]["matchLengthUtf16"] == 3);
        }
    });
    std::cout << "[PASS] test_s161_indic_spacing_marks_in_search_tokens\n";
}

void test_s170_japanese_kana_voicing_preserved_in_search() {
    TempDir tmp("s170");
    const std::string edition_sha(64, 'c');
    const std::string futa = "ふた";
    const std::string buta_nfc = "ぶた";
    const std::string buta_nfd = "\xE3\x81\xB5\xE3\x82\x99\xE3\x81\x9F"; // U+3075 U+3099 U+305F
    const std::string hasu = "ハス";
    const std::string basu = "バス";
    const std::string pasu = "パス";

    with_search_gateway(tmp.path, [&](const auto& request) {
        Json book{
            {"title", "Kana fixture"},
            {"editionId", edition_sha},
            {"language", "ja"},
            {"chapters", Json::array({
                {
                    {"index", 0},
                    {"blocks", Json::array({
                        {{"blockId", 1}, {"text", futa}},
                        {{"blockId", 2}, {"text", buta_nfc}},
                        {{"blockId", 3}, {"text", buta_nfd}},
                        {{"blockId", 4}, {"text", hasu}},
                        {{"blockId", 5}, {"text", basu}},
                        {{"blockId", 6}, {"text", pasu}},
                        {{"blockId", 7}, {"text", "cafe"}},
                        {{"blockId", 8}, {"text", "caf\xC3\xA9"}},
                        {{"blockId", 9}, {"text", "замок"}},
                        {{"blockId", 10}, {"text", "за\xCC\x81мок"}},
                    })}
                }
            })}
        };
        request("PUT", "/v1/search/books/kana-fixture", book.dump());

        // Sync one note per spelling to the same indexed edition.
        const std::vector<std::pair<std::string, std::string>> notes = {
            {"n-futa", futa},
            {"n-buta-nfc", buta_nfc},
            {"n-buta-nfd", buta_nfd},
            {"n-hasu", hasu},
            {"n-basu", basu},
            {"n-pasu", pasu},
        };
        Json events = Json::array();
        int idx = 0;
        for (const auto& [sid, txt] : notes) {
            events.push_back(Json{
                {"eventId", "ev-s170-" + std::to_string(++idx)},
                {"entityType", "annotation"},
                {"syncId", sid},
                {"bookSha256", edition_sha},
                {"editionGroupId", "work:kana|author"},
                {"baseRevision", 0},
                {"op", "upsert"},
                {"clientUpdatedAtMs", 1733911200000LL + idx},
                {"payload", {
                    {"kind", "note"},
                    {"noteText", txt},
                    {"quote", ""},
                    {"spineIndex", 0},
                    {"blockIndex", idx},
                    {"startOffset", 0},
                    {"endOffset", 2},
                }},
            });
        }
        request("POST", "/v1/sync/events", Json{{"deviceId", "reader"}, {"events", events}}.dump());

        auto run_query = [&](const std::string& scope, const std::string& q, std::optional<bool> accent_ins) {
            Json body{{"scope", scope}, {"query", q}, {"bookId", "kana-fixture"}};
            if (accent_ins.has_value()) body["accentInsensitive"] = *accent_ins;
            return request("POST", "/v1/search/query", body.dump());
        };

        for (const std::optional<bool> mode : {std::optional<bool>{}, std::optional<bool>{false}}) {
            // ぶた and ぶた match each other (blocks 2 and 3) with original UTF-16 lengths 2 and 3, never ふた.
            for (const std::string& q : {buta_nfc, buta_nfd}) {
                const auto rb = run_query("books", q, mode);
                if (!mode.has_value()) assert(rb["accentInsensitive"] == true);
                assert(rb["hits"].size() == 2);
                bool saw_nfc = false, saw_nfd = false;
                for (const auto& h : rb["hits"]) {
                    if (h["blockId"] == 2) {
                        assert(h["matchOffsetUtf16"] == 0 && h["matchLengthUtf16"] == 2);
                        saw_nfc = true;
                    } else if (h["blockId"] == 3) {
                        assert(h["matchOffsetUtf16"] == 0 && h["matchLengthUtf16"] == 3);
                        saw_nfd = true;
                    }
                }
                assert(saw_nfc && saw_nfd);

                const auto ra = run_query("annotations", q, mode);
                assert(ra["hits"].size() == 2);
                bool a_nfc = false, a_nfd = false;
                for (const auto& h : ra["hits"]) {
                    if (h["id"] == "n-buta-nfc") {
                        assert(h["matchOffsetUtf16"] == 0 && h["matchLengthUtf16"] == 2);
                        a_nfc = true;
                    } else if (h["id"] == "n-buta-nfd") {
                        assert(h["matchOffsetUtf16"] == 0 && h["matchLengthUtf16"] == 3);
                        a_nfd = true;
                    }
                }
                assert(a_nfc && a_nfd);
            }

            // ふた matches only block 1 / n-futa
            const auto rf_b = run_query("books", futa, mode);
            assert(rf_b["hits"].size() == 1 && rf_b["hits"][0]["blockId"] == 1);
            const auto rf_a = run_query("annotations", futa, mode);
            assert(rf_a["hits"].size() == 1 && rf_a["hits"][0]["id"] == "n-futa");

            // バス matches only block 5 / n-basu; パス matches only block 6 / n-pasu
            const auto rbasu_b = run_query("books", basu, mode);
            assert(rbasu_b["hits"].size() == 1 && rbasu_b["hits"][0]["blockId"] == 5);
            const auto rbasu_a = run_query("annotations", basu, mode);
            assert(rbasu_a["hits"].size() == 1 && rbasu_a["hits"][0]["id"] == "n-basu");

            const auto rpasu_b = run_query("books", pasu, mode);
            assert(rpasu_b["hits"].size() == 1 && rpasu_b["hits"][0]["blockId"] == 6);
            const auto rpasu_a = run_query("annotations", pasu, mode);
            assert(rpasu_a["hits"].size() == 1 && rpasu_a["hits"][0]["id"] == "n-pasu");
        }

        // Controls: default mode still folds Latin accents and Ukrainian combining acute stress.
        const auto rcafe = run_query("books", "cafe", std::nullopt);
        assert(rcafe["hits"].size() == 2);
        const auto rzamok = run_query("books", "замок", std::nullopt);
        assert(rzamok["hits"].size() == 2);
    });
    std::cout << "[PASS] test_s170_japanese_kana_voicing_preserved_in_search\n";
}

void test_s162_sha256_edition_id_case_insensitive_matching() {
    TempDir tmp("s162");
    const std::string sha_lower = "0123456789abcdef0123456789abcdef0123456789abcdef0123456789abcdef";
    const std::string sha_upper = "0123456789ABCDEF0123456789ABCDEF0123456789ABCDEF0123456789ABCDEF";
    const std::string sha_mixed = "0123456789AbCdEf0123456789aBcDeF0123456789AbCdEf0123456789aBcDeF";
    const std::string sha_other = "fedcba9876543210fedcba9876543210fedcba9876543210fedcba9876543210";

    auto check_counts = [](const auto& request, const std::string& book_id, std::size_t expected) {
        const auto list = request("GET", "/v1/annotations?bookId=" + book_id);
        assert(list["annotations"].size() == expected);
        const auto srch = request("POST", "/v1/search/query", Json{
            {"scope", "annotations"}, {"query", "synced"}, {"bookId", book_id}
        }.dump());
        assert(srch["hits"].size() == expected);
        const auto exp = request(
            "GET", "/v1/annotations/export?format=json&includeUnresolved=true&bookId=" + book_id);
        assert(exp["annotations"].size() == expected);
    };

    with_search_gateway(tmp.path, [&](const auto& request) {
        // 1. Sync a Reader annotation using lowercase SHA-256.
        request("POST", "/v1/sync/events", Json{
            {"deviceId", "reader"},
            {"events", Json::array({
                {
                    {"eventId", "ev-s162-1"},
                    {"entityType", "annotation"},
                    {"syncId", "ann-s162"},
                    {"bookSha256", sha_lower},
                    {"editionGroupId", "work:s162|author"},
                    {"baseRevision", 0},
                    {"op", "upsert"},
                    {"clientUpdatedAtMs", 1733911200000LL},
                    {"payload", {
                        {"kind", "note"},
                        {"noteText", "A synced note for S162."},
                        {"quote", "Quote"},
                        {"spineIndex", 0},
                        {"blockIndex", 1},
                        {"startOffset", 0},
                        {"endOffset", 5},
                    }},
                }
            })}
        }.dump());

        // 2. Single-book PUT with uppercase SHA-256 -> all 3 views return 1.
        request("PUT", "/v1/search/books/indexed-book", Json{
            {"editionId", sha_upper},
            {"title", "S162 Book"},
            {"chapters", Json::array({{{"index", 0}, {"blocks", Json::array({{{"blockId", 1}, {"text", "hello"}}})}}})}
        }.dump());
        check_counts(request, "indexed-book", 1);

        // Edition filter with uppercase/mixed SHA-256 also matches.
        assert(request("GET", "/v1/annotations?editionId=" + sha_upper)["annotations"].size() == 1);
        assert(request("GET", "/v1/annotations/export?format=json&editionId=" + sha_mixed)["annotations"].size() == 1);

        // 3. Batch indexing with mixed-case SHA-256 -> all 3 views return 1.
        request("POST", "/v1/search/books/batch", Json{
            {"books", Json::array({
                {
                    {"bookId", "indexed-book"},
                    {"editionId", sha_mixed},
                    {"title", "S162 Book Mixed"},
                    {"chapters", Json::array({{{"index", 0}, {"blocks", Json::array({{{"blockId", 1}, {"text", "hello"}}})}}})}
                }
            })}
        }.dump());
        check_counts(request, "indexed-book", 1);

        // 4. Different SHA-256 -> all 3 views return 0.
        request("PUT", "/v1/search/books/indexed-book", Json{
            {"editionId", sha_other},
            {"title", "Other Book"},
            {"chapters", Json::array({{{"index", 0}, {"blocks", Json::array({{{"blockId", 1}, {"text", "hello"}}})}}})}
        }.dump());
        check_counts(request, "indexed-book", 0);

        // 5. Opaque book IDs remain case-sensitive!
        request("PUT", "/v1/search/books/OpaqueBook", Json{
            {"title", "Opaque Upper"},
            {"chapters", Json::array({{{"index", 0}, {"blocks", Json::array({{{"blockId", 1}, {"text", "opaquealpha"}}})}}})}
        }.dump());
        request("PUT", "/v1/search/books/opaquebook", Json{
            {"title", "Opaque Lower"},
            {"chapters", Json::array({{{"index", 0}, {"blocks", Json::array({{{"blockId", 1}, {"text", "opaquebeta"}}})}}})}
        }.dump());
        const auto q_up = request("POST", "/v1/search/query", Json{
            {"scope", "books"}, {"query", "opaquealpha"}, {"bookId", "OpaqueBook"}
        }.dump());
        assert(q_up["hits"].size() == 1 && q_up["hits"][0]["bookId"] == "OpaqueBook");
        const auto q_miss = request("POST", "/v1/search/query", Json{
            {"scope", "books"}, {"query", "opaquealpha"}, {"bookId", "opaquebook"}
        }.dump());
        assert(q_miss["hits"].empty());
    });

    // 6. Legacy books.json written before the fix with uppercase SHA-256 on disk, reopened without new sync write.
    const auto books_file = tmp.path / "search" / "owners" / "deployment-owner-v1" / "search" / "books.json";
    std::ofstream(books_file) << Json{
        {"version", 1},
        {"books", Json::array({
            {
                {"bookId", "legacy-indexed-book"},
                {"editionId", sha_upper},
                {"title", "Legacy Upper Book"},
                {"chapters", Json::array({{{"index", 0}, {"blocks", Json::array({{{"blockId", 1}, {"text", "hello"}}})}}})}
            }
        })}
    }.dump();

    with_search_gateway(tmp.path, [&](const auto& request) {
        check_counts(request, "legacy-indexed-book", 1);
        const auto list = request("GET", "/v1/annotations?bookId=legacy-indexed-book");
        assert(list["annotations"][0]["bookTitle"] == "Legacy Upper Book");
    });

    std::cout << "[PASS] test_s162_sha256_edition_id_case_insensitive_matching\n";
}

void test_s155_synced_annotations_stay_out_of_different_edition() {
    TempDir tmp("s155");
    const std::string sha_a(64, 'a');
    const std::string sha_b(64, 'b');

    auto check_book_scoped_empty = [](const auto& request, const std::string& bid) {
        assert(request("GET", "/v1/annotations?bookId=" + bid)["annotations"].empty());
        assert(request("GET", "/v1/annotations/export?format=json&includeUnresolved=true&bookId=" + bid)["annotations"].empty());
        assert(request("POST", "/v1/search/query", Json{
            {"query", "synced"}, {"scope", "annotations"}, {"bookId", bid}
        }.dump())["hits"].empty());
    };

    with_search_gateway(tmp.path, [&](const auto& request) {
        // 1. Index Edition A under SHA-shaped book ID /{A}.
        request("PUT", "/v1/search/books/" + sha_a, Json{
            {"editionId", sha_a},
            {"title", "Edition A"},
            {"chapters", Json::array({{{"index", 0}, {"blocks", Json::array({{{"blockId", 2}, {"text", "A passage."}}})}}})}
        }.dump());

        // Also index Edition B under an opaque book ID matching Reader locatorJson.pub BEFORE push.
        request("PUT", "/v1/search/books/opaque-pub-1", Json{
            {"editionId", sha_b},
            {"title", "Edition B Opaque"},
            {"chapters", Json::array({{{"index", 0}, {"blocks", Json::array({{{"blockId", 2}, {"text", "B passage."}}})}}})}
        }.dump());

        // 2. Push two Reader annotations for Edition A:
        //    - ann-plain (no locatorJson.pub, falls back to SHA-shaped book ID A)
        //    - ann-pub (locatorJson.pub == "opaque-pub-1", which currently holds Edition B)
        const std::string locator_pub = Json{
            {"v", 1}, {"pub", "opaque-pub-1"}, {"sha", sha_a}, {"href", "ch1.xhtml"}, {"si", 0}, {"bi", 2}
        }.dump();
        request("POST", "/v1/sync/events", Json{
            {"deviceId", "peer"},
            {"deviceLabel", "Peer"},
            {"events", Json::array({
                {
                    {"eventId", "note-plain"},
                    {"entityType", "annotation"},
                    {"syncId", "ann-plain"},
                    {"bookSha256", sha_a},
                    {"editionGroupId", "work:книга том|автор"},
                    {"baseRevision", 0},
                    {"op", "upsert"},
                    {"clientUpdatedAtMs", 1733911200000LL},
                    {"payload", {
                        {"kind", "note"},
                        {"colorHex", "#FDE047"},
                        {"noteText", "A synced note plain."},
                        {"quote", "Quote A"},
                        {"spineIndex", 0},
                        {"blockIndex", 2},
                        {"startOffset", 0},
                        {"endOffset", 5},
                    }},
                },
                {
                    {"eventId", "note-pub"},
                    {"entityType", "annotation"},
                    {"syncId", "ann-pub"},
                    {"bookSha256", sha_a},
                    {"editionGroupId", "work:книга том|автор"},
                    {"baseRevision", 0},
                    {"op", "upsert"},
                    {"clientUpdatedAtMs", 1733911200001LL},
                    {"payload", {
                        {"kind", "note"},
                        {"colorHex", "#FDE047"},
                        {"noteText", "A synced note pub."},
                        {"quote", "Quote Pub"},
                        {"spineIndex", 0},
                        {"blockIndex", 2},
                        {"startOffset", 0},
                        {"endOffset", 5},
                        {"locatorJson", locator_pub},
                    }},
                },
            })}
        }.dump());

        // 3. Replace /{A} with Edition B!
        request("PUT", "/v1/search/books/" + sha_a, Json{
            {"editionId", sha_b},
            {"title", "Edition B"},
            {"chapters", Json::array({{{"index", 0}, {"blocks", Json::array({{{"blockId", 2}, {"text", "B passage."}}})}}})}
        }.dump());

        // Neither /{A} nor /opaque-pub-1 (both serving Edition B) may include Edition A's notes.
        check_book_scoped_empty(request, sha_a);
        check_book_scoped_empty(request, "opaque-pub-1");

        // Unfiltered and editionId=A views still preserve both notes without Edition B's title!
        const auto ed_a = request("GET", "/v1/annotations?editionId=" + sha_a);
        assert(ed_a["annotations"].size() == 2);
        for (const auto& a : ed_a["annotations"]) {
            assert(a["editionId"] == sha_a);
            assert(a["bookTitle"] != "Edition B" && a["bookTitle"] != "Edition B Opaque");
        }
    });

    // 4. Reopen store (restart) and verify exclusion and preservation still hold,
    //    then index exact Edition A under a different book ID and verify exact relink!
    with_search_gateway(tmp.path, [&](const auto& request) {
        check_book_scoped_empty(request, sha_a);
        check_book_scoped_empty(request, "opaque-pub-1");

        const auto ed_a = request("GET", "/v1/annotations?editionId=" + sha_a);
        assert(ed_a["annotations"].size() == 2);

        request("PUT", "/v1/search/books/relinked-a", Json{
            {"editionId", sha_a},
            {"title", "Edition A Relinked"},
            {"chapters", Json::array({{{"index", 0}, {"blocks", Json::array({{{"blockId", 2}, {"text", "A passage."}}})}}})}
        }.dump());

        const auto relinked_list = request("GET", "/v1/annotations?bookId=relinked-a");
        assert(relinked_list["annotations"].size() == 2);
        for (const auto& a : relinked_list["annotations"]) {
            assert(a["bookId"] == "relinked-a");
            assert(a["editionId"] == sha_a);
            assert(a["bookTitle"] == "Edition A Relinked");
        }
        const auto relinked_search = request("POST", "/v1/search/query", Json{
            {"query", "synced"}, {"scope", "annotations"}, {"bookId", "relinked-a"}
        }.dump());
        assert(relinked_search["hits"].size() == 2);
        const auto relinked_export = request(
            "GET", "/v1/annotations/export?format=json&includeUnresolved=true&bookId=relinked-a");
        assert(relinked_export["annotations"].size() == 2);

        // Book IDs serving Edition B still exclude Edition A's notes.
        check_book_scoped_empty(request, sha_a);
        check_book_scoped_empty(request, "opaque-pub-1");
    });

    std::cout << "[PASS] test_s155_synced_annotations_stay_out_of_different_edition\n";
}

void test_s159_synced_paragraph_anchors_separate_from_chapter_ids() {
    TempDir tmp("s159_para_anchors");
    const std::string sha_a = "aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa";
    const std::string sha_b = "bbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbb";

    auto push_note = [](const auto& request, const std::string& sha, const std::string& entity_id,
                        const std::string& event_id, int spine, int block,
                        const std::string& href, const std::string& frag,
                        int start_off, int end_off, const std::string& note) {
        const std::string loc_json = Json{
            {"v", 1}, {"sha", sha}, {"href", href},
            {"si", spine}, {"bi", block}, {"frag", frag}, {"q", "Quote " + frag}
        }.dump();
        const auto resp = request("POST", "/v1/sync/events", Json{
            {"deviceId", "dev-s159"},
            {"events", Json::array({
                {
                    {"eventId", event_id},
                    {"entityType", "annotation"},
                    {"syncId", entity_id},
                    {"baseRevision", 0},
                    {"op", "upsert"},
                    {"clientUpdatedAtMs", 1767225600000LL},
                    {"bookSha256", sha},
                    {"editionGroupId", "work:Test Book|Author"},
                    {"payload", {
                        {"noteText", note},
                        {"quote", "Quote " + frag},
                        {"spineIndex", spine},
                        {"blockIndex", block},
                        {"startOffset", start_off},
                        {"endOffset", end_off},
                        {"locatorJson", loc_json},
                    }},
                },
            })}
        }.dump());
        assert(resp["results"].size() == 1 && resp["results"][0]["status"] == "applied");
    };

    // 1. Index book BEFORE sync, including repeated href across two spine occurrences.
    with_search_gateway(tmp.path, [&](const auto& request) {
        request("PUT", "/v1/search/books/indexed-book", Json{
            {"title", "Test Book"},
            {"editionId", sha_a},
            {"chapters", Json::array({
                {{"index", 0}, {"id", "spine-one"}, {"title", "Chapter One"},
                 {"href", "Text/chapter-one.xhtml"},
                 {"blocks", Json::array({
                     {{"blockId", 2}, {"text", "Passage A"}},
                     {{"blockId", 3}, {"text", "Passage B"}}
                 })}},
                {{"index", 1}, {"id", "spine-two"}, {"title", "Chapter Two"},
                 {"href", "Text/chapter-one.xhtml"},
                 {"blocks", Json::array({
                     {{"blockId", 1}, {"text", "Passage C"}}
                 })}}
            })}
        }.dump());

        push_note(request, sha_a, "ann-a", "ev-a", 0, 2, "Text/chapter-one.xhtml", "para-a", 0, 5, "Repeated needle alpha");
        push_note(request, sha_a, "ann-b", "ev-b", 0, 3, "Text/chapter-one.xhtml", "para-b", 0, 5, "Repeated needle beta");
        push_note(request, sha_a, "ann-c", "ev-c", 1, 1, "Text/chapter-one.xhtml", "para-c", 0, 5, "Repeated needle gamma");

        // Book text search agrees on chapterId.
        const auto book_search = request("POST", "/v1/search/query", Json{
            {"query", "Passage"}, {"scope", "book"}, {"bookId", "indexed-book"}
        }.dump());
        assert(book_search["hits"].size() == 3);
        int spine_one_hits = 0, spine_two_hits = 0;
        for (const auto& h : book_search["hits"]) {
            if (h["chapterIndex"] == 0) { assert(h["chapterId"] == "spine-one"); ++spine_one_hits; }
            if (h["chapterIndex"] == 1) { assert(h["chapterId"] == "spine-two"); ++spine_two_hits; }
        }
        assert(spine_one_hits == 2 && spine_two_hits == 1);

        // Annotation search, list, and JSON export resolve chapterId & chapterTitle, keeping fragment separate.
        const auto ann_search = request("POST", "/v1/search/query", Json{
            {"query", "needle"}, {"scope", "annotations"}, {"bookId", "indexed-book"}
        }.dump());
        assert(ann_search["hits"].size() == 3);
        for (const auto& h : ann_search["hits"]) {
            if (h["id"] == "ann-a") {
                assert(h["chapterId"] == "spine-one" && h["chapterTitle"] == "Chapter One" && h["fragment"] == "para-a");
            } else if (h["id"] == "ann-b") {
                assert(h["chapterId"] == "spine-one" && h["chapterTitle"] == "Chapter One" && h["fragment"] == "para-b");
            } else if (h["id"] == "ann-c") {
                assert(h["chapterId"] == "spine-two" && h["chapterTitle"] == "Chapter Two" && h["fragment"] == "para-c");
            }
        }

        const auto ann_list = request("GET", "/v1/annotations?bookId=indexed-book");
        assert(ann_list["annotations"].size() == 3);
        for (const auto& a : ann_list["annotations"]) {
            if (a["id"] == "ann-a") {
                assert(a["locator"]["chapterId"] == "spine-one");
                assert(a["locator"]["chapterTitle"] == "Chapter One");
                assert(a["locator"]["fragment"] == "para-a");
            } else if (a["id"] == "ann-b") {
                assert(a["locator"]["chapterId"] == "spine-one");
                assert(a["locator"]["chapterTitle"] == "Chapter One");
                assert(a["locator"]["fragment"] == "para-b");
            } else if (a["id"] == "ann-c") {
                assert(a["locator"]["chapterId"] == "spine-two");
                assert(a["locator"]["chapterTitle"] == "Chapter Two");
                assert(a["locator"]["fragment"] == "para-c");
            }
        }

        const auto json_exp = request("GET", "/v1/annotations/export?format=json&bookId=indexed-book");
        assert(json_exp["annotations"].size() == 3);
        for (const auto& a : json_exp["annotations"]) {
            if (a["id"] == "ann-a") assert(a["locator"]["chapterId"] == "spine-one" && a["locator"]["fragment"] == "para-a");
            if (a["id"] == "ann-b") assert(a["locator"]["chapterId"] == "spine-one" && a["locator"]["fragment"] == "para-b");
            if (a["id"] == "ann-c") assert(a["locator"]["chapterId"] == "spine-two" && a["locator"]["fragment"] == "para-c");
        }

        // 2. Sync BEFORE indexing: group by chapter coordinates, preserve fragment as anchor evidence.
        push_note(request, sha_b, "unidx-a", "ev-ub-a", 0, 2, "", "frag-only-a", 0, 0, "Unindexed needle 1");
        push_note(request, sha_b, "unidx-b", "ev-ub-b", 0, 3, "", "frag-only-b", 0, 0, "Unindexed needle 2");
        push_note(request, sha_b, "unidx-c", "ev-ub-c", 1, 1, "", "frag-only-c", 0, 0, "Unindexed needle 3");

        const Json unidx_list = request("GET", "/v1/annotations?editionId=" + sha_b);
        assert(unidx_list["annotations"].size() == 3);
        for (const Json& a : unidx_list["annotations"]) {
            assert(a["locator"]["chapterId"] == "");
            assert(!a["locator"]["fragment"].get<std::string>().empty());
            assert(a["locator"]["anchorStatus"] == "working");
        }

        const std::string owner_id = unidx_list["ownerId"].get<std::string>();
        // Verify Markdown export headings via LibrarySearchStore directly for both indexed and unindexed books.
        {
            holos::LibrarySearchStore md_store(tmp.path / "search", true);
            holos::AnnotationExportOptions opt_idx;
            opt_idx.format = holos::AnnotationExportFormat::markdown;
            opt_idx.book_id = "indexed-book";
            const auto md = md_store.export_annotations(owner_id, opt_idx).body;
            assert(md.find("## Chapter One\n") != std::string::npos);
            assert(md.find("## Chapter Two\n") != std::string::npos);
            assert(md.find("## para-a") == std::string::npos);
            assert(md.find("## para-b") == std::string::npos);
            assert(md.find("## para-c") == std::string::npos);
            assert(md.find("fragment=para-a") != std::string::npos);
            assert(md.find("fragment=para-b") != std::string::npos);
            assert(md.find("fragment=para-c") != std::string::npos);
            const auto first_h = md.find("## Chapter One\n");
            assert(md.find("## Chapter One\n", first_h + 1) == std::string::npos);

            holos::AnnotationExportOptions opt_unidx;
            opt_unidx.format = holos::AnnotationExportFormat::markdown;
            opt_unidx.edition_id = sha_b;
            const auto unidx_md = md_store.export_annotations(owner_id, opt_unidx).body;
            assert(unidx_md.find("## Chapter 0\n") != std::string::npos);
            assert(unidx_md.find("## Chapter 1\n") != std::string::npos);
            assert(unidx_md.find("## frag-only-a") == std::string::npos);
            assert(unidx_md.find("## frag-only-b") == std::string::npos);
            const auto ch0_pos = unidx_md.find("## Chapter 0\n");
            assert(unidx_md.find("## Chapter 0\n", ch0_pos + 1) == std::string::npos);
        }

        // Index sha_b AFTER sync and confirm chapter metadata resolves.
        request("PUT", "/v1/search/books/indexed-after", Json{
            {"title", "Indexed After"},
            {"editionId", sha_b},
            {"chapters", Json::array({
                {{"index", 0}, {"id", "after-ch0"}, {"title", "After Zero"}, {"href", "ch0.xhtml"},
                 {"blocks", Json::array({{{"blockId", 2}, {"text", "After text"}}})}},
                {{"index", 1}, {"id", "after-ch1"}, {"title", "After One"}, {"href", "ch0.xhtml"},
                 {"blocks", Json::array({{{"blockId", 1}, {"text", "After text 2"}}})}}
            })}
        }.dump());
        const auto after_list = request("GET", "/v1/annotations?bookId=indexed-after");
        assert(after_list["annotations"].size() == 3);
        for (const auto& a : after_list["annotations"]) {
            if (a["id"] == "unidx-a" || a["id"] == "unidx-b") {
                assert(a["locator"]["chapterId"] == "after-ch0");
                assert(a["locator"]["chapterTitle"] == "After Zero");
            } else {
                assert(a["locator"]["chapterId"] == "after-ch1");
                assert(a["locator"]["chapterTitle"] == "After One");
            }
        }

        // Direct API annotation retains its supplied chapter metadata untouched.
        request("PUT", "/v1/annotations/direct-ann-1", Json{
            {"id", "direct-ann-1"},
            {"bookId", "indexed-book"},
            {"editionId", sha_a},
            {"locator", {
                {"chapterIndex", 0}, {"chapterId", "custom-direct-ch"},
                {"chapterTitle", "Direct Title"}, {"blockId", 2},
                {"utf16Start", 0}, {"utf16End", 4}
            }},
            {"quote", "Direct quote"},
            {"note", "Direct note"}
        }.dump());
    });

    // 3. Legacy stored sync projection in annotations.json (chapterId holds fragment, no "fragment" key)
    //    is repaired on load without touching direct API annotations.
    std::filesystem::path ann_path;
    for (const auto& entry : std::filesystem::directory_iterator(tmp.path / "search" / "owners")) {
        const auto candidate = entry.path() / "search" / "annotations.json";
        if (std::filesystem::exists(candidate)) {
            ann_path = candidate;
            break;
        }
    }
    assert(!ann_path.empty());
    {
        std::ifstream ifs(ann_path);
        Json root = Json::parse(ifs);
        bool patched_sync = false;
        for (auto& a : root["annotations"]) {
            if (a["id"] == "ann-a") {
                a["locator"].erase("fragment");
                a["locator"]["chapterId"] = "legacy-para-a";
                a["locator"]["chapterTitle"] = "";
                patched_sync = true;
            }
        }
        assert(patched_sync);
        std::ofstream ofs(ann_path, std::ios::trunc);
        ofs << root.dump(2);
    }

    with_search_gateway(tmp.path, [&](const auto& request) {
        const auto list_after = request("GET", "/v1/annotations?bookId=indexed-book");
        bool saw_legacy_sync = false, saw_direct = false;
        for (const auto& a : list_after["annotations"]) {
            if (a["id"] == "ann-a") {
                assert(a["locator"]["chapterId"] == "spine-one");
                assert(a["locator"]["chapterTitle"] == "Chapter One");
                assert(a["locator"]["fragment"] == "legacy-para-a");
                saw_legacy_sync = true;
            } else if (a["id"] == "direct-ann-1") {
                assert(a["locator"]["chapterId"] == "custom-direct-ch");
                assert(a["locator"]["chapterTitle"] == "Direct Title");
                assert(a["locator"]["fragment"] == "");
                saw_direct = true;
            }
        }
        assert(saw_legacy_sync && saw_direct);
    });

    std::cout << "[PASS] test_s159_synced_paragraph_anchors_separate_from_chapter_ids\n";
}

void test_s160_preserve_first_synced_creation_timestamp() {
    TempDir tmp("s160_created_ts");
    const std::string sha = "cccccccccccccccccccccccccccccccccccccccccccccccccccccccccccccccc";
    constexpr std::int64_t jan1_ms = 1767225600000LL; // 2026-01-01T00:00:00Z
    constexpr std::int64_t jan2_ms = 1767312000000LL; // 2026-01-02T00:00:00Z

    auto push_rev = [&](holos::SyncStore& store, std::string_view owner,
                        const std::string& sync_id, const std::string& event_id,
                        int base_rev, std::int64_t client_ms, const std::string& note) {
        Json ev{
            {"eventId", event_id},
            {"entityType", "annotation"},
            {"syncId", sync_id},
            {"bookSha256", sha},
            {"editionGroupId", "work:Journal Book|Author"},
            {"baseRevision", base_rev},
            {"op", "upsert"},
            {"payload", {
                {"noteText", note},
                {"quote", "Quoted line"},
                {"spineIndex", 0},
                {"blockIndex", 1},
                {"startOffset", 0},
                {"endOffset", 6},
            }},
        };
        if (client_ms > 0) ev["clientUpdatedAtMs"] = client_ms;
        const auto resp = store.push_events(owner, Json{
            {"deviceId", "dev-s160"},
            {"events", Json::array({std::move(ev)})}
        }.dump());
        assert(resp.status == 200);
        const Json body = Json::parse(resp.body_json);
        assert(body["results"][0]["status"] == "applied");
    };

    auto check_dates = [&](const holos::LibrarySearchStore& search, std::string_view owner,
                           const std::string& expected_created, const std::string& expected_updated,
                           const std::string& expected_note) {
        const auto list = search.list_annotations(owner);
        bool found = false;
        for (const auto& r : list) {
            if (r.id == "ann-s160") {
                assert(r.created_at == expected_created);
                assert(r.updated_at == expected_updated);
                assert(r.note == expected_note);
                found = true;
            }
        }
        assert(found);

        holos::AnnotationExportOptions jopt;
        jopt.format = holos::AnnotationExportFormat::json;
        const Json jexp = Json::parse(search.export_annotations(owner, jopt).body);
        bool found_json = false;
        for (const auto& a : jexp["annotations"]) {
            if (a["id"] == "ann-s160") {
                assert(a["createdAt"] == expected_created);
                assert(a["updatedAt"] == expected_updated);
                assert(a["note"] == expected_note);
                found_json = true;
            }
        }
        assert(found_json);

        holos::AnnotationExportOptions mopt;
        mopt.format = holos::AnnotationExportFormat::markdown;
        const auto md = search.export_annotations(owner, mopt).body;
        assert(md.find("- Created: `" + expected_created + "`") != std::string::npos);
        assert(md.find("- Updated: `" + expected_updated + "`") != std::string::npos);
        assert(md.find(expected_note) != std::string::npos);
    };

    // 1. Path A: Incremental projection after each push + direct API annotation + second owner isolation.
    {
        holos::SyncStore sync(tmp.path / "sync");
        holos::LibrarySearchStore search(tmp.path / "search", true);

        // Direct API annotation should stay untouched.
        holos::AnnotationRecord direct;
        direct.id = "direct-s160";
        direct.book_id = "direct-book";
        direct.edition_id = "direct-book";
        direct.locator.chapter_index = 0;
        direct.locator.block_id = 0;
        direct.locator.utf16_start = 0;
        direct.locator.utf16_end = 4;
        direct.quote = "Direct quote";
        direct.note = "Direct note";
        direct.created_at = "2025-05-05T05:05:05Z";
        direct.updated_at = "2025-05-06T06:06:06Z";
        search.upsert_annotation("owner-a", direct);

        push_rev(sync, "owner-a", "ann-s160", "ev-1", 0, jan1_ms, "v1 note");
        search.sync_annotations_from("owner-a", sync);
        push_rev(sync, "owner-a", "ann-s160", "ev-2", 1, jan2_ms, "v2 edited note");
        search.sync_annotations_from("owner-a", sync);

        // Second owner has independent annotation.
        push_rev(sync, "owner-b", "ann-s160", "ev-b1", 0, jan2_ms, "owner-b note");
        search.sync_annotations_from("owner-b", sync);

        check_dates(search, "owner-a", "2026-01-01T00:00:00Z", "2026-01-02T00:00:00Z", "v2 edited note");
        check_dates(search, "owner-b", "2026-01-02T00:00:00Z", "2026-01-02T00:00:00Z", "owner-b note");

        // Direct API annotation preserved.
        const auto list_a = search.list_annotations("owner-a");
        bool saw_direct = false;
        for (const auto& r : list_a) {
            if (r.id == "direct-s160") {
                assert(r.created_at == "2025-05-05T05:05:05Z");
                assert(r.updated_at == "2025-05-06T06:06:06Z");
                saw_direct = true;
            }
        }
        assert(saw_direct);
    }

    // 2. Path B: Fresh search store against the same completed sync journal + restart.
    {
        holos::SyncStore sync(tmp.path / "sync");
        holos::LibrarySearchStore fresh_search(tmp.path / "search_fresh", true);
        fresh_search.sync_annotations_from("owner-a", sync);
        check_dates(fresh_search, "owner-a", "2026-01-01T00:00:00Z", "2026-01-02T00:00:00Z", "v2 edited note");
    }
    // Restart fresh search store and verify persisted createdAt.
    {
        holos::LibrarySearchStore reopened_search(tmp.path / "search_fresh", true);
        check_dates(reopened_search, "owner-a", "2026-01-01T00:00:00Z", "2026-01-02T00:00:00Z", "v2 edited note");
    }

    // 3. Path C: Full rebuild via divergent checkpoint + legacy state.json (no first* fields) + journal rotation!
    {
        TempDir rot_tmp("s160_rot");
        // Small max_snapshot_bytes forces segment rotation between rev 1 and rev 2.
        {
            holos::SyncStore rot_sync(rot_tmp.path / "sync", 8192);
            push_rev(rot_sync, "owner-a", "ann-s160", "ev-r1", 0, jan1_ms, std::string(1000, 'a'));
            // Repeatedly update one filler entity so log.events rotates into a cold segment without bloating entities.
            for (int i = 0; i < 12; ++i) {
                push_rev(rot_sync, "owner-a", "filler-0",
                         "ev-fill-" + std::to_string(i), i, jan1_ms + i * 1000, std::string(800, 'f'));
            }
            push_rev(rot_sync, "owner-a", "ann-s160", "ev-r2", 1, jan2_ms, "v2 rotated edited note");
        }
        // Strip firstClientUpdatedAtMs / firstServerReceivedAtMs to simulate legacy state.json.
        const auto state_path = rot_tmp.path / "sync" / "owners" / "owner-a" / "sync" / "state.json";
        {
            std::ifstream ifs(state_path);
            Json st = Json::parse(ifs);
            assert(st.contains("segments") && !st["segments"].empty());
            for (auto& [k, ent] : st["entities"].items()) {
                ent.erase("firstClientUpdatedAtMs");
                ent.erase("firstServerReceivedAtMs");
            }
            std::ofstream ofs(state_path, std::ios::trunc);
            ofs << st.dump();
        }
        // Reopen rotated legacy store and rebuild into a fresh search store.
        holos::SyncStore rot_sync(rot_tmp.path / "sync", 8192);
        holos::LibrarySearchStore rot_search(rot_tmp.path / "search", true);
        rot_search.sync_annotations_from("owner-a", rot_sync);
        check_dates(rot_search, "owner-a", "2026-01-01T00:00:00Z", "2026-01-02T00:00:00Z", "v2 rotated edited note");
    }

    // 4. Device clock skew (journal order wins) & absent clientUpdatedAtMs fallback (original receipt time).
    {
        TempDir skew_tmp("s160_skew");
        holos::SyncStore sync(skew_tmp.path / "sync");
        // Skewed clocks: rev 1 has Jan 2, rev 2 has Jan 1 -> createdAt must stay Jan 2 (first revision).
        push_rev(sync, "owner-a", "ann-skew", "ev-sk1", 0, jan2_ms, "rev1");
        push_rev(sync, "owner-a", "ann-skew", "ev-sk2", 1, jan1_ms, "rev2");

        // Absent client time on rev 1 -> falls back to original serverReceivedAtMs, NOT rev 2 client time.
        push_rev(sync, "owner-a", "ann-noclient", "ev-nc1", 0, 0, "nc rev1");
        const auto snap1 = sync.snapshot_annotations_since("owner-a", std::nullopt);
        std::int64_t orig_receipt_ms = 0;
        for (const auto& item : snap1.items) {
            if (item.sync_id == "ann-noclient") orig_receipt_ms = item.first_server_received_at_ms;
        }
        assert(orig_receipt_ms > 0);
        push_rev(sync, "owner-a", "ann-noclient", "ev-nc2", 1, jan2_ms, "nc rev2");

        holos::LibrarySearchStore search(skew_tmp.path / "search", true);
        search.sync_annotations_from("owner-a", sync);
        const auto list = search.list_annotations("owner-a");
        bool saw_skew = false, saw_nc = false;
        for (const auto& r : list) {
            if (r.id == "ann-skew") {
                assert(r.created_at == "2026-01-02T00:00:00Z");
                assert(r.updated_at == "2026-01-01T00:00:00Z");
                saw_skew = true;
            } else if (r.id == "ann-noclient") {
                assert(r.updated_at == "2026-01-02T00:00:00Z");
                assert(r.created_at != "2026-01-02T00:00:00Z");
                saw_nc = true;
            }
        }
        assert(saw_skew && saw_nc);
    }

    std::cout << "[PASS] test_s160_preserve_first_synced_creation_timestamp\n";
}

void test_s167_deleted_sync_annotation_consistency_across_rebuild() {
    const std::string sha = "dddddddddddddddddddddddddddddddddddddddddddddddddddddddddddddddd";
    const Json upsert_ev{
        {"eventId", "s167-ev-1"},
        {"entityType", "annotation"},
        {"syncId", "s167-ann"},
        {"bookSha256", sha},
        {"editionGroupId", "work:Tombstone Book|Author"},
        {"baseRevision", 0},
        {"op", "upsert"},
        {"clientUpdatedAtMs", 1767225600000LL},
        {"payload", {
            {"noteText", "Deleted note text"},
            {"quote", "Deleted quote text"},
            {"spineIndex", 1},
            {"blockIndex", 2},
            {"startOffset", 0},
            {"endOffset", 4},
        }},
    };
    const Json delete_ev{
        {"eventId", "s167-ev-2"},
        {"entityType", "annotation"},
        {"syncId", "s167-ann"},
        {"bookSha256", sha},
        {"editionGroupId", "work:Tombstone Book|Author"},
        {"baseRevision", 1},
        {"op", "delete"},
        {"clientUpdatedAtMs", 1767312000000LL},
    };
    const Json orphan_delete_ev{
        {"eventId", "s167-ev-orphan"},
        {"entityType", "annotation"},
        {"syncId", "s167-orphan"},
        {"bookSha256", sha},
        {"editionGroupId", "work:Tombstone Book|Author"},
        {"baseRevision", 0},
        {"op", "delete"},
        {"clientUpdatedAtMs", 1767312000000LL},
    };

    auto verify_all_views = [&](const auto& request, bool expect_orphan) {
        // Normal list omits deleted rows.
        const Json normal_list = request("GET", "/v1/annotations");
        assert(normal_list["annotations"].empty());

        // Search returns 0 hits for deleted note/quote text.
        const Json search_res = request("POST", "/v1/search/query", Json{
            {"query", "Deleted"}, {"scope", "annotations"}
        }.dump());
        assert(search_res["hits"].empty());

        // Normal export (includeDeleted=false) omits deleted rows.
        const Json exp_no_del = request(
            "GET", "/v1/annotations/export?format=json&includeDeleted=false&includeUnresolved=true");
        assert(exp_no_del["annotations"].empty());

        // List with includeDeleted=true.
        const Json del_list = request("GET", "/v1/annotations?includeDeleted=true");
        assert(del_list["annotations"].size() == (expect_orphan ? 2u : 1u));
        bool saw_placed = false, saw_orphan = false;
        for (const Json& a : del_list["annotations"]) {
            assert(a["deleted"] == true);
            if (a["id"] == "s167-ann") {
                assert(a["locator"]["anchorStatus"] == "working");
                assert(a["locator"]["chapterIndex"] == 1);
                assert(a["locator"]["blockId"] == 2);
                assert(a["locator"]["utf16Start"] == 0);
                assert(a["locator"]["utf16End"] == 4);
                assert(a["note"] == "Deleted note text");
                assert(a["quote"] == "Deleted quote text");
                saw_placed = true;
            } else if (a["id"] == "s167-orphan") {
                assert(a["locator"]["anchorStatus"] == "unresolved");
                assert(a["locator"]["chapterIndex"] == -1);
                assert(a["locator"]["blockId"] == -1);
                assert(a["note"] == "");
                assert(a["quote"] == "");
                saw_orphan = true;
            }
        }
        assert(saw_placed);
        assert(saw_orphan == expect_orphan);

        // Resolved-only export with includeDeleted=true includes s167-ann and excludes s167-orphan.
        const Json exp_resolved = request(
            "GET", "/v1/annotations/export?format=json&includeDeleted=true&includeUnresolved=false");
        assert(exp_resolved["annotations"].size() == 1);
        const Json& ra = exp_resolved["annotations"][0];
        assert(ra["id"] == "s167-ann");
        assert(ra["deleted"] == true);
        assert(ra["locator"]["anchorStatus"] == "working");
        assert(ra["locator"]["chapterIndex"] == 1);
        assert(ra["locator"]["blockId"] == 2);
        assert(ra["locator"]["utf16Start"] == 0);
        assert(ra["locator"]["utf16End"] == 4);
        assert(ra["note"] == "Deleted note text");
        assert(ra["quote"] == "Deleted quote text");

        // Export with includeDeleted=true & includeUnresolved=true includes both with matching anchorStatus.
        const Json exp_all = request(
            "GET", "/v1/annotations/export?format=json&includeDeleted=true&includeUnresolved=true");
        assert(exp_all["annotations"].size() == (expect_orphan ? 2u : 1u));
        for (const Json& a : exp_all["annotations"]) {
            if (a["id"] == "s167-ann") {
                assert(a["locator"]["anchorStatus"] == "working");
                assert(a["locator"]["chapterIndex"] == 1);
                assert(a["locator"]["blockId"] == 2);
            } else if (a["id"] == "s167-orphan") {
                assert(a["locator"]["anchorStatus"] == "unresolved");
                assert(a["locator"]["chapterIndex"] == -1);
                assert(a["locator"]["blockId"] == -1);
            }
        }
    };

    // Scenario 1: Separate POSTs with existing projection.
    TempDir tmp_sep("s167_sep");
    with_search_gateway(tmp_sep.path, [&](const auto& request) {
        request("POST", "/v1/sync/events", Json{
            {"deviceId", "dev-s167"}, {"events", Json::array({upsert_ev})}
        }.dump());
        const Json live_list = request("GET", "/v1/annotations");
        assert(live_list["annotations"].size() == 1);

        request("POST", "/v1/sync/events", Json{
            {"deviceId", "dev-s167"}, {"events", Json::array({delete_ev, orphan_delete_ev})}
        }.dump());
        verify_all_views(request, true);
    });

    // Scenario 2: Restart with existing projection.
    with_search_gateway(tmp_sep.path, [&](const auto& request) {
        verify_all_views(request, true);
    });

    // Scenario 3: Fresh search directory against the same sync journal.
    std::filesystem::remove_all(tmp_sep.path / "search");
    with_search_gateway(tmp_sep.path, [&](const auto& request) {
        verify_all_views(request, true);
    });

    // Scenario 4: Restart after fresh projection is persisted.
    with_search_gateway(tmp_sep.path, [&](const auto& request) {
        verify_all_views(request, true);
    });

    // Scenario 4b: Legacy state.json without lastLivePayload + fresh search directory (recovers from journal).
    std::filesystem::remove_all(tmp_sep.path / "search");
    for (const auto& entry : std::filesystem::directory_iterator(tmp_sep.path / "sync" / "owners")) {
        const auto st_path = entry.path() / "sync" / "state.json";
        if (!std::filesystem::exists(st_path)) continue;
        std::ifstream ifs(st_path);
        Json st = Json::parse(ifs);
        for (auto& [k, ent] : st["entities"].items()) {
            ent.erase("lastLivePayload");
        }
        std::ofstream ofs(st_path, std::ios::trunc);
        ofs << st.dump();
    }
    with_search_gateway(tmp_sep.path, [&](const auto& request) {
        verify_all_views(request, true);
    });

    // Scenario 5: Both upsert and delete in ONE single POST in a separate empty store.
    TempDir tmp_batch("s167_batch");
    with_search_gateway(tmp_batch.path, [&](const auto& request) {
        request("POST", "/v1/sync/events", Json{
            {"deviceId", "dev-s167"},
            {"events", Json::array({upsert_ev, delete_ev, orphan_delete_ev})}
        }.dump());
        verify_all_views(request, true);
    });

    std::cout << "[PASS] test_s167_deleted_sync_annotation_consistency_across_rebuild\n";
}

void test_s175_preserve_quote_context_and_spine_occurrence_in_json_export() {
    TempDir tmp("s175_locator_export");
    const std::string sha_hex(64, 'a');
    const std::string quote_loc_json = Json{
        {"v", 1},
        {"pub", "pub-s175"},
        {"sha", sha_hex},
        {"href", "Text/ch1.xhtml"},
        {"occ", 0},
        {"b", 2},
        {"u", "utf16"},
        {"s", 14},
        {"e", 28},
        {"q", "Repeated line."},
        {"pre", "A clear lead. "},
        {"suf", " End of this paragraph."},
    }.dump();
    const std::string occ_loc_json = Json{
        {"v", 1},
        {"pub", "pub-s175"},
        {"sha", sha_hex},
        {"href", "Text/chapter.xhtml"},
        {"occ", 1},
        {"b", 0},
        {"u", "utf16"},
        {"s", 0},
        {"e", 11},
        {"q", "Second copy"},
    }.dump();

    auto verify_export = [&](const auto& request) {
        const Json doc = request("GET", "/v1/annotations/export?format=json");
        assert(doc["annotations"].size() >= 3u);
        bool saw_quote = false;
        bool saw_occ = false;
        bool saw_direct = false;
        for (const auto& ann : doc["annotations"]) {
            const std::string id = ann["id"].get<std::string>();
            const auto& loc = ann["locator"];
            if (id == "ann-s175-quote") {
                saw_quote = true;
                assert(loc["chapterHref"] == "Text/ch1.xhtml");
                assert(loc["blockId"] == 2);
                assert(loc["quotePrefix"] == "A clear lead. ");
                assert(loc["quoteSuffix"] == " End of this paragraph.");
                assert(loc["offsetUnit"] == "utf16");
                assert(loc["hrefOccurrence"] == 0);
                assert(loc["readerLocator"]["pre"] == "A clear lead. ");
                assert(loc["readerLocator"]["suf"] == " End of this paragraph.");
                assert(loc["readerLocator"]["sha"] == sha_hex);
                assert(loc["readerLocatorJson"].get<std::string>() == quote_loc_json);
            } else if (id == "ann-s175-occ") {
                saw_occ = true;
                assert(loc["chapterHref"] == "Text/chapter.xhtml");
                assert(loc["chapterIndex"] == 1);
                assert(loc["hrefOccurrence"] == 1);
                assert(loc["readerLocator"]["occ"] == 1);
                assert(loc["readerLocatorJson"].get<std::string>() == occ_loc_json);
            } else if (id == "ann-s175-direct") {
                saw_direct = true;
                assert(!loc.contains("readerLocator"));
                assert(!loc.contains("readerLocatorJson"));
            }
        }
        assert(saw_quote && saw_occ && saw_direct);
    };

    // 1. Initial sync + direct annotation + export before restart
    with_search_gateway(tmp.path, [&](const auto& request) {
        request("POST", "/v1/sync/events", Json{
            {"deviceId", "dev-s175"},
            {"events", Json::array({
                Json{
                    {"eventId", "ev-s175-1"},
                    {"entityType", "annotation"},
                    {"syncId", "ann-s175-quote"},
                    {"editionGroupId", "book-s175"},
                    {"bookSha256", sha_hex},
                    {"baseRevision", 0},
                    {"op", "upsert"},
                    {"clientUpdatedAtMs", 1710000001000LL},
                    {"payload", {
                        {"spineIndex", 0},
                        {"blockIndex", 2},
                        {"startOffset", 14},
                        {"endOffset", 28},
                        {"quote", "Repeated line."},
                        {"noteText", "Quote note"},
                        {"locatorJson", quote_loc_json},
                    }},
                },
                Json{
                    {"eventId", "ev-s175-2"},
                    {"entityType", "annotation"},
                    {"syncId", "ann-s175-occ"},
                    {"editionGroupId", "book-s175"},
                    {"bookSha256", sha_hex},
                    {"baseRevision", 0},
                    {"op", "upsert"},
                    {"clientUpdatedAtMs", 1710000002000LL},
                    {"payload", {
                        {"spineIndex", 1},
                        {"blockIndex", 0},
                        {"startOffset", 0},
                        {"endOffset", 11},
                        {"quote", "Second copy"},
                        {"noteText", "Occ note"},
                        {"locatorJson", occ_loc_json},
                    }},
                },
            })}
        }.dump());
        request("PUT", "/v1/annotations/ann-s175-direct", Json{
            {"bookId", "book-s175"},
            {"editionId", sha_hex},
            {"quote", "Direct quote"},
            {"note", "Direct note"},
            {"locator", {{"chapterIndex", 0}, {"blockId", 0}, {"utf16Start", 0}, {"utf16End", 5}}},
        }.dump());
        verify_export(request);
    });

    // 2. Restart preserves readerLocator evidence from persisted annotations.json
    with_search_gateway(tmp.path, [&](const auto& request) {
        verify_export(request);
    });

    // 3. Simulate pre-v2 projection on disk (strip syncProjectionVersion & readerLocatorJson);
    //    restart must recover readerLocator evidence from the sync journal without a new Reader edit.
    bool stripped_any = false;
    for (const auto& entry : std::filesystem::recursive_directory_iterator(tmp.path / "search")) {
        if (!entry.is_regular_file() || entry.path().filename() != "annotations.json") continue;
        const auto& ann_path = entry.path();
        std::ifstream ifs(ann_path);
        Json persisted = Json::parse(ifs);
        persisted.erase("syncProjectionVersion");
        for (auto& a : persisted["annotations"]) {
            if (a.contains("locator") && a["locator"].is_object()) {
                a["locator"].erase("readerLocatorJson");
            }
        }
        std::ofstream ofs(ann_path, std::ios::trunc);
        ofs << persisted.dump(2);
        stripped_any = true;
    }
    assert(stripped_any);
    with_search_gateway(tmp.path, [&](const auto& request) {
        verify_export(request);
    });

    std::cout << "[PASS] test_s175_preserve_quote_context_and_spine_occurrence_in_json_export\n";
}

void test_s178_reader_locator_unit_exposed_as_offset_unit() {
    TempDir tmp("s178");
    const std::string sha_hex(64, 'c');
    // Production Reader PublicationLocator JSON uses "unit":"utf16_code_unit" with supplementary emoji (UTF-16 start 3, end 17).
    const std::string prod_loc = Json{
        {"v", 1}, {"pub", "book-s178"}, {"sha", sha_hex},
        {"si", 0}, {"href", "ch1.xhtml"}, {"occ", 1}, {"bi", 0},
        {"unit", "utf16_code_unit"}, {"s", 3}, {"e", 17},
        {"q", "Repeated line."}, {"pre", "\xF0\x9F\x99\x82 "}, {"suf", " End of this paragraph."},
    }.dump();

    auto verify = [&](const auto& request) {
        const Json j = request("GET", "/v1/annotations/export?format=json&includeUnresolved=true");
        bool found = false;
        for (const auto& item : j["annotations"]) {
            if (item["id"] == "ann-s178-prod") {
                found = true;
                const auto& loc = item["locator"];
                assert(loc["offsetUnit"] == "utf16_code_unit");
                assert(loc["utf16Start"] == 3);
                assert(loc["utf16End"] == 17);
                assert(loc["hrefOccurrence"] == 1);
                assert(loc["readerLocator"]["unit"] == "utf16_code_unit");
            }
        }
        assert(found);
    };

    with_search_gateway(tmp.path, [&](const auto& request) {
        request("POST", "/v1/sync/events", Json{
            {"deviceId", "dev-s178"}, {"deviceLabel", "Phone"},
            {"events", Json::array({{
                {"eventId", "ev-s178-1"}, {"entityType", "annotation"}, {"syncId", "ann-s178-prod"},
                {"bookSha256", sha_hex}, {"editionGroupId", "work:s178"}, {"baseRevision", 0},
                {"op", "upsert"}, {"clientUpdatedAtMs", 1700000000000LL},
                {"payload", {
                    {"spineIndex", 0}, {"blockIndex", 0}, {"startOffset", 3}, {"endOffset", 17},
                    {"quote", "Repeated line."}, {"noteText", "Emoji offset note"},
                    {"locatorJson", prod_loc},
                }},
            }})}
        }.dump());
        verify(request);
    });
    // Restart must preserve offsetUnit
    with_search_gateway(tmp.path, [&](const auto& request) {
        verify(request);
    });
    std::cout << "[PASS] test_s178_reader_locator_unit_exposed_as_offset_unit\n";
}

void test_s186_preserve_payload_created_at_ms() {
    TempDir tmp("s186_created_at_ms");
    const std::string sha = "dddddddddddddddddddddddddddddddddddddddddddddddddddddddddddddddd";
    constexpr std::int64_t jan1_ms = 1767225600000LL; // 2026-01-01T00:00:00Z
    constexpr std::int64_t jan2_ms = 1767312000000LL; // 2026-01-02T00:00:00Z
    constexpr std::int64_t jan3_ms = 1767398400000LL; // 2026-01-03T00:00:00Z

    auto push_note = [&](holos::SyncStore& store, std::string_view owner,
                         const std::string& sync_id, const std::string& event_id,
                         int base_rev, std::int64_t client_updated_ms,
                         const std::string& note, std::optional<Json> payload_created_at) {
        Json payload{
            {"noteText", note},
            {"quote", "Original passage"},
            {"spineIndex", 0},
            {"blockIndex", 1},
            {"startOffset", 0},
            {"endOffset", 16},
        };
        if (payload_created_at.has_value()) payload["createdAtMs"] = *payload_created_at;
        const auto resp = store.push_events(owner, Json{
            {"deviceId", "dev-s186"},
            {"events", Json::array({{
                {"eventId", event_id},
                {"entityType", "annotation"},
                {"syncId", sync_id},
                {"bookSha256", sha},
                {"editionGroupId", "work:Journal S186|Author"},
                {"baseRevision", base_rev},
                {"op", "upsert"},
                {"clientUpdatedAtMs", client_updated_ms},
                {"payload", std::move(payload)},
            }})}
        }.dump());
        assert(resp.status == 200);
        const Json body = Json::parse(resp.body_json);
        assert(body["results"][0]["status"] == "applied");
    };

    auto assert_dates = [&](const holos::LibrarySearchStore& search, std::string_view owner,
                            const std::string& sync_id,
                            const std::string& expected_created,
                            const std::string& expected_updated) {
        bool found_list = false;
        for (const auto& r : search.list_annotations(owner)) {
            if (r.id == sync_id) {
                assert(r.created_at == expected_created);
                assert(r.updated_at == expected_updated);
                found_list = true;
            }
        }
        assert(found_list);

        holos::AnnotationExportOptions jopt;
        jopt.format = holos::AnnotationExportFormat::json;
        const Json jexp = Json::parse(search.export_annotations(owner, jopt).body);
        bool found_json = false;
        for (const auto& a : jexp["annotations"]) {
            if (a["id"] == sync_id) {
                assert(a["createdAt"] == expected_created);
                assert(a["updatedAt"] == expected_updated);
                found_json = true;
            }
        }
        assert(found_json);

        holos::AnnotationExportOptions mopt;
        mopt.format = holos::AnnotationExportFormat::markdown;
        const auto md = search.export_annotations(owner, mopt).body;
        assert(md.find("- Created: `" + expected_created + "`") != std::string::npos);
        assert(md.find("- Updated: `" + expected_updated + "`") != std::string::npos);
    };

    // 1. One-upsert fixture: created Jan 1, edited offline Jan 2 before first push.
    {
        holos::SyncStore sync(tmp.path / "sync");
        holos::LibrarySearchStore search(tmp.path / "search", true);
        push_note(sync, "owner-a", "ann-s186", "ev-1", 0, jan2_ms, "edited offline", Json(jan1_ms));
        assert(search.sync_annotations_from("owner-a", sync) == 1);
        assert_dates(search, "owner-a", "ann-s186", "2026-01-01T00:00:00Z", "2026-01-02T00:00:00Z");
    }

    // Restart preserves Jan 1 / Jan 2 across list, JSON and Markdown.
    {
        holos::SyncStore sync(tmp.path / "sync");
        holos::LibrarySearchStore search(tmp.path / "search", true);
        assert_dates(search, "owner-a", "ann-s186", "2026-01-01T00:00:00Z", "2026-01-02T00:00:00Z");

        // 2. Subsequent edit (Jan 3) changes only Updated.
        push_note(sync, "owner-a", "ann-s186", "ev-2", 1, jan3_ms, "edited again", Json(jan1_ms));
        assert(search.sync_annotations_from("owner-a", sync) == 1);
        assert_dates(search, "owner-a", "ann-s186", "2026-01-01T00:00:00Z", "2026-01-03T00:00:00Z");
    }

    // Rebuild from scratch retains Jan 1 / Jan 3.
    {
        holos::SyncStore sync(tmp.path / "sync");
        holos::LibrarySearchStore rebuilt(tmp.path / "search_rebuilt", true);
        assert(rebuilt.sync_annotations_from("owner-a", sync) == 1);
        assert_dates(rebuilt, "owner-a", "ann-s186", "2026-01-01T00:00:00Z", "2026-01-03T00:00:00Z");
    }

    // Pre-v3 materialized projection (syncProjectionVersion == 2 with stale createdAt = Jan 2)
    // replays once and repairs createdAt to Jan 1 without modifying SyncStore events.
    {
        std::filesystem::path ann_file;
        for (const auto& entry : std::filesystem::recursive_directory_iterator(tmp.path / "search")) {
            if (entry.is_regular_file() && entry.path().filename() == "annotations.json") {
                ann_file = entry.path();
                break;
            }
        }
        assert(!ann_file.empty());
        Json persisted;
        {
            std::ifstream in(ann_file);
            persisted = Json::parse(in);
        }
        persisted["syncProjectionVersion"] = 2;
        for (auto& aj : persisted["annotations"]) {
            if (aj["id"] == "ann-s186") aj["createdAt"] = "2026-01-02T00:00:00Z";
        }
        {
            std::ofstream out(ann_file);
            out << persisted.dump(2) << "\n";
        }
        holos::SyncStore sync(tmp.path / "sync");
        holos::LibrarySearchStore upgraded(tmp.path / "search", true);
        assert(upgraded.sync_annotations_from("owner-a", sync) == 1);
        assert_dates(upgraded, "owner-a", "ann-s186", "2026-01-01T00:00:00Z", "2026-01-03T00:00:00Z");
        std::ifstream in(ann_file);
        const Json after = Json::parse(in);
        assert(after.at("syncProjectionVersion") == 4);
        const auto pull = sync.pull_events("owner-a", 0, 10);
        assert(pull.status == 200);
        const Json pbody = Json::parse(pull.body_json);
        assert(pbody["events"].size() == 2);
        assert(pbody["events"][0]["eventId"] == "ev-1");
        assert(pbody["events"][1]["eventId"] == "ev-2");
    }

    // 3. Invalid or missing payload.createdAtMs falls back to firstClientUpdatedAtMs (#160).
    {
        TempDir inv_tmp("s186_invalid");
        holos::SyncStore sync(inv_tmp.path / "sync");
        holos::LibrarySearchStore search(inv_tmp.path / "search", true);
        const std::pair<std::string, std::optional<Json>> invalid_cases[] = {
            {"missing", std::nullopt},
            {"zero", Json(0)},
            {"negative", Json(-1000)},
            {"float", Json(1767225600000.5)},
            {"string", Json("1767225600000")},
            {"bool", Json(true)},
            {"null", Json(nullptr)},
            {"year10000", Json(253402300800000LL)},
        };
        for (std::size_t i = 0; i < std::size(invalid_cases); ++i) {
            const std::string sid = "ann-s186-inv-" + invalid_cases[i].first;
            push_note(sync, "owner-a", sid, "ev-inv-" + std::to_string(i), 0, jan2_ms,
                      "invalid " + invalid_cases[i].first, invalid_cases[i].second);
        }
        assert(search.sync_annotations_from("owner-a", sync) == std::size(invalid_cases));
        for (const auto& [label, _] : invalid_cases) {
            const std::string sid = "ann-s186-inv-" + label;
            assert_dates(search, "owner-a", sid, "2026-01-02T00:00:00Z", "2026-01-02T00:00:00Z");
        }
    }

    std::cout << "[PASS] test_s186_preserve_payload_created_at_ms\n";
}

void test_s187_promote_full_locator_quote_for_search_and_export() {
    TempDir tmp("s187_full_quote");
    const std::string sha = "eeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeee";
    const std::string other_sha = "ffffffffffffffffffffffffffffffffffffffffffffffffffffffffffffffff";
    constexpr std::int64_t ts_ms = 1767225600000LL;

    auto make_locator = [&](const std::string& lsha, int si, int bi, int s, int e,
                            const std::string& q, const std::string& unit = "utf16_code_unit") {
        return Json{
            {"v", 1}, {"pub", "pub-s187"}, {"sha", lsha},
            {"si", si}, {"href", "ch1.xhtml"}, {"occ", 0}, {"bi", bi},
            {"unit", unit}, {"s", s}, {"e", e}, {"q", q},
        }.dump();
    };

    auto push_hl = [&](holos::SyncStore& store, const std::string& sync_id, const std::string& event_id,
                       int start, int end, const std::string& preview,
                       const std::optional<std::string>& locator_json,
                       const std::string& note = "") {
        Json payload{
            {"kind", "highlight"}, {"colorHex", "#FDE047"},
            {"noteText", note}, {"quote", preview},
            {"spineIndex", 0}, {"blockIndex", 2},
            {"startOffset", start}, {"endOffset", end},
            {"createdAtMs", ts_ms},
        };
        if (locator_json.has_value()) payload["locatorJson"] = *locator_json;
        const auto resp = store.push_events("owner-a", Json{
            {"deviceId", "dev-s187"},
            {"events", Json::array({{
                {"eventId", event_id}, {"entityType", "annotation"}, {"syncId", sync_id},
                {"bookSha256", sha}, {"editionGroupId", "work:Long Quote|Author"},
                {"baseRevision", 0}, {"op", "upsert"}, {"clientUpdatedAtMs", ts_ms},
                {"payload", std::move(payload)},
            }})}
        }.dump());
        assert(resp.status == 200);
        assert(Json::parse(resp.body_json)["results"][0]["status"] == "applied");
    };

    auto assert_all_four_formats = [&](const holos::LibrarySearchStore& search,
                                       const std::string& sync_id,
                                       const std::string& expected_quote) {
        holos::AnnotationExportOptions jopt;
        jopt.format = holos::AnnotationExportFormat::json;
        const Json jexp = Json::parse(search.export_annotations("owner-a", jopt).body);
        bool found_json = false;
        for (const auto& a : jexp["annotations"]) {
            if (a["id"] == sync_id) {
                assert(a["quote"] == expected_quote);
                found_json = true;
            }
        }
        assert(found_json);

        holos::AnnotationExportOptions mopt;
        mopt.format = holos::AnnotationExportFormat::markdown;
        assert(search.export_annotations("owner-a", mopt).body.find(expected_quote) != std::string::npos);

        holos::AnnotationExportOptions topt;
        topt.format = holos::AnnotationExportFormat::text;
        assert(search.export_annotations("owner-a", topt).body.find(expected_quote) != std::string::npos);

        holos::AnnotationExportOptions hopt;
        hopt.format = holos::AnnotationExportFormat::html;
        assert(search.export_annotations("owner-a", hopt).body.find(expected_quote) != std::string::npos);
    };

    auto search_has = [&](const holos::LibrarySearchStore& search, const std::string& query,
                          const std::string& sync_id) {
        holos::SearchQueryRequest req;
        req.scope = holos::SearchScope::annotations;
        req.query = query;
        const auto res = search.search("owner-a", req);
        for (const auto& h : res.hits) {
            if (h.id == sync_id) return true;
        }
        return false;
    };

    // Build test selections matching ReaderSyncModels.truncateUtf16Safe(value, 512):
    const std::string q512 = std::string(505, 'a') + " quartz"; // 512 UTF-16 units
    const std::string q513 = std::string(506, 'a') + " quartz"; // 513 UTF-16 units
    const std::string q600 = std::string(593, 'b') + " quartz"; // 600 UTF-16 units
    // Surrogate pair (U+1F600, 2 UTF-16 units) spanning cutoff 511/512:
    const std::string sur_prefix(511, 'c');
    const std::string q_surrogate = sur_prefix + "\xF0\x9F\x98\x80" + " quartz"; // 511 + 2 + 7 = 520 UTF-16 units
    const std::string preview_surrogate = sur_prefix; // truncateUtf16Safe backs up to 511

    // Control cases that must NOT promote:
    const std::string q_mismatch_len = std::string(590, 'd') + " obsidian"; // 599 units vs range 600
    const std::string q_mismatch_prev = std::string(593, 'e') + " emerald"; // prefix 'e' != preview 'f'
    const std::string q_mismatch_sha = std::string(593, 'g') + " topaz";
    const std::string q_mismatch_block = std::string(593, 'h') + " garnet";
    const std::string q_mismatch_unit = std::string(593, 'j') + " amber";
    const std::string preview_legacy = std::string(512, 'k');

    {
        holos::SyncStore sync(tmp.path / "sync");
        holos::LibrarySearchStore search(tmp.path / "search", true);
        push_hl(sync, "hl-512", "ev-512", 0, 512, q512, make_locator(sha, 0, 2, 0, 512, q512));
        push_hl(sync, "hl-513", "ev-513", 0, 513, q513.substr(0, 512), make_locator(sha, 0, 2, 0, 513, q513));
        push_hl(sync, "hl-600", "ev-600", 10, 610, q600.substr(0, 512), make_locator(sha, 0, 2, 10, 610, q600));
        push_hl(sync, "hl-sur", "ev-sur", 0, 520, preview_surrogate, make_locator(sha, 0, 2, 0, 520, q_surrogate));
        push_hl(sync, "hl-bad-len", "ev-bl", 0, 600, q_mismatch_len.substr(0, 512), make_locator(sha, 0, 2, 0, 600, q_mismatch_len));
        push_hl(sync, "hl-bad-prev", "ev-bp", 0, 601, std::string(512, 'f'), make_locator(sha, 0, 2, 0, 601, q_mismatch_prev));
        push_hl(sync, "hl-bad-sha", "ev-bs", 0, 599, q_mismatch_sha.substr(0, 512), make_locator(other_sha, 0, 2, 0, 599, q_mismatch_sha));
        push_hl(sync, "hl-bad-bi", "ev-bb", 0, 600, q_mismatch_block.substr(0, 512), make_locator(sha, 0, 9, 0, 600, q_mismatch_block));
        push_hl(sync, "hl-bad-unit", "ev-bu", 0, 599, q_mismatch_unit.substr(0, 512), make_locator(sha, 0, 2, 0, 599, q_mismatch_unit, "utf8_byte"));
        push_hl(sync, "hl-legacy", "ev-leg", 0, 600, preview_legacy, std::nullopt);

        // Also seed a direct record that must stay untouched.
        holos::AnnotationRecord direct;
        direct.id = "direct-s187";
        direct.book_id = sha;
        direct.edition_id = sha;
        direct.quote = "direct-only quote";
        direct.note = "untouched";
        direct.created_at = "2026-01-01T00:00:00Z";
        direct.updated_at = "2026-01-01T00:00:00Z";
        search.upsert_annotation("owner-a", direct);

        assert(search.sync_annotations_from("owner-a", sync) == 10);

        auto verify_store = [&](const holos::LibrarySearchStore& st) {
            assert_all_four_formats(st, "hl-512", q512);
            assert_all_four_formats(st, "hl-513", q513);
            assert_all_four_formats(st, "hl-600", q600);
            assert_all_four_formats(st, "hl-sur", q_surrogate);
            assert_all_four_formats(st, "hl-bad-len", q_mismatch_len.substr(0, 512));
            assert_all_four_formats(st, "hl-bad-prev", std::string(512, 'f'));
            assert_all_four_formats(st, "hl-bad-sha", q_mismatch_sha.substr(0, 512));
            assert_all_four_formats(st, "hl-bad-bi", q_mismatch_block.substr(0, 512));
            assert_all_four_formats(st, "hl-bad-unit", q_mismatch_unit.substr(0, 512));
            assert_all_four_formats(st, "hl-legacy", preview_legacy);
            assert_all_four_formats(st, "direct-s187", "direct-only quote");

            // Search finds quartz beyond 512 without any matching note.
            assert(search_has(st, "quartz", "hl-512"));
            assert(search_has(st, "quartz", "hl-513"));
            assert(search_has(st, "quartz", "hl-600"));
            assert(search_has(st, "quartz", "hl-sur"));
            assert(!search_has(st, "obsidian", "hl-bad-len"));
            assert(!search_has(st, "emerald", "hl-bad-prev"));
            assert(!search_has(st, "topaz", "hl-bad-sha"));
            assert(!search_has(st, "garnet", "hl-bad-bi"));
            assert(!search_has(st, "amber", "hl-bad-unit"));
        };

        verify_store(search);
    }

    // Restart preserves full promoted quotes and search hits.
    {
        holos::LibrarySearchStore restarted(tmp.path / "search", true);
        assert_all_four_formats(restarted, "hl-600", q600);
        assert_all_four_formats(restarted, "hl-sur", q_surrogate);
        assert(search_has(restarted, "quartz", "hl-600"));
        assert(search_has(restarted, "quartz", "hl-sur"));
        assert(!search_has(restarted, "obsidian", "hl-bad-len"));
    }

    // Fresh rebuild from SyncStore retains full promoted quotes and search hits.
    {
        holos::SyncStore sync(tmp.path / "sync");
        holos::LibrarySearchStore rebuilt(tmp.path / "search_rebuilt", true);
        assert(rebuilt.sync_annotations_from("owner-a", sync) == 10);
        assert_all_four_formats(rebuilt, "hl-513", q513);
        assert_all_four_formats(rebuilt, "hl-600", q600);
        assert_all_four_formats(rebuilt, "hl-sur", q_surrogate);
        assert(search_has(rebuilt, "quartz", "hl-513"));
        assert(search_has(rebuilt, "quartz", "hl-600"));
        assert(search_has(rebuilt, "quartz", "hl-sur"));
        assert(!search_has(rebuilt, "emerald", "hl-bad-prev"));
    }

    // Pre-v4 projection (syncProjectionVersion == 3 with truncated quote) replays once and promotes.
    {
        std::filesystem::path ann_file;
        for (const auto& entry : std::filesystem::recursive_directory_iterator(tmp.path / "search")) {
            if (entry.is_regular_file() && entry.path().filename() == "annotations.json") {
                ann_file = entry.path();
                break;
            }
        }
        assert(!ann_file.empty());
        Json persisted;
        {
            std::ifstream in(ann_file);
            persisted = Json::parse(in);
        }
        persisted["syncProjectionVersion"] = 3;
        for (auto& aj : persisted["annotations"]) {
            if (aj["id"] == "hl-600") aj["quote"] = q600.substr(0, 512);
        }
        {
            std::ofstream out(ann_file);
            out << persisted.dump(2) << "\n";
        }
        holos::SyncStore sync(tmp.path / "sync");
        holos::LibrarySearchStore upgraded(tmp.path / "search", true);
        assert(upgraded.sync_annotations_from("owner-a", sync) == 10);
        assert_all_four_formats(upgraded, "hl-600", q600);
        assert(search_has(upgraded, "quartz", "hl-600"));
        std::ifstream in(ann_file);
        assert(Json::parse(in).at("syncProjectionVersion") == 4);
    }

    std::cout << "[PASS] test_s187_promote_full_locator_quote_for_search_and_export\n";
}

void test_s194_soft_hyphen_in_books_and_synced_annotations() {
    const std::string shy = "\xC2\xAD"; // U+00AD
    const std::string word_plain = "бібліотека";
    const std::string word_shy = "бібліо" + shy + "тека";
    const std::string word_hyph = "бібліо-тека";
    const std::string sha = "1941941941941941941941941941941941941941941941941941941941941941";

    auto verify_books = [&](const auto& request) {
        for (bool accent_insensitive : {false, true}) {
            for (const std::string& q : {word_plain, word_shy}) {
                const auto res = request("POST", "/v1/search/query", Json{
                    {"query", q},
                    {"scope", "books"},
                    {"accentInsensitive", accent_insensitive},
                    {"bookId", "shy-demo"},
                }.dump());
                assert(res["hits"].size() == 2);
                bool saw_b0 = false, saw_b1 = false;
                for (const auto& h : res["hits"]) {
                    const int bid = h["blockId"].template get<int>();
                    assert(bid == 0 || bid == 1);
                    if (bid == 0) {
                        assert(h["matchOffsetUtf16"] == 0);
                        assert(h["matchLengthUtf16"] == 11);
                        assert(h["snippet"] == word_shy);
                        saw_b0 = true;
                    } else {
                        assert(h["matchOffsetUtf16"] == 0);
                        assert(h["matchLengthUtf16"] == 10);
                        assert(h["snippet"] == word_plain);
                        saw_b1 = true;
                    }
                }
                assert(saw_b0 && saw_b1);
            }
        }
    };

    // Clean dedicated fixture matching the card (blocks 0, 1, 2) + extra control + reopen + synced highlight.
    TempDir clean_tmp("s194_clean");
    const std::string loc_json = Json{
        {"v", 1}, {"pub", "pub-s194"}, {"sha", sha},
        {"si", 0}, {"href", "ch1.xhtml"}, {"occ", 0}, {"bi", 0},
        {"unit", "utf16_code_unit"}, {"s", 0}, {"e", 11}, {"q", word_shy},
    }.dump();

    with_search_gateway(clean_tmp.path, [&](const auto& request) {
        request("PUT", "/v1/search/books/shy-demo", Json{
            {"title", "Demo"},
            {"chapters", Json::array({{
                {"index", 0},
                {"blocks", Json::array({
                    {{"blockId", 0}, {"text", word_shy}},
                    {{"blockId", 1}, {"text", word_plain}},
                    {{"blockId", 2}, {"text", word_hyph}},
                })},
            }})},
        }.dump());
        verify_books(request);

        // Extra control: consecutive soft hyphens + combining acute stress mark.
        const std::string word_dbl_shy_stress = "бібліо" + shy + shy + "\xCC\x81тека";
        request("PUT", "/v1/search/books/shy-extra", Json{
            {"title", "Extra"},
            {"chapters", Json::array({{
                {"index", 0},
                {"blocks", Json::array({
                    {{"blockId", 0}, {"text", word_dbl_shy_stress}},
                    {{"blockId", 1}, {"text", word_hyph}},
                })},
            }})},
        }.dump());
        const auto rx = request("POST", "/v1/search/query", Json{
            {"query", word_plain},
            {"scope", "books"},
            {"accentInsensitive", true},
            {"bookId", "shy-extra"},
        }.dump());
        assert(rx["hits"].size() == 1);
        assert(rx["hits"][0]["blockId"] == 0);
        assert(rx["hits"][0]["matchOffsetUtf16"] == 0);
        assert(rx["hits"][0]["matchLengthUtf16"] == 13);

        // Push synced highlight containing U+00AD and verify annotation-scope search + unchanged quote/locator.
        request("POST", "/v1/sync/events", Json{
            {"deviceId", "dev-s194"},
            {"deviceLabel", "Phone"},
            {"events", Json::array({{
                {"eventId", "ev-s194-1"}, {"entityType", "annotation"}, {"syncId", "ann-s194"},
                {"bookSha256", sha}, {"editionGroupId", "work:shy"}, {"baseRevision", 0},
                {"op", "upsert"}, {"clientUpdatedAtMs", 1767225600000LL},
                {"payload", {
                    {"kind", "highlight"}, {"colorHex", "#FDE047"},
                    {"spineIndex", 0}, {"blockIndex", 0},
                    {"startOffset", 0}, {"endOffset", 11},
                    {"quote", word_shy}, {"noteText", ""},
                    {"locatorJson", loc_json},
                }},
            }})},
        }.dump());

        for (bool accent_insensitive : {false, true}) {
            for (const std::string& q : {word_plain, word_shy}) {
                const auto ares = request("POST", "/v1/search/query", Json{
                    {"query", q},
                    {"scope", "annotations"},
                    {"accentInsensitive", accent_insensitive},
                }.dump());
                assert(ares["hits"].size() == 1);
                assert(ares["hits"][0]["id"] == "ann-s194");
                assert(ares["hits"][0]["matchOffsetUtf16"] == 0);
                assert(ares["hits"][0]["matchLengthUtf16"] == 11);
            }
        }
        const auto exp = request("GET", "/v1/annotations/export?format=json", "");
        bool found = false;
        for (const auto& a : exp["annotations"]) {
            if (a["id"] == "ann-s194") {
                assert(a["quote"] == word_shy);
                assert(a["locator"]["readerLocator"]["q"] == word_shy);
                assert(a["locator"]["utf16Start"] == 0);
                assert(a["locator"]["utf16End"] == 11);
                found = true;
            }
        }
        assert(found);
    });

    // Reopen fresh gateway on the same persisted directory and verify postings rebuilt cleanly.
    with_search_gateway(clean_tmp.path, [&](const auto& request) {
        verify_books(request);
        const auto ares = request("POST", "/v1/search/query", Json{
            {"query", word_plain},
            {"scope", "annotations"},
            {"accentInsensitive", true},
        }.dump());
        assert(ares["hits"].size() == 1);
        assert(ares["hits"][0]["id"] == "ann-s194");
        assert(ares["hits"][0]["matchOffsetUtf16"] == 0);
        assert(ares["hits"][0]["matchLengthUtf16"] == 11);
    });

    std::cout << "[PASS] test_s194_soft_hyphen_in_books_and_synced_annotations\n";
}

void test_s182_preserve_devanagari_nonspacing_vowel_signs() {
    TempDir tmp("s182_devanagari");
    const std::string emoji_prefix = "\xF0\x9F\x99\x82 "; // U+1F642 (2 UTF-16 units) + space (1 unit) = 3
    struct WordCase {
        int id;
        const char* word;
        std::int32_t utf16_len;
    };
    const WordCase words[] = {
        {1, "पुल", 3},
        {2, "पल", 2},
        {3, "फूल", 3},
        {4, "फल", 2},
    };

    with_search_gateway(tmp.path, [&](const auto& request) {
        Json blocks = Json::array();
        for (const auto& w : words) {
            blocks.push_back({{"blockId", w.id}, {"text", emoji_prefix + w.word}});
        }
        // Accent folding controls: cafe/café and замок/за́мок.
        blocks.push_back({{"blockId", 5}, {"text", "caf\xC3\xA9"}});
        blocks.push_back({{"blockId", 6}, {"text", "за\xCC\x81мок"}});

        request("PUT", "/v1/search/books/vowel-sign-fixture", Json{
            {"title", "Vowel sign fixture"},
            {"language", "hi"},
            {"chapters", Json::array({{{"index", 0}, {"blocks", std::move(blocks)}}})},
        }.dump());

        for (const auto& w : words) {
            const std::string ann_id = "ann-s182-" + std::to_string(w.id);
            request("PUT", "/v1/annotations/" + ann_id, Json{
                {"id", ann_id},
                {"bookId", "vowel-sign-fixture"},
                {"editionId", "vowel-sign-fixture"},
                {"bookTitle", "Vowel sign fixture"},
                {"locator", {{"chapterIndex", 0}, {"blockId", w.id}, {"utf16Start", 3}, {"utf16End", 3 + w.utf16_len}}},
                {"note", emoji_prefix + w.word},
                {"quote", ""},
            }.dump());
        }

        for (const bool accent_insensitive : {true, false}) {
            for (const auto& w : words) {
                const std::string expected_snippet = emoji_prefix + w.word;
                const auto br = request("POST", "/v1/search/query", Json{
                    {"query", w.word},
                    {"scope", "book"},
                    {"bookId", "vowel-sign-fixture"},
                    {"accentInsensitive", accent_insensitive},
                }.dump());
                assert(br["hits"].size() == 1);
                assert(br["hits"][0]["blockId"] == w.id);
                assert(br["hits"][0]["matchOffsetUtf16"] == 3);
                assert(br["hits"][0]["matchLengthUtf16"] == w.utf16_len);
                assert(br["hits"][0]["snippet"] == expected_snippet);

                const auto ar = request("POST", "/v1/search/query", Json{
                    {"query", w.word},
                    {"scope", "annotations"},
                    {"bookId", "vowel-sign-fixture"},
                    {"accentInsensitive", accent_insensitive},
                }.dump());
                assert(ar["hits"].size() == 1);
                assert(ar["hits"][0]["id"] == "ann-s182-" + std::to_string(w.id));
                assert(ar["hits"][0]["matchOffsetUtf16"] == 3);
                assert(ar["hits"][0]["matchLengthUtf16"] == w.utf16_len);
                assert(ar["hits"][0]["snippet"] == expected_snippet);
            }
        }

        // Verify omitted accentInsensitive defaults to true and still distinguishes पुल/पल/फूल/फल.
        for (const auto& w : words) {
            const auto dr = request("POST", "/v1/search/query", Json{
                {"query", w.word},
                {"scope", "book"},
                {"bookId", "vowel-sign-fixture"},
            }.dump());
            assert(dr["hits"].size() == 1);
            assert(dr["hits"][0]["blockId"] == w.id);
        }

        // Latin accent & Ukrainian stress controls stay folded in default mode, distinct in sensitive mode.
        const auto cafe_def = request("POST", "/v1/search/query", Json{
            {"query", "cafe"}, {"scope", "book"}, {"bookId", "vowel-sign-fixture"},
        }.dump());
        assert(cafe_def["hits"].size() == 1 && cafe_def["hits"][0]["blockId"] == 5);
        const auto cafe_sens = request("POST", "/v1/search/query", Json{
            {"query", "cafe"}, {"scope", "book"}, {"bookId", "vowel-sign-fixture"}, {"accentInsensitive", false},
        }.dump());
        assert(cafe_sens["hits"].empty());

        const auto zamok_def = request("POST", "/v1/search/query", Json{
            {"query", "замок"}, {"scope", "book"}, {"bookId", "vowel-sign-fixture"},
        }.dump());
        assert(zamok_def["hits"].size() == 1 && zamok_def["hits"][0]["blockId"] == 6);
        const auto zamok_sens = request("POST", "/v1/search/query", Json{
            {"query", "замок"}, {"scope", "book"}, {"bookId", "vowel-sign-fixture"}, {"accentInsensitive", false},
        }.dump());
        assert(zamok_sens["hits"].empty());
    });

    std::cout << "[PASS] test_s182_preserve_devanagari_nonspacing_vowel_signs\n";
}

} // namespace

int main() {
    ::signal(SIGPIPE, SIG_IGN);
    test_annotation_export_unit();
    test_ukrainian_normalization_and_search();
    test_search_store_lifecycle_timing_and_isolation();
    test_gateway_http_owner_isolation_and_routes();
    test_s135_empty_export_selection_stays_empty();
    test_s134_unplaced_and_missing_locators_stay_unresolved();
    test_s129_search_snippets_aligned_with_match_ranges();
    test_s130_search_store_write_failure_and_generation_consistency();
    test_s128_synced_reader_annotations_available_to_search_and_export();
    test_s138_sync_work_group_metadata();
    test_s139_projection_reconciles_restored_history();
    test_s140_sync_catalog_order();
    test_s146_search_coordinates();
    test_s161_indic_spacing_marks_in_search_tokens();
    test_s170_japanese_kana_voicing_preserved_in_search();
    test_s162_sha256_edition_id_case_insensitive_matching();
    test_s155_synced_annotations_stay_out_of_different_edition();
    test_s159_synced_paragraph_anchors_separate_from_chapter_ids();
    test_s160_preserve_first_synced_creation_timestamp();
    test_s167_deleted_sync_annotation_consistency_across_rebuild();
    test_s175_preserve_quote_context_and_spine_occurrence_in_json_export();
    test_s178_reader_locator_unit_exposed_as_offset_unit();
    test_s186_preserve_payload_created_at_ms();
    test_s187_promote_full_locator_quote_for_search_and_export();
    test_s194_soft_hyphen_in_books_and_synced_annotations();
    test_s182_preserve_devanagari_nonspacing_vowel_signs();
    std::cout << "ALL C13 EXPORT & SEARCH TESTS PASSED\n";
    return 0;
}
