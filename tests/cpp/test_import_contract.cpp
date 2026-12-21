#include <doctest/doctest.h>

#include "classifier/type_matching.h"
#include "core/db/database.h"
#include "core/repo/repositories.h"
#include "interface/api/import_manager.h"
#include "interface/api/import_orchestrator.h"
#include "interface/api/routes.h"
#include "interface/service/editing/history.h"
#include "interface/service/import/source_path.h"
#include "plugin/task_service.h"
#include "util/config_store.h"
#include "../support/test_environment.h"
#include <httplib.h>

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <fstream>
#include <future>
#include <mutex>
#include <nlohmann/json.hpp>
#include <spdlog/sinks/ostream_sink.h>
#include <sqlite3.h>
#include <sstream>
#include <thread>

using namespace kforge;
namespace fs = std::filesystem;

TEST_CASE("U08PATH source roles distinguish a symbol file from a footprint directory")
{
    test_support::TempDirectory temp;
    const auto file = temp.path() / "Device.KICAD_SYM";
    std::ofstream(file) << "(kicad_symbol_lib (version 20231120))";
    auto symbol = services::validate_library_source_path(file.string(), services::LibrarySourceKind::Symbols);
    REQUIRE(symbol.has_value());
    CHECK(symbol->single_file);
    CHECK(symbol->path == file);
    auto footprint = services::validate_library_source_path(file.string(), services::LibrarySourceKind::Footprints);
    REQUIRE_FALSE(footprint.has_value());
    CHECK(footprint.error().message().find("Symbol path") != std::string::npos);
    CHECK_NOTHROW(nlohmann::json({{"error", footprint.error().message()}}).dump());
    auto directory = services::validate_library_source_path(temp.path().string(), services::LibrarySourceKind::Footprints);
    REQUIRE(directory.has_value());
    CHECK_FALSE(directory->single_file);
}

TEST_CASE("U08PATH configuration permits future roots but imports require existing sources")
{
    test_support::TempDirectory temp;
    for (auto kind : {services::LibrarySourceKind::Symbols, services::LibrarySourceKind::Footprints,
                      services::LibrarySourceKind::Models})
    {
        const auto missing = temp.path() / "not-created";
        CHECK(services::validate_library_source_path(missing.string(), kind, true).has_value());
        CHECK_FALSE(services::validate_library_source_path(missing.string(), kind).has_value());
        CHECK_FALSE(fs::exists(missing));
        CHECK_FALSE(services::validate_library_source_path("", kind, true).has_value());
    }
    const auto future_symbol = temp.path() / "Future.kicad_sym";
    CHECK(services::validate_library_source_path(future_symbol.string(), services::LibrarySourceKind::Symbols, true).has_value());
    CHECK_FALSE(services::validate_library_source_path(future_symbol.string(), services::LibrarySourceKind::Footprints, true).has_value());
    const auto wrong = temp.path() / "text.txt";
    std::ofstream(wrong) << "not a library";
    CHECK_FALSE(services::validate_library_source_path(wrong.string(), services::LibrarySourceKind::Symbols).has_value());
    CHECK_FALSE(services::validate_library_source_path(wrong.string(), services::LibrarySourceKind::Footprints).has_value());
    CHECK_FALSE(services::validate_library_source_path(wrong.string(), services::LibrarySourceKind::Models).has_value());
    for (const auto* extension : {".STEP", ".stp", ".WRL", ".iges", ".IGS", ".kicad_sym", ".kicad_mod"})
    {
        const auto future_model = temp.path() / (std::string("Future") + extension);
        CHECK_FALSE(services::validate_library_source_path(future_model.string(),
                    services::LibrarySourceKind::Models, true).has_value());
    }
    const auto model_directory = temp.path() / "Directory.STEP";
    fs::create_directory(model_directory);
    CHECK(services::validate_library_source_path(model_directory.string(),
                services::LibrarySourceKind::Models).has_value());
}

TEST_CASE("U08ORCH concurrent manual import is rejected without waiting on the database")
{
    using namespace std::chrono_literals;
    test_support::TempDirectory temp;
    auto opened = storage::Database::open(temp.path() / "isolated.db");
    REQUIRE(opened.has_value());
    auto db = std::move(*opened);
    REQUIRE(db->execute("DELETE FROM component_libraries").has_value());
    classifier::TypeMatchingStore matching;
    api::ImportOrchestrator orchestrator(*db, nullptr, &matching);
    std::future<services::ImportPipeline::Result> first;
    std::future<services::ImportPipeline::Result> duplicate;
    bool ready = false;
    services::ImportPipeline::Result duplicate_result;
    {
        auto held = db->session();
        first = std::async(std::launch::async, [&] { return orchestrator.run_now(); });
        const auto deadline = std::chrono::steady_clock::now() + 1s;
        while (!orchestrator.is_running() && std::chrono::steady_clock::now() < deadline)
            std::this_thread::sleep_for(1ms);
        CHECK(orchestrator.is_running());
        duplicate = std::async(std::launch::async, [&] { return orchestrator.run_now(); });
        ready = duplicate.wait_for(200ms) == std::future_status::ready;
        CHECK(ready);
        if (ready) duplicate_result = duplicate.get();
        // Release the held session before joining either future, even on failure.
    }
    CHECK(first.get().ok());
    if (!ready) duplicate_result = duplicate.get();
    CHECK_FALSE(duplicate_result.ok());
    CHECK(duplicate_result.error_count == 1);
    CHECK(orchestrator.import_seq() == 1);
    CHECK_FALSE(orchestrator.is_running());
}

TEST_CASE("U08ORCH identical symbol and footprint file fields cannot bypass validation")
{
    test_support::TempDirectory temp;
    const auto file = temp.path() / "Device.kicad_sym";
    std::ofstream(file) << "(kicad_symbol_lib (version 20231120) (symbol \"R\"))";
    auto opened = storage::Database::open(temp.path() / "isolated.db");
    REQUIRE(opened.has_value());
    auto db = std::move(*opened);
    REQUIRE(db->execute("DELETE FROM component_libraries").has_value());
    {
        auto session = db->session();
        storage::ComponentLibraryRepository::ComponentLibrary lib;
        lib.name = "Incorrect fields";
        lib.symbol_path = file.string();
        lib.footprint_path = file.string();
        REQUIRE(storage::ComponentLibraryRepository(session).insert(lib).has_value());
    }
    classifier::TypeMatchingStore matching;
    api::ImportOrchestrator orchestrator(*db, nullptr, &matching);
    auto result = orchestrator.run_now();
    CHECK_FALSE(result.ok());
    REQUIRE(result.errors.size() == 1);
    CHECK(result.errors[0].find("Footprint path") != std::string::npos);
    CHECK(result.errors[0].find(".kicad_sym") != std::string::npos);
    CHECK(orchestrator.import_seq() == 0);
    CHECK(orchestrator.progress_snapshot().phase == "failed");
    auto session = db->session();
    auto symbols = storage::SymbolRepository(session).find_all();
    REQUIRE(symbols.has_value());
    CHECK(symbols->empty());
}

namespace
{
struct ImportBoundaryFixture
{
    test_support::TempDirectory temp;
    classifier::TypeMatchingStore matching;
    std::unique_ptr<storage::Database> db;
    ImportBoundaryFixture()
    {
        const auto config = temp.path() / "matching.json";
        std::ofstream(config) << R"({"schema_version":1,"revision":0,"rules":[],"exceptions":[]})";
        REQUIRE(matching.load(config.string()).has_value());
        auto opened = storage::Database::open(temp.path() / "test.db");
        REQUIRE(opened.has_value());
        db = std::move(*opened);
        REQUIRE(db->execute("DELETE FROM component_libraries").has_value());
    }
    void write(const fs::path& path, std::string_view contents)
    {
        fs::create_directories(path.parent_path());
        std::ofstream out(path);
        out << contents;
        REQUIRE(out.good());
    }
    services::ImportPipeline pipeline()
    {
        return services::ImportPipeline(*db, nullptr, false, &matching);
    }
};
constexpr std::string_view boundary_symbol =
    R"((kicad_symbol_lib (version 20231120) (symbol "Part" (property "Reference" "R"))))";
}

TEST_CASE_FIXTURE(ImportBoundaryFixture, "U08EDGE nested sources and uppercase suffixes are imported once")
{
    const auto root = temp.path() / "sources";
    write(root / "nested" / "symbols" / "Device.KICAD_SYM", boundary_symbol);
    write(root / "nested" / "Pkg.PRETTY" / "Pad.KICAD_MOD", "(footprint \"Pad\")");
    auto pipe = pipeline();
    auto result = pipe | services::symbols_from{root.string(), ""} | services::execute;
    CHECK(result.ok());
    CHECK(result.symbols == 1);
    CHECK(result.footprints == 1);
    auto session = db->session();
    auto footprints = storage::FootprintRepository(session).find_all();
    REQUIRE(footprints.has_value());
    REQUIRE(footprints->size() == 1);
    CHECK(footprints->front().footprint_lib_name() == "Pkg");
    auto snapshots = storage::ImportedFilesRepository(session).all();
    REQUIRE(snapshots.has_value());
    CHECK(snapshots->size() == 2);
}

