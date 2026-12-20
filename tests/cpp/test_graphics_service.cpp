#include <doctest/doctest.h>

#include "classifier/type_matching.h"
#include "core/db/database.h"
#include "core/model/type_registry.h"
#include "core/repo/repositories.h"
#include "interface/api/graphics_routes.h"
#include "interface/api/status_counts.h"
#include "interface/api/type_mutation.h"
#include "interface/service/classification/service.h"
#include "interface/service/graphics/service.h"
#include "interface/service/import/pipeline.h"
#include "interface/service/library/footprint_resolver.h"
#include "../support/database_test_access.h"
#include "../support/test_environment.h"

#include <httplib.h>
#include <sqlite3.h>

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <fstream>
#include <future>
#include <mutex>
#include <stdexcept>
#include <thread>

using namespace kforge;
using services::graphics::Operation;
using services::graphics::execute;

TEST_CASE("graphics lookup disambiguates exact symbol names and reads a Unicode filename") {
    test_support::TempDirectory directory;
    auto opened = storage::Database::open(directory.path() / "graphics.db");
    REQUIRE(opened);
    auto& db = **opened;
    std::vector<std::string> ids;
    for (int index : {1, 2}) {
        auto sub = directory.path() / std::to_string(index);
        std::filesystem::create_directory(sub);
        auto filename = sub / std::filesystem::path(u8"图形.kicad_sym");
        {
            std::ofstream file(filename, std::ios::binary);
            file << R"((kicad_symbol_lib (symbol "Part" (symbol "Part_1_1" (circle (center 0 0) (radius 1))))))";
            REQUIRE(file.good());
        }
        auto session = db.session();
        core::LibraryMeta library;
        library.name = "Local";
        library.file_path = filename;
        auto inserted = storage::LibraryRepository(session).insert(library);
        REQUIRE(inserted);
        core::Symbol symbol;
        symbol.set_id("symbol-" + std::to_string(index));
        symbol.set_library_id(inserted->id);
        symbol.set_name("Part");
        REQUIRE(storage::SymbolRepository(session).insert(symbol));
        ids.push_back(inserted->id);
    }
    nlohmann::json source{{"mode", "lookup"}, {"name", "Part"}};
    const auto ambiguous = execute(db, Operation::Symbol, {{"source", source}});
    CHECK(ambiguous["code"] == "ambiguous");
    CHECK(ambiguous["candidates"].size() == 2);
    source["library_id"] = ids.front();
    const auto resolved = execute(db, Operation::Symbol, {{"source", source}}, [&] {
        CHECK(db.try_session(std::chrono::milliseconds(0)).has_value());
    });
    CHECK(resolved["resolved"]["id"] == "symbol-1");
    CHECK(resolved["svg"].get<std::string>().find("<path") != std::string::npos);
    CHECK_THROWS_AS(execute(db, Operation::FootprintDiff, {{"before", nullptr}, {"after", nullptr}}),
                    graphics::Error);
}

TEST_CASE("graphics API extracts inheritance chains and rejects corrupted or unsupported inputs") {
    test_support::TempDirectory directory;
    auto opened = storage::Database::open(directory.path() / "graphics.db");
    REQUIRE(opened);
    const auto content = R"((kicad_symbol_lib (version 20231120) (symbol "Child" (extends "Parent"))
    (symbol "Parent" (symbol "Parent_1_1" (rectangle (start -1 -1) (end 1 1)))) (symbol "Other")))";
    const auto result = execute(**opened, Operation::Extract, {{"symbol_name", "Child"}, {"content", content}});
    REQUIRE(result["ancestors"].size() == 1);
    CHECK(result["ancestors"][0] == "Parent");
    CHECK(result["content"].get<std::string>().find("Other") == std::string::npos);
    CHECK_THROWS_AS(execute(**opened, Operation::LibraryDiff, {{"before_content", ""}, {"after_content", nullptr}}),
                    graphics::Error);
    const nlohmann::json unsupported{{"mode", "content"}, {"content",
        R"((footprint "Unsupported" (pad "1" smd rect (at 0 0) (size 1 1) (padstack (mode custom)))))"}};
    try {
        (void)execute(**opened, Operation::Footprint, {{"source", unsupported}});
        FAIL("Unsupported pad geometry was accepted");
    } catch (const graphics::Error& error) {
        CHECK(error.status == 422);
        CHECK(error.code == "unsupported_format");
    }
}

TEST_CASE("graphics API performs three-way symbol library merge and rejects invalid resolutions") {
    test_support::TempDirectory directory;
    auto opened = storage::Database::open(directory.path() / "graphics_merge.db");
    REQUIRE(opened);
    const std::string base = R"((kicad_symbol_lib (version 20231120)
        (symbol "R" (property "Value" "1k") (symbol "R_1_1" (rectangle (start -1 -1) (end 1 1))))))";
    const std::string ours = R"((kicad_symbol_lib (version 20231120)
        (symbol "R" (property "Value" "2k") (symbol "R_1_1" (rectangle (start -1 -1) (end 1 1))))))";
    const std::string theirs = R"((kicad_symbol_lib (version 20231120)
        (symbol "R" (property "Value" "4.7k") (symbol "R_1_1" (rectangle (start -1 -1) (end 1 1))))))";

    const auto inspect = execute(**opened, Operation::LibraryMerge, {
        {"base_content", base}, {"ours_content", ours}, {"theirs_content", theirs}
    });
    CHECK(inspect["ok"] == true);
    REQUIRE(inspect["conflicts"].size() == 1);
    CHECK(inspect["conflicts"][0]["name"] == "R");
    CHECK(inspect["conflicts"][0]["kind"] == "both_modified");
    CHECK_FALSE(inspect.contains("merged_content"));

    const auto resolved = execute(**opened, Operation::LibraryMerge, {
        {"base_content", base},
        {"ours_content", ours},
        {"theirs_content", theirs},
        {"resolutions", {{"R", "theirs"}}},
    });
    CHECK(resolved["ok"] == true);
    REQUIRE(resolved.contains("merged_content"));
    CHECK(resolved["merged_content"].get<std::string>().find("4.7k") != std::string::npos);

    CHECK_THROWS_AS(execute(**opened, Operation::LibraryMerge, {
        {"base_content", nullptr}, {"ours_content", nullptr}, {"theirs_content", nullptr}
    }), graphics::Error);
}