TEST_CASE_FIXTURE(ImportBoundaryFixture, "Footprint success details are trace-only and directory totals stay visible")
{
    std::ostringstream output;
    test_support::RestoreDefaultLogger restore;
    auto sink = std::make_shared<spdlog::sinks::ostream_sink_mt>(output);
    auto logger = std::make_shared<spdlog::logger>("footprint-log", sink);
    bool detail = false;
    SUBCASE("normal debug logging") {}
    SUBCASE("explicit trace logging") { detail = true; }
    logger->set_level(detail ? spdlog::level::trace : spdlog::level::debug);
    spdlog::set_default_logger(logger);
    const auto dir = temp.path() / "packages";
    write(dir / "Pad.pretty" / "Pad.kicad_mod", R"((footprint "Pad" (model "Unresolved.step")))");
    auto pipe = pipeline();
    const auto result = pipe | services::footprints_from{dir.string()} | services::execute;
    REQUIRE(result.ok());
    CHECK(result.footprints == 1);
    const auto log = output.str();
    CHECK(log.find("FP DIR:") != std::string::npos);
    CHECK((log.find("FP: Pad.kicad_mod") != std::string::npos) == detail);
    CHECK((log.find("FP 3D: 1 refs") != std::string::npos) == detail);
}

TEST_CASE_FIXTURE(ImportBoundaryFixture, "U08EDGE parse failures are failures and same-mtime repair retries")
{
    const auto root = temp.path() / "sources";
    bool symbols = false;
    SUBCASE("symbol parse failure") { symbols = true; }
    SUBCASE("footprint parse failure") { symbols = false; }
    const auto bad = root / (symbols ? "Bad.kicad_sym" : "Bad.kicad_mod");
    write(bad, "(wrong_root)");
    const auto timestamp = fs::last_write_time(bad);
    write(root / (symbols ? "Good.kicad_sym" : "Good.kicad_mod"),
          symbols ? boundary_symbol : "(footprint \"Good\")");
    auto first_pipe = pipeline();
    auto first = first_pipe | services::symbols_from{root.string(), ""} | services::execute;
    CHECK_FALSE(first.ok());
    CHECK(first.error_count == 1);
    CHECK(first.failed_files == 1);
    CHECK(first.skipped == 0);
    CHECK((symbols ? first.symbols : first.footprints) == 1);
    REQUIRE(first.errors.size() == 1);
    CHECK(first.errors.front().find(bad.filename().string()) != std::string::npos);
    write(bad, symbols ? boundary_symbol : "(footprint \"Repaired\")");
    fs::last_write_time(bad, timestamp);
    auto retry_pipe = pipeline();
    auto retry = retry_pipe | services::symbols_from{root.string(), ""} | services::execute;
    CHECK(retry.ok());
    CHECK(retry.failed_files == 0);
    CHECK(retry.skipped == 1);
    CHECK((symbols ? retry.symbols : retry.footprints) == 1);
}

TEST_CASE_FIXTURE(ImportBoundaryFixture, "U08EDGE disappearing source is reported rather than skipped")
{
    const auto root = temp.path() / "sources";
    bool symbols = false;
    SUBCASE("symbol disappears after scan") { symbols = true; }
    SUBCASE("footprint disappears after scan") { symbols = false; }
    const auto file = root / (symbols ? "Gone.kicad_sym" : "Gone.kicad_mod");
    write(file, symbols ? boundary_symbol : "(footprint \"Gone\")");
    auto pipe = pipeline();
    pipe | services::symbols_from{root.string(), ""};
    pipe | services::progress{[&](const std::string& phase, int completed, int)
    {
        if (completed == 0 && phase == (symbols ? "symbols_parse" : "footprints_parse"))
            fs::remove(file);
    }};
    auto result = pipe | services::execute;
    CHECK_FALSE(result.ok());
    CHECK(result.failed_files == 1);
    CHECK(result.error_count == 1);
    CHECK(result.skipped == 0);
}

TEST_CASE_FIXTURE(ImportBoundaryFixture, "U08EDGE model file root is rejected before any symbol is committed")
{
    const auto symbols = temp.path() / "symbols";
    const auto model_file = temp.path() / "Part.STEP";
    write(symbols / "Part.kicad_sym", boundary_symbol);
    write(model_file, "model");
    auto pipe = pipeline();
    services::ImportPipeline::Result result;
    CHECK_NOTHROW(result = pipe | services::symbols_from{symbols.string(), ""}
                               | services::models_from{model_file.string()} | services::execute);
    CHECK_FALSE(result.ok());
    CHECK(result.error_count == 1);
    CHECK(result.symbols == 0);
    auto session = db->session();
    auto rows = storage::SymbolRepository(session).find_all();
    REQUIRE(rows.has_value());
    CHECK(rows->empty());
}

TEST_CASE_FIXTURE(ImportBoundaryFixture, "U08EDGE model scan disappearance preserves earlier committed counts")
{
    const auto symbols = temp.path() / "symbols";
    const auto models = temp.path() / "models";
    write(symbols / "Part.kicad_sym", boundary_symbol);
    write(models / "nested" / "Part.step", "model");
    bool model_scan = false;
    auto pipe = pipeline();
    pipe | services::symbols_from{symbols.string(), ""} | services::models_from{models.string()};
    pipe | services::progress{[&](const std::string& phase, int completed, int)
    {
        if (phase == "symbols_import" && completed == 1) model_scan = true;
        if (model_scan && phase == "scanning" && completed == 1)
            fs::remove_all(models);
    }};
    services::ImportPipeline::Result result;
    CHECK_NOTHROW(result = pipe | services::execute);
    CHECK_FALSE(result.ok());
    CHECK(result.error_count >= 1);
    CHECK(result.symbols == 1);
    CHECK(result.models_3d == 0);
}

TEST_CASE("Default component library initialization handles missing KiCad, legacy locked rows, and partial UTF-8 share dirs")
{
    test_support::TempDirectory temp;
    const auto db_path = temp.path() / "default-lib.db";

    auto find_default = [](storage::Database& database) -> std::optional<storage::ComponentLibraryRepository::ComponentLibrary>
    {
        auto session = database.session();
        auto libs = storage::ComponentLibraryRepository(session).find_all();
        REQUIRE(libs.has_value());
        for (const auto& lib : *libs)
        {
            if (lib.id == "default")
                return lib;
        }
        return std::nullopt;
    };

    SUBCASE("fresh DB without KiCad keeps default library unlocked and editable")
    {
        auto opened = storage::Database::open(db_path, std::string(""));
        REQUIRE(opened.has_value());
        auto def = find_default(**opened);
        REQUIRE(def.has_value());
        CHECK(def->symbol_path.empty());
        CHECK(def->footprint_path.empty());
        CHECK(def->model_3d_path.empty());
        CHECK_FALSE(def->locked);
        CHECK_FALSE(def->is_protected);
    }

    SUBCASE("reopening legacy DB with empty locked default row unlocks it")
    {
        {
            auto opened = storage::Database::open(db_path, std::string(""));
            REQUIRE(opened.has_value());
            REQUIRE((*opened)->execute(
                "UPDATE component_libraries SET locked=1, protected=1 WHERE id='default'").has_value());
        }
        auto reopened = storage::Database::open(db_path, std::string(""));
        REQUIRE(reopened.has_value());
        auto def = find_default(**reopened);
        REQUIRE(def.has_value());
        CHECK_FALSE(def->locked);
        CHECK_FALSE(def->is_protected);
    }

    SUBCASE("reopening DB with custom non-empty default paths preserves paths and lock flags")
    {
        const std::string custom_sym = (temp.path() / "custom_sym").string();
        {
            auto opened = storage::Database::open(db_path, std::string(""));
            REQUIRE(opened.has_value());
            auto def = find_default(**opened);
            REQUIRE(def.has_value());
            def->symbol_path = custom_sym;
            def->locked = true;
            def->is_protected = false;
            auto session = (*opened)->session();
            storage::ComponentLibraryRepository repo(session);
            REQUIRE(repo.update(*def).has_value());
        }
        auto reopened = storage::Database::open(db_path, std::string(""));
        REQUIRE(reopened.has_value());
        auto def = find_default(**reopened);
        REQUIRE(def.has_value());
        CHECK(def->symbol_path == custom_sym);
        CHECK(def->locked);
        CHECK_FALSE(def->is_protected);
    }

    SUBCASE("reopening empty unlocked default with valid KiCad populates paths, locks, and preserves enabled=0")
    {
        const auto share = temp.path() / "KiCad" / "share" / "kicad";
        fs::create_directories(share / "symbols");
        {
            auto opened = storage::Database::open(db_path, std::string(""));
            REQUIRE(opened.has_value());
            REQUIRE((*opened)->execute("UPDATE component_libraries SET enabled=0 WHERE id='default'").has_value());
        }
        const auto share_u8 = share.generic_u8string();
        const std::string share_utf8(reinterpret_cast<const char*>(share_u8.data()), share_u8.size());
        auto reopened = storage::Database::open(db_path, share_utf8);
        REQUIRE(reopened.has_value());
        auto def = find_default(**reopened);
        REQUIRE(def.has_value());
        CHECK_FALSE(def->symbol_path.empty());
        CHECK(def->footprint_path.empty());
        CHECK(def->model_3d_path.empty());
        CHECK_FALSE(def->enabled);
        CHECK(def->locked);
        CHECK(def->is_protected);
    }

    SUBCASE("Chinese UTF-8 share path without 3dmodels imports cleanly via ImportOrchestrator")
    {
        const auto share = temp.path() / fs::path(u8"中文KiCad") / "share" / "kicad";
        const auto sym_dir = share / "symbols";
        const auto fp_dir = share / "footprints" / "Pkg.pretty";
        fs::create_directories(sym_dir);
        fs::create_directories(fp_dir);
        {
            std::ofstream out(sym_dir / "Device.kicad_sym");
            out << boundary_symbol;
            REQUIRE(out.good());
        }
        {
            std::ofstream out(fp_dir / "Pad.kicad_mod");
            out << "(footprint \"Pad\")";
            REQUIRE(out.good());
        }

        const auto share_u8 = share.generic_u8string();
        const std::string share_utf8(reinterpret_cast<const char*>(share_u8.data()), share_u8.size());
        auto opened = storage::Database::open(db_path, share_utf8);
        REQUIRE(opened.has_value());
        auto def = find_default(**opened);
        REQUIRE(def.has_value());
        CHECK(def->symbol_path == share_utf8 + "/symbols");
        CHECK(def->footprint_path == share_utf8 + "/footprints");
        CHECK(def->model_3d_path.empty());
        CHECK(def->locked);
        CHECK(def->is_protected);

        const auto matching_cfg = temp.path() / "matching.json";
        {
            std::ofstream out(matching_cfg);
            out << R"({"schema_version":1,"revision":0,"rules":[],"exceptions":[]})";
            REQUIRE(out.good());
        }
        classifier::TypeMatchingStore matching;
        REQUIRE(matching.load(matching_cfg.string()).has_value());
        api::ImportOrchestrator orchestrator(**opened, nullptr, &matching);
        const auto res = orchestrator.run_now();
        CHECK(res.ok());
        CHECK(res.symbols == 1);
        CHECK(res.footprints == 1);

        auto session = (*opened)->session();
        auto libs = storage::LibraryRepository(session).find_all();
        REQUIRE(libs.has_value());
        REQUIRE(libs->size() == 1);
        CHECK(libs->front().source_key == storage::existing_source_key(sym_dir / "Device.kicad_sym"));
        CHECK_FALSE(libs->front().source_key.empty());
    }
}

namespace kforge::api
{
struct ImportManagerTestAccess
{
    static void set_restart_hook(ImportManager& mgr, std::function<util::Result<void>()> hook)
    {
        mgr.set_restart_hook(std::move(hook));
    }
    static void set_before_async_start_hook(ImportManager& mgr, std::function<void()> hook)
    {
        mgr.set_before_async_start_hook(std::move(hook));
    }
    static void set_after_reset_readmit_hook(ImportManager& mgr, std::function<void()> hook)
    {
        mgr.set_after_reset_readmit_hook(std::move(hook));
    }
    static void set_default_reset_drain_timeout(ImportManager& mgr,
                                                std::chrono::milliseconds timeout)
    {
        mgr.set_default_reset_drain_timeout(timeout);
    }
};
}  // namespace kforge::api

namespace
{
void check_db_integrity_and_fks(storage::Database& db)
{
    auto session = db.session();
    sqlite3_stmt* stmt = nullptr;
    REQUIRE(sqlite3_prepare_v2(session.handle(), "PRAGMA integrity_check", -1, &stmt, nullptr) ==
            SQLITE_OK);
    REQUIRE(sqlite3_step(stmt) == SQLITE_ROW);
    const auto* txt = reinterpret_cast<const char*>(sqlite3_column_text(stmt, 0));
    CHECK(txt != nullptr);
    if (txt)
        CHECK(std::string(txt) == "ok");
    CHECK(sqlite3_step(stmt) == SQLITE_DONE);
    sqlite3_finalize(stmt);

    stmt = nullptr;
    REQUIRE(sqlite3_prepare_v2(session.handle(), "PRAGMA foreign_key_check", -1, &stmt, nullptr) ==
            SQLITE_OK);
    CHECK(sqlite3_step(stmt) == SQLITE_DONE);
    sqlite3_finalize(stmt);
}

int query_table_count(storage::Database& db, const char* table)
{
    auto session = db.session();
    sqlite3_stmt* stmt = nullptr;
    const std::string sql = std::string("SELECT COUNT(*) FROM ") + table;
    REQUIRE(sqlite3_prepare_v2(session.handle(), sql.c_str(), -1, &stmt, nullptr) == SQLITE_OK);
    REQUIRE(sqlite3_step(stmt) == SQLITE_ROW);
    const int n = sqlite3_column_int(stmt, 0);
    sqlite3_finalize(stmt);
    return n;
}

std::string make_test_symbol_lib(const std::string& sym_name)
{
    return "(kicad_symbol_lib (version 20231120) (generator test)\n"
           "  (symbol \"" + sym_name + "\"\n"
           "    (property \"Reference\" \"U\")\n"
           "    (property \"Value\" \"" + sym_name + "\")\n"
           "    (property \"Footprint\" \"\")\n"
           "    (symbol \"" + sym_name + "_1_1\"\n"
           "      (pin passive line (at 0 0 0) (length 2.54)\n"
           "        (name \"1\") (number \"1\"))\n"
           "    )\n"
           "  )\n"
           ")\n";
}
}  // namespace

TEST_CASE("PHASE2 R4 reset pauses directory import between batches, rejects duplicate reset and new imports, and leaves no stale writeback")
{
    test_support::TempDirectory temp;
    const auto db_path = temp.path() / "phase2_r4_pause.db";
    const auto sym_dir = temp.path() / "dir_symbols";
    fs::create_directories(sym_dir);
    std::ofstream(sym_dir / "A_First.kicad_sym") << make_test_symbol_lib("SymFirst");
    std::ofstream(sym_dir / "B_Second.kicad_sym") << make_test_symbol_lib("SymSecond");

    const auto matching_cfg = temp.path() / "matching.json";
    std::ofstream(matching_cfg) << R"({"schema_version":1,"revision":0,"rules":[],"exceptions":[]})";
    classifier::TypeMatchingStore matching;
    REQUIRE(matching.load(matching_cfg.string()).has_value());

    auto opened = storage::Database::open(db_path, std::string(""));
    REQUIRE(opened.has_value());
    auto& db = **opened;

    // 预置一条操作日志与配置行，验证 reset 保留配置、版本表与操作记录
    REQUIRE(db.execute(
        "INSERT INTO import_operations(id,request_digest,result_json) "
        "VALUES('keep-op-1','digest-1','{\"ok\":true}')").has_value());

    api::ImportManager mgr(db, nullptr, &matching);
    std::mutex barrier_mtx;
    std::condition_variable barrier_cv;
    bool paused_between_batches = false;
    bool release_import = false;

    services::ImportPipeline::Result dir_result;
    std::thread dir_thread([&] {
        dir_result = mgr.import_directory(
            sym_dir.string(),
            services::progress{[&](const std::string& phase, int completed, int total) {
                if (phase == "symbols_import" && completed == 1 && total == 2)
                {
                    std::unique_lock lock(barrier_mtx);
                    paused_between_batches = true;
                    barrier_cv.notify_all();
                    barrier_cv.wait(lock, [&] { return release_import; });
                }
            }});
    });

    {
        std::unique_lock lock(barrier_mtx);
        REQUIRE(barrier_cv.wait_for(lock, std::chrono::seconds(5),
                                    [&] { return paused_between_batches; }));
    }
    REQUIRE(query_table_count(db, "symbols") == 1);

    // 发起 reset（将在排空阶段等待暂停的目录导入退出）
    api::ResetReport reset_report;
    std::thread reset_thread([&] {
        reset_report = mgr.reset_database(api::ResetOptions{.restart_after_reset = false});
    });

    // 确定性等待 reset_thread 进入 reset_in_progress，再发起第二次重复重置与新导入
    const auto wait_deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
    while (!mgr.is_reset_in_progress() && std::chrono::steady_clock::now() < wait_deadline)
        std::this_thread::yield();
    REQUIRE(mgr.is_reset_in_progress());

    const auto dup_report = mgr.reset_database(api::ResetOptions{.restart_after_reset = false});
    REQUIRE(dup_report.rejected);
    CHECK_FALSE(dup_report.cleared);

    // reset 期间新目录导入与手动导入均被拒
    const auto rejected_dir = mgr.import_directory(sym_dir.string());
    CHECK_FALSE(rejected_dir.ok());
    CHECK(rejected_dir.errors.front().find("reset") != std::string::npos);

    const auto rejected_manual = mgr.import_all(api::ImportManager::Options{.force = false});
    CHECK_FALSE(rejected_manual.ok());
    CHECK(rejected_manual.errors.front().find("reset") != std::string::npos);

    // 放行被暂停的目录导入：它观测取消信号退出，不再写回第二批
    {
        std::lock_guard lock(barrier_mtx);
        release_import = true;
    }
    barrier_cv.notify_all();

    dir_thread.join();
    reset_thread.join();

    REQUIRE(reset_report.ok);
    CHECK(reset_report.drained);
    CHECK(reset_report.cleared);
    CHECK(reset_report.vacuum_ok);
    CHECK(reset_report.restart_skipped);

    // 清空后无旧任务回写；配置、版本表与操作记录完好
    CHECK(query_table_count(db, "symbols") == 0);
    CHECK(query_table_count(db, "libraries") == 0);
    CHECK(query_table_count(db, "footprints") == 0);
    CHECK(query_table_count(db, "imported_files") == 0);
    CHECK(query_table_count(db, "component_libraries") == 1);
    CHECK(query_table_count(db, "import_operations") == 1);
    CHECK(query_table_count(db, "kforge_data_revision") == 1);
    CHECK(db.data_version() >= 2);
    check_db_integrity_and_fks(db);

    // 准入恢复：reset 后可再次正常导入
    const auto after_reset = mgr.import_directory(sym_dir.string());
    CHECK(after_reset.ok());
    CHECK(after_reset.symbols == 2);
    CHECK(query_table_count(db, "symbols") == 2);
    check_db_integrity_and_fks(db);
}