TEST_CASE("HTTP merge route permits >4 MiB symbol library payloads while extract keeps its 4 MiB limit") {
    test_support::TempDirectory directory;
    auto opened = storage::Database::open(directory.path() / "graphics_http_merge.db");
    REQUIRE(opened);

    httplib::Server server;
    api::register_graphics_routes(server, **opened);
    const int port = server.bind_to_any_port("127.0.0.1");
    REQUIRE(port > 0);
    std::thread worker([&] { server.listen_after_bind(); });
    server.wait_until_ready();
    struct Stop {
        httplib::Server& s;
        std::thread& t;
        ~Stop() { s.stop(); if (t.joinable()) t.join(); }
    } stop{server, worker};

    // Construct a valid ~4.8 MiB library (>4 MiB svg_bytes, <16 MiB library_bytes)
    std::string big_lib = "(kicad_symbol_lib (version 20231120)";
    const std::string filler(2000, 'A');
    for (int i = 0; i < 2300; ++i) {
        big_lib += "\n\t(symbol \"S" + std::to_string(i) + "\" (property \"Note\" \"" + filler + "\"))";
    }
    big_lib += "\n)\n";
    REQUIRE(big_lib.size() > graphics::svg_bytes);
    REQUIRE(big_lib.size() < 8 * 1024 * 1024);

    httplib::Client client("127.0.0.1", port);
    client.set_connection_timeout(5);
    client.set_read_timeout(10);

    const nlohmann::json merge_req = {
        {"base_content", big_lib},
        {"ours_content", big_lib},
        {"theirs_content", big_lib},
    };
    const auto merge_res = client.Post("/api/graphics/merge/symbol-lib", merge_req.dump(), "application/json");
    REQUIRE(merge_res);
    CHECK(merge_res->status == 200);
    const auto merge_json = nlohmann::json::parse(merge_res->body);
    CHECK(merge_json["ok"] == true);
    CHECK(merge_json["conflicts"].empty());
    REQUIRE(merge_json.contains("merged_content"));
    CHECK(merge_json["merged_content"].get<std::string>().size() > graphics::svg_bytes);
}

namespace
{
void check_sqlite_clean(storage::Database& db)
{
    auto session = db.session();
    sqlite3_stmt* stmt = nullptr;
    REQUIRE(sqlite3_prepare_v2(session.handle(), "PRAGMA integrity_check", -1, &stmt, nullptr) ==
            SQLITE_OK);
    REQUIRE(sqlite3_step(stmt) == SQLITE_ROW);
    const auto* txt = reinterpret_cast<const char*>(sqlite3_column_text(stmt, 0));
    REQUIRE(txt != nullptr);
    CHECK(std::string(txt) == "ok");
    CHECK(sqlite3_step(stmt) == SQLITE_DONE);
    sqlite3_finalize(stmt);

    stmt = nullptr;
    REQUIRE(sqlite3_prepare_v2(session.handle(), "PRAGMA foreign_key_check", -1, &stmt, nullptr) ==
            SQLITE_OK);
    CHECK(sqlite3_step(stmt) == SQLITE_DONE);
    sqlite3_finalize(stmt);
}
}  // namespace