TEST_CASE("PHASE2 R4 reset covers undrained timeout, rollback, long WAL reader, active statement, external writer, restart failure, and writer halt")
{
    test_support::TempDirectory temp;
    const auto db_path = temp.path() / "phase2_r4_matrix.db";
    const auto sym_dir = temp.path() / "symbols";
    fs::create_directories(sym_dir);
    std::ofstream(sym_dir / "A.kicad_sym") << make_test_symbol_lib("Alpha");
    std::ofstream(sym_dir / "B.kicad_sym") << make_test_symbol_lib("Beta");

    const auto matching_cfg = temp.path() / "matching.json";
    std::ofstream(matching_cfg) << R"({"schema_version":1,"revision":0,"rules":[],"exceptions":[]})";
    classifier::TypeMatchingStore matching;
    REQUIRE(matching.load(matching_cfg.string()).has_value());

    auto opened = storage::Database::open(db_path, std::string(""));
    REQUIRE(opened.has_value());
    auto& db = **opened;
    api::ImportManager mgr(db, nullptr, &matching);

    auto seed_symbols = [&] {
        const auto res = mgr.import_directory(sym_dir.string());
        REQUIRE(res.ok());
        REQUIRE(query_table_count(db, "symbols") == 2);
    };

    SUBCASE("undrained timeout fails reset without clearing data and restores admission")
    {
        std::mutex mtx;
        std::condition_variable cv;
        bool paused = false;
        bool release = false;
        std::thread dir_thread([&] {
            (void) mgr.import_directory(
                sym_dir.string(),
                services::progress{[&](const std::string& phase, int completed, int total) {
                    if (phase == "symbols_import" && completed == 1 && total == 2)
                    {
                        std::unique_lock lock(mtx);
                        paused = true;
                        cv.notify_all();
                        cv.wait(lock, [&] { return release; });
                    }
                }});
        });
        {
            std::unique_lock lock(mtx);
            REQUIRE(cv.wait_for(lock, std::chrono::seconds(5), [&] { return paused; }));
        }
        const auto report = mgr.reset_database(api::ResetOptions{
            .drain_timeout = std::chrono::milliseconds(40),
            .restart_after_reset = false,
        });
        CHECK_FALSE(report.ok);
        CHECK_FALSE(report.drained);
        CHECK_FALSE(report.cleared);
        CHECK(query_table_count(db, "symbols") == 1);

        {
            std::lock_guard lock(mtx);
            release = true;
        }
        cv.notify_all();
        dir_thread.join();

        // 准入恢复
        const auto ok_reset = mgr.reset_database(api::ResetOptions{.restart_after_reset = false});
        CHECK(ok_reset.ok);
        CHECK(ok_reset.cleared);
        CHECK(query_table_count(db, "symbols") == 0);
        check_db_integrity_and_fks(db);
    }

    SUBCASE("DELETE failure rolls back cleanly without partial clear or restart")
    {
        seed_symbols();
        bool restart_called = false;
        api::ImportManagerTestAccess::set_restart_hook(mgr, [&]() -> util::Result<void> {
            restart_called = true;
            return {};
        });
        {
            auto session = db.session();
            REQUIRE(sqlite3_set_authorizer(
                        session.handle(),
                        [](void*, int op, const char* tbl, const char*, const char*, const char*) {
                            if (op == SQLITE_DELETE && tbl && std::string_view(tbl) == "libraries")
                                return SQLITE_DENY;
                            return SQLITE_OK;
                        },
                        nullptr) == SQLITE_OK);
        }
        const auto report = mgr.reset_database(api::ResetOptions{.restart_after_reset = true});
        {
            auto session = db.session();
            sqlite3_set_authorizer(session.handle(), nullptr, nullptr);
        }
        CHECK_FALSE(report.ok);
        CHECK(report.drained);
        CHECK_FALSE(report.cleared);
        CHECK_FALSE(restart_called);
        // 回滚完整：symbols 与 libraries 都未丢失
        CHECK(query_table_count(db, "symbols") == 2);
        CHECK(query_table_count(db, "libraries") == 2);
        check_db_integrity_and_fks(db);

        // 准入恢复
        api::ImportManagerTestAccess::set_restart_hook(mgr, {});
        const auto after = mgr.reset_database(api::ResetOptions{.restart_after_reset = false});
        CHECK(after.ok);
        CHECK(after.cleared);
    }

    SUBCASE("long WAL reader does not block reset clear or VACUUM")
    {
        seed_symbols();
        sqlite3* wal_reader = nullptr;
        REQUIRE(sqlite3_open_v2(storage::path_to_utf8(db_path).c_str(), &wal_reader,
                                SQLITE_OPEN_READONLY, nullptr) == SQLITE_OK);
        REQUIRE(sqlite3_exec(wal_reader, "BEGIN DEFERRED", nullptr, nullptr, nullptr) == SQLITE_OK);
        sqlite3_stmt* rstmt = nullptr;
        REQUIRE(sqlite3_prepare_v2(wal_reader, "SELECT COUNT(*) FROM symbols", -1, &rstmt,
                                   nullptr) == SQLITE_OK);
        REQUIRE(sqlite3_step(rstmt) == SQLITE_ROW);
        CHECK(sqlite3_column_int(rstmt, 0) == 2);
        sqlite3_finalize(rstmt);

        const auto report = mgr.reset_database(api::ResetOptions{.restart_after_reset = false});
        CHECK(report.ok);
        CHECK(report.cleared);
        CHECK(report.vacuum_ok);

        // 长 WAL 读者仍看到旧快照，直到结束读事务
        rstmt = nullptr;
        REQUIRE(sqlite3_prepare_v2(wal_reader, "SELECT COUNT(*) FROM symbols", -1, &rstmt,
                                   nullptr) == SQLITE_OK);
        REQUIRE(sqlite3_step(rstmt) == SQLITE_ROW);
        CHECK(sqlite3_column_int(rstmt, 0) == 2);
        sqlite3_finalize(rstmt);
        REQUIRE(sqlite3_exec(wal_reader, "END", nullptr, nullptr, nullptr) == SQLITE_OK);
        REQUIRE(sqlite3_close(wal_reader) == SQLITE_OK);

        CHECK(query_table_count(db, "symbols") == 0);
        check_db_integrity_and_fks(db);
    }

    SUBCASE("active statement on writer causes VACUUM maintenance failure while reporting cleared")
    {
        seed_symbols();
        sqlite3_stmt* active_stmt = nullptr;
        {
            auto session = db.session();
            REQUIRE(sqlite3_prepare_v2(session.handle(), "SELECT id FROM component_libraries", -1,
                                       &active_stmt, nullptr) == SQLITE_OK);
            REQUIRE(sqlite3_step(active_stmt) == SQLITE_ROW);
        }
        const auto report = mgr.reset_database(api::ResetOptions{.restart_after_reset = false});
        {
            auto session = db.session();
            sqlite3_finalize(active_stmt);
            active_stmt = nullptr;
        }
        CHECK_FALSE(report.ok);
        CHECK(report.cleared);
        CHECK_FALSE(report.vacuum_ok);
        CHECK(report.maintenance_error.find("cleared") != std::string::npos);
        CHECK(report.maintenance_error.find("VACUUM") != std::string::npos);
        CHECK(query_table_count(db, "symbols") == 0);
        check_db_integrity_and_fks(db);
    }

    SUBCASE("external writer contention rejects reset cleanly without clearing data")
    {
        seed_symbols();
        {
            auto session = db.session();
            sqlite3_busy_timeout(session.handle(), 50);
        }
        sqlite3* ext = nullptr;
        REQUIRE(sqlite3_open_v2(storage::path_to_utf8(db_path).c_str(), &ext,
                                SQLITE_OPEN_READWRITE, nullptr) == SQLITE_OK);
        REQUIRE(sqlite3_exec(ext, "BEGIN IMMEDIATE", nullptr, nullptr, nullptr) == SQLITE_OK);

        const auto report = mgr.reset_database(api::ResetOptions{.restart_after_reset = false});
        REQUIRE(sqlite3_exec(ext, "ROLLBACK", nullptr, nullptr, nullptr) == SQLITE_OK);
        REQUIRE(sqlite3_close(ext) == SQLITE_OK);
        {
            auto session = db.session();
            sqlite3_busy_timeout(session.handle(), 5000);
        }

        CHECK_FALSE(report.ok);
        CHECK_FALSE(report.cleared);
        CHECK(query_table_count(db, "symbols") == 2);
        check_db_integrity_and_fks(db);
    }

    SUBCASE("restart failure reports cleared separately, and halted writer skips restart")
    {
        seed_symbols();
        api::ImportManagerTestAccess::set_restart_hook(mgr, []() -> util::Result<void> {
            return std::unexpected(
                util::Error::make<util::Error::Kind::ServiceError>("injected restart failure"));
        });
        const auto report = mgr.reset_database(api::ResetOptions{.restart_after_reset = true});
        CHECK_FALSE(report.ok);
        CHECK(report.cleared);
        CHECK(report.vacuum_ok);
        CHECK_FALSE(report.restarted);
        CHECK_FALSE(report.restart_skipped);
        CHECK(report.restart_error.find("injected restart failure") != std::string::npos);
        CHECK(query_table_count(db, "symbols") == 0);
        check_db_integrity_and_fks(db);

        // 停写状态下拒绝清空且不重启
        api::ImportManagerTestAccess::set_restart_hook(mgr, {});
        db.halt_writer("injected writer halt");
        const auto halted_report = mgr.reset_database(api::ResetOptions{.restart_after_reset = true});
        CHECK_FALSE(halted_report.ok);
        CHECK_FALSE(halted_report.cleared);
        CHECK_FALSE(halted_report.restarted);
        CHECK(halted_report.error.find("halted") != std::string::npos);
    }

    SUBCASE("a manual import wins readmission and the failed restart cannot undo the clear")
    {
        using namespace std::chrono_literals;
        seed_symbols();
        const int64_t rev_before = db.data_version();

        std::promise<void> cleared, started, resume;
        auto go = resume.get_future().share();
        std::atomic<bool> cleared_once{false};
        std::atomic<bool> paused_once{false};
        db.set_data_observer([&](int64_t) {
            if (!cleared_once.exchange(true))
                cleared.set_value();
        });
        mgr.orchestrator()->set_progress_observer([&](const auto&, bool running) {
            if (running && !paused_once.exchange(true))
            {
                started.set_value();
                go.wait_for(5s);
            }
        });

        // 仅持有编辑历史锁：reset 必须在等待历史锁前完成写事务并恢复准入；
        // 随后并发手动导入抢占执行闸门，reset 的重启尝试失败但不能撤销已提交的清空。
        std::unique_lock history(services::editing_commit_mutex());
        auto resetting = std::async(std::launch::async, [&] {
            return mgr.reset_database(api::ResetOptions{.restart_after_reset = true});
        });
        REQUIRE(cleared.get_future().wait_for(3s) == std::future_status::ready);
        const auto until = std::chrono::steady_clock::now() + 3s;
        while (mgr.is_reset_in_progress() && std::chrono::steady_clock::now() < until)
            std::this_thread::yield();
        REQUIRE_FALSE(mgr.is_reset_in_progress());

        auto manual = std::async(std::launch::async, [&] {
            return mgr.import_all(api::ImportManager::Options{});
        });
        REQUIRE(started.get_future().wait_for(3s) == std::future_status::ready);
        history.unlock();
        REQUIRE(resetting.wait_for(3s) == std::future_status::ready);
        resume.set_value();

        const auto report = resetting.get();
        CHECK(manual.get().ok());
        mgr.stop_async();
        db.set_data_observer({});
        mgr.orchestrator()->set_progress_observer({});

        CHECK_FALSE(report.ok);
        CHECK(report.cleared);
        CHECK(report.vacuum_ok);
        CHECK_FALSE(report.restarted);
        CHECK(report.restart_error.find("Data cleared") != std::string::npos);
        CHECK(report.restart_error.find("restart failed") != std::string::npos);
        CHECK(db.data_version() >= rev_before + 1);
        // 后续目录导入入口完全正常
        CHECK(mgr.import_directory(sym_dir.string()).symbols == 2);
        check_db_integrity_and_fks(db);
    }
}

TEST_CASE("PHASE2 P0-3 background start paused after admission cannot write back after reset or shutdown")
{
    using namespace std::chrono_literals;
    test_support::TempDirectory temp;
    const auto db_path = temp.path() / "p0_3_start_race.db";
    const auto sym_dir = temp.path() / "symbols";
    fs::create_directories(sym_dir);
    std::ofstream(sym_dir / "Race.kicad_sym") << make_test_symbol_lib("LatePart");

    const auto matching_cfg = temp.path() / "matching.json";
    std::ofstream(matching_cfg) << R"({"schema_version":1,"revision":0,"rules":[],"exceptions":[]})";
    classifier::TypeMatchingStore matching;
    REQUIRE(matching.load(matching_cfg.string()).has_value());

    auto opened = storage::Database::open(db_path, std::string(""));
    REQUIRE(opened.has_value());
    auto& db = **opened;
    {
        auto session = db.session();
        storage::ComponentLibraryRepository::ComponentLibrary cl;
        cl.id = "cl-p03";
        cl.name = "P03";
        cl.symbol_path = sym_dir.string();
        cl.enabled = true;
        REQUIRE(storage::ComponentLibraryRepository(session).insert(cl).has_value());
    }

    SUBCASE("reset invalidates paused background start so nothing is written back after clear")
    {
        api::ImportManager mgr(db, nullptr, &matching);
        REQUIRE(mgr.import_all(api::ImportManager::Options{.force = true}).symbols == 1);
        REQUIRE(query_table_count(db, "symbols") == 1);

        std::promise<void> paused_p, release_p;
        auto release_f = release_p.get_future().share();
        std::atomic<bool> hooked_once{false};
        api::ImportManagerTestAccess::set_before_async_start_hook(mgr, [&] {
            if (!hooked_once.exchange(true))
            {
                paused_p.set_value();
                release_f.wait_for(5s);
            }
        });

        auto starting = std::async(std::launch::async, [&] { return mgr.start_async_checked(); });
        REQUIRE(paused_p.get_future().wait_for(3s) == std::future_status::ready);

        auto resetting = std::async(std::launch::async, [&] {
            return mgr.reset_database(api::ResetOptions{.restart_after_reset = false});
        });
        const auto wait_end = std::chrono::steady_clock::now() + 3s;
        while (!mgr.is_reset_in_progress() && std::chrono::steady_clock::now() < wait_end)
            std::this_thread::yield();
        REQUIRE(mgr.is_reset_in_progress());

        // 放行暂停在准入之后的旧启动 -> 旧令牌失效，不得清除 cancel_ 或写回
        release_p.set_value();
        auto start_res = starting.get();
        auto reset_res = resetting.get();
        api::ImportManagerTestAccess::set_before_async_start_hook(mgr, {});

        CHECK_FALSE(start_res.has_value());
        REQUIRE(reset_res.ok);
        CHECK(reset_res.cleared);
        mgr.stop_async();
        CHECK(query_table_count(db, "symbols") == 0);
        check_db_integrity_and_fks(db);
    }

    SUBCASE("shutdown invalidates paused background start so nothing is written back after close")
    {
        api::ImportManager mgr(db, nullptr, &matching);
        std::promise<void> paused_p, release_p;
        auto release_f = release_p.get_future().share();
        std::atomic<bool> hooked_once{false};
        api::ImportManagerTestAccess::set_before_async_start_hook(mgr, [&] {
            if (!hooked_once.exchange(true))
            {
                paused_p.set_value();
                release_f.wait_for(5s);
            }
        });

        auto starting = std::async(std::launch::async, [&] { return mgr.start_async_checked(); });
        REQUIRE(paused_p.get_future().wait_for(3s) == std::future_status::ready);

        std::promise<void> close_entered;
        auto closing = std::async(std::launch::async, [&] {
            close_entered.set_value();
            mgr.stop_all_and_close();
        });
        REQUIRE(close_entered.get_future().wait_for(3s) == std::future_status::ready);
        // 使用只读握手等待 shutting_down 生效，再单独核验目录导入被拒绝（避免误执行真实导入）
        const auto wait_end = std::chrono::steady_clock::now() + 3s;
        while (!mgr.is_shutting_down() && std::chrono::steady_clock::now() < wait_end)
            std::this_thread::yield();
        REQUIRE(mgr.is_shutting_down());
        CHECK_FALSE(mgr.import_directory(sym_dir.string()).errors.empty());

        release_p.set_value();
        auto start_res = starting.get();
        REQUIRE(closing.wait_for(3s) == std::future_status::ready);
        closing.get();

        CHECK_FALSE(start_res.has_value());
        CHECK(query_table_count(db, "symbols") == 0);
        check_db_integrity_and_fks(db);
    }
}