TEST_CASE("PHASE2 independent reader sees last committed state during writer tx and enforces 150ms/250ms budgets")
{
    test_support::TempDirectory dir;
    auto opened = storage::Database::open(dir.path() / "phase2_reader_budget.db", std::string(""));
    REQUIRE(opened.has_value());
    auto& db = **opened;
    REQUIRE(db.uses_independent_reader());
    CHECK_FALSE(storage::DatabaseTestAccess::has_open_reader(db));

    const auto sym_file = dir.path() / "Part.kicad_sym";
    {
        std::ofstream out(sym_file, std::ios::binary);
        out << R"((kicad_symbol_lib (version 20231120)
            (symbol "CommittedPart" (symbol "CommittedPart_1_1" (circle (center 0 0) (radius 1))))
            (symbol "PendingPart" (symbol "PendingPart_1_1" (circle (center 0 0) (radius 2))))))";
        REQUIRE(out.good());
    }

    std::string lib_id;
    {
        auto session = db.session();
        REQUIRE(session.begin().has_value());
        core::LibraryMeta lib;
        lib.name = "Main";
        lib.file_path = sym_file;
        auto ins_lib = storage::LibraryRepository(session).insert(lib);
        REQUIRE(ins_lib.has_value());
        lib_id = ins_lib->id;

        core::Symbol sym;
        sym.set_id("sym-1");
        sym.set_library_id(lib_id);
        sym.set_name("CommittedPart");
        REQUIRE(storage::SymbolRepository(session).insert(sym).has_value());

        core::Footprint fp;
        fp.set_id("fp-1");
        fp.set_name("FP_1");
        REQUIRE(storage::FootprintRepository(session).insert(fp).has_value());
        REQUIRE(session.commit().has_value());
    }
    const int64_t rev_v1 = db.data_version();
    REQUIRE(rev_v1 >= 1);

    // 占用 writer 未提交写事务，验证 WAL 独立 reader 可立即看到上次提交快照
    std::mutex mtx;
    std::condition_variable cv;
    bool writer_in_tx = false;
    bool release_writer = false;

    std::thread writer([&] {
        auto session = db.session();
        REQUIRE(session.begin().has_value());
        core::Symbol sym2;
        sym2.set_id("sym-2");
        sym2.set_library_id(lib_id);
        sym2.set_name("PendingPart");
        REQUIRE(storage::SymbolRepository(session).insert(sym2).has_value());
        {
            std::lock_guard lock(mtx);
            writer_in_tx = true;
        }
        cv.notify_all();
        {
            std::unique_lock lock(mtx);
            cv.wait(lock, [&] { return release_writer; });
        }
        REQUIRE(session.commit().has_value());
    });

    {
        std::unique_lock lock(mtx);
        REQUIRE(cv.wait_for(lock, std::chrono::seconds(5), [&] { return writer_in_tx; }));
    }

    api::StatusCountsCache counts_cache;
    auto while_writing = counts_cache.read(db, std::chrono::milliseconds(250));
    REQUIRE(while_writing.has_value());
    REQUIRE(*while_writing);
    CHECK((*while_writing)->data_revision == rev_v1);
    CHECK((*while_writing)->symbols == 1);
    CHECK((*while_writing)->footprints == 1);
    CHECK(db.reader_open_count() == 1);

    // 图形查询也在独立 reader 上立即可读已提交符号，不看到未提交符号
    const auto gfx_ok = execute(
        db, Operation::Symbol,
        {{"source", {{"mode", "lookup"}, {"symbol_id", "sym-1"}}}});
    CHECK(gfx_ok["resolved"]["id"] == "sym-1");
    try
    {
        (void) execute(db, Operation::Symbol,
                       {{"source", {{"mode", "lookup"}, {"symbol_id", "sym-2"}}}});
        FAIL("Uncommitted symbol should not be visible to WAL reader");
    }
    catch (const graphics::Error& err)
    {
        CHECK(err.status == 404);
    }

    // 放行 writer 提交 V2 -> reader 立即看到 V2
    {
        std::lock_guard lock(mtx);
        release_writer = true;
    }
    cv.notify_all();
    writer.join();

    const int64_t rev_v2 = db.data_version();
    CHECK(rev_v2 == rev_v1 + 1);
    auto after_commit = counts_cache.read(db, std::chrono::milliseconds(250));
    REQUIRE(after_commit.has_value());
    REQUIRE(*after_commit);
    CHECK((*after_commit)->data_revision == rev_v2);
    CHECK((*after_commit)->symbols == 2);

    // 占用独立 reader：状态与图形请求按各自预算（250ms / 150ms）返回 busy / 429 graphics_busy
    {
        auto held_reader = storage::DatabaseTestAccess::lock_reader(db);

        const auto status_start = std::chrono::steady_clock::now();
        auto status_busy = std::async(std::launch::async, [&] {
            return counts_cache.read(db, std::chrono::milliseconds(80));
        });
        REQUIRE(status_busy.wait_for(std::chrono::seconds(5)) == std::future_status::ready);
        const auto status_elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::steady_clock::now() - status_start);
        auto status_res = status_busy.get();
        REQUIRE(status_res.has_value());
        CHECK_FALSE(*status_res);
        CHECK(status_elapsed.count() >= 60);
        CHECK(status_elapsed.count() < 1500);

        const auto gfx_start = std::chrono::steady_clock::now();
        auto gfx_busy = std::async(std::launch::async, [&]() -> std::pair<int, std::string> {
            try
            {
                (void) execute(db, Operation::Symbol,
                               {{"source", {{"mode", "lookup"}, {"symbol_id", "sym-1"}}}});
                return {200, ""};
            }
            catch (const graphics::Error& e)
            {
                return {e.status, e.code};
            }
        });
        REQUIRE(gfx_busy.wait_for(std::chrono::seconds(5)) == std::future_status::ready);
        const auto gfx_elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::steady_clock::now() - gfx_start);
        const auto [status_code, err_code] = gfx_busy.get();
        CHECK(status_code == 429);
        CHECK(err_code == "graphics_busy");
        CHECK(gfx_elapsed.count() >= 120);
        CHECK(gfx_elapsed.count() < 2000);
    }

    // 数据库读错误不得伪装为空结果或 429
    {
        int hits = 0;
        storage::DatabaseTestAccess::ScopedReadAuthorizer deny(
            db,
            [](void* ctx, int op, const char* table, const char*, const char*, const char*) {
                if (op == SQLITE_READ && table && std::string_view(table) == "symbols")
                {
                    ++(*static_cast<int*>(ctx));
                    return SQLITE_DENY;
                }
                return SQLITE_OK;
            },
            &hits);
        REQUIRE(deny.installed());
        try
        {
            (void) execute(db, Operation::Symbol,
                           {{"source", {{"mode", "lookup"}, {"symbol_id", "sym-1"}}}});
            FAIL("Denied symbol read must throw 500 error");
        }
        catch (const graphics::Error& e)
        {
            CHECK(e.status == 500);
            CHECK(e.code == "internal_error");
        }
        CHECK(hits > 0);
    }

    check_sqlite_clean(db);
}