TEST_CASE("PHASE2 P1-2-gate background and manual imports recheck generation under gate lock after join before clearing cancel")
{
    using namespace std::chrono_literals;
    test_support::TempDirectory temp;
    const auto db_path = temp.path() / "p1_2_gate_recheck.db";
    const auto sym_dir = temp.path() / "symbols";
    fs::create_directories(sym_dir);
    std::ofstream(sym_dir / "Gate.kicad_sym")
        << "(kicad_symbol_lib (version 20231120) (symbol \"G1\" (property \"Reference\" \"R\") (property \"Value\" \"1k\")))";

    const auto matching_cfg = temp.path() / "matching.json";
    std::ofstream(matching_cfg) << R"({"schema_version":1,"revision":0,"rules":[],"exceptions":[]})";
    classifier::TypeMatchingStore matching;
    REQUIRE(matching.load(matching_cfg.string()).has_value());

    auto opened = storage::Database::open(db_path, std::string(""));
    REQUIRE(opened.has_value());
    auto& db = **opened;
    {
        auto session = db.session();
        storage::ComponentLibraryRepository::ComponentLibrary cl;
        cl.id = "cl-p12-gate";
        cl.name = "P12Gate";
        cl.symbol_path = sym_dir.string();
        cl.enabled = true;
        REQUIRE(storage::ComponentLibraryRepository(session).insert(cl).has_value());
    }

    SUBCASE("background start paused after join cannot clear cancel_ or write back after reset")
    {
        api::ImportManager mgr(db, nullptr, &matching);
        REQUIRE(mgr.import_all(api::ImportManager::Options{.force = true}).symbols == 1);
        REQUIRE(query_table_count(db, "symbols") == 1);

        std::promise<void> paused_p, release_p;
        auto release_f = release_p.get_future().share();
        std::atomic<bool> hooked_once{false};
        mgr.orchestrator()->set_before_commit_admitted_hook([&] {
            if (!hooked_once.exchange(true))
            {
                paused_p.set_value();
                release_f.wait_for(5s);
            }
        });

        auto starting = std::async(std::launch::async, [&] { return mgr.start_async_checked(); });
        REQUIRE(paused_p.get_future().wait_for(3s) == std::future_status::ready);

        auto resetting = std::async(std::launch::async, [&] {
            return mgr.reset_database(api::ResetOptions{.restart_after_reset = false});
        });
        const auto wait_end = std::chrono::steady_clock::now() + 3s;
        while (!mgr.is_reset_in_progress() && std::chrono::steady_clock::now() < wait_end)
            std::this_thread::yield();
        REQUIRE(mgr.is_reset_in_progress());
        CHECK(mgr.orchestrator()->cancel_requested());

        release_p.set_value();
        auto start_res = starting.get();
        auto reset_res = resetting.get();
        mgr.orchestrator()->set_before_commit_admitted_hook({});

        CHECK_FALSE(start_res.has_value());
        CHECK(mgr.orchestrator()->cancel_requested());
        REQUIRE(reset_res.ok);
        CHECK(reset_res.cleared);
        CHECK(query_table_count(db, "symbols") == 0);
        check_db_integrity_and_fks(db);
    }

    SUBCASE("manual import_all paused after join cannot clear cancel_ or write back after reset")
    {
        api::ImportManager mgr(db, nullptr, &matching);
        REQUIRE(mgr.import_all(api::ImportManager::Options{.force = true}).symbols == 1);
        REQUIRE(query_table_count(db, "symbols") == 1);

        std::promise<void> paused_p, release_p;
        auto release_f = release_p.get_future().share();
        std::atomic<bool> hooked_once{false};
        mgr.orchestrator()->set_before_commit_admitted_hook([&] {
            if (!hooked_once.exchange(true))
            {
                paused_p.set_value();
                release_f.wait_for(5s);
            }
        });

        auto manual = std::async(std::launch::async, [&] {
            return mgr.import_all(api::ImportManager::Options{.force = true});
        });
        REQUIRE(paused_p.get_future().wait_for(3s) == std::future_status::ready);

        auto resetting = std::async(std::launch::async, [&] {
            return mgr.reset_database(api::ResetOptions{.restart_after_reset = false});
        });
        const auto wait_end = std::chrono::steady_clock::now() + 3s;
        while (!mgr.is_reset_in_progress() && std::chrono::steady_clock::now() < wait_end)
            std::this_thread::yield();
        REQUIRE(mgr.is_reset_in_progress());
        CHECK(mgr.orchestrator()->cancel_requested());

        release_p.set_value();
        auto manual_res = manual.get();
        auto reset_res = resetting.get();
        mgr.orchestrator()->set_before_commit_admitted_hook({});

        CHECK_FALSE(manual_res.ok());
        CHECK(manual_res.symbols == 0);
        CHECK(mgr.orchestrator()->cancel_requested());
        REQUIRE(reset_res.ok);
        CHECK(reset_res.cleared);
        CHECK(query_table_count(db, "symbols") == 0);
        check_db_integrity_and_fks(db);
    }
}

TEST_CASE("PHASE2 P1-3 orchestrator active_ RAII recovers from throwing progress observer and shutdown cancel is allocation-safe")
{
    using namespace std::chrono_literals;
    test_support::TempDirectory temp;
    const auto db_path = temp.path() / "p1_3_raii.db";
    const auto sym_dir = temp.path() / "symbols";
    fs::create_directories(sym_dir);
    std::ofstream(sym_dir / "Raii.kicad_sym")
        << "(kicad_symbol_lib (version 20231120) (symbol \"R1\" (property \"Reference\" \"R\") (property \"Value\" \"1k\")))";

    const auto matching_cfg = temp.path() / "matching.json";
    std::ofstream(matching_cfg) << R"({"schema_version":1,"revision":0,"rules":[],"exceptions":[]})";
    classifier::TypeMatchingStore matching;
    REQUIRE(matching.load(matching_cfg.string()).has_value());

    auto opened = storage::Database::open(db_path, std::string(""));
    REQUIRE(opened.has_value());
    auto& db = **opened;

    SUBCASE("throwing progress observer copy clears active_ in both start_checked and run_now")
    {
        struct ThrowingCopyObserver
        {
            std::shared_ptr<std::atomic<bool>> arm;
            ThrowingCopyObserver(std::shared_ptr<std::atomic<bool>> a) : arm(std::move(a)) {}
            ThrowingCopyObserver(const ThrowingCopyObserver& other) : arm(other.arm)
            {
                if (arm && arm->load(std::memory_order_acquire))
                    throw std::runtime_error("observer copy boom");
            }
            ThrowingCopyObserver(ThrowingCopyObserver&&) noexcept = default;
            void operator()(const api::ImportOrchestrator::ProgressSnapshot&, bool) const {}
        };

        auto arm = std::make_shared<std::atomic<bool>>(false);
        api::ImportOrchestrator orch(db, nullptr, &matching);
        orch.set_progress_observer(ThrowingCopyObserver{arm});

        // 启用拷贝抛异常：start_checked 必须捕获并经 RAII 清除 active_，后续 stop_until 不得卡死
        arm->store(true, std::memory_order_release);
        auto start_res = orch.start_checked();
        CHECK_FALSE(start_res.has_value());
        CHECK_FALSE(orch.is_running());
        CHECK(orch.stop_until(std::chrono::steady_clock::now() + 200ms));

        // run_now 路径同样经 RAII 清除 active_，后续 stop_until 不得卡死
        CHECK_THROWS_AS((void) orch.run_now(false), std::runtime_error);
        CHECK_FALSE(orch.is_running());
        CHECK(orch.stop_until(std::chrono::steady_clock::now() + 200ms));

        arm->store(false, std::memory_order_release);
        orch.set_progress_observer({});
        check_db_integrity_and_fks(db);
    }

    SUBCASE("shutdown cancel and destructor drain active directory import without allocation")
    {
        std::promise<void> entered_p, release_p;
        auto release_f = release_p.get_future().share();
        std::future<services::ImportPipeline::Result> dir_future;
        {
            api::ImportManager mgr(db, nullptr, &matching);
            dir_future = std::async(std::launch::async, [&] {
                return mgr.import_directory(
                    sym_dir.string(),
                    services::progress{[&](const std::string&, int, int) {
                        try { entered_p.set_value(); } catch (...) {}
                        release_f.wait_for(5s);
                    }});
            });
            REQUIRE(entered_p.get_future().wait_for(3s) == std::future_status::ready);
            // noexcept 零分配取消入口
            mgr.request_shutdown_cancel();
            CHECK(mgr.is_shutting_down());
            release_p.set_value();
            // 析构触发 stop_all_and_close() 零分配收尾
        }
        auto dir_res = dir_future.get();
        CHECK(dir_res.error_count == 0);
        check_db_integrity_and_fks(db);
    }
}

TEST_CASE("PHASE2 P1-shutdown-race reset holds active_reset_calls across readmission and restart decision so concurrent destroy waits without UAF")
{
    using namespace std::chrono_literals;
    test_support::TempDirectory temp;
    const auto db_path = temp.path() / "p1_shutdown_race.db";
    const auto sym_dir = temp.path() / "symbols";
    fs::create_directories(sym_dir);
    std::ofstream(sym_dir / "Shut.kicad_sym")
        << "(kicad_symbol_lib (version 20231120) (symbol \"S1\" (property \"Reference\" \"R\") (property \"Value\" \"1k\")))";

    const auto matching_cfg = temp.path() / "matching.json";
    std::ofstream(matching_cfg) << R"({"schema_version":1,"revision":0,"rules":[],"exceptions":[]})";
    classifier::TypeMatchingStore matching;
    REQUIRE(matching.load(matching_cfg.string()).has_value());

    auto opened = storage::Database::open(db_path, std::string(""));
    REQUIRE(opened.has_value());
    auto& db = **opened;
    {
        auto session = db.session();
        storage::ComponentLibraryRepository::ComponentLibrary cl;
        cl.id = "cl-shut-race";
        cl.name = "ShutRace";
        cl.symbol_path = sym_dir.string();
        cl.enabled = true;
        REQUIRE(storage::ComponentLibraryRepository(session).insert(cl).has_value());
    }

    SUBCASE("concurrent destroy waits until reset finishes post-readmission restart check and never clears db_ early")
    {
        auto mgr = std::make_unique<api::ImportManager>(db, nullptr, &matching);
        REQUIRE(mgr->import_all(api::ImportManager::Options{.force = true}).symbols == 1);
        REQUIRE(query_table_count(db, "symbols") == 1);

        std::promise<void> paused_after_readmit, release_reset;
        auto release_f = release_reset.get_future().share();
        std::atomic<bool> restart_hook_called{false};
        api::ImportManagerTestAccess::set_restart_hook(*mgr, [&]() -> util::Result<void> {
            restart_hook_called.store(true, std::memory_order_release);
            return {};
        });
        api::ImportManagerTestAccess::set_after_reset_readmit_hook(*mgr, [&] {
            paused_after_readmit.set_value();
            release_f.wait_for(5s);
        });

        auto reset_future = std::async(std::launch::async, [&] {
            return mgr->reset_database(api::ResetOptions{.restart_after_reset = true});
        });
        REQUIRE(paused_after_readmit.get_future().wait_for(5s) == std::future_status::ready);
        // 此时 reset_in_progress 已经恢复为 false，但 active_reset_calls 仍为 1
        CHECK_FALSE(mgr->is_reset_in_progress());

        std::atomic<bool> destroy_done{false};
        auto destroy_future = std::async(std::launch::async, [&] {
            auto r = mgr->destroy();
            destroy_done.store(true, std::memory_order_release);
            return r;
        });

        // 确定性等待 destroy 进入 shutting_down 状态；此时 destroy 必须被 active_reset_calls 阻塞而不得返回或清空 db_
        const auto wait_end = std::chrono::steady_clock::now() + 3s;
        while (!mgr->is_shutting_down() && std::chrono::steady_clock::now() < wait_end)
            std::this_thread::yield();
        REQUIRE(mgr->is_shutting_down());
        CHECK_FALSE(destroy_done.load(std::memory_order_acquire));

        // 放行 reset：reset 见到 shutting_down_now == true 跳过默认重启（绝不启动新导入或解引用失效 db_），
        // 随后 ResetCallGuard 在锁内递减 active_reset_calls 并唤醒 destroy 完成退出
        release_reset.set_value();
        auto rep = reset_future.get();
        auto d_res = destroy_future.get();
        CHECK(d_res.has_value());
        CHECK(destroy_done.load(std::memory_order_acquire));
        CHECK(rep.ok);
        CHECK(rep.cleared);
        CHECK(rep.restart_skipped);
        CHECK_FALSE(rep.restarted);
        CHECK_FALSE(restart_hook_called.load(std::memory_order_acquire));
        CHECK(query_table_count(db, "symbols") == 0);
        check_db_integrity_and_fks(db);
    }

    SUBCASE("concurrent destructor waits for paused reset and exits cleanly without UAF")
    {
        auto mgr = std::make_unique<api::ImportManager>(db, nullptr, &matching);
        REQUIRE(mgr->import_all(api::ImportManager::Options{.force = true}).symbols == 1);
        REQUIRE(query_table_count(db, "symbols") == 1);

        std::promise<void> paused_after_readmit, release_reset;
        auto release_f = release_reset.get_future().share();
        api::ImportManagerTestAccess::set_after_reset_readmit_hook(*mgr, [&] {
            paused_after_readmit.set_value();
            release_f.wait_for(5s);
        });

        auto reset_future = std::async(std::launch::async, [&] {
            return mgr->reset_database(api::ResetOptions{.restart_after_reset = true});
        });
        REQUIRE(paused_after_readmit.get_future().wait_for(5s) == std::future_status::ready);
        CHECK_FALSE(mgr->is_reset_in_progress());

        std::atomic<bool> dtor_done{false};
        api::ImportManager* raw_mgr = mgr.get();
        auto dtor_future = std::async(std::launch::async, [&] {
            mgr.reset();
            dtor_done.store(true, std::memory_order_release);
        });

        const auto wait_end = std::chrono::steady_clock::now() + 3s;
        while (!raw_mgr->is_shutting_down() && std::chrono::steady_clock::now() < wait_end)
            std::this_thread::yield();
        REQUIRE(raw_mgr->is_shutting_down());
        CHECK_FALSE(dtor_done.load(std::memory_order_acquire));

        release_reset.set_value();
        auto rep = reset_future.get();
        dtor_future.get();
        CHECK(dtor_done.load(std::memory_order_acquire));
        CHECK(rep.ok);
        CHECK(rep.cleared);
        CHECK(rep.restart_skipped);
        CHECK(query_table_count(db, "symbols") == 0);
        check_db_integrity_and_fks(db);
    }
}