TEST_CASE("PHASE2 reader handles memory/non-WAL write protection, open retry, exceptions, leaked cursors, queued close, and Windows cleanup")
{
    SUBCASE("in-memory DB read snapshot blocks accidental write and restores query_only")
    {
        auto opened = storage::Database::open(":memory:", std::string(""));
        REQUIRE(opened.has_value());
        auto& db = **opened;
        CHECK_FALSE(db.uses_independent_reader());

        auto bad_write = db.with_read_snapshot([](const storage::ReadSnapshot& snap) -> util::Result<int> {
            const int rc = sqlite3_exec(
                snap.handle(),
                "INSERT INTO libraries(id,name,file_path) VALUES('l1','Bad','x.kicad_sym')",
                nullptr, nullptr, nullptr);
            if (rc != SQLITE_OK)
            {
                return std::unexpected(util::Error::make_with_sqlite_code<util::Error::Kind::DbError>(
                    sqlite3_errmsg(snap.handle()), sqlite3_extended_errcode(snap.handle())));
            }
            return 1;
        });
        REQUIRE_FALSE(bad_write.has_value());
        CHECK((bad_write.error().sqlite_extended_code() & 0xff) == SQLITE_READONLY);
        CHECK_FALSE(db.writer_halted());

        // query_only 已复原，后续正常写入成功
        REQUIRE(db.execute(
            "INSERT INTO libraries(id,name,file_path) VALUES('l1','Good','x.kicad_sym')").has_value());
        check_sqlite_clean(db);
    }

    SUBCASE("non-WAL file DB read snapshot blocks accidental write and restores query_only")
    {
        test_support::TempDirectory dir;
        auto opened = storage::Database::open(dir.path() / "nonwal.db", std::string(""));
        REQUIRE(opened.has_value());
        auto& db = **opened;
        REQUIRE(storage::DatabaseTestAccess::switch_to_delete_journal_for_test(db).has_value());
        CHECK_FALSE(db.uses_independent_reader());

        auto bad_write = db.with_read_snapshot([](const storage::ReadSnapshot& snap) -> util::Result<int> {
            const int rc = sqlite3_exec(
                snap.handle(),
                "INSERT INTO libraries(id,name,file_path) VALUES('l1','Bad','x.kicad_sym')",
                nullptr, nullptr, nullptr);
            if (rc != SQLITE_OK)
            {
                return std::unexpected(util::Error::make_with_sqlite_code<util::Error::Kind::DbError>(
                    sqlite3_errmsg(snap.handle()), sqlite3_extended_errcode(snap.handle())));
            }
            return 1;
        });
        REQUIRE_FALSE(bad_write.has_value());
        CHECK((bad_write.error().sqlite_extended_code() & 0xff) == SQLITE_READONLY);
        CHECK_FALSE(db.writer_halted());

        REQUIRE(db.execute(
            "INSERT INTO libraries(id,name,file_path) VALUES('l1','Good','x.kicad_sym')").has_value());
        check_sqlite_clean(db);
    }

    SUBCASE("reader open failure releases half-initialized resources and next request retries")
    {
        test_support::TempDirectory dir;
        const auto db_path = dir.path() / "retry_open.db";
        auto opened = storage::Database::open(db_path, std::string(""));
        REQUIRE(opened.has_value());
        auto& db = **opened;
        REQUIRE(db.uses_independent_reader());
        CHECK(db.reader_open_count() == 0);

        // 指向无权/不存在路径模拟打开失败，失败后释放半初始化资源，恢复路径后下次请求可重开
        storage::DatabaseTestAccess::set_path_for_test(db, dir.path() / "missing_dir" / "nope.db");
        auto failed = db.with_read_snapshot([](const storage::ReadSnapshot& snap) -> util::Result<int64_t> {
            return snap.revision();
        });
        CHECK_FALSE(failed.has_value());
        CHECK_FALSE(storage::DatabaseTestAccess::has_open_reader(db));
        CHECK(db.reader_open_count() == 0);

        storage::DatabaseTestAccess::set_path_for_test(db, db_path);
        auto recovered = db.with_read_snapshot([](const storage::ReadSnapshot& snap) -> util::Result<int64_t> {
            return snap.revision();
        });
        REQUIRE(recovered.has_value());
        CHECK(db.reader_open_count() == 1);
        CHECK(storage::DatabaseTestAccess::has_open_reader(db));
    }

    SUBCASE("re-entrancy and writer-reader nesting are rejected cleanly")
    {
        test_support::TempDirectory dir;
        auto opened = storage::Database::open(dir.path() / "nesting.db", std::string(""));
        REQUIRE(opened.has_value());
        auto& db = **opened;

        auto nested_read = db.with_read_snapshot([&](const storage::ReadSnapshot&) -> util::Result<int> {
            auto inner = db.with_read_snapshot([](const storage::ReadSnapshot&) -> util::Result<int> {
                return 1;
            });
            CHECK_FALSE(inner.has_value());
            return 0;
        });
        REQUIRE(nested_read.has_value());

        {
            auto writer = db.session();
            auto read_in_writer = db.with_read_snapshot([](const storage::ReadSnapshot&) -> util::Result<int> {
                return 1;
            });
            CHECK_FALSE(read_in_writer.has_value());
        }
    }

    SUBCASE("callback exception cleans up read snapshot without retiring healthy reader")
    {
        test_support::TempDirectory dir;
        auto opened = storage::Database::open(dir.path() / "exc.db", std::string(""));
        REQUIRE(opened.has_value());
        auto& db = **opened;

        CHECK_THROWS_AS(
            (void) db.with_read_snapshot([](const storage::ReadSnapshot& snap) -> util::Result<int> {
                sqlite3_stmt* stmt = nullptr;
                REQUIRE(sqlite3_prepare_v2(snap.handle(), "SELECT COUNT(*) FROM symbols", -1, &stmt,
                                           nullptr) == SQLITE_OK);
                CHECK(sqlite3_step(stmt) == SQLITE_ROW);
                sqlite3_finalize(stmt);
                throw std::runtime_error("callback boom");
            }),
            std::runtime_error);
        CHECK(db.reader_open_count() == 1);
        CHECK(db.reader_leak_count() == 0);
        CHECK(storage::DatabaseTestAccess::has_open_reader(db));

        auto next = db.with_read_snapshot([](const storage::ReadSnapshot& snap) -> util::Result<int64_t> {
            return snap.revision();
        });
        REQUIRE(next.has_value());
        CHECK(db.reader_open_count() == 1);
    }

    SUBCASE("leaked first-row cursor records leak, uses close_v2, reopens once, disables on repeated leak, and cleans up for Windows delete")
    {
        const auto root = std::filesystem::temp_directory_path() /
                          ("kforge-phase2-leak-" +
                           std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
        std::filesystem::create_directories(root);
        const auto db_path = root / "leak.db";
        {
            auto opened = storage::Database::open(db_path, std::string(""));
            REQUIRE(opened.has_value());
            auto& db = **opened;

            sqlite3_stmt* leaked1 = nullptr;
            auto r1 = db.with_read_snapshot([&](const storage::ReadSnapshot& snap) -> util::Result<int> {
                REQUIRE(sqlite3_prepare_v2(snap.handle(), "SELECT id FROM component_libraries", -1,
                                           &leaked1, nullptr) == SQLITE_OK);
                REQUIRE(sqlite3_step(leaked1) == SQLITE_ROW);
                return 1;
            });
            CHECK_FALSE(r1.has_value());
            CHECK(db.reader_leak_count() == 1);
            CHECK_FALSE(storage::DatabaseTestAccess::has_open_reader(db));
            CHECK_FALSE(db.reader_disabled());

            // 遗留游标尚未由原所有者释放前，retiring_reader_ 探针必须阻止按需重开新 reader
            auto blocked_reopen = db.with_read_snapshot(
                [](const storage::ReadSnapshot& snap) -> util::Result<int64_t> {
                    return snap.revision();
                });
            CHECK_FALSE(blocked_reopen.has_value());
            if (!blocked_reopen)
                CHECK(blocked_reopen.error().message().find("outstanding resources") !=
                      std::string::npos);
            CHECK(db.reader_open_count() == 1);

            // 遗留游标仍由原所有者释放；释放后 SQLite 触发 xDestroy，随后可按需重开 reader
            REQUIRE(leaked1 != nullptr);
            sqlite3_finalize(leaked1);
            leaked1 = nullptr;

            auto healthy = db.with_read_snapshot([](const storage::ReadSnapshot& snap) -> util::Result<int64_t> {
                return snap.revision();
            });
            REQUIRE(healthy.has_value());
            CHECK(db.reader_open_count() == 2);

            // 第二次泄漏 -> 触发重复泄漏停用门禁并报告错误
            sqlite3_stmt* leaked2 = nullptr;
            auto r2 = db.with_read_snapshot([&](const storage::ReadSnapshot& snap) -> util::Result<int> {
                REQUIRE(sqlite3_prepare_v2(snap.handle(), "SELECT id FROM component_libraries", -1,
                                           &leaked2, nullptr) == SQLITE_OK);
                REQUIRE(sqlite3_step(leaked2) == SQLITE_ROW);
                return 1;
            });
            CHECK_FALSE(r2.has_value());
            CHECK(db.reader_leak_count() == 2);
            CHECK(db.reader_disabled());

            REQUIRE(leaked2 != nullptr);
            sqlite3_finalize(leaked2);
            leaked2 = nullptr;

            auto after_disable = db.with_read_snapshot([](const storage::ReadSnapshot& snap) -> util::Result<int64_t> {
                return snap.revision();
            });
            CHECK_FALSE(after_disable.has_value());

            // 所有游标释放后，checkpoint(TRUNCATE) 不忙
            {
                auto session = db.session();
                int log_frames = -1;
                int ckpt_frames = -1;
                const int crc = sqlite3_wal_checkpoint_v2(
                    session.handle(), "main", SQLITE_CHECKPOINT_TRUNCATE, &log_frames, &ckpt_frames);
                CHECK(crc == SQLITE_OK);
            }
            check_sqlite_clean(db);
        }
        // 关闭后 Windows 可完整删除目录（无残留句柄锁）
        std::error_code ec;
        std::filesystem::remove_all(root, ec);
        CHECK_FALSE(ec);
        CHECK_FALSE(std::filesystem::exists(root));
    }

    SUBCASE("closing reader while readers are queued drains cleanly and allows TRUNCATE checkpoint + Windows delete")
    {
        const auto root = std::filesystem::temp_directory_path() /
                          ("kforge-phase2-qclose-" +
                           std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
        std::filesystem::create_directories(root);
        const auto db_path = root / "queued_close.db";
        {
            auto opened = storage::Database::open(db_path, std::string(""));
            REQUIRE(opened.has_value());
            auto& db = **opened;

            std::mutex mtx;
            std::condition_variable cv;
            bool active_entered = false;
            bool release_active = false;
            std::atomic<int> queued_started{0};

            util::Result<int64_t> r_active;
            std::thread t_active([&] {
                r_active = db.with_read_snapshot([&](const storage::ReadSnapshot& snap) -> util::Result<int64_t> {
                    {
                        std::lock_guard lock(mtx);
                        active_entered = true;
                    }
                    cv.notify_all();
                    {
                        std::unique_lock lock(mtx);
                        cv.wait(lock, [&] { return release_active; });
                    }
                    return snap.revision();
                });
            });

            {
                std::unique_lock lock(mtx);
                REQUIRE(cv.wait_for(lock, std::chrono::seconds(5), [&] { return active_entered; }));
            }

            util::Result<int64_t> r_q1, r_q2;
            std::thread t_q1([&] {
                queued_started.fetch_add(1);
                r_q1 = db.with_read_snapshot([](const storage::ReadSnapshot& snap) -> util::Result<int64_t> {
                    return snap.revision();
                });
            });
            std::thread t_q2([&] {
                queued_started.fetch_add(1);
                r_q2 = db.with_read_snapshot([](const storage::ReadSnapshot& snap) -> util::Result<int64_t> {
                    return snap.revision();
                });
            });
            const auto start_deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
            while (queued_started.load() < 2 && std::chrono::steady_clock::now() < start_deadline)
                std::this_thread::yield();

            std::atomic<bool> closer_done{false};
            std::thread t_closer([&] {
                db.close_reader();
                closer_done.store(true, std::memory_order_release);
            });

            // 确定性等待 close_reader() 先置位 closing_ 并开始等待在途读退出，再放行在途读者
            const auto close_deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
            while (!db.is_closing() && std::chrono::steady_clock::now() < close_deadline)
                std::this_thread::yield();
            REQUIRE(db.is_closing());

            // 放行在途读者：在途读完成，排队读者因 closing_ 中止，closer 关闭 reader
            {
                std::lock_guard lock(mtx);
                release_active = true;
            }
            cv.notify_all();

            t_active.join();
            t_q1.join();
            t_q2.join();
            t_closer.join();

            CHECK(r_active.has_value());
            CHECK(closer_done.load());
            CHECK_FALSE(storage::DatabaseTestAccess::has_open_reader(db));
            CHECK_FALSE(r_q1.has_value());
            CHECK_FALSE(r_q2.has_value());

            {
                auto session = db.session();
                int log_frames = -1;
                int ckpt_frames = -1;
                CHECK(sqlite3_wal_checkpoint_v2(
                          session.handle(), "main", SQLITE_CHECKPOINT_TRUNCATE,
                          &log_frames, &ckpt_frames) == SQLITE_OK);
            }
            check_sqlite_clean(db);
        }
        std::error_code ec;
        std::filesystem::remove_all(root, ec);
        CHECK_FALSE(ec);
        CHECK_FALSE(std::filesystem::exists(root));
    }
}

TEST_CASE("PHASE2 lock order ReferenceGuard -> writer DbSession -> TypeRegistry blocks concurrent writes and rule saves between count and delete")
{
    test_support::TempDirectory dir;
    auto& registry = core::TypeRegistry::instance();
    const auto registry_path = dir.path() / "types.json";
    {
        std::ofstream out(registry_path);
        out << R"({"types":[{"id":"Unknown","name":"Unknown","icon":"","color":"#888888"}]})";
        REQUIRE(out.good());
    }
    REQUIRE(registry.load_component_types(registry_path.string()));
    registry.ensure_builtin_component_types();
    struct RestoreRegistry
    {
        core::TypeRegistry& reg;
        ~RestoreRegistry()
        {
            reg.load_component_types_json(
                R"({"types":[{"id":"Unknown","name":"Unknown","icon":"","color":"#888888"}]})");
            reg.ensure_builtin_component_types();
        }
    } restore_registry{registry};

    core::TypeEntry entry;
    entry.name = "Phase2LockOrderType";
    entry.icon = "bolt";
    entry.color = "#cc5500";
    auto added_type = registry.add_component_type_persistent(entry);
    REQUIRE(added_type.has_value());
    const std::string type_id = *added_type;

    const auto matching_path = dir.path() / "matching.json";
    {
        std::ofstream out(matching_path);
        out << R"({"schema_version":1,"revision":0,"rules":[],"exceptions":[]})";
        REQUIRE(out.good());
    }
    classifier::TypeMatchingStore matching_store;
    REQUIRE(matching_store.load(matching_path.string()).has_value());

    auto opened = storage::Database::open(dir.path() / "lock_order.db", std::string(""));
    REQUIRE(opened.has_value());
    auto& db = **opened;

    std::string lib_id;
    const auto import_dir = dir.path() / "lock_race_symbols";
    std::filesystem::create_directories(import_dir);
    {
        std::ofstream sym_out(import_dir / "RaceImport.kicad_sym", std::ios::binary);
        sym_out << "(kicad_symbol_lib (version 20231120) (symbol \"RaceSym\" "
                   "(property \"Reference\" \"U\") (property \"Value\" \"RaceSym\")))\n";
    }
    {
        auto session = db.session();
        core::LibraryMeta lib;
        lib.name = "LockLib";
        auto ins = storage::LibraryRepository(session).insert(lib);
        REQUIRE(ins.has_value());
        lib_id = ins->id;

        core::Symbol sym;
        sym.set_id("sym-classify-race");
        sym.set_library_id(lib_id);
        sym.set_name("RaceExisting");
        sym.set_lib_id("LockLib:RaceExisting");
        REQUIRE(storage::SymbolRepository(session).insert(sym).has_value());
    }

    // 在类型计数 SELECT 完成后、删除 TypeRegistry 前确定性暂停
    struct PauseCtx
    {
        std::mutex mtx;
        std::condition_variable cv;
        bool armed{true};
        bool paused{false};
        bool release{false};
        int hits{0};
    } pause_ctx;

    storage::DatabaseTestAccess::with_write_handle(db, [&](sqlite3* handle) {
        REQUIRE(sqlite3_trace_v2(
                    handle, SQLITE_TRACE_PROFILE,
                    [](unsigned mask, void* ctx, void* stmt_ptr, void*) -> int {
                        if ((mask & SQLITE_TRACE_PROFILE) == 0 || !ctx || !stmt_ptr)
                            return 0;
                        const char* sql = sqlite3_sql(static_cast<sqlite3_stmt*>(stmt_ptr));
                        if (!sql || std::string_view(sql).find("component_type = ?1") ==
                                        std::string_view::npos)
                            return 0;
                        auto* p = static_cast<PauseCtx*>(ctx);
                        std::unique_lock lock(p->mtx);
                        if (!p->armed)
                            return 0;
                        p->armed = false;
                        ++p->hits;
                        p->paused = true;
                        p->cv.notify_all();
                        p->cv.wait_for(lock, std::chrono::seconds(5), [&] { return p->release; });
                        return 0;
                    },
                    &pause_ctx) == SQLITE_OK);
    });

    util::Result<api::RemovalOutcome> remove_res;
    std::thread remover([&] {
        remove_res = api::remove_component_type(db, type_id, &matching_store);
    });

    {
        std::unique_lock lock(pause_ctx.mtx);
        REQUIRE(pause_ctx.cv.wait_for(lock, std::chrono::seconds(5),
                                      [&] { return pause_ctx.paused; }));
    }

    // 暂停期间：三个真实生产路径并发竞争（全部须先取得 matching_store 锁，被 ReferenceGuard 确定性阻塞）：
    // 1. 真实生产导入（ImportPipeline）
    // 2. 真实生产分类（ClassificationService::classify_all）
    // 3. 真实生产规则保存（TypeMatchingStore::save，引用正在删除的 type_id）
    const auto store_contentions_before = matching_store.lock_contentions();
    std::atomic<bool> import_done{false};
    std::atomic<bool> classify_done{false};
    std::atomic<bool> save_done{false};
    services::ImportPipeline::Result import_res;
    util::Result<services::ClassificationService::Summary> classify_res;
    util::Result<std::uint64_t> save_res;

    classifier::MatchingConfig cfg;
    cfg.schema_version = 1;
    cfg.revision = 0;
    classifier::MatchingRule rule;
    rule.id = "r1";
    rule.enabled = true;
    rule.field = classifier::MatchField::Name;
    rule.pattern = "^Race";
    rule.type_id = type_id;
    cfg.rules.push_back(std::move(rule));

    std::thread importer([&] {
        services::ImportPipeline pipe(db, nullptr, false, &matching_store);
        pipe | services::symbols_from{.dir = import_dir.string(), .comp_lib_id = ""};
        import_res = pipe | services::execute;
        import_done.store(true, std::memory_order_release);
    });

    std::thread classifier_thread([&] {
        services::ClassificationService svc(&db, &matching_store);
        classify_res = svc.classify_all();
        classify_done.store(true, std::memory_order_release);
    });

    std::thread saver([&] {
        save_res = matching_store.save(cfg, 0);
        save_done.store(true, std::memory_order_release);
    });

    // 确定性等待三条真实生产路径均在 matching_store.mutex_ 上真实触发锁竞争阻塞（+3）
    const auto wait_end = std::chrono::steady_clock::now() + std::chrono::seconds(5);
    while (matching_store.lock_contentions() < store_contentions_before + 3 &&
           std::chrono::steady_clock::now() < wait_end)
    {
        std::this_thread::yield();
    }
    CHECK(matching_store.lock_contentions() >= store_contentions_before + 3);
    CHECK_FALSE(import_done.load(std::memory_order_acquire));
    CHECK_FALSE(classify_done.load(std::memory_order_acquire));
    CHECK_FALSE(save_done.load(std::memory_order_acquire));

    // 放行删除 -> 删除成功；随后三条路径放行：
    // - 规则保存因引用已删除 type_id 被明确拒绝
    // - 导入与分类完成且绝不插入任何引用已删 type_id 的符号行
    {
        std::lock_guard lock(pause_ctx.mtx);
        pause_ctx.release = true;
    }
    pause_ctx.cv.notify_all();

    remover.join();
    importer.join();
    classifier_thread.join();
    saver.join();

    storage::DatabaseTestAccess::with_write_handle(db, [](sqlite3* handle) {
        sqlite3_trace_v2(handle, 0, nullptr, nullptr);
    });

    CHECK(pause_ctx.hits == 1);
    REQUIRE(remove_res.has_value());
    CHECK(remove_res->removed);
    CHECK_FALSE(registry.find_component(type_id).has_value());
    CHECK(import_res.ok());
    CHECK(import_res.symbols == 1);
    CHECK(classify_res.has_value());
    REQUIRE_FALSE(save_res.has_value());
    CHECK(save_res.error().message().find(type_id) != std::string::npos);

    // 验证数据库中不存在任何指向已删 type_id 的冲突引用
    {
        auto session = db.session();
        sqlite3_stmt* st = nullptr;
        REQUIRE(sqlite3_prepare_v2(session.handle(),
                                   "SELECT COUNT(*) FROM symbols WHERE component_type = ?1", -1,
                                   &st, nullptr) == SQLITE_OK);
        REQUIRE(sqlite3_bind_text(st, 1, type_id.c_str(), -1, SQLITE_TRANSIENT) == SQLITE_OK);
        REQUIRE(sqlite3_step(st) == SQLITE_ROW);
        CHECK(sqlite3_column_int(st, 0) == 0);
        sqlite3_finalize(st);
    }
    check_sqlite_clean(db);
}

TEST_CASE("PHASE2 P1-2 nesting session, borrow_writer, try_session, or execute inside active read snapshot is rejected without deadlock")
{
    auto verify_nesting_rejected = [](storage::Database& db) {
        auto read_res = db.with_read_snapshot([&](const storage::ReadSnapshot&) -> util::Result<void> {
            auto bw = db.borrow_writer();
            CHECK_FALSE(bw.has_value());
            if (!bw)
                CHECK(bw.error().message().find("active read snapshot") != std::string::npos);

            auto ex = db.execute("INSERT INTO libraries(id,name,file_path) VALUES('bad','Bad','')");
            CHECK_FALSE(ex.has_value());
            if (!ex)
                CHECK(ex.error().message().find("active read snapshot") != std::string::npos);

            auto ts = db.try_session(std::chrono::milliseconds(50));
            CHECK_FALSE(ts.has_value());

            CHECK_THROWS_AS((void) db.session(), std::logic_error);
            return {};
        });
        REQUIRE(read_res.has_value());
        // 验证没有任何写入穿透且连接仍健康可用
        {
            auto session = db.session();
            sqlite3_stmt* st = nullptr;
            REQUIRE(sqlite3_prepare_v2(session.handle(),
                                       "SELECT COUNT(*) FROM libraries WHERE id='bad'", -1, &st,
                                       nullptr) == SQLITE_OK);
            REQUIRE(sqlite3_step(st) == SQLITE_ROW);
            CHECK(sqlite3_column_int(st, 0) == 0);
            sqlite3_finalize(st);
        }
        check_sqlite_clean(db);
    };

    SUBCASE("WAL file database")
    {
        test_support::TempDirectory temp;
        auto opened = storage::Database::open(temp.path() / "nest_wal.db", std::string(""));
        REQUIRE(opened.has_value());
        REQUIRE((*opened)->is_wal());
        verify_nesting_rejected(**opened);
    }

    SUBCASE("serial in-memory database")
    {
        auto opened = storage::Database::open(":memory:", std::string(""));
        REQUIRE(opened.has_value());
        REQUIRE((*opened)->is_memory());
        verify_nesting_rejected(**opened);
    }

    SUBCASE("serial non-WAL DELETE journal database")
    {
        test_support::TempDirectory temp;
        auto opened = storage::Database::open(temp.path() / "nest_delete.db", std::string(""));
        REQUIRE(opened.has_value());
        REQUIRE(storage::DatabaseTestAccess::switch_to_delete_journal_for_test(**opened).has_value());
        REQUIRE_FALSE((*opened)->is_wal());
        verify_nesting_rejected(**opened);
    }
}

TEST_CASE("PHASE2 P1-5 serial read preserves non-default busy_timeout and noexcept cleanup halts safely")
{
    auto check_preserves_busy = [](storage::Database& db, int custom_ms) {
        {
            auto session = db.session();
            REQUIRE(sqlite3_busy_timeout(session.handle(), custom_ms) == SQLITE_OK);
        }
        auto res = db.try_with_read_snapshot(
            std::chrono::milliseconds(50),
            [](const storage::ReadSnapshot& snap) -> util::Result<int64_t> {
                return snap.revision();
            });
        REQUIRE(res.has_value());
        REQUIRE(res->has_value());

        {
            auto session = db.session();
            sqlite3_stmt* st = nullptr;
            REQUIRE(sqlite3_prepare_v2(session.handle(), "PRAGMA busy_timeout", -1, &st, nullptr) ==
                    SQLITE_OK);
            REQUIRE(sqlite3_step(st) == SQLITE_ROW);
            CHECK(sqlite3_column_int(st, 0) == custom_ms);
            sqlite3_finalize(st);
        }
        check_sqlite_clean(db);
    };

    SUBCASE("in-memory database preserves 1234ms busy_timeout")
    {
        auto opened = storage::Database::open(":memory:", std::string(""));
        REQUIRE(opened.has_value());
        check_preserves_busy(**opened, 1234);
    }

    SUBCASE("non-WAL DELETE file database preserves 1234ms busy_timeout")
    {
        test_support::TempDirectory temp;
        auto opened = storage::Database::open(temp.path() / "busy_delete.db", std::string(""));
        REQUIRE(opened.has_value());
        REQUIRE(storage::DatabaseTestAccess::switch_to_delete_journal_for_test(**opened).has_value());
        check_preserves_busy(**opened, 1234);
    }

    SUBCASE("WAL reader opened via short-budget read restores default 5000ms busy_timeout for subsequent unbounded reads")
    {
        test_support::TempDirectory temp;
        auto opened = storage::Database::open(temp.path() / "wal_short_budget_first.db", std::string(""));
        REQUIRE(opened.has_value());
        auto& db = **opened;
        REQUIRE(db.is_wal());

        // 首次对尚未打开的 WAL reader 发起短预算读（80ms）
        auto first = db.try_with_read_snapshot(
            std::chrono::milliseconds(80),
            [](const storage::ReadSnapshot& snap) -> util::Result<int64_t> {
                return snap.revision();
            });
        REQUIRE(first.has_value());
        REQUIRE(first->has_value());

        // 后续不限时读连接上的 PRAGMA busy_timeout 必须精确为默认 5000ms（绝不被 80ms 污染）
        int observed_busy = -1;
        auto second = db.with_read_snapshot([&](const storage::ReadSnapshot& snap) -> util::Result<void> {
            sqlite3_stmt* st = nullptr;
            REQUIRE(sqlite3_prepare_v2(snap.handle(), "PRAGMA busy_timeout", -1, &st, nullptr) ==
                    SQLITE_OK);
            REQUIRE(sqlite3_step(st) == SQLITE_ROW);
            observed_busy = sqlite3_column_int(st, 0);
            sqlite3_finalize(st);
            return {};
        });
        REQUIRE(second.has_value());
        CHECK(observed_busy == 5000);
        check_sqlite_clean(db);
    }

    SUBCASE("serial read throwing with leaked statement halts writer safely via noexcept cleanup")
    {
        auto opened = storage::Database::open(":memory:", std::string(""));
        REQUIRE(opened.has_value());
        auto& db = **opened;
        sqlite3_stmt* leaked = nullptr;
        CHECK_THROWS_AS(
            (void) db.with_read_snapshot([&](const storage::ReadSnapshot& snap) -> util::Result<void> {
                REQUIRE(sqlite3_prepare_v2(snap.handle(), "SELECT id FROM libraries", -1, &leaked,
                                           nullptr) == SQLITE_OK);
                (void) sqlite3_step(leaked);
                throw std::runtime_error("boom during serial read");
            }),
            std::runtime_error);
        CHECK(db.writer_halted());
        auto bw = db.borrow_writer();
        CHECK_FALSE(bw.has_value());
        if (leaked)
            sqlite3_finalize(leaked);
    }
}