TEST_CASE("PHASE2 P1-1 HTTP reset uses bounded drain timeout during scanning progress callback and restores admission")
{
    using namespace std::chrono_literals;
    test_support::TempDirectory temp;
    const auto db_path = temp.path() / "p1_1_http_reset.db";
    const auto sym_dir = temp.path() / "symbols";
    fs::create_directories(sym_dir);
    std::ofstream(sym_dir / "Scan.kicad_sym") << make_test_symbol_lib("ScanPart");

    const auto matching_cfg = temp.path() / "matching.json";
    std::ofstream(matching_cfg) << R"({"schema_version":1,"revision":0,"rules":[],"exceptions":[]})";
    classifier::TypeMatchingStore matching;
    REQUIRE(matching.load(matching_cfg.string()).has_value());

    auto opened = storage::Database::open(db_path, std::string(""));
    REQUIRE(opened.has_value());
    auto& db = **opened;
    {
        auto session = db.session();
        storage::ComponentLibraryRepository::ComponentLibrary cl;
        cl.id = "cl-p11";
        cl.name = "P11";
        cl.symbol_path = sym_dir.string();
        cl.enabled = true;
        REQUIRE(storage::ComponentLibraryRepository(session).insert(cl).has_value());
    }

    api::ImportManager mgr(db, nullptr, &matching);
    REQUIRE(mgr.import_all(api::ImportManager::Options{.force = true}).symbols == 1);
    REQUIRE(query_table_count(db, "symbols") == 1);
    // 把默认 HTTP 排空期限缩短到 150ms 以确定性验证默认 HTTP 入口带有限超时
    api::ImportManagerTestAccess::set_default_reset_drain_timeout(mgr, 150ms);

    util::ConfigStore cfg_store((temp.path() / "config.json").string());
    httplib::Server srv;
    api::register_settings_routes(srv, db, &mgr, &cfg_store);
    const int port = srv.bind_to_any_port("127.0.0.1");
    REQUIRE(port > 0);
    std::thread server_thread([&] { srv.listen_after_bind(); });
    struct ServerGuard
    {
        httplib::Server& s;
        std::thread& t;
        ~ServerGuard() noexcept
        {
            s.stop();
            if (t.joinable())
                t.join();
        }
    } server_guard{srv, server_thread};
    srv.wait_until_ready();

    std::promise<void> in_scanning, release_scanning;
    auto release_f = release_scanning.get_future().share();
    std::atomic<bool> released{false};
    auto release_once = [&]() noexcept
    {
        if (!released.exchange(true))
        {
            try { release_scanning.set_value(); } catch (...) {}
        }
    };
    struct ReleaseGuard
    {
        decltype(release_once)& fn;
        ~ReleaseGuard() noexcept { fn(); }
    } release_guard{release_once};
    std::atomic<bool> paused_once{false};
    mgr.orchestrator()->set_progress_observer([&](const auto& snap, bool running) {
        if (running && snap.phase == "scanning" && !paused_once.exchange(true))
        {
            in_scanning.set_value();
            release_f.wait_for(5s);
        }
    });

    auto manual = std::async(std::launch::async, [&] {
        return mgr.import_all(api::ImportManager::Options{.force = true});
    });
    REQUIRE(in_scanning.get_future().wait_for(3s) == std::future_status::ready);

    // 默认 HTTP POST /api/db/reset 必须在有限期限内超时失败（不死等、不清空）
    httplib::Client client("127.0.0.1", port);
    auto timed_out = client.Post("/api/db/reset", R"({"confirm":true})", "application/json");
    REQUIRE(timed_out != nullptr);
    INFO("timed_out status=" << timed_out->status << " body=" << timed_out->body);
    auto j1 = nlohmann::json::parse(timed_out->body);
    CHECK_FALSE(j1.value("ok", true));
    CHECK_FALSE(j1.value("cleared", true));
    CHECK(query_table_count(db, "symbols") == 1);

    // 放行 scanning 回调后，准入已恢复，再次 POST /api/db/reset 成功清空
    release_once();
    (void) manual.get();
    mgr.orchestrator()->set_progress_observer({});

    api::ImportManagerTestAccess::set_default_reset_drain_timeout(mgr, 5000ms);
    api::ImportManagerTestAccess::set_restart_hook(mgr, []() -> util::Result<void> { return {}; });
    auto succeeded = client.Post("/api/db/reset", R"({"confirm":true})", "application/json");
    REQUIRE(succeeded != nullptr);
    INFO("succeeded status=" << succeeded->status << " body=" << succeeded->body);
    auto j2 = nlohmann::json::parse(succeeded->body);
    CHECK(j2.value("ok", false));
    CHECK(j2.value("cleared", false));
    CHECK(query_table_count(db, "symbols") == 0);

    srv.stop();
    if (server_thread.joinable())
        server_thread.join();
    check_db_integrity_and_fks(db);
}

TEST_CASE("PHASE2 P1-6 exception safety restores TaskService reset drain and releases inflight operation ID")
{
    // 1. TaskService::begin_reset_drain 在观察者抛异常时仍恢复 reset_paused_ 且 shutdown_all 不卡死
    std::atomic<bool> throw_on_cancel{true};
    plugin::TaskService tasks(nullptr, plugin::TaskLimits{}, [&](const plugin::TaskUpdate& u) {
        if (u.cancel_requested && throw_on_cancel.exchange(false))
            throw std::runtime_error("observer boom");
    });

    std::promise<void> entered, release;
    auto release_f = release.get_future().share();
    auto sub = tasks.submit(
        "p16.plugin", "import", true,
        [&](plugin::TaskService::Context&) -> util::Result<nlohmann::json> {
            entered.set_value();
            release_f.wait_for(std::chrono::seconds(5));
            return nlohmann::json{{"ok", true}};
        },
        std::nullopt, false, /*blocks_db_reset=*/true);
    REQUIRE(sub.ok);
    REQUIRE(entered.get_future().wait_for(std::chrono::seconds(3)) == std::future_status::ready);

    // notify_update 内部吞掉观察者异常或即使未来路径抛出，begin_reset_drain 超时也能恢复准入
    CHECK_FALSE(tasks.begin_reset_drain(std::chrono::milliseconds(40)));
    release.set_value();
    REQUIRE(tasks.wait_terminal(sub.task_id).has_value());

    // 恢复后可重新提交并正常排空与关闭
    auto retry = tasks.submit(
        "p16.plugin", "import", true,
        [](plugin::TaskService::Context&) -> util::Result<nlohmann::json> {
            return nlohmann::json{{"ok", true}};
        },
        std::nullopt, false, /*blocks_db_reset=*/true);
    REQUIRE(retry.ok);
    REQUIRE(tasks.wait_terminal(retry.task_id).has_value());
    CHECK(tasks.begin_reset_drain(std::chrono::seconds(2)));
    tasks.end_reset_drain();
    tasks.shutdown_all();

    // 2. Database::try_claim_operation RAII 全出口释放 ID，异常退出后可立即重领
    auto opened = storage::Database::open(":memory:", std::string(""));
    REQUIRE(opened.has_value());
    auto& db = **opened;
    try
    {
        auto guard = db.try_claim_operation("op-p16");
        REQUIRE(guard.has_value());
        CHECK_FALSE(db.try_claim_operation("op-p16").has_value());
        throw std::runtime_error("abort after claim");
    }
    catch (const std::runtime_error&)
    {
    }
    auto reclaimed = db.try_claim_operation("op-p16");
    CHECK(reclaimed.has_value());
}

TEST_CASE("PHASE2 P1-7 non-ASCII Chinese 3D model path reimport hits pool without UNIQUE conflict and preserves UUID")
{
    test_support::TempDirectory temp;
    const auto db_path = temp.path() / "p1_7_utf8_models.db";
    const auto model_dir = temp.path() / fs::path(std::u8string(u8"三维模型库"));
    const auto model_file = model_dir / fs::path(std::u8string(u8"电阻_0603.step"));
    fs::create_directories(model_dir);
    {
        std::ofstream out(model_file, std::ios::binary);
        out << "ISO-10303-21;\nHEADER;\nENDSEC;\nDATA;\nENDSEC;\nEND-ISO-10303-21;\n";
    }

    const auto matching_cfg = temp.path() / "matching.json";
    std::ofstream(matching_cfg) << R"({"schema_version":1,"revision":0,"rules":[],"exceptions":[]})";
    classifier::TypeMatchingStore matching;
    REQUIRE(matching.load(matching_cfg.string()).has_value());

    std::string first_uuid;
    {
        auto opened = storage::Database::open(db_path, std::string(""));
        REQUIRE(opened.has_value());
        services::ImportPipeline pipe(**opened, nullptr, false, &matching);
        pipe | services::models_from{storage::path_to_utf8(model_dir)};
        const auto res = pipe | services::execute;
        CHECK(res.ok());
        CHECK(res.error_count == 0);
        CHECK(res.models_3d == 1);

        {
            auto session = (*opened)->session();
            auto all = storage::Model3DRepository(session).find_all();
            REQUIRE(all.has_value());
            REQUIRE(all->size() == 1);
            first_uuid = all->front().id();
            CHECK(storage::path_to_utf8(all->front().file_path()) ==
                  storage::path_to_utf8(model_file));
        }
        check_db_integrity_and_fks(**opened);
    }

    // 重开数据库并做增量 + 强制重导：UTF-8 键必须命中预载模型池，无 UNIQUE 约束冲突且 UUID 不变
    {
        auto reopened = storage::Database::open(db_path, std::string(""));
        REQUIRE(reopened.has_value());
        for (bool force : {false, true})
        {
            services::ImportPipeline pipe(**reopened, nullptr, force, &matching);
            pipe | services::models_from{storage::path_to_utf8(model_dir)};
            const auto res = pipe | services::execute;
            if (!res.ok() && !res.errors.empty())
                MESSAGE("reimport error: ", res.errors.front());
            CHECK(res.ok());
            CHECK(res.error_count == 0);
        }
        {
            auto session = (*reopened)->session();
            auto all = storage::Model3DRepository(session).find_all();
            REQUIRE(all.has_value());
            REQUIRE(all->size() == 1);
            CHECK(all->front().id() == first_uuid);
        }
        check_db_integrity_and_fks(**reopened);
    }
}
