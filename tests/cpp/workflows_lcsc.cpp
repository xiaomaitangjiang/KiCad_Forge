#include "workflows_fixture.h"
#include "interface/api/routes.h"
#include "plugin/task_service.h"
#include <future>
#include <httplib.h>

// ============================================================
// LCSC01 —— Import LCSC 重写：元件库包（符号库 + 封装库）作为导入目标
// 目标是一个 component_libraries 行（包）：符号写进包的符号路径
// （目录 → LCSC.kicad_sym；直接配置的 .kicad_sym 文件 → 该文件），
// 封装写进包的封装路径（.pretty → 直接落该目录；普通根目录 → 其下
// <符号文件 stem>.pretty）。空包首次导入不提前登记符号库行，
// 提交成功后按来源键补齐。旧 target_library_id 入口语义保持不变。
// ============================================================

TEST_CASE_FIXTURE(LibraryFixture, "LCSCSUB protocol rejects a child library outside package mode")
{
    nlohmann::json body{{"lcsc_id", "C811"}, {"target_library_id", "legacy"},
                        {"symbol_library_choice", {{"mode", "existing"},
                                                    {"path", "Device.kicad_sym"}}}};
    CHECK_FALSE(api::parse_staged_request(body, "stub.lcsc", "import").has_value());
    body.erase("target_library_id");
    body["target_component_library_id"] = "package";
    body["footprint_choice"] = {{"mode", "new"}};
    for (const auto& malformed : {nlohmann::json(nullptr), nlohmann::json::object(),
                                  nlohmann::json{{"mode", "existing"}},
                                  nlohmann::json{{"mode", "new"}, {"name", "../Outside"}},
                                  nlohmann::json{{"mode", "existing"},
                                                 {"path", "../Outside.kicad_sym"}},
                                  nlohmann::json{{"mode", "new"},
                                                 {"name", "X.kicad_sym.KICAD_SYM"}},
                                  nlohmann::json{{"mode", "new"}, {"name", 42}},
                                  nlohmann::json{{"mode", "existing"},
                                                 {"path", "C:/Outside.kicad_sym"}},
                                  nlohmann::json{{"mode", "existing"},
                                                 {"path", "nested\\Device.kicad_sym"}},
                                  nlohmann::json{{"mode", "existing"},
                                                 {"path", "nested//Device.kicad_sym"}},
                                  nlohmann::json{{"mode", "new"}, {"name", "CON"}}})
    {
        body["symbol_library_choice"] = malformed;
        CHECK_FALSE(api::parse_staged_request(body, "stub.lcsc", "import").has_value());
    }
}

TEST_CASE_FIXTURE(LibraryFixture, "LCSCSUB selected nested child is the actual import target")
{
    if (!audit_python_available()) return;
    const auto root = temp.path() / "lcscsub_selected";
    const auto symbols = root / "symbols";
    const auto chosen = symbols / "nested" / "Device.kicad_sym";
    const auto untouched = symbols / "Device.kicad_sym";
    write(chosen, "");  // 真正的零字节空子库同样可导入。
    write(untouched, source);
    const auto owner = lcsc01_register_package(*db, "Selected child", symbols.string(),
                                              (root / "footprints").string());
    std::string registered_id;
    {
        auto session = db->session();
        core::LibraryMeta meta;
        meta.name = "Device";
        meta.file_path = chosen;
        meta.component_library_id = owner;
        auto registered = storage::LibraryRepository(session).insert(meta);
        REQUIRE(registered.has_value());
        registered_id = registered->id;
    }
    auto plugins = lcsc01_plugins(temp.path() / "lcscsub_plugins");
    api::StagedImporter importer(*db, *plugins, &matching_store);
    nlohmann::json body{{"lcsc_id", "C811"}, {"target_component_library_id", owner},
                        {"operation_id", "lcscsub-selected"},
                        {"footprint_choice", {{"mode", "new"}}},
                        {"symbol_library_choice", {{"mode", "existing"},
                                                    {"path", "nested/Device.kicad_sym"}}}};
    auto parsed = api::parse_staged_request(body, "stub.lcsc", "import");
    REQUIRE(parsed.has_value());
    auto imported = importer.run(parsed->request);
    REQUIRE(imported.has_value());
    CHECK(read(chosen).find("STUB_C811") != std::string::npos);
    CHECK(read(untouched) == source);
    CHECK_FALSE(fs::exists(symbols / "LCSC.kicad_sym"));
    {
        auto session = db->session();
        auto target = storage::LibraryRepository(session).find_by_source_key(storage::source_key(chosen));
        REQUIRE(target.has_value());
        CHECK(target->component_library_id == owner);
        CHECK(target->id == registered_id);
    }
    const auto selected_content = read(chosen);
    body["symbol_library_choice"]["path"] = "Device.kicad_sym";
    auto changed = api::parse_staged_request(body, "stub.lcsc", "import");
    REQUIRE(changed.has_value());
    CHECK_FALSE(importer.run(changed->request).has_value());
    CHECK(read(chosen) == selected_content);
    CHECK(read(untouched) == source);
    changed->request.operation_id = "lcscsub-other-child";
    auto other = importer.run(changed->request);
    REQUIRE(other.has_value());
    CHECK(other->at("symbol_id") != imported->at("symbol_id"));
    CHECK(read(untouched).find("STUB_C811") != std::string::npos);
}

TEST_CASE_FIXTURE(LibraryFixture, "LCSCSUB new child name chooses its own file and footprint library")
{
    if (!audit_python_available()) return;
    const auto root = temp.path() / "lcscsub_new";
    const auto symbols = root / "symbols";
    const auto owner = lcsc01_register_package(*db, "New child", symbols.string(),
                                              (root / "footprints").string());
    auto plugins = lcsc01_plugins(temp.path() / "lcscsub_new_plugins");
    api::StagedImporter importer(*db, *plugins, &matching_store);
    nlohmann::json body{{"lcsc_id", "C812"}, {"target_component_library_id", owner},
                        {"operation_id", "lcscsub-new"},
                        {"footprint_choice", {{"mode", "new"}}},
                        {"symbol_library_choice", {{"mode", "new"},
                                                    {"name", "Switches.kicad_sym"}}}};
    auto parsed = api::parse_staged_request(body, "stub.lcsc", "import");
    REQUIRE(parsed.has_value());
    auto imported = importer.run(parsed->request);
    REQUIRE(imported.has_value());
    CHECK(fs::is_regular_file(symbols / "Switches.kicad_sym"));
    CHECK_FALSE(fs::exists(symbols / "LCSC.kicad_sym"));
    CHECK(imported->value("footprint_reference", "") == "Switches:STUBFP");
    auto replayed = importer.run(parsed->request);
    REQUIRE(replayed.has_value());
    CHECK(replayed->value("replayed", false));
    parsed->request.operation_id = "lcscsub-new-collision";
    CHECK_FALSE(importer.run(parsed->request).has_value());
}

TEST_CASE_FIXTURE(LibraryFixture, "LCSCSUB preflight checks the confirmed target and preserves staging baselines")
{
    if (!audit_python_available()) return;
    const auto root = temp.path() / "lcsc_preflight";
    const auto symbols = root / "symbols";
    const auto footprint = root / "footprints";
    const auto chosen = symbols / "Target.kicad_sym";
    const std::string new_content = "(kicad_symbol_lib (version 20231120) (generator changed))\n";
    write(chosen, "(kicad_symbol_lib (version 20231120))\n");
    const auto owner = lcsc01_register_package(*db, "Preflight", symbols.string(), footprint.string());
    auto plugins = lcsc01_plugins(temp.path() / "lcsc_preflight_plugins");
    api::StagedImporter importer(*db, *plugins, &matching_store);
    auto request = lcsc01_request(owner, "C901", "lcsc-preflight");
    request.symbol_library_mode = "existing";
    request.symbol_library_path = "Target.kicad_sym";
    request.expected_target = api::StagedImporter::TargetSnapshot{
        "Outdated", symbols.string(), footprint.string(), true, false, false};
    int stages = 0;
    api::StagedImporter::RunHooks hooks;
    hooks.on_phase = [&](const std::string& phase) {
        if (phase == "staging")
        {
            ++stages;
            write(chosen, new_content);
        }
    };
    auto rejected = importer.run(request, hooks);
    REQUIRE(rejected.has_value());
    CHECK((*rejected)["code"] == "target_changed");
    CHECK((*rejected)["current_target"]["name"] == "Preflight");
    CHECK(stages == 0);

    request.expected_target->name = "Preflight";
    const auto previous_revision = db->data_version();
    auto drift = importer.run(request, hooks);
    REQUIRE(drift.has_value());
    CHECK((*drift)["code"] == "symbol_changed");
    CHECK(read(chosen) == new_content);
    CHECK(db->data_version() == previous_revision);

    auto committed = importer.run(request);
    REQUIRE(committed.has_value());
    REQUIRE(committed->value("ok", false));
    CHECK((*committed)["data_revision"] == db->data_version());
    request.expected_target->name = "Old name after commit";
    auto replayed = importer.run(request, hooks);
    REQUIRE(replayed.has_value());
    CHECK(replayed->value("replayed", false));
    CHECK((*replayed)["data_revision"] == (*committed)["data_revision"]);
    CHECK(stages == 1);
}

TEST_CASE_FIXTURE(LibraryFixture, "LCSCSUB listing includes physical empty and unregistered nested files")
{
    const auto root = temp.path() / "lcscsub_list";
    const auto symbols = root / "symbols";
    write(symbols / "Device.kicad_sym", "");
    write(symbols / "nested" / "Device.kicad_sym", "");
    write(symbols / "Unparsed.kicad_sym", "this is deliberately not a parsed symbol library");
    fs::create_directories(symbols / "Directory.kicad_sym");
    const auto owner = lcsc01_register_package(*db, "Listing", symbols.string(),
                                              (root / "footprints").string());
    std::string registered_id;
    {
        auto session = db->session();
        core::LibraryMeta meta;
        meta.name = "Device";
        meta.file_path = symbols / "Device.kicad_sym";
        meta.component_library_id = owner;
        auto registered = storage::LibraryRepository(session).insert(meta);
        REQUIRE(registered.has_value());
        registered_id = registered->id;
    }
    auto listed = api::list_component_symbol_libraries(*db, owner);
    REQUIRE(listed.has_value());
    CHECK(listed->value("can_create", false));
    REQUIRE(listed->at("libraries").size() == 3);
    CHECK(listed->at("libraries")[0] == nlohmann::json{{"name", "Device"},
          {"path", "Device.kicad_sym"}, {"id", registered_id}});
    CHECK(listed->at("libraries")[2] == nlohmann::json{{"name", "Device"},
          {"path", "nested/Device.kicad_sym"}, {"id", ""}});
    auto session = db->session();
    auto registered = storage::LibraryRepository(session).find_all();
    REQUIRE(registered.has_value());
    CHECK(registered->size() == 1);  // 只读列表不会登记物理文件。
}

TEST_CASE_FIXTURE(LibraryFixture, "LCSCSUB listing distinguishes missing directories and single files")
{
    const auto root = temp.path() / "lcscsub_missing";
    const auto missing_dir = root / "not-created";
    const auto directory_owner = lcsc01_register_package(*db, "Directory", missing_dir.string(),
                                                        (root / "footprints").string());
    auto directory = api::list_component_symbol_libraries(*db, directory_owner);
    REQUIRE(directory.has_value());
    CHECK(directory->at("libraries").empty());
    CHECK(directory->at("can_create") == true);
    CHECK_FALSE(fs::exists(missing_dir));
    const auto direct = root / "Direct.kicad_sym";
    const auto file_owner = lcsc01_register_package(*db, "Direct", direct.string(),
                                                   (root / "direct-footprints").string());
    auto missing = api::list_component_symbol_libraries(*db, file_owner);
    REQUIRE(missing.has_value());
    CHECK(missing->at("libraries").empty());
    CHECK(missing->at("can_create") == false);
    write(direct, "");
    auto existing = api::list_component_symbol_libraries(*db, file_owner);
    REQUIRE(existing.has_value());
    CHECK(existing->at("libraries") == nlohmann::json::array({
        {{"name", "Direct"}, {"path", "Direct.kicad_sym"}, {"id", ""}}}));
    CHECK_FALSE(api::list_component_symbol_libraries(*db, "missing-package").has_value());
    write(root / "wrong-kind", "ordinary file");
    const auto wrong_owner = lcsc01_register_package(*db, "Wrong", (root / "wrong-kind").string(),
                                                    (root / "wrong-fp").string());
    CHECK_FALSE(api::list_component_symbol_libraries(*db, wrong_owner).has_value());
}

TEST_CASE_FIXTURE(LibraryFixture, "LCSCSUB existing selection rejects absent directories and foreign ownership")
{
    const auto root = temp.path() / "lcscsub_bad_existing";
    const auto symbols = root / "symbols";
    fs::create_directories(symbols / "Directory.kicad_sym");
    write(symbols / "Foreign.kicad_sym", source);
    const auto owner = lcsc01_register_package(*db, "Mine", symbols.string(),
                                              (root / "footprints").string());
    const auto other = lcsc01_register_package(*db, "Other", (root / "elsewhere").string(),
                                              (root / "other-fp").string());
    {
        auto session = db->session();
        core::LibraryMeta meta;
        meta.name = "Foreign";
        meta.file_path = symbols / "Foreign.kicad_sym";
        meta.component_library_id = other;
        REQUIRE(storage::LibraryRepository(session).insert(meta).has_value());
    }
    plugin::PluginManager plugins(std::vector<fs::path>{});  // 预检失败须早于插件查找。
    api::StagedImporter importer(*db, plugins, &matching_store);
    auto request = lcsc01_request(owner, "C813", "lcscsub-invalid-existing");
    request.symbol_library_mode = "existing";
    for (const auto* path : {"Missing.kicad_sym", "Directory.kicad_sym", "Foreign.kicad_sym",
                              "../Outside.kicad_sym", "/Outside.kicad_sym", "C:/Outside.kicad_sym"})
    {
        request.symbol_library_path = path;
        auto rejected = importer.run(request);
        REQUIRE_FALSE(rejected.has_value());
        CHECK(rejected.error().kind() == util::Error::Kind::ValidationError);
    }
    CHECK_FALSE(api::list_component_symbol_libraries(*db, owner).has_value());
    CHECK(read(symbols / "Foreign.kicad_sym") == source);
    CHECK_FALSE(fs::exists(symbols / "LCSC.kicad_sym"));
}

TEST_CASE_FIXTURE(LibraryFixture, "LCSCSUB single-file configuration permits only its own existing file")
{
    if (!audit_python_available()) return;
    const auto root = temp.path() / "lcscsub_direct";
    const auto direct = root / "Direct.kicad_sym";
    write(direct, "");
    const auto owner = lcsc01_register_package(*db, "Direct", direct.string(),
                                              (root / "footprints").string());
    auto plugins = lcsc01_plugins(temp.path() / "lcscsub_direct_plugins");
    api::StagedImporter importer(*db, *plugins, &matching_store);
    auto request = lcsc01_request(owner, "C814", "lcscsub-direct");
    request.symbol_library_mode = "new";
    request.symbol_library_name = "Other";
    CHECK_FALSE(importer.run(request).has_value());
    request.symbol_library_mode = "existing";
    request.symbol_library_name.clear();
    request.symbol_library_path = "Else.kicad_sym";
    CHECK_FALSE(importer.run(request).has_value());
    request.symbol_library_path = "nested/Direct.kicad_sym";
    CHECK_FALSE(importer.run(request).has_value());
    request.symbol_library_path = "Direct.kicad_sym";
    auto imported = importer.run(request);
    REQUIRE(imported.has_value());
    CHECK(read(direct).find("STUB_C814") != std::string::npos);
}

TEST_CASE_FIXTURE(LibraryFixture, "LCSCSUB new child commit failure leaves no file or registration")
{
    if (!audit_python_available()) return;
    const auto root = temp.path() / "lcscsub_rollback";
    const auto symbols = root / "symbols";
    const auto owner = lcsc01_register_package(*db, "Rollback", symbols.string(),
                                              (root / "footprints").string());
    auto plugins = lcsc01_plugins(temp.path() / "lcscsub_rollback_plugins");
    api::StagedImporter importer(*db, *plugins, &matching_store);
    REQUIRE(db->execute("CREATE TRIGGER lcscsub_fail_symbol BEFORE INSERT ON symbols "
                        "BEGIN SELECT RAISE(ABORT, 'lcscsub forced rollback'); END").has_value());
    auto request = lcsc01_request(owner, "C815", "lcscsub-rollback");
    request.symbol_library_mode = "new";
    request.symbol_library_name = "Rollback";
    CHECK_FALSE(importer.run(request).has_value());
    CHECK_FALSE(fs::exists(symbols / "Rollback.kicad_sym"));
    CHECK_FALSE(fs::exists(root / "footprints" / "Rollback.pretty" / "STUBFP.kicad_mod"));
    {
        auto session = db->session();
        auto libraries = storage::LibraryRepository(session).find_all();
        REQUIRE(libraries.has_value());
        CHECK(libraries->empty());
    }
    REQUIRE(db->execute("DROP TRIGGER lcscsub_fail_symbol").has_value());
    CHECK(importer.run(request).has_value());
}

TEST_CASE_FIXTURE(LibraryFixture, "LCSCSUB Unicode child names retain file names and footprint references")
{
    if (!audit_python_available()) return;
    const auto root = temp.path() / services::path_from_utf8("lcscsub_中文目录");
    const auto symbols = root / services::path_from_utf8("符号");
    const auto owner = lcsc01_register_package(*db, "Unicode", services::path_to_utf8(symbols),
                                              services::path_to_utf8(root / "footprints"));
    auto plugins = lcsc01_plugins(temp.path() / "lcscsub_unicode_plugins");
    api::StagedImporter importer(*db, *plugins, &matching_store);
    auto request = lcsc01_request(owner, "C816", "lcscsub-unicode");
    request.symbol_library_mode = "new";
    request.symbol_library_name = "开关.kicad_sym";
    auto imported = importer.run(request);
    if (!imported) MESSAGE(imported.error().format_message());
    REQUIRE(imported.has_value());
    const auto chosen = symbols / services::path_from_utf8("开关.kicad_sym");
    CHECK(fs::is_regular_file(chosen));
    CHECK(imported->value("footprint_reference", "") == "开关:STUBFP");
    auto listed = api::list_component_symbol_libraries(*db, owner);
    REQUIRE(listed.has_value());
    REQUIRE(listed->at("libraries").size() == 1);
    CHECK(listed->at("libraries")[0].at("path") == "开关.kicad_sym");
    request.symbol_library_mode = "existing";
    request.symbol_library_name.clear();
    request.symbol_library_path = "开关.kicad_sym";
    request.operation_id = "lcscsub-unicode-update";
    auto updated = importer.run(request);
    REQUIRE(updated.has_value());
    CHECK(updated->at("symbol_id") == imported->at("symbol_id"));
}

TEST_CASE_FIXTURE(LibraryFixture, "LCSCSUB directory redirections are neither traversed nor selectable")
{
    if (!audit_python_available()) return;
    const auto root = temp.path() / "lcscsub_redirect";
    const auto symbols = root / "symbols";
    const auto outside = root / "outside";
    const auto redirect = symbols / "Linked";
    write(symbols / "Visible.kicad_sym", "");
    write(outside / "Hidden.kicad_sym", "");
    const auto scan = temp.path() / "lcscsub_redirect_plugins";
    auto plugins = lcsc01_plugins(scan);
    // 只在本测试临时树内建立重定向。Windows 使用不需要符号链接特权的目录联接。
    write(scan / "stub" / "plugin.py", R"PY(
import json, os, subprocess, sys
args = json.loads(sys.argv[2])
if os.name == 'nt':
    result = subprocess.run(['cmd.exe', '/d', '/c', 'mklink', '/J', args['link'], args['target']],
                            stdout=subprocess.PIPE, stderr=subprocess.PIPE,
                            creationflags=subprocess.CREATE_NO_WINDOW)
    print(json.dumps({'ok': result.returncode == 0,
                      'error': result.stderr.decode(errors='replace')}))
else:
    os.symlink(args['target'], args['link'], target_is_directory=True)
    print(json.dumps({'ok': True}))
)PY");
    auto created = plugins->execute("stub.lcsc", "import", nlohmann::json{
        {"link", services::path_to_utf8(redirect)},
        {"target", services::path_to_utf8(outside)}}.dump());
    REQUIRE(created.has_value());
    auto result = nlohmann::json::parse(*created);
    if (!result.value("ok", false)) MESSAGE(result.dump());
    REQUIRE(result.value("ok", false));
    const auto owner = lcsc01_register_package(*db, "Redirect", symbols.string(),
                                              (root / "footprints").string());
    auto listed = api::list_component_symbol_libraries(*db, owner);
    REQUIRE(listed.has_value());
    REQUIRE(listed->at("libraries").size() == 1);
    CHECK(listed->at("libraries")[0].at("path") == "Visible.kicad_sym");
    api::StagedImporter importer(*db, *plugins, &matching_store);
    auto request = lcsc01_request(owner, "C817", "lcscsub-redirect");
    request.symbol_library_mode = "existing";
    request.symbol_library_path = "Linked/Hidden.kicad_sym";
    auto rejected = importer.run(request);
    REQUIRE_FALSE(rejected.has_value());
    CHECK(rejected.error().kind() == util::Error::Kind::ValidationError);
    const auto alias_owner = lcsc01_register_package(*db, "Alias root", redirect.string(),
                                                    (root / "alias-footprints").string());
    CHECK_FALSE(api::list_component_symbol_libraries(*db, alias_owner).has_value());
    CHECK(read(outside / "Hidden.kicad_sym").empty());
    CHECK(count_rows(*db, "libraries") == 0);
    CHECK(count_rows(*db, "import_operations") == 0);
    // 联接先解除，临时目录清理不能有机会递归进它的目标。
    std::error_code remove_error;
    CHECK(fs::remove(redirect, remove_error));
    CHECK_FALSE(remove_error);
    CHECK(fs::is_regular_file(outside / "Hidden.kicad_sym"));
}

TEST_CASE_FIXTURE(LibraryFixture, "LCSCSUB file and package changes during plugin execution abort the import")
{
    if (!audit_python_available()) return;
    const auto root = temp.path() / "lcscsub_drift";
    const auto symbols = root / "symbols";
    const auto chosen = symbols / "Chosen.kicad_sym";
    const auto owner = lcsc01_register_package(*db, "Drift", symbols.string(),
                                              (root / "footprints").string());
    const auto scan = temp.path() / "lcscsub_drift_plugins";
    auto plugins = lcsc01_plugins(scan);
    api::StagedImporter importer(*db, *plugins, &matching_store);
    auto request = lcsc01_request(owner, "C818", "lcscsub-drift");
    request.symbol_library_mode = "new";
    request.symbol_library_name = "Chosen";
    const auto literal = [](const auto& text) { return nlohmann::json(text).dump(); };
    std::string prefix;
    bool competitor_file = false;
    bool deleted_existing = false;
    SUBCASE("another process creates the new child")
    {
        competitor_file = true;
        prefix = "import pathlib\n_p=pathlib.Path(" + literal(services::path_to_utf8(chosen)) +
                 ")\n_p.parent.mkdir(parents=True,exist_ok=True)\n_p.write_text('competitor',encoding='utf-8')\n";
    }
    SUBCASE("selected existing child disappears")
    {
        deleted_existing = true;
        write(chosen, "");
        request.symbol_library_mode = "existing";
        request.symbol_library_name.clear();
        request.symbol_library_path = "Chosen.kicad_sym";
        prefix = "import pathlib\npathlib.Path(" + literal(services::path_to_utf8(chosen)) + ").unlink()\n";
    }
    SUBCASE("the package becomes locked")
    {
        prefix = "import sqlite3\n_c=sqlite3.connect(" + literal(services::path_to_utf8(db->path())) +
                 ")\n_c.execute('UPDATE component_libraries SET locked=1 WHERE id=?',(" +
                 literal(owner) + ",))\n_c.commit()\n_c.close()\n";
    }
    SUBCASE("the package becomes disabled")
    {
        prefix = "import sqlite3\n_c=sqlite3.connect(" + literal(services::path_to_utf8(db->path())) +
                 ")\n_c.execute('UPDATE component_libraries SET enabled=0 WHERE id=?',(" +
                 literal(owner) + ",))\n_c.commit()\n_c.close()\n";
    }
    SUBCASE("the package symbol root changes")
    {
        prefix = "import sqlite3\n_c=sqlite3.connect(" + literal(services::path_to_utf8(db->path())) +
                 ")\n_c.execute('UPDATE component_libraries SET symbol_path=? WHERE id=?',(" +
                 literal(services::path_to_utf8(root / "different-symbols")) + "," + literal(owner) +
                 "))\n_c.commit()\n_c.close()\n";
    }
    REQUIRE_FALSE(prefix.empty());
    write(scan / "stub" / "plugin.py", prefix + LCSC01_STUB_PLUGIN_PY);
    auto rejected = importer.run(request);
    if (rejected) MESSAGE(rejected->dump());
    REQUIRE_FALSE(rejected.has_value());
    CHECK(rejected.error().kind() == util::Error::Kind::ValidationError);
    if (competitor_file)
        CHECK(read(chosen) == "competitor");
    else
        CHECK_FALSE(fs::exists(chosen));
    if (deleted_existing) CHECK_FALSE(fs::exists(chosen));
    CHECK_FALSE(fs::exists(root / "footprints" / "Chosen.pretty" / "STUBFP.kicad_mod"));
    CHECK(count_rows(*db, "libraries") == 0);
    CHECK(count_rows(*db, "symbols") == 0);
    CHECK(count_rows(*db, "import_sources") == 0);
    CHECK(count_rows(*db, "import_operations") == 0);
}

TEST_CASE_FIXTURE(LibraryFixture, "LCSCSUB directory and reserved new names never become import destinations")
{
    const auto root = temp.path() / "lcscsub_new_names";
    const auto symbols = root / "symbols";
    fs::create_directories(symbols / "Taken.kicad_sym");
    const auto owner = lcsc01_register_package(*db, "Names", symbols.string(),
                                              (root / "footprints").string());
    plugin::PluginManager plugins(std::vector<fs::path>{});
    api::StagedImporter importer(*db, plugins, &matching_store);
    auto request = lcsc01_request(owner, "C819", "lcscsub-new-name");
    request.symbol_library_mode = "new";
    for (const auto& name : {std::string("Taken"), std::string("../Outside"), std::string("NUL.txt"),
                              std::string("Tail."), std::string("Tail "), std::string(""),
                              std::string("X.kicad_sym.kicad_sym"), std::string(250, 'A')})
    {
        request.symbol_library_name = name;
        auto rejected = importer.run(request);
        REQUIRE_FALSE(rejected.has_value());
        CHECK(rejected.error().kind() == util::Error::Kind::ValidationError);
    }
    CHECK(fs::is_directory(symbols / "Taken.kicad_sym"));
    CHECK(count_rows(*db, "libraries") == 0);
}

TEST_CASE_FIXTURE(LibraryFixture, "LCSCSUB a late new-file claimant survives atomic group publication")
{
    const auto owner = group();
    const auto newly_claimed = file.parent_path() / services::path_from_utf8("Late_中文.kicad_sym");
    const std::string competitor = "(kicad_symbol_lib (version 20231120) (symbol \"OTHER_PROCESS\"))";
    struct ClaimAtPreparedCommit
    {
        fs::path target;
        std::string content;
        bool fired = false;
        bool written = false;
    } claim{newly_claimed, competitor};
    {
        auto session = db->session();
        // prepared日志事务提交前，全部exists/digest预检已经做完，真实文件尚未替换。
        // 这里稳定模拟外部进程恰在这个窗口抢先创建同名目标，无睡眠/时间竞争。
        sqlite3_commit_hook(session.handle(), [](void* value) -> int
        {
            auto& context = *static_cast<ClaimAtPreparedCommit*>(value);
            if (!context.fired)
            {
                context.fired = true;
                std::ofstream output(context.target, std::ios::binary);
                output << context.content;
                output.close();
                context.written = !output.fail();
            }
            return 0;
        }, &claim);
    }
    bool business_called = false;
    io::SourceMutationService mutations(*db);
    auto changed = mutations.apply(
        {io::FileChange{.path = file,
                        .content = "(kicad_symbol_lib (version 20231120) (symbol \"FIRST_CHANGED\"))",
                        .expected_digest = io::content_digest(std::string(source)),
                        .owner = owner},
         io::FileChange{.path = newly_claimed,
                        .content = "(kicad_symbol_lib (version 20231120) (symbol \"OUR_NEW_FILE\"))",
                        .allow_missing = true,
                        .expected_missing = true,
                        .owner = owner}},
        [&](storage::DbSession&) -> util::Result<void>
        {
            business_called = true;
            return {};
        });
    {
        auto session = db->session();
        sqlite3_commit_hook(session.handle(), nullptr, nullptr);
    }
    CHECK(claim.fired);
    CHECK(claim.written);
    CHECK_FALSE(changed.has_value());
    if (!changed)
        CHECK_NOTHROW(nlohmann::json({{"error", changed.error().format_message()}}).dump());
    CHECK_FALSE(business_called);
    CHECK(read(file) == source);
    CHECK(read(newly_claimed) == competitor);
    CHECK(count_rows(*db, "file_mutations") == 0);
    CHECK(count_rows(*db, "libraries") == 0);
    for (const auto& entry : fs::directory_iterator(file.parent_path()))
    {
        CHECK(entry.path().extension() != ".tmp");
        CHECK(entry.path().extension() != ".bak");
    }
}

TEST_CASE_FIXTURE(LibraryFixture, "LCSC01 component library mode imports into an empty package")
{
    if (!audit_python_available())
    {
        WARN("python not available — staged import test skipped");
        return;
    }

    auto root = temp.path() / "lcsc01a";
    auto sym_dir = root / "symbols";
    auto fp_dir = root / "footprints";
    fs::create_directories(sym_dir);
    fs::create_directories(fp_dir);
    auto package_id = lcsc01_register_package(*db, "LCSC", sym_dir.string(), fp_dir.string());

    auto manager = lcsc01_plugins(temp.path() / "plugins_lcsc01a");
    api::StagedImporter importer(*db, *manager, &matching_store);
    auto request = lcsc01_request(package_id, "C801", "lcsc01-a");

    auto result = importer.run(request);
    if (!result)
        MESSAGE("component library import failed: ", result.error().format_message());
    REQUIRE(result.has_value());
    CHECK(result->value("ok", false));

    auto symbol_file = sym_dir / "LCSC.kicad_sym";
    REQUIRE(fs::exists(symbol_file));
    CHECK(read(symbol_file).find("STUB_C801") != std::string::npos);
    CHECK(read(symbol_file).find("\"LCSC:STUBFP\"") != std::string::npos);
    CHECK(fs::exists(fp_dir / "LCSC.pretty" / "STUBFP.kicad_mod"));
    CHECK(result->value("footprint_reference", std::string("")) == "LCSC:STUBFP");
    CHECK(result->value("created_library", false));

    std::string symbol_id = result->value("symbol_id", std::string(""));
    std::string footprint_id = result->value("footprint_id", std::string(""));
    REQUIRE_FALSE(symbol_id.empty());
    REQUIRE_FALSE(footprint_id.empty());

    // 空包没有被提前写行；提交成功后按来源键登记，归属就是选中的包
    std::string library_id;
    {
        auto session = db->session();
        auto library = storage::LibraryRepository(session).find_by_source_key(
            storage::existing_source_key(symbol_file));
        REQUIRE(library.has_value());
        CHECK(library->component_library_id == package_id);
        CHECK(library->name == "LCSC");
        auto symbol = storage::SymbolRepository(session).find_by_id(symbol_id);
        REQUIRE(symbol.has_value());
        CHECK(symbol->library_id() == library->id);
        CHECK(symbol->footprint() == "LCSC:STUBFP");
        auto footprint = storage::FootprintRepository(session).find_by_id(footprint_id);
        REQUIRE(footprint.has_value());
        auto link = storage::RelationshipRepository(session).find_footprint_for_symbol(symbol_id);
        REQUIRE(link.has_value());
        REQUIRE(link->has_value());
        CHECK(**link == footprint_id);
        library_id = library->id;
    }
    // 会话已释放，才能用会自取会话的辅助函数
    CHECK(audit_scalar_text(*db,
                            "SELECT target_library_id FROM import_sources "
                            "WHERE provider='LCSC' AND external_id='C801'") == library_id);

    // 同 operation_id 回放：返回原结果，不写第二遍
    const std::string after_first = read(symbol_file);
    auto replay = importer.run(request);
    REQUIRE(replay.has_value());
    CHECK(replay->value("replayed", false));
    CHECK(replay->value("symbol_id", std::string("")) == symbol_id);
    CHECK(read(symbol_file) == after_first);

    // 不同 operation_id 的同来源导入：最终输出一致 = no-op，UUID 与文件都不变
    auto repeat = request;
    repeat.operation_id = "lcsc01-a2";
    auto again = importer.run(repeat);
    if (!again)
        MESSAGE("repeat import failed: ", again.error().format_message());
    REQUIRE(again.has_value());
    CHECK(again->value("noop", false));
    CHECK(again->value("symbol_id", std::string("")) == symbol_id);
    CHECK(again->value("footprint_id", std::string("")) == footprint_id);
    CHECK(read(symbol_file) == after_first);
    CHECK(count_rows(*db, "symbols") == 1);

    // 同一 operation_id 换了目标包 → 拒绝（摘要身份包含包 ID 与目标路径）
    auto other_root = temp.path() / "lcsc01a_other";
    fs::create_directories(other_root / "symbols");
    fs::create_directories(other_root / "footprints");
    auto other_package = lcsc01_register_package(*db, "LCSC2", (other_root / "symbols").string(),
                                                 (other_root / "footprints").string());
    auto switched = request;
    switched.target_component_library_id = other_package;
    CHECK_FALSE(importer.run(switched).has_value());
    CHECK_FALSE(fs::exists(other_root / "symbols" / "LCSC.kicad_sym"));

    // 同一 operation_id 换了模式 → 拒绝
    auto reused_mode = request;
    reused_mode.footprint_mode = "reuse";
    reused_mode.footprint_id = footprint_id;
    CHECK_FALSE(importer.run(reused_mode).has_value());
}

TEST_CASE_FIXTURE(LibraryFixture, "LCSC01 component library mode reuses a footprint without copying it")
{
    if (!audit_python_available())
    {
        WARN("python not available — staged import test skipped");
        return;
    }

    auto root = temp.path() / "lcsc01b";
    auto sym_dir = root / "symbols";
    auto fp_dir = root / "footprints";
    fs::create_directories(sym_dir);
    fs::create_directories(fp_dir);
    auto package_id = lcsc01_register_package(*db, "LCSC", sym_dir.string(), fp_dir.string());
    auto existing = footprint("CHOSEN");

    auto manager = lcsc01_plugins(temp.path() / "plugins_lcsc01b");
    api::StagedImporter importer(*db, *manager, &matching_store);
    auto request = lcsc01_request(package_id, "C802", "lcsc01-b");
    request.footprint_mode = "reuse";
    request.footprint_id = existing.id();

    auto result = importer.run(request);
    if (!result)
        MESSAGE("reuse import failed: ", result.error().format_message());
    REQUIRE(result.has_value());
    CHECK(result->value("mode", std::string("")) == "reuse");

    auto symbol_file = sym_dir / "LCSC.kicad_sym";
    REQUIRE(fs::exists(symbol_file));
    CHECK(read(symbol_file).find("\"Pkg:CHOSEN\"") != std::string::npos);
    // 复用不写封装文件：包的封装路径里不能出现新建的 .pretty
    CHECK_FALSE(fs::exists(fp_dir / "LCSC.pretty"));
    CHECK(result->value("footprint_id", std::string("")) == existing.id());

    std::string symbol_id = result->value("symbol_id", std::string(""));
    REQUIRE_FALSE(symbol_id.empty());
    {
        auto session = db->session();
        auto symbol = storage::SymbolRepository(session).find_by_id(symbol_id);
        REQUIRE(symbol.has_value());
        CHECK(symbol->footprint() == "Pkg:CHOSEN");
        auto link = storage::RelationshipRepository(session).find_footprint_for_symbol(symbol_id);
        REQUIRE(link.has_value());
        REQUIRE(link->has_value());
        CHECK(**link == existing.id());
    }

    // 同一 operation_id 换一个复用封装 UUID → 拒绝
    auto other = footprint("OTHER");
    auto switched = request;
    switched.footprint_id = other.id();
    CHECK_FALSE(importer.run(switched).has_value());

    // 复用必须显式给候选 UUID：空值直接拒绝，不能默认 new、也不能取 top1
    auto missing_id = request;
    missing_id.operation_id = "lcsc01-b2";
    missing_id.footprint_id.clear();
    auto rejected = importer.run(missing_id);
    if (rejected)
        MESSAGE("reuse without a candidate id was accepted: ", rejected->dump());
    CHECK_FALSE(rejected.has_value());
}

TEST_CASE_FIXTURE(LibraryFixture, "LCSC01 component library mode rejects unusable targets")
{
    if (!audit_python_available())
    {
        WARN("python not available — staged import test skipped");
        return;
    }

    auto root = temp.path() / "lcsc01c";
    auto sym_dir = root / "symbols";
    auto fp_dir = root / "footprints";
    fs::create_directories(sym_dir);
    fs::create_directories(fp_dir);
    auto package_id = lcsc01_register_package(*db, "LCSC", sym_dir.string(), fp_dir.string());
    auto manager = lcsc01_plugins(temp.path() / "plugins_lcsc01c");
    api::StagedImporter importer(*db, *manager, &matching_store);

    // 未知包
    {
        auto request = lcsc01_request("no-such-package", "C803", "lcsc01-c1");
        CHECK_FALSE(importer.run(request).has_value());
    }
    // disabled
    {
        auto off_root = temp.path() / "lcsc01c_off";
        fs::create_directories(off_root / "symbols");
        auto disabled = lcsc01_register_package(*db, "Off", (off_root / "symbols").string(),
                                                (off_root / "footprints").string(), false);
        auto request = lcsc01_request(disabled, "C803", "lcsc01-c2");
        CHECK_FALSE(importer.run(request).has_value());
        CHECK_FALSE(fs::exists(off_root / "symbols" / "LCSC.kicad_sym"));
    }
    // locked
    {
        auto locked_root = temp.path() / "lcsc01c_locked";
        fs::create_directories(locked_root / "symbols");
        auto locked = lcsc01_register_package(*db, "Locked", (locked_root / "symbols").string(),
                                              (locked_root / "footprints").string());
        lcsc01_lock_package(*db, locked);
        auto request = lcsc01_request(locked, "C803", "lcsc01-c3");
        CHECK_FALSE(importer.run(request).has_value());
        CHECK_FALSE(fs::exists(locked_root / "symbols" / "LCSC.kicad_sym"));
    }
    // 缺符号路径 / 缺封装路径
    {
        auto half = lcsc01_register_package(*db, "Half", "", fp_dir.string());
        CHECK_FALSE(importer.run(lcsc01_request(half, "C803", "lcsc01-c4")).has_value());
        auto other_half = lcsc01_register_package(*db, "Half2", sym_dir.string(), "");
        CHECK_FALSE(importer.run(lcsc01_request(other_half, "C803", "lcsc01-c5")).has_value());
        CHECK_FALSE(fs::exists(sym_dir / "LCSC.kicad_sym"));
    }
    // 同时给旧目标与新目标 → 拒绝（新字段独立，不做静默取舍）
    {
        auto request = lcsc01_request(package_id, "C803", "lcsc01-c6");
        request.target_library_id = "some-library-uuid";
        CHECK_FALSE(importer.run(request).has_value());
    }
    // 未知封装模式
    {
        auto request = lcsc01_request(package_id, "C803", "lcsc01-c7");
        request.footprint_mode = "guess";
        CHECK_FALSE(importer.run(request).has_value());
    }
    // 普通文件当符号路径（不是 .kicad_sym 也不是目录）→ 拒绝
    {
        auto plain_root = temp.path() / "lcsc01c_plain";
        auto plain = plain_root / "notasymbol.txt";
        write(plain, "plain");
        auto wrong = lcsc01_register_package(*db, "Wrong", plain.string(), fp_dir.string());
        auto request = lcsc01_request(wrong, "C803", "lcsc01-c8");
        CHECK_FALSE(importer.run(request).has_value());
    }
    // 不存在的符号路径按「待创建目录」处理：其下建 LCSC.kicad_sym
    {
        auto fresh_root = temp.path() / "lcsc01c_fresh";
        auto fresh_sym = fresh_root / "not-yet-there";
        auto fresh_fp = fresh_root / "footprints";
        fs::create_directories(fresh_fp);
        auto fresh = lcsc01_register_package(*db, "Fresh", fresh_sym.string(), fresh_fp.string());
        auto request = lcsc01_request(fresh, "C803", "lcsc01-c9");
        auto created = importer.run(request);
        if (!created)
            MESSAGE("to-be-created directory target rejected: ", created.error().format_message());
        REQUIRE(created.has_value());
        CHECK(fs::exists(fresh_sym / "LCSC.kicad_sym"));
    }
    // 已有符号库行属于别的包 → 拒绝，且不改旧归属
    {
        auto foreign_root = temp.path() / "lcsc01c_foreign";
        auto foreign_sym = foreign_root / "symbols";
        fs::create_directories(foreign_sym);
        auto foreign_file = foreign_sym / "LCSC.kicad_sym";
        write(foreign_file, "(kicad_symbol_lib (version 20231120) (generator KiCad_Forge)\n"
                            "  (symbol \"OTHER_PART\" (property \"Reference\" \"U\"))\n)\n");
        auto other_package = lcsc01_register_package(*db, "Other", foreign_sym.string(),
                                                     (foreign_root / "footprints").string());
        {
            auto session = db->session();
            core::LibraryMeta meta;
            meta.name = "LCSC";
            meta.file_path = foreign_file;
            meta.component_library_id = other_package;
            REQUIRE(storage::LibraryRepository(session).insert(meta).has_value());
        }
        const std::string before = read(foreign_file);
        auto mine = lcsc01_register_package(*db, "Mine", foreign_sym.string(),
                                            (foreign_root / "footprints").string());
        auto request = lcsc01_request(mine, "C803", "lcsc01-c10");
        auto denied = importer.run(request);
        if (denied)
            MESSAGE("foreign-owned library was overwritten: ", denied->dump());
        CHECK_FALSE(denied.has_value());
        CHECK(read(foreign_file) == before);
        auto session = db->session();
        auto row = storage::LibraryRepository(session).find_by_source_key(
            storage::existing_source_key(foreign_file));
        REQUIRE(row.has_value());
        CHECK(row->component_library_id == other_package);  // 旧归属没被改
    }
}

TEST_CASE_FIXTURE(LibraryFixture, "LCSC01 component library mode honors direct symbol file and .pretty paths")
{
    if (!audit_python_available())
    {
        WARN("python not available — staged import test skipped");
        return;
    }

    auto root = temp.path() / "lcsc01d";
    auto direct = root / "Direct.kicad_sym";
    write(direct, "(kicad_symbol_lib (version 20231120) (generator KiCad_Forge)\n"
                  "  (symbol \"EXISTING\" (property \"Reference\" \"U\"))\n)\n");
    auto pretty = root / "Pkgs.pretty";
    fs::create_directories(pretty);
    auto package_id = lcsc01_register_package(*db, "Direct", direct.string(), pretty.string());

    auto manager = lcsc01_plugins(temp.path() / "plugins_lcsc01d");
    api::StagedImporter importer(*db, *manager, &matching_store);
    auto request = lcsc01_request(package_id, "C804", "lcsc01-d");

    auto result = importer.run(request);
    if (!result)
        MESSAGE("direct-path import failed: ", result.error().format_message());
    REQUIRE(result.has_value());

    const std::string merged = read(direct);
    CHECK(merged.find("EXISTING") != std::string::npos);  // 原有符号保留
    CHECK(merged.find("STUB_C804") != std::string::npos);
    CHECK(merged.find("\"Pkgs:STUBFP\"") != std::string::npos);  // 前缀 = .pretty 的 stem
    CHECK(fs::exists(pretty / "STUBFP.kicad_mod"));
    CHECK_FALSE(fs::exists(pretty / "Pkgs.pretty"));  // 不再多套一层
    CHECK(result->value("footprint_reference", std::string("")) == "Pkgs:STUBFP");

    {
        auto session = db->session();
        auto library = storage::LibraryRepository(session).find_by_source_key(
            storage::existing_source_key(direct));
        REQUIRE(library.has_value());
        CHECK(library->name == "Direct");
        CHECK(library->component_library_id == package_id);
    }
}

TEST_CASE_FIXTURE(LibraryFixture, "LCSC01 same-named packages stay distinct by id and path")
{
    if (!audit_python_available())
    {
        WARN("python not available — staged import test skipped");
        return;
    }

    auto root = temp.path() / "lcsc01e";
    auto first_root = root / "first";
    auto second_root = root / "second";
    fs::create_directories(first_root / "symbols");
    fs::create_directories(second_root / "symbols");
    auto first_package = lcsc01_register_package(*db, "Same", (first_root / "symbols").string(),
                                                 (first_root / "footprints").string());
    auto second_package = lcsc01_register_package(*db, "Same", (second_root / "symbols").string(),
                                                  (second_root / "footprints").string());
    REQUIRE(first_package != second_package);

    auto manager = lcsc01_plugins(temp.path() / "plugins_lcsc01e");
    api::StagedImporter importer(*db, *manager, &matching_store);

    auto first = importer.run(lcsc01_request(first_package, "C805", "lcsc01-e1"));
    if (!first)
        MESSAGE("first package import failed: ", first.error().format_message());
    REQUIRE(first.has_value());
    auto second = importer.run(lcsc01_request(second_package, "C805", "lcsc01-e2"));
    if (!second)
        MESSAGE("second package import failed: ", second.error().format_message());
    REQUIRE(second.has_value());

    // 两个包各自成库：文件、归属、符号行都不混
    CHECK(fs::exists(first_root / "symbols" / "LCSC.kicad_sym"));
    CHECK(fs::exists(second_root / "symbols" / "LCSC.kicad_sym"));
    CHECK(fs::exists(first_root / "footprints" / "LCSC.pretty" / "STUBFP.kicad_mod"));
    CHECK(fs::exists(second_root / "footprints" / "LCSC.pretty" / "STUBFP.kicad_mod"));
    {
        auto session = db->session();
        auto first_library = storage::LibraryRepository(session).find_by_source_key(
            storage::existing_source_key(first_root / "symbols" / "LCSC.kicad_sym"));
        REQUIRE(first_library.has_value());
        CHECK(first_library->component_library_id == first_package);
        auto second_library = storage::LibraryRepository(session).find_by_source_key(
            storage::existing_source_key(second_root / "symbols" / "LCSC.kicad_sym"));
        REQUIRE(second_library.has_value());
        CHECK(second_library->component_library_id == second_package);
        CHECK(first_library->id != second_library->id);
        CHECK(first->value("symbol_id", std::string("")) !=
              second->value("symbol_id", std::string("")));
    }
    // 会话已释放，才能用会自取会话的辅助函数
    // 同一个来源编号在两个包里各有一条映射（目标库不同不是重复导入）
    CHECK(count_rows(*db, "import_sources") == 2);
}

TEST_CASE_FIXTURE(LibraryFixture, "LCSC01 a failed commit restores the file and leaves no orphan rows")
{
    if (!audit_python_available())
    {
        WARN("python not available — staged import test skipped");
        return;
    }

    auto root = temp.path() / "lcsc01f";
    auto sym_dir = root / "symbols";
    auto fp_dir = root / "footprints";
    fs::create_directories(sym_dir);
    fs::create_directories(fp_dir);
    auto package_id = lcsc01_register_package(*db, "LCSC", sym_dir.string(), fp_dir.string());

    auto manager = lcsc01_plugins(temp.path() / "plugins_lcsc01f");
    api::StagedImporter importer(*db, *manager, &matching_store);
    auto first = importer.run(lcsc01_request(package_id, "C806", "lcsc01-f1"));
    if (!first)
        MESSAGE("first import failed: ", first.error().format_message());
    REQUIRE(first.has_value());

    auto symbol_file = sym_dir / "LCSC.kicad_sym";
    const std::string before = read(symbol_file);
    const auto footprint_file = fp_dir / "LCSC.pretty" / "STUBFP.kicad_mod";
    const std::string footprint_before = read(footprint_file);

    // 桩插件的 "X" 尾缀：不同来源编号、相同符号名 —— 业务事务必然冲突
    auto conflicting = lcsc01_request(package_id, "C806X", "lcsc01-f2");
    auto failed = importer.run(conflicting);
    if (failed)
        MESSAGE("same-name conflict was accepted: ", failed->dump());
    REQUIRE_FALSE(failed.has_value());
    CHECK(failed.error().kind() == util::Error::Kind::ValidationError);

    // 文件回到原状、没有孤立行、恢复日志不留残渣
    CHECK(read(symbol_file) == before);
    CHECK(read(footprint_file) == footprint_before);
    CHECK(count_rows(*db, "symbols") == 1);
    CHECK(count_rows(*db, "import_sources") == 1);
    CHECK(count_rows(*db, "import_operations") == 1);
    // 首次导入已结案，失败的操作也已移除 prepared 记录。
    CHECK(count_rows(*db, "file_mutations") == 0);
    CHECK(audit_scalar_int(*db, "SELECT COUNT(*) FROM file_mutations WHERE state='prepared'") ==
          0);
    CHECK_FALSE(fs::exists(sym_dir / "LCSC.pretty"));
}

TEST_CASE_FIXTURE(LibraryFixture, "LCSC01 component library mode propagates source lookup failures")
{
    if (!audit_python_available())
    {
        WARN("python not available — staged import test skipped");
        return;
    }

    auto root = temp.path() / "lcsc01g";
    auto sym_dir = root / "symbols";
    auto fp_dir = root / "footprints";
    fs::create_directories(sym_dir);
    fs::create_directories(fp_dir);
    auto package_id = lcsc01_register_package(*db, "LCSC", sym_dir.string(), fp_dir.string());

    auto manager = lcsc01_plugins(temp.path() / "plugins_lcsc01g");
    api::StagedImporter importer(*db, *manager, &matching_store);
    auto request = lcsc01_request(package_id, "C809", "lcsc01-g1");
    REQUIRE(importer.run(request).has_value());

    auto symbol_file = sym_dir / "LCSC.kicad_sym";
    const std::string before = read(symbol_file);
    auto denied_request = request;
    denied_request.operation_id = "lcsc01-g2";

    {
        auto session = db->session();
        REQUIRE(sqlite3_set_authorizer(session.handle(), deny_import_sources_read, nullptr) ==
                SQLITE_OK);
    }
    auto denied = importer.run(denied_request);
    {
        auto session = db->session();
        sqlite3_set_authorizer(session.handle(), nullptr, nullptr);
    }
    if (denied)
        MESSAGE("denied source lookup still imported: ", denied->dump());
    REQUIRE_FALSE(denied.has_value());
    CHECK(denied.error().kind() == util::Error::Kind::DbError);

    CHECK(read(symbol_file) == before);
    CHECK(count_rows(*db, "symbols") == 1);
    CHECK(count_rows(*db, "import_sources") == 1);
    CHECK(count_rows(*db, "import_operations") == 1);
    CHECK(count_rows(*db, "file_mutations") == 0);
    CHECK(audit_scalar_int(*db, "SELECT COUNT(*) FROM file_mutations WHERE state='prepared'") ==
          0);
    CHECK(fs::exists(fp_dir / "LCSC.pretty" / "STUBFP.kicad_mod"));
    // 查询失败不能顺手建第二个包目录
    CHECK_FALSE(fs::exists(sym_dir / "LCSC.pretty"));
}

// ------------------------------------------------------------
// LCSC01-J：符号表读取失败必须报错回滚
// 只拒 symbols 的读（其它 SELECT/INSERT 放行）：空包首导必须 DbError，
// 文件与新登记的符号库行一起回滚，不能把读失败当成「库里没有同名符号」插第二行。
// ------------------------------------------------------------
TEST_CASE_FIXTURE(LibraryFixture, "LCSC01 a failed symbol table read aborts the component import")
{
    if (!audit_python_available())
    {
        WARN("python not available — staged import test skipped");
        return;
    }

    auto root = temp.path() / "lcsc01j";
    auto sym_dir = root / "symbols";
    auto fp_dir = root / "footprints";
    fs::create_directories(sym_dir);
    fs::create_directories(fp_dir);
    auto package_id = lcsc01_register_package(*db, "LCSC", sym_dir.string(), fp_dir.string());

    auto manager = lcsc01_plugins(temp.path() / "plugins_lcsc01j");
    api::StagedImporter importer(*db, *manager, &matching_store);
    auto request = lcsc01_request(package_id, "C810", "lcsc01-j1");

    const int libraries_before = count_rows(*db, "libraries");
    const int sources_before = count_rows(*db, "import_sources");

    {
        auto session = db->session();
        REQUIRE(sqlite3_set_authorizer(session.handle(), deny_symbols_read, nullptr) == SQLITE_OK);
    }
    auto denied = importer.run(request);
    {
        auto session = db->session();
        sqlite3_set_authorizer(session.handle(), nullptr, nullptr);
    }
    if (denied)
        MESSAGE("denied symbol read still imported: ", denied->dump());
    REQUIRE_FALSE(denied.has_value());
    CHECK(denied.error().kind() == util::Error::Kind::DbError);

    // 文件、符号库登记行、来源映射、操作记录全部回滚
    CHECK_FALSE(fs::exists(sym_dir / "LCSC.kicad_sym"));
    // 变更过程中新建的封装产物必须撤掉（恢复系统只回滚文件，不回滚自己建的目录）
    CHECK_FALSE(fs::exists(fp_dir / "LCSC.pretty" / "STUBFP.kicad_mod"));
    CHECK(count_rows(*db, "libraries") == libraries_before);
    CHECK(count_rows(*db, "symbols") == 0);
    CHECK(count_rows(*db, "import_sources") == sources_before);
    CHECK(count_rows(*db, "import_operations") == 0);
    CHECK(count_rows(*db, "file_mutations") == 0);
}

// ------------------------------------------------------------
// LCSC01-H：existence 预期覆盖「目标以目录形态出现」
// 只断言 allow_missing 时，目录（或任何不可读目标）会被当成「不存在的新文件」，
// 一路走到替换阶段才失败；必须和「文件被抢先建出来」一样在锁内直接拒绝。
// ------------------------------------------------------------
TEST_CASE_FIXTURE(LibraryFixture, "LCSC01 expected_missing refuses a target that appeared as a directory")
{
    auto target = temp.path() / "symbols" / "pkgdir.kicad_sym";
    fs::create_directories(target);  // 目标以目录形态出现（不是常规文件）
    auto owner = group();

    io::SourceMutationService mutations(*db);
    auto ok = [](storage::DbSession&) -> util::Result<void> { return {}; };
    auto result = mutations.apply({io::FileChange{.path = target,
                                                  .content = "(kicad_symbol_lib (version 20231120))",
                                                  .allow_missing = true,
                                                  .expected_missing = true,
                                                  .owner = owner}},
                                  ok);
    if (result)
        MESSAGE("directory was overwritten as a new file");
    REQUIRE_FALSE(result.has_value());
    CHECK(result.error().kind() == util::Error::Kind::ValidationError);
    CHECK(fs::is_directory(target));  // 别人的目录原样保留
    CHECK(count_rows(*db, "file_mutations") == 0);

    // 目录存在但没有 existence 预期时，同样不能把它当新文件覆盖
    auto second = mutations.apply({io::FileChange{.path = target,
                                                  .content = "(kicad_symbol_lib (version 20231120))",
                                                  .allow_missing = true,
                                                  .owner = owner}},
                                  ok);
    CHECK_FALSE(second.has_value());
    CHECK(fs::is_directory(target));
    CHECK(count_rows(*db, "file_mutations") == 0);
}

// ------------------------------------------------------------
// LCSC01-I：旧符号库入口语义不变（直接给符号库 UUID）
// 新增 target_component_library_id 是独立字段，不能改变旧请求的行为。
// ------------------------------------------------------------
TEST_CASE_FIXTURE(LibraryFixture, "LCSC01 the legacy symbol library entry keeps its behavior")
{
    if (!audit_python_available())
    {
        WARN("python not available — staged import test skipped");
        return;
    }

    auto root = temp.path() / "lcsc01i";
    auto sym_dir = root / "symbols";
    auto fp_dir = root / "footprints";
    auto target = sym_dir / "Legacy.kicad_sym";
    write(target, "(kicad_symbol_lib (version 20231120) (generator KiCad_Forge)\n"
                  "  (symbol \"EXISTING\" (property \"Reference\" \"U\"))\n)\n");
    auto library_id = audit_register_user_library(*db, target, sym_dir, fp_dir);

    auto manager = lcsc01_plugins(temp.path() / "plugins_lcsc01i");
    api::StagedImporter importer(*db, *manager, &matching_store);
    api::StagedImporter::Request request;
    request.plugin_id = "stub.lcsc";
    request.external_id = "C810";
    request.target_library_id = library_id;  // 旧入口：符号库 UUID
    request.footprint_mode = "new";
    request.operation_id = "lcsc01-i";

    auto result = importer.run(request);
    if (!result)
        MESSAGE("legacy entry failed: ", result.error().format_message());
    REQUIRE(result.has_value());
    CHECK(read(target).find("STUB_C810") != std::string::npos);
    CHECK(read(target).find("\"Legacy:STUBFP\"") != std::string::npos);
    CHECK(fs::exists(fp_dir / "Legacy.pretty" / "STUBFP.kicad_mod"));
}

// ============================================================
// LCSC01-K：HTTP 请求体解析（README/docs 的嵌套写法与旧的顶层写法等价）
// 解析实现在 staged_import.cpp，routes 与测试共用同一份，避免文档/解析两套写法。
// ============================================================
namespace
{
const char* kPackageId = "11111111-1111-1111-1111-111111111111";
const char* kFootprintA = "aaaaaaaa-aaaa-aaaa-aaaa-aaaaaaaaaaaa";
const char* kFootprintB = "bbbbbbbb-bbbb-bbbb-bbbb-bbbbbbbbbbbb";

nlohmann::json component_body(const nlohmann::json& choice)
{
    nlohmann::json body{{"lcsc_id", "C14663"}, {"target_component_library_id", kPackageId}};
    if (!choice.is_null())
        body["footprint_choice"] = choice;
    return body;
}
}  // namespace

TEST_CASE_FIXTURE(LibraryFixture, "LCSC01 request parsing accepts nested and top-level footprint ids")
{
    // 文档示例写法 footprint_choice.footprint_id
    auto nested = api::parse_staged_request(
        component_body({{"mode", "reuse"}, {"footprint_id", kFootprintA}}),
        "com.kicad_forge.lcsc_import", "import");
    if (!nested)
        MESSAGE("nested footprint_id rejected: ", nested.error().format_message());
    REQUIRE(nested.has_value());
    CHECK(nested->request.footprint_mode == "reuse");
    CHECK(nested->request.footprint_id == kFootprintA);
    CHECK(nested->request.external_id == "C14663");
    CHECK(nested->request.provider == "LCSC");  // 缺省 provider 保持 LCSC

    // footprint_choice.id 别名
    auto alias = api::parse_staged_request(component_body({{"mode", "reuse"}, {"id", kFootprintA}}),
                                           "com.kicad_forge.lcsc_import", "import");
    REQUIRE(alias.has_value());
    CHECK(alias->request.footprint_id == kFootprintA);

    // 旧前端的顶层 footprint_id
    auto top = component_body({{"mode", "reuse"}});
    top["footprint_id"] = kFootprintA;
    auto top_parsed = api::parse_staged_request(top, "com.kicad_forge.lcsc_import", "import");
    REQUIRE(top_parsed.has_value());
    CHECK(top_parsed->request.footprint_id == kFootprintA);

    // 三处写法给出同一个 UUID：一致就接受
    auto same =
        component_body({{"mode", "reuse"}, {"id", kFootprintA}, {"footprint_id", kFootprintA}});
    same["footprint_id"] = kFootprintA;
    auto same_parsed = api::parse_staged_request(same, "com.kicad_forge.lcsc_import", "import");
    REQUIRE(same_parsed.has_value());
    CHECK(same_parsed->request.footprint_id == kFootprintA);

    // 同给不同 UUID：请求自相矛盾，必须拒绝
    auto conflict = component_body({{"mode", "reuse"}, {"id", kFootprintA}});
    conflict["footprint_id"] = kFootprintB;
    auto conflict_parsed =
        api::parse_staged_request(conflict, "com.kicad_forge.lcsc_import", "import");
    REQUIRE_FALSE(conflict_parsed.has_value());
    CHECK(conflict_parsed.error().kind() == util::Error::Kind::ValidationError);
    CHECK(conflict_parsed.error().format_message().find("agree") != std::string::npos);

    // 组件包模式缺 footprint_choice / reuse 缺 ID
    auto missing_choice =
        api::parse_staged_request(component_body(nullptr), "com.kicad_forge.lcsc_import", "import");
    REQUIRE_FALSE(missing_choice.has_value());
    CHECK(missing_choice.error().format_message().find("footprint_choice is required") !=
          std::string::npos);
    auto missing_id = api::parse_staged_request(component_body({{"mode", "reuse"}}),
                                                "com.kicad_forge.lcsc_import", "import");
    REQUIRE_FALSE(missing_id.has_value());
    CHECK(missing_id.error().format_message().find("reuse requires") != std::string::npos);

    // new 不能保留任何旧 UUID（嵌套与顶层都算）
    auto new_with_id = api::parse_staged_request(component_body({{"mode", "new"}, {"id", kFootprintA}}),
                                                 "com.kicad_forge.lcsc_import", "import");
    REQUIRE_FALSE(new_with_id.has_value());
    CHECK(new_with_id.error().format_message().find("only valid in reuse mode") !=
          std::string::npos);
    auto new_with_top = component_body({{"mode", "new"}});
    new_with_top["footprint_id"] = kFootprintA;
    auto new_top_parsed =
        api::parse_staged_request(new_with_top, "com.kicad_forge.lcsc_import", "import");
    REQUIRE_FALSE(new_top_parsed.has_value());
    CHECK(new_top_parsed.error().format_message().find("only valid in reuse mode") !=
          std::string::npos);
    auto plain_new = api::parse_staged_request(component_body({{"mode", "new"}}),
                                               "com.kicad_forge.lcsc_import", "import");
    REQUIRE(plain_new.has_value());
    CHECK(plain_new->request.footprint_id.empty());  // new 不保留任何旧 UUID

    // 非法 mode 的消息保持原样
    auto bad_mode = api::parse_staged_request(component_body({{"mode", "top"}}),
                                              "com.kicad_forge.lcsc_import", "import");
    REQUIRE_FALSE(bad_mode.has_value());
    CHECK(bad_mode.error().format_message().find("Unknown footprint mode") != std::string::npos);

    // 类型错误：给具体消息，不落 "Execute error"
    auto bad_nested = component_body({{"mode", "reuse"}, {"id", 42}});
    auto bad_nested_parsed =
        api::parse_staged_request(bad_nested, "com.kicad_forge.lcsc_import", "import");
    REQUIRE_FALSE(bad_nested_parsed.has_value());
    CHECK(bad_nested_parsed.error().format_message() == "footprint_choice.id must be a string");
    auto bad_top = component_body({{"mode", "reuse"}});
    bad_top["footprint_id"] = 7;
    auto bad_top_parsed =
        api::parse_staged_request(bad_top, "com.kicad_forge.lcsc_import", "import");
    REQUIRE_FALSE(bad_top_parsed.has_value());
    CHECK(bad_top_parsed.error().format_message() == "footprint_id must be a string");
    // provider 的类型检查必须发生在取用之前（先 value() 会抛异常被外层吞掉）
    auto provider_body = component_body({{"mode", "new"}});
    provider_body["provider"] = 3;
    auto provider_parsed =
        api::parse_staged_request(provider_body, "com.kicad_forge.lcsc_import", "import");
    REQUIRE_FALSE(provider_parsed.has_value());
    CHECK(provider_parsed.error().format_message() == "provider must be a string");
    CHECK(provider_parsed.error().kind() == util::Error::Kind::ValidationError);
    auto bad_choice_type = component_body(nlohmann::json::array());
    auto bad_choice_parsed =
        api::parse_staged_request(bad_choice_type, "com.kicad_forge.lcsc_import", "import");
    REQUIRE_FALSE(bad_choice_parsed.has_value());
    CHECK(bad_choice_parsed.error().format_message() == "footprint_choice must be an object");

    // 旧符号库入口：footprint_choice 可省略，mode 默认 new，library/name 透出给调用方查库
    nlohmann::json legacy{{"lcsc_id", "C1"}, {"target_library_id", "lib-uuid"}};
    auto legacy_parsed = api::parse_staged_request(legacy, "stub.lcsc", "import");
    REQUIRE(legacy_parsed.has_value());
    CHECK(legacy_parsed->request.footprint_mode == "new");
    CHECK(legacy_parsed->request.target_library_id == "lib-uuid");
    CHECK(legacy_parsed->legacy_library.empty());
    nlohmann::json legacy_choice{{"lcsc_id", "C1"},
                                 {"target_library_id", "lib-uuid"},
                                 {"footprint_choice",
                                  {{"mode", "reuse"}, {"library", "Pkgs"}, {"name", "STUBFP"}}}};
    auto legacy_named = api::parse_staged_request(legacy_choice, "stub.lcsc", "import");
    REQUIRE(legacy_named.has_value());
    CHECK(legacy_named->request.footprint_mode == "reuse");
    CHECK(legacy_named->request.footprint_id.empty());  // 等调用方按 (库, 名) 唯一定位
    CHECK(legacy_named->legacy_library == "Pkgs");
    CHECK(legacy_named->legacy_name == "STUBFP");
}

// ============================================================
// LCSC01-L：编号规范化发生在任何幂等/来源逻辑之前（真实 LCSC 插件 + 元件库包模式）
// ' c123 ' / C123 / 123 必须落在同一条来源上；非法编号在插件执行之前拒绝；
// 第三方插件的通用外部编号不受这条规则影响。
// ============================================================
namespace
{
const char* LCSC01_REAL_MANIFEST = R"JSON({
  "id": "com.kicad_forge.lcsc_import",
  "name": "Stub LCSC (offline)",
  "version": "1.0.0",
  "actions": [ { "id": "import", "name": "Import", "protocol": "staged-import-v1" } ]
})JSON";

/// 离线桩：只按宿主给的（已规范化的）编号产出固定产物，不联网；
/// 每次执行在插件目录里追加一行，用来证明「非法编号没有执行插件」。
const char* LCSC01_REAL_STUB_PY = R"PY(
import json, os, sys
args = json.loads(sys.argv[2]) if len(sys.argv) > 2 else {}
staging = args.get("staging_dir", "")
here = os.path.dirname(os.path.abspath(__file__))
with open(os.path.join(here, "invocations.log"), "a", encoding="utf-8") as log:
    log.write("run\n")
lcsc = args.get("lcsc_id", "")
name = "STUB_" + lcsc
os.makedirs(staging, exist_ok=True)
symbol = ('(symbol "%s" (property "Reference" "U") (property "Footprint" "old:fp")'
          ' (property "Stamp" "%s"))') % (name, lcsc)
with open(os.path.join(staging, name + ".kicad_sym"), "w", encoding="utf-8") as f:
    f.write("(kicad_symbol_lib (version 20231120) (generator stub)\n" + symbol + "\n)\n")
with open(os.path.join(staging, "STUBFP.kicad_mod"), "w", encoding="utf-8") as f:
    f.write('(footprint "STUBFP" (layer "F.Cu"))')
manifest = {"protocol": "staged-import-v1", "lcsc_id": lcsc,
            "symbols": [{"name": name, "file": name + ".kicad_sym"}],
            "footprint": {"name": "STUBFP", "file": "STUBFP.kicad_mod"}}
with open(os.path.join(staging, "manifest.json"), "w", encoding="utf-8") as f:
    json.dump(manifest, f)
print(json.dumps({"ok": True}))
)PY";

/// 真实 LCSC 插件 ID 的请求（离线桩按这个 ID 注册）
api::StagedImporter::Request lcsc01_real_request(const std::string& package_id,
                                                 const std::string& external_id,
                                                 const std::string& operation_id)
{
    auto request = lcsc01_request(package_id, external_id, operation_id);
    request.plugin_id = "com.kicad_forge.lcsc_import";
    return request;
}

int count_lines(const fs::path& path)
{
    const std::string text = read(path);
    int lines = 0;
    for (char c : text)
        if (c == '\n')
            ++lines;
    return lines;
}
}  // namespace

TEST_CASE_FIXTURE(LibraryFixture, "LCSC01 the LCSC part number is canonicalized before source identity")
{
    if (!audit_python_available())
    {
        WARN("python not available — staged import test skipped");
        return;
    }

    auto root = temp.path() / "lcsc01l";
    auto sym_dir = root / "symbols";
    auto fp_dir = root / "footprints";
    fs::create_directories(sym_dir);
    fs::create_directories(fp_dir);
    auto package_id = lcsc01_register_package(*db, "LCSC", sym_dir.string(), fp_dir.string());

    auto scan = temp.path() / "plugins_lcsc01l";
    write(scan / "lcsc" / "manifest.json", LCSC01_REAL_MANIFEST);
    write(scan / "lcsc" / "plugin.py", LCSC01_REAL_STUB_PY);
    plugin::PluginManager manager({scan});
    manager.discover();

    api::StagedImporter importer(*db, manager, &matching_store);
    auto symbol_file = sym_dir / "LCSC.kicad_sym";
    auto mark = scan / "lcsc" / "invocations.log";

    // 首导用原始写法 ' c123 '：宿主先规范成 C123 再算来源/摘要并交给插件
    auto first = importer.run(lcsc01_real_request(package_id, " c123 ", "lcsc01-l1"));
    if (!first)
        MESSAGE("canonical first import failed: ", first.error().format_message());
    REQUIRE(first.has_value());
    CHECK(first->value("lcsc_id", std::string("")) == "C123");
    CHECK(read(symbol_file).find("STUB_C123") != std::string::npos);
    CHECK(read(symbol_file).find(" c123 ") == std::string::npos);
    const std::string symbol_id = first->value("symbol_id", std::string(""));
    REQUIRE_FALSE(symbol_id.empty());
    CHECK(count_lines(mark) == 1);

    // 规范写法 + 同一个 operation_id：摘要一致 → 回放，不重跑插件
    auto replay = importer.run(lcsc01_real_request(package_id, "C123", "lcsc01-l1"));
    if (!replay)
        MESSAGE("canonical replay rejected: ", replay.error().format_message());
    REQUIRE(replay.has_value());
    CHECK(replay->value("replayed", false));
    CHECK(replay->value("symbol_id", std::string("")) == symbol_id);
    CHECK(count_lines(mark) == 1);

    // 纯数字、不同 operation_id：同源同产物 → no-op，一条来源、同一个符号
    auto digits = importer.run(lcsc01_real_request(package_id, "123", "lcsc01-l2"));
    if (!digits)
        MESSAGE("digit form treated as a different source: ", digits.error().format_message());
    REQUIRE(digits.has_value());
    CHECK(digits->value("noop", false));
    CHECK(digits->value("symbol_id", std::string("")) == symbol_id);
    CHECK(count_rows(*db, "import_sources") == 1);
    CHECK(count_rows(*db, "symbols") == 1);
    CHECK(count_lines(mark) == 2);

    // 非法编号：插件没有被执行，文件与数据库一个字节都没动
    const std::string before = read(symbol_file);
    auto invalid_id = importer.run(lcsc01_real_request(package_id, "C12A3", "lcsc01-l3"));
    if (invalid_id)
        MESSAGE("invalid part number was imported: ", invalid_id->dump());
    REQUIRE_FALSE(invalid_id.has_value());
    CHECK(invalid_id.error().kind() == util::Error::Kind::ValidationError);
    CHECK(invalid_id.error().format_message().find("Invalid LCSC part number") != std::string::npos);
    CHECK(count_lines(mark) == 2);  // 插件没有被执行
    CHECK(read(symbol_file) == before);
    CHECK(count_rows(*db, "import_sources") == 1);
    CHECK(count_rows(*db, "symbols") == 1);
    // l1（首导）与 l2（no-op）各一条；非法编号那次没有留下任何记录
    CHECK(count_rows(*db, "import_operations") == 2);

    // 第三方插件的通用外部编号不受 LCSC 规则约束：原样进插件、原样登记
    auto other_root = temp.path() / "lcsc01l2";
    auto other_sym = other_root / "symbols";
    auto other_fp = other_root / "footprints";
    fs::create_directories(other_sym);
    fs::create_directories(other_fp);
    auto other_package = lcsc01_register_package(*db, "Other", other_sym.string(), other_fp.string());
    auto other_plugins = lcsc01_plugins(temp.path() / "plugins_lcsc01l2");
    api::StagedImporter other_importer(*db, *other_plugins, &matching_store);
    auto third = other_importer.run(lcsc01_request(other_package, "abc123", "lcsc01-l4"));
    if (!third)
        MESSAGE("third-party external id was rewritten: ", third.error().format_message());
    REQUIRE(third.has_value());
    CHECK(third->value("lcsc_id", std::string("")) == "abc123");
    CHECK(read(other_sym / "LCSC.kicad_sym").find("STUB_abc123") != std::string::npos);
}

// ============================================================
// LCSC01-M：封装路径尾部分隔符不能让 .pretty 判定失效
// '…/Pkgs.pretty/' 必须仍然落在 Pkgs.pretty 本身，不能再套一层 <stem>.pretty。
// ============================================================
TEST_CASE_FIXTURE(LibraryFixture, "LCSC01 a trailing separator on the .pretty path does not nest a directory")
{
    if (!audit_python_available())
    {
        WARN("python not available — staged import test skipped");
        return;
    }

    auto root = temp.path() / "lcsc01m";
    auto direct = root / "Trail.kicad_sym";
    write(direct, "(kicad_symbol_lib (version 20231120) (generator KiCad_Forge)\n"
                  "  (symbol \"EXISTING\" (property \"Reference\" \"U\"))\n)\n");
    auto pretty = root / "Pkgs.pretty";
    fs::create_directories(pretty);
    // 用户配置里带了尾部分隔符（Windows 上同样会出现在界面上）
    auto package_id =
        lcsc01_register_package(*db, "Trail", direct.string(), pretty.string() + "/");

    auto manager = lcsc01_plugins(temp.path() / "plugins_lcsc01m");
    api::StagedImporter importer(*db, *manager, &matching_store);
    auto request = lcsc01_request(package_id, "C811", "lcsc01-m");
    auto result = importer.run(request);
    if (!result)
        MESSAGE("trailing-separator import failed: ", result.error().format_message());
    REQUIRE(result.has_value());

    CHECK(result->value("footprint_reference", std::string("")) == "Pkgs:STUBFP");
    CHECK(fs::exists(pretty / "STUBFP.kicad_mod"));
    // 没有嵌套的第二层 .pretty（修复前会新建 Pkgs.pretty/Trail.pretty 并引用 Trail:）
    CHECK_FALSE(fs::exists(pretty / "Trail.pretty"));
    CHECK_FALSE(fs::exists(pretty / "LCSC.pretty"));
    CHECK_FALSE(fs::exists(root / "Trail.pretty"));
    CHECK(read(direct).find("EXISTING") != std::string::npos);
    CHECK(read(direct).find("\"Pkgs:STUBFP\"") != std::string::npos);

    // 数据库里的落点与引用前缀和磁盘一致
    const std::string footprint_id = result->value("footprint_id", std::string(""));
    const std::string symbol_id = result->value("symbol_id", std::string(""));
    REQUIRE_FALSE(footprint_id.empty());
    REQUIRE_FALSE(symbol_id.empty());
    {
        auto session = db->session();
        auto footprint = storage::FootprintRepository(session).find_by_id(footprint_id);
        REQUIRE(footprint.has_value());
        CHECK(footprint->footprint_lib_name() == "Pkgs");
        CHECK(fs::path(footprint->library_path()) == pretty / "STUBFP.kicad_mod");
        auto symbol = storage::SymbolRepository(session).find_by_id(symbol_id);
        REQUIRE(symbol.has_value());
        CHECK(symbol->footprint() == "Pkgs:STUBFP");
    }
}

// ============================================================
// LCSC01-N：existence 预期不跟随符号链接
// fs::exists 对悬空链接返回 false，会把已经占位的目录项当成「不存在的新文件」。
// ============================================================
TEST_CASE_FIXTURE(LibraryFixture, "LCSC01 expected_missing refuses a dangling symlink")
{
    auto owner = group();
    io::SourceMutationService mutations(*db);
    auto ok = [](storage::DbSession&) -> util::Result<void> { return {}; };

    // 目录与普通文件两条老路径不依赖创建链接的能力，先在同一用例内复验：
    // 链接无法构造时用例会提前返回，放在返回之后它们就永远执行不到。
    auto directory = temp.path() / "symbols" / "still-a-dir.kicad_sym";
    fs::create_directories(directory);
    auto directory_result =
        mutations.apply({io::FileChange{.path = directory,
                                        .content = "(kicad_symbol_lib (version 20231120))",
                                        .allow_missing = true,
                                        .expected_missing = true,
                                        .owner = owner}},
                        ok);
    CHECK_FALSE(directory_result.has_value());
    CHECK(fs::is_directory(directory));
    auto present = temp.path() / "symbols" / "already-there.kicad_sym";
    write(present, "(kicad_symbol_lib (version 20231120))");
    auto present_result =
        mutations.apply({io::FileChange{.path = present,
                                        .content = "(kicad_symbol_lib (version 20231120))",
                                        .allow_missing = true,
                                        .expected_missing = true,
                                        .owner = owner}},
                        ok);
    CHECK_FALSE(present_result.has_value());
    CHECK(read(present) == "(kicad_symbol_lib (version 20231120))");
    CHECK(count_rows(*db, "file_mutations") == 0);

    // 悬空链接一条：链接本身占位、目标不存在
    auto target = temp.path() / "symbols" / "dangling.kicad_sym";
    fs::create_directories(target.parent_path());
    const fs::path link_target = temp.path() / "missing-target.kicad_sym";
    std::error_code ec;
    fs::create_symlink(link_target, target, ec);
#ifdef _WIN32
    if (ec)
    {
        // MinGW libstdc++ 的 create_symlink 在 Windows 上直接判「未实现」（ENOSYS），
        // 改用官方 Win32 API 在同一测试临时目录里重试：需要开发者模式或创建符号
        // 链接特权，两者都没有时如实报告无权限（不改机器开发者模式）。
        if (!::CreateSymbolicLinkW(target.c_str(), link_target.c_str(),
                                   SYMBOLIC_LINK_FLAG_ALLOW_UNPRIVILEGED_CREATE))
        {
            // 开发者模式关闭时 unprivileged flag 被判成非法参数，去掉标志再试一次
            if (::CreateSymbolicLinkW(target.c_str(), link_target.c_str(), 0))
                ec.clear();
            else
                ec.assign(static_cast<int>(::GetLastError()), std::system_category());
        }
        else
        {
            ec.clear();
        }
    }
#endif
    if (ec)
    {
        // 无法构造这一形态：如实报告能力缺失，不把未执行的分支算成通过
        MESSAGE("cannot create a symlink here (", ec.message(),
                ") — dangling-symlink branch not executed");
        return;
    }

    const auto check_link_entry = [&] {
#ifdef _WIN32
        // 部分 MinGW 标准库不能正确报告悬空链接类型，使用不跟随目标的
        // Win32 目录项信息验证 reparse tag；不能把链接检查降级为 exists。
        WIN32_FIND_DATAW entry{};
        const HANDLE found = ::FindFirstFileW(target.c_str(), &entry);
        REQUIRE(found != INVALID_HANDLE_VALUE);
        ::FindClose(found);
        REQUIRE((entry.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) != 0);
        CHECK(entry.dwReserved0 == IO_REPARSE_TAG_SYMLINK);
#else
        CHECK(fs::is_symlink(target));
#endif
        CHECK_FALSE(fs::exists(link_target));
    };
    check_link_entry();  // 先证明夹具确实是悬空链接，再执行被测操作。

    auto result = mutations.apply({io::FileChange{.path = target,
                                                  .content = "(kicad_symbol_lib (version 20231120))",
                                                  .allow_missing = true,
                                                  .expected_missing = true,
                                                  .owner = owner}},
                                  ok);
    if (result)
        MESSAGE("dangling symlink was treated as a missing file");
    REQUIRE_FALSE(result.has_value());
    CHECK(result.error().kind() == util::Error::Kind::ValidationError);
    check_link_entry();  // 链接本身保留，悬空目标没有被创建。
    CHECK(count_rows(*db, "file_mutations") == 0);
}

// ============================================================
// LCSC01-O：只拒 symbol_footprint_links 的读，空包首导必须 DbError 并整体回滚
// 关联表查询失败 ≠「没有旧关联」，不能吞成未找到继续插一条新关联。
// ============================================================
namespace
{
int deny_symbol_footprint_links_read(void*, int action, const char* arg1, const char*, const char*,
                                     const char*)
{
    if (action == SQLITE_READ && arg1 != nullptr &&
        std::string(arg1) == "symbol_footprint_links")
        return SQLITE_DENY;
    return SQLITE_OK;
}
}  // namespace

TEST_CASE_FIXTURE(LibraryFixture, "LCSC01 a failed footprint link read aborts the first component import")
{
    if (!audit_python_available())
    {
        WARN("python not available — staged import test skipped");
        return;
    }

    auto root = temp.path() / "lcsc01o";
    auto sym_dir = root / "symbols";
    auto fp_dir = root / "footprints";
    fs::create_directories(sym_dir);
    fs::create_directories(fp_dir);
    auto package_id = lcsc01_register_package(*db, "LCSC", sym_dir.string(), fp_dir.string());

    auto manager = lcsc01_plugins(temp.path() / "plugins_lcsc01o");
    api::StagedImporter importer(*db, *manager, &matching_store);
    auto request = lcsc01_request(package_id, "C812", "lcsc01-o1");

    const int libraries_before = count_rows(*db, "libraries");
    const int sources_before = count_rows(*db, "import_sources");

    {
        auto session = db->session();
        REQUIRE(sqlite3_set_authorizer(session.handle(), deny_symbol_footprint_links_read,
                                       nullptr) == SQLITE_OK);
    }
    auto denied = importer.run(request);
    {
        auto session = db->session();
        sqlite3_set_authorizer(session.handle(), nullptr, nullptr);
    }
    if (denied)
        MESSAGE("denied link read still imported: ", denied->dump());
    REQUIRE_FALSE(denied.has_value());
    CHECK(denied.error().kind() == util::Error::Kind::DbError);

    // 文件与全部业务表一起回滚
    CHECK_FALSE(fs::exists(sym_dir / "LCSC.kicad_sym"));
    CHECK_FALSE(fs::exists(fp_dir / "LCSC.pretty" / "STUBFP.kicad_mod"));
    CHECK(count_rows(*db, "libraries") == libraries_before);
    CHECK(count_rows(*db, "symbols") == 0);
    CHECK(count_rows(*db, "footprints") == 0);
    CHECK(count_rows(*db, "symbol_footprint_links") == 0);
    CHECK(count_rows(*db, "import_sources") == sources_before);
    CHECK(count_rows(*db, "import_operations") == 0);
    CHECK(count_rows(*db, "file_mutations") == 0);
}

// ============================================================
// FPSTATUS —— 封装/3D 存在性的统一判定
// 参考缺陷：符号写着 "My_Library:SW-SMD_SS-0323PG-5N5WW"、库里没有这条记录时，
// 旧接口只看「引用非空 / 名称非空 / UUID 非空」就报正常。
// 这里全部用 TempDirectory 里的真实 .kicad_mod / 模型文件做证据。
// ============================================================
namespace
{
using namespace kforge;

/// 一站式取「解析结果 + JSON 适配器字段」
struct FpStatusProbe
{
    services::Resolution resolution;
    nlohmann::json json;
};

FpStatusProbe fpstatus_probe(LibraryFixture& fixture, const std::string& sym_id)
{
    FpStatusProbe probe;
    probe.resolution = fixture.resolve(sym_id);
    api::apply_footprint_status(probe.json, probe.resolution);
    return probe;
}

/// sqlite3_trace_v2 计数：只数 SELECT（不管行数），证明批量读的语句数是固定的
struct SelectCounter
{
    int selects{0};
};

int count_selects(unsigned mask, void* context, void* statement, void* sql_text)
{
    auto* counter = static_cast<SelectCounter*>(context);
    if ((mask & SQLITE_TRACE_STMT) != 0 && counter != nullptr)
    {
        auto* sql = static_cast<const char*>(sql_text);
        if (sql != nullptr && std::string(sql).find("SELECT") != std::string::npos)
        {
            ++counter->selects;
        }
    }
    (void) statement;
    return 0;
}

/// u8 字面量 → UTF-8 std::string（绑定到局部变量再取迭代器，避免两个临时对象）
std::string utf8_text(const char8_t* text)
{
    std::u8string value(text);
    return std::string(value.begin(), value.end());
}

/// authorizer：拒掉指定表的所有读（按表名切换）
thread_local std::string g_denied_table;
int deny_table_read(void*, int action, const char* arg1, const char*, const char*, const char*)
{
    if (action == SQLITE_READ && arg1 != nullptr && g_denied_table == arg1)
    {
        return SQLITE_DENY;
    }
    return SQLITE_OK;
}

/// 读「中途」失败注入（对应正式环境里的 IO/中断错误）：authorizer 看到关联表的
/// 列读取时打开中断标志，progress handler 在下一次触发时返回 1 —— 语句以
/// SQLITE_INTERRUPT 结束，而不是读完之后的 SQLITE_DONE。
/// 与拒读整表（prepare 就失败）不同，这条路径专门证明最终 step 的错误也会传播。
thread_local bool g_interrupt_armed = false;
int arm_interrupt_on_links_read(void*, int action, const char* arg1, const char*, const char*,
                                const char*)
{
    if (action == SQLITE_READ && arg1 != nullptr &&
        std::string(arg1) == "symbol_footprint_links")
    {
        g_interrupt_armed = true;
    }
    return SQLITE_OK;
}

int interrupt_when_armed(void*)
{
    if (!g_interrupt_armed)
    {
        return 0;
    }
    g_interrupt_armed = false;
    return 1;  // 非 0 = 中断当前语句
}
}  // namespace

TEST_CASE_FIXTURE(LibraryFixture, "FPSTATUS unassigned and missing references are never reported as existing")
{
    // 1) 根本没有引用 → unassigned（也不拿数据库里的陈旧关联反向恢复）
    auto bare = symbol();
    set_reference(bare.id(), "");
    auto orphan = footprint_in("Pkg.pretty", "Ghost");
    link_footprint(bare.id(), orphan.id());
    auto unassigned = fpstatus_probe(*this, bare.id());
    CHECK(unassigned.resolution.status == services::FootprintStatus::Unassigned);
    CHECK(unassigned.resolution.reason == std::string(services::fp_reason::kNoReference));
    CHECK(unassigned.resolution.footprint_id.empty());
    CHECK_FALSE(unassigned.json["has_footprint"].get<bool>());
    CHECK_FALSE(unassigned.json["has_3d_model"].get<bool>());

    // 2) 用户示例：写了引用、库里没有这条记录 → not_found，原始引用照样留着
    auto sym = extra_symbol("R_LCSC", "My_Library:SW-SMD_SS-0323PG-5N5WW");
    auto missing = fpstatus_probe(*this, sym.id());
    CHECK(missing.resolution.status == services::FootprintStatus::NotFound);
    CHECK(missing.resolution.reason == std::string(services::fp_reason::kNoMatch));
    CHECK(missing.resolution.footprint_id.empty());
    CHECK(missing.resolution.reference == "My_Library:SW-SMD_SS-0323PG-5N5WW");
    CHECK(missing.json["footprint_reference"].get<std::string>() ==
          "My_Library:SW-SMD_SS-0323PG-5N5WW");
    CHECK_FALSE(missing.json["has_footprint"].get<bool>());
    CHECK_FALSE(missing.json["has_3d_model"].get<bool>());
    CHECK(missing.json["footprint_status"].get<std::string>() == "not_found");
}

TEST_CASE_FIXTURE(LibraryFixture, "FPSTATUS available needs the real file and reports each stale reason")
{
    auto sym = symbol();
    set_reference(sym.id(), "Pkg:Part");
    auto fp = footprint_in("Pkg.pretty", "Part", true, true);
    auto ok = fpstatus_probe(*this, sym.id());
    CHECK(ok.resolution.status == services::FootprintStatus::Available);
    CHECK(ok.resolution.footprint_id == fp.id());
    CHECK(ok.resolution.resolved_reference == "Pkg:Part");
    CHECK(ok.json["has_footprint"].get<bool>());
    CHECK_FALSE(ok.json["has_3d_model"].get<bool>());  // 没有模型关联

    // 文件被删除 → stale/missing_file（DB 行还在也不代表存在）
    auto path = fs::path(fp.library_path());
    fs::remove(path);
    auto gone = fpstatus_probe(*this, sym.id());
    CHECK(gone.resolution.status == services::FootprintStatus::Stale);
    CHECK(gone.resolution.reason == std::string(services::fp_reason::kMissingFile));
    CHECK(gone.resolution.footprint_id == fp.id());  // 身份仍在，不自动切到别的行
    CHECK_FALSE(gone.json["has_footprint"].get<bool>());

    // 路径被目录替代 → stale/not_regular_file
    fs::create_directories(path);
    auto dir = fpstatus_probe(*this, sym.id());
    CHECK(dir.resolution.status == services::FootprintStatus::Stale);
    CHECK(dir.resolution.reason == std::string(services::fp_reason::kNotRegularFile));
    fs::remove_all(path);

    // 空路径 → stale/empty_path
    {
        auto session = db->session();
        REQUIRE(storage::FootprintRepository(session).remove(fp.id()).has_value());
    }
    auto empty = footprint_row("Part", fs::path());
    set_reference(sym.id(), "Part");
    auto empty_result = fpstatus_probe(*this, sym.id());
    CHECK(empty_result.resolution.status == services::FootprintStatus::Stale);
    CHECK(empty_result.resolution.reason == std::string(services::fp_reason::kEmptyPath));
    CHECK(empty_result.resolution.footprint_id == empty.id());
}

TEST_CASE_FIXTURE(LibraryFixture, "FPSTATUS a changed source identity is stale even though the path exists")
{
    auto sym = symbol();
    set_reference(sym.id(), "Pkg:Part");
    auto path = temp.path() / "Pkg.pretty" / "Part.kicad_mod";
    write(path, "(footprint \"Part\" (layer \"F.Cu\"))");
    // 来源键指向别处：文件在、身份不对 → stale/source_key_mismatch
    auto other = temp.path() / "Elsewhere.pretty" / "Part.kicad_mod";
    auto fp = footprint_row("Part", path, storage::source_key(other));
    auto result = fpstatus_probe(*this, sym.id());
    CHECK(result.resolution.status == services::FootprintStatus::Stale);
    CHECK(result.resolution.reason == std::string(services::fp_reason::kSourceKeyMismatch));
    CHECK(result.resolution.footprint_id == fp.id());

    // 同一个文件、正确的来源键 → available
    auto fixed = footprint_row("Part2", path, storage::source_key(path));
    set_reference(sym.id(), "Pkg:Part2");
    auto ok = fpstatus_probe(*this, sym.id());
    CHECK(ok.resolution.footprint_id == fixed.id());
    CHECK(ok.resolution.status == services::FootprintStatus::Available);
}

TEST_CASE_FIXTURE(LibraryFixture, "FPSTATUS never falls back across libraries with the same name")
{
    auto sym = symbol();
    // 别的库里有同名封装且文件真实存在 —— 但用户引用的是 PkgA
    footprint_in("PkgB.pretty", "Part");
    set_reference(sym.id(), "PkgA:Part");
    auto cross = fpstatus_probe(*this, sym.id());
    CHECK(cross.resolution.status == services::FootprintStatus::NotFound);
    CHECK(cross.resolution.reason == std::string(services::fp_reason::kNoMatch));
    CHECK(cross.resolution.footprint_id.empty());
    CHECK_FALSE(cross.json["has_footprint"].get<bool>());

    // 无前缀引用按裸名全局匹配：跨库同名 → ambiguous，不猜一个
    footprint_in("PkgC.pretty", "Part");
    set_reference(sym.id(), "Part");
    auto bare = fpstatus_probe(*this, sym.id());
    CHECK(bare.resolution.status == services::FootprintStatus::Ambiguous);
    CHECK(bare.resolution.reason == std::string(services::fp_reason::kMultipleMatches));
    CHECK(bare.resolution.footprint_id.empty());
}

TEST_CASE_FIXTURE(LibraryFixture, "FPSTATUS same name in the same library is ambiguous until a link pins the UUID")
{
    auto sym = symbol();
    // 同库同名、两个不同来源（两个 .pretty 目录都登记成 "Pkg"）
    auto first = footprint_in("one/Pkg.pretty", "Part", true, true, "Pkg");
    auto second = footprint_in("two/Pkg.pretty", "Part", true, true, "Pkg");
    set_reference(sym.id(), "Pkg:Part");
    auto ambiguous = fpstatus_probe(*this, sym.id());
    CHECK(ambiguous.resolution.status == services::FootprintStatus::Ambiguous);
    CHECK(ambiguous.resolution.footprint_id.empty());

    // 明确关联一条 → 歧义解除，身份就是被关联的那条
    link_footprint(sym.id(), first.id());
    auto pinned = fpstatus_probe(*this, sym.id());
    CHECK(pinned.resolution.status == services::FootprintStatus::Available);
    CHECK(pinned.resolution.footprint_id == first.id());

    // 两条不同的匹配关联：仍然 ambiguous，不能按顺序挑
    link_footprint(sym.id(), second.id());
    auto two_links = fpstatus_probe(*this, sym.id());
    CHECK(two_links.resolution.status == services::FootprintStatus::Ambiguous);
    CHECK(two_links.resolution.footprint_id.empty());
}

TEST_CASE_FIXTURE(LibraryFixture, "FPSTATUS aggregates every link instead of reading the first row")
{
    auto sym = symbol();
    set_reference(sym.id(), "Pkg:Part");
    auto other = footprint_in("Pkg.pretty", "Other", true, true);
    auto part = footprint_in("Pkg.pretty", "Part", true, true);
    // 第一条关联与当前引用不匹配：不能盖过匹配的那条
    link_footprint(sym.id(), other.id());
    link_footprint(sym.id(), part.id());
    auto result = fpstatus_probe(*this, sym.id());
    CHECK(result.resolution.status == services::FootprintStatus::Available);
    CHECK(result.resolution.footprint_id == part.id());

    // 外部把引用改成 New：只关联了 Old 的符号不能因为旧关联就报正常
    set_reference(sym.id(), "Pkg:New");
    auto changed = fpstatus_probe(*this, sym.id());
    CHECK(changed.resolution.status == services::FootprintStatus::NotFound);
    CHECK(changed.resolution.footprint_id.empty());
    CHECK_FALSE(changed.json["has_footprint"].get<bool>());
    // 读接口不删关联
    {
        auto session = db->session();
        auto rows = storage::RelationshipRepository(session).find_symbol_link_rows(sym.id());
        REQUIRE(rows.has_value());
        CHECK(rows->size() == 2);
    }
}

TEST_CASE_FIXTURE(LibraryFixture, "FPSTATUS checks each unique path once per response")
{
    auto fp = footprint_in("Pkg.pretty", "Part", true, true);
    std::vector<std::string> symbols;
    for (int i = 0; i < 3; ++i)
    {
        auto sym = extra_symbol("R_shared" + std::to_string(i), "Pkg:Part");
        link_footprint(sym.id(), fp.id());
        symbols.push_back(sym.id());
    }
    services::Snapshot snapshot;
    std::vector<core::Symbol> rows;
    {
        auto session = db->session();
        for (const auto& id : symbols)
        {
            auto row = storage::SymbolRepository(session).find_by_id(id);
            REQUIRE(row.has_value());
            rows.push_back(*row);
        }
        auto loaded = services::load_snapshot(session);
        REQUIRE(loaded.has_value());
        snapshot = std::move(*loaded);
    }
    services::FileCheckContext files;
    for (const auto& row : rows)
    {
        auto result = services::resolve_symbol(row, snapshot, files);
        CHECK(result.status == services::FootprintStatus::Available);
    }
    CHECK(files.stat_calls() == 1);  // 同一个文件只 stat 一次
}

TEST_CASE_FIXTURE(LibraryFixture, "FPSTATUS snapshot loading uses a fixed number of queries")
{
    auto measure = [this]() -> int
    {
        SelectCounter counter;
        auto session = db->session();
        sqlite3_trace_v2(session.handle(), SQLITE_TRACE_STMT, count_selects, &counter);
        auto loaded = services::load_snapshot(session);
        sqlite3_trace_v2(session.handle(), 0, nullptr, nullptr);
        REQUIRE(loaded.has_value());
        return counter.selects;
    };
    auto fp = footprint_in("Pkg.pretty", "Part", false, false);
    auto one = extra_symbol("R_query0", "Pkg:Part");
    link_footprint(one.id(), fp.id());
    const int baseline = measure();
    CHECK(baseline >= 4);  // 封装/模型/关联行/模型关联各一条
    for (int i = 0; i < 20; ++i)
    {
        auto extra = extra_symbol("R_query" + std::to_string(i + 1), "Pkg:Part");
        link_footprint(extra.id(), fp.id());
    }
    CHECK(measure() == baseline);  // 语句数不随符号数增长
}

TEST_CASE_FIXTURE(LibraryFixture, "FPSTATUS model status follows the real model files")
{
    auto sym = symbol();
    set_reference(sym.id(), "Pkg:Part");
    auto fp = footprint_in("Pkg.pretty", "Part", true, true);

    auto none = fpstatus_probe(*this, sym.id());
    CHECK(none.resolution.model_status == services::ModelStatus::Unassigned);
    CHECK(none.resolution.model_reason == std::string(services::fp_reason::kNoModelLink));
    CHECK_FALSE(none.json["has_3d_model"].get<bool>());

    // 关联文件存在 → available
    auto present = model_file("present.step", true);
    link_model(fp.id(), present.id());
    auto linked = fpstatus_probe(*this, sym.id());
    CHECK(linked.resolution.model_status == services::ModelStatus::Available);
    CHECK(linked.resolution.model_id == present.id());
    CHECK(linked.resolution.model_name == "present.step");
    CHECK(linked.json["has_3d_model"].get<bool>());

    // 多关联、一个在另一个缺 → available（选存在的那个）
    auto missing = model_file("missing.step", false);
    link_model(fp.id(), missing.id());
    auto partial = fpstatus_probe(*this, sym.id());
    CHECK(partial.resolution.model_status == services::ModelStatus::Available);
    CHECK(partial.resolution.model_id == present.id());
    CHECK(partial.json["has_3d_model"].get<bool>());

    // 全部缺文件 → stale，且不能报正常
    fs::remove(fs::path(present.file_path()));
    auto stale = fpstatus_probe(*this, sym.id());
    CHECK(stale.resolution.model_status == services::ModelStatus::Stale);
    CHECK(stale.resolution.model_reason == std::string(services::fp_reason::kModelFilesMissing));
    CHECK(stale.resolution.model_id.empty());
    CHECK_FALSE(stale.json["has_3d_model"].get<bool>());

    // 封装本身失效时，3D 一律不能显示正常（即使模型文件还在）
    auto again = model_file("again.step", true);
    link_model(fp.id(), again.id());
    fs::remove(fs::path(fp.library_path()));
    auto broken = fpstatus_probe(*this, sym.id());
    CHECK(broken.resolution.status == services::FootprintStatus::Stale);
    CHECK(broken.resolution.model_status != services::ModelStatus::Available);
    CHECK_FALSE(broken.json["has_3d_model"].get<bool>());
}

TEST_CASE_FIXTURE(LibraryFixture, "FPSTATUS propagates database read failures instead of faking an empty catalog")
{
    auto fp = footprint_in("Pkg.pretty", "Part", true, true);
    auto sym = symbol();
    link_footprint(sym.id(), fp.id());
    set_reference(sym.id(), "Pkg:Part");

    const char* tables[] = {"footprints", "models_3d", "symbol_footprint_links",
                            "footprint_model_links"};
    for (const char* table : tables)
    {
        g_denied_table = table;
        {
            auto session = db->session();
            REQUIRE(sqlite3_set_authorizer(session.handle(), deny_table_read, nullptr) == SQLITE_OK);
        }
        util::Result<services::Snapshot> denied = [&]
        {
            auto session = db->session();
            return services::load_snapshot(session);
        }();
        CHECK_FALSE(denied.has_value());
        if (!denied)
        {
            CHECK(denied.error().kind() == util::Error::Kind::DbError);
        }
        {
            auto session = db->session();
            sqlite3_set_authorizer(session.handle(), nullptr, nullptr);
        }
        g_denied_table.clear();
        auto recovered = fpstatus_probe(*this, sym.id());
        CHECK(recovered.resolution.status == services::FootprintStatus::Available);
    }
}

TEST_CASE_FIXTURE(LibraryFixture, "FPSTATUS resolves utf8 chinese source paths through char8_t")
{
    auto sym = symbol();
    // 中文目录名/文件名：数据库里存的是 UTF-8 字节，落盘用的是同一串
    auto directory = temp.path() / fs::path(std::u8string(u8"中文库.pretty"));
    auto path = directory / fs::path(std::u8string(u8"封装.kicad_mod"));
    write(path, "(footprint \"Part\" (layer \"F.Cu\"))");
    auto utf8_path = utf8_text(path.u8string().c_str());
    auto utf8_lib = utf8_text(u8"中文库");
    auto utf8_name = utf8_text(u8"封装");
    core::Footprint fp;
    fp.set_name(utf8_name);
    fp.set_library_path(utf8_path);
    fp.set_footprint_lib_name(utf8_lib);
    fp.set_source_key(storage::existing_source_key(path));
    {
        auto session = db->session();
        auto inserted = storage::FootprintRepository(session).insert(fp);
        REQUIRE(inserted.has_value());
        fp = *inserted;
    }
    set_reference(sym.id(), utf8_lib + ":" + fp.name());
    auto ok = fpstatus_probe(*this, sym.id());
    CHECK(ok.resolution.status == services::FootprintStatus::Available);
    CHECK(ok.resolution.footprint_id == fp.id());

    std::error_code error;
    fs::remove(path, error);
    REQUIRE_FALSE(error);
    auto gone = fpstatus_probe(*this, sym.id());
    CHECK(gone.resolution.status == services::FootprintStatus::Stale);
    CHECK(gone.resolution.reason == std::string(services::fp_reason::kMissingFile));
}

TEST_CASE_FIXTURE(LibraryFixture, "FPSTATUS binding refuses unavailable targets and replaces every old link")
{
    auto sym = symbol();
    auto old = footprint_in("Pkg.pretty", "Old", true, true);
    auto doomed = footprint_in("Pkg.pretty", "Doomed", true, true);
    link_footprint(sym.id(), old.id(), "imported");
    link_footprint(sym.id(), doomed.id(), "imported");  // 历史遗留的第二条旧关联
    fs::remove(fs::path(doomed.library_path()));

    services::SymbolBindingManager manager(*db);
    auto refused = manager.assign_footprint(sym.id(), doomed.id());
    CHECK_FALSE(refused.has_value());
    CHECK(read(file) == source);  // 源文件没有被改写
    {
        auto session = db->session();
        auto row = storage::SymbolRepository(session).find_by_id(sym.id());
        REQUIRE(row.has_value());
        CHECK(row->footprint() == "Pkg:Old");
        auto links = storage::RelationshipRepository(session).find_symbol_link_rows(sym.id());
        REQUIRE(links.has_value());
        CHECK(links->size() == 2);  // 旧关联原样保留
    }

    // 正常替换：成功后只剩目标那一条
    auto next = footprint_in("Pkg.pretty", "Next", true, true);
    auto assigned = manager.assign_footprint(sym.id(), next.id());
    REQUIRE(assigned.has_value());
    {
        auto session = db->session();
        auto links = storage::RelationshipRepository(session).find_symbol_link_rows(sym.id());
        REQUIRE(links.has_value());
        REQUIRE(links->size() == 1);
        CHECK(links->front().footprint_id == next.id());
    }
    auto bound = fpstatus_probe(*this, sym.id());
    CHECK(bound.resolution.status == services::FootprintStatus::Available);
    CHECK(bound.resolution.footprint_id == next.id());
}

TEST_CASE_FIXTURE(LibraryFixture, "FPSTATUS refuses to bind a model to a footprint whose file is gone"){
    auto fp = footprint_in("Pkg.pretty", "Part", true, true);
    auto model = model_file("manual.step", true);
    services::SymbolBindingManager manager(*db);
    REQUIRE(manager.assign_model(fp.id(), model.id()).has_value());
    fs::remove(fs::path(fp.library_path()));
    auto other = model_file("other.step", true);
    auto refused = manager.assign_model(fp.id(), other.id());
    CHECK_FALSE(refused.has_value());
    {
        auto session = db->session();
        auto links = storage::RelationshipRepository(session).find_models_for_footprint(fp.id());
        REQUIRE(links.has_value());
        REQUIRE(links->size() == 1);
        CHECK(links->front() == model.id());  // 旧关联没有被换掉
    }
}

namespace
{
/// 执行期间删掉复用封装文件的桩插件（路径/计数文件直接嵌进脚本）
std::string fpstatus_delete_stub(const fs::path& victim, const fs::path& marker)
{
    std::string script = R"PY(
import json, os, sys
args = json.loads(sys.argv[2]) if len(sys.argv) > 2 else {}
staging = args.get("staging_dir", "")
os.makedirs(staging, exist_ok=True)
lcsc = args.get("lcsc_id", "")
name = "STUB_" + lcsc
symbol = ('(symbol "%s" (property "Reference" "U") (property "Footprint" "old:fp"))') % name
with open(os.path.join(staging, name + ".kicad_sym"), "w", encoding="utf-8") as f:
    f.write("(kicad_symbol_lib (version 20231120) (generator stub)\n" + symbol + "\n)\n")
manifest = {"protocol": "staged-import-v1", "lcsc_id": lcsc,
            "symbols": [{"name": name, "file": name + ".kicad_sym"}], "footprint": None}
with open(os.path.join(staging, "manifest.json"), "w", encoding="utf-8") as f:
    json.dump(manifest, f)
try:
    os.remove(r"__VICTIM__")
except OSError:
    pass
with open(r"__MARKER__", "a", encoding="utf-8") as f:
    f.write("run\n")
print(json.dumps({"ok": True}))
)PY";
    auto replace_all = [](std::string& text, const std::string& needle, const std::string& value)
    {
        for (auto at = text.find(needle); at != std::string::npos; at = text.find(needle, at))
            text.replace(at, needle.size(), value);
    };
    replace_all(script, "__VICTIM__", victim.string());
    replace_all(script, "__MARKER__", marker.string());
    return script;
}
}  // namespace

TEST_CASE_FIXTURE(LibraryFixture, "FPSTATUS staged reuse deleted during the plugin run rolls back everything")
{
    if (!audit_python_available())
    {
        WARN("python not available — staged reuse test skipped");
        return;
    }

    auto root = temp.path() / "fpstatus_stage";
    auto sym_dir = root / "symbols";
    auto fp_dir = root / "footprints";
    fs::create_directories(sym_dir);
    fs::create_directories(fp_dir);
    auto package_id = lcsc01_register_package(*db, "LCSC", sym_dir.string(), fp_dir.string());

    // 先正常导入一次，得到一个真实的封装行
    auto seed_manager = lcsc01_plugins(temp.path() / "plugins_fpstatus_seed");
    api::StagedImporter seed_importer(*db, *seed_manager, &matching_store);
    auto seeded = seed_importer.run(lcsc01_request(package_id, "C901", "fpstatus-seed"));
    if (!seeded)
        MESSAGE("seed import failed: ", seeded.error().format_message());
    REQUIRE(seeded.has_value());
    const std::string footprint_id = seeded->value("footprint_id", std::string(""));
    REQUIRE_FALSE(footprint_id.empty());
    auto reused_path = fp_dir / "LCSC.pretty" / "STUBFP.kicad_mod";
    REQUIRE(fs::exists(reused_path));
    auto symbol_file = sym_dir / "LCSC.kicad_sym";
    const std::string symbol_before = read(symbol_file);
    const int operations_before = count_rows(*db, "import_operations");
    const int links_before = count_rows(*db, "symbol_footprint_links");

    // 第二次请求复用这个封装，而插件在执行期间把它删掉
    auto marker = temp.path() / "delete_runs.txt";
    auto scan = temp.path() / "plugins_fpstatus_delete";
    write(scan / "stub" / "manifest.json", STUB_PLUGIN_MANIFEST);
    write(scan / "stub" / "plugin.py", fpstatus_delete_stub(reused_path, marker));
    plugin::PluginManager manager(std::vector<fs::path>{scan});
    manager.discover();
    api::StagedImporter importer(*db, manager, &matching_store);

    auto request = lcsc01_request(package_id, "C902", "fpstatus-reuse");
    request.footprint_mode = "reuse";
    request.footprint_id = footprint_id;
    auto result = importer.run(request);
    CHECK_FALSE(result.has_value());
    CHECK(count_lines(marker) == 1);  // 插件确实跑过（不是被前置检查拦下）
    CHECK_FALSE(fs::exists(reused_path));  // 复用文件在插件执行期间消失

    // 整次失败：源文件回滚、没有新关联、没有新操作记录
    CHECK(read(symbol_file) == symbol_before);
    CHECK(count_rows(*db, "import_operations") == operations_before);
    CHECK(count_rows(*db, "symbol_footprint_links") == links_before);
    CHECK(count_rows(*db, "import_sources") == 1);
    CHECK(count_rows(*db, "symbols") == 1);
}

TEST_CASE_FIXTURE(LibraryFixture, "FPSTATUS replays a recorded operation without reimporting a vanished reuse source")
{
    if (!audit_python_available())
    {
        WARN("python not available — staged replay test skipped");
        return;
    }

    auto root = temp.path() / "fpstatus_replay";
    auto sym_dir = root / "symbols";
    auto fp_dir = root / "footprints";
    fs::create_directories(sym_dir);
    fs::create_directories(fp_dir);
    auto package_id = lcsc01_register_package(*db, "LCSC", sym_dir.string(), fp_dir.string());

    auto manager = lcsc01_plugins(temp.path() / "plugins_fpstatus_replay");
    api::StagedImporter importer(*db, *manager, &matching_store);
    auto seeded = importer.run(lcsc01_request(package_id, "C903", "fpstatus-replay-seed"));
    REQUIRE(seeded.has_value());
    const std::string footprint_id = seeded->value("footprint_id", std::string(""));
    REQUIRE_FALSE(footprint_id.empty());

    auto request = lcsc01_request(package_id, "C904", "fpstatus-replay");
    request.footprint_mode = "reuse";
    request.footprint_id = footprint_id;
    auto first = importer.run(request);
    if (!first)
        MESSAGE("reuse import failed: ", first.error().format_message());
    REQUIRE(first.has_value());
    CHECK(first->value("mode", std::string("")) == "reuse");
    CHECK(first->value("footprint_reference", std::string("")) == "LCSC:STUBFP");
    const std::string symbol_id = first->value("symbol_id", std::string(""));
    const int operations = count_rows(*db, "import_operations");

    // 复用来源随后失效：回放仍然返回原结果（不为修状态重跑），但列表要显示失效
    auto reused_path = fp_dir / "LCSC.pretty" / "STUBFP.kicad_mod";
    std::error_code error;
    fs::remove(reused_path, error);
    REQUIRE_FALSE(error);
    auto replay = importer.run(request);
    if (!replay)
        MESSAGE("replay of a vanished reuse source failed: ", replay.error().format_message());
    REQUIRE(replay.has_value());
    CHECK(replay->value("replayed", false));
    CHECK(replay->value("symbol_id", std::string("")) == symbol_id);
    CHECK(count_rows(*db, "import_operations") == operations);

    auto live = fpstatus_probe(*this, symbol_id);
    CHECK(live.resolution.status == services::FootprintStatus::Stale);
    CHECK(live.resolution.reason == std::string(services::fp_reason::kMissingFile));
    CHECK_FALSE(live.json["has_footprint"].get<bool>());
}

// ============================================================
// FPSTATUS round1 —— 针对「当前实现仍然存在」的缺陷补行为回归。
// 全部用 TempDirectory 里的真实文件/真实 SQLite 行做证据；不为制造红色
// 而放宽断言，也不修改产品实现。
// ============================================================
namespace
{
void fpstatus_substitute(std::string& text, const std::string& needle, const std::string& value)
{
    for (auto at = text.find(needle); at != std::string::npos; at = text.find(needle, at))
        text.replace(at, needle.size(), value);
}

/// 产物与 LCSC01 桩一致（符号名由零件号决定），但会在插件执行期间按内嵌 SQL
/// 改一次库，并且每执行一次就往计数文件追加一行 —— 用来区分「宿主拒绝」与
/// 「前置检查就把插件挡掉了」。
std::string fpstatus_mutating_stub(const fs::path& marker, const fs::path& db_path,
                                   const std::string& sql)
{
    std::string script = R"PY(
import json, os, sqlite3, sys
args = json.loads(sys.argv[2]) if len(sys.argv) > 2 else {}
staging = args.get("staging_dir", "")
os.makedirs(staging, exist_ok=True)
lcsc = args.get("lcsc_id", "")
base = lcsc[:-1] if lcsc.endswith("X") else lcsc
name = "STUB_" + base
symbol = ('(symbol "%s" (property "Reference" "U") (property "Footprint" "old:fp"))') % name
with open(os.path.join(staging, name + ".kicad_sym"), "w", encoding="utf-8") as f:
    f.write("(kicad_symbol_lib (version 20231120) (generator stub)\n" + symbol + "\n)\n")
mode = (args.get("footprint_choice") or {}).get("mode", "new")
entry = None
if mode != "reuse":
    with open(os.path.join(staging, "STUBFP.kicad_mod"), "w", encoding="utf-8") as f:
        f.write('(footprint "STUBFP" (layer "F.Cu"))')
    entry = {"name": "STUBFP", "file": "STUBFP.kicad_mod"}
manifest = {"protocol": "staged-import-v1", "lcsc_id": lcsc,
            "symbols": [{"name": name, "file": name + ".kicad_sym"}], "footprint": entry}
with open(os.path.join(staging, "manifest.json"), "w", encoding="utf-8") as f:
    json.dump(manifest, f)
mutation = r"__SQL__"
if mutation:
    con = sqlite3.connect(r"__DB__")
    con.execute(mutation)
    con.commit()
    con.close()
with open(r"__MARKER__", "a", encoding="utf-8") as f:
    f.write("run\n")
print(json.dumps({"ok": True}))
)PY";
    fpstatus_substitute(script, "__SQL__", sql);
    fpstatus_substitute(script, "__DB__", db_path.string());
    fpstatus_substitute(script, "__MARKER__", marker.string());
    return script;
}

/// 复用导入的最小环境：包 + 桩 + 导入器（返回导入器与计数文件）
struct FpstatusReuse
{
    storage::Database* db{nullptr};
    classifier::TypeMatchingStore* matching_store{nullptr};
    fs::path root;
    fs::path sym_dir;
    fs::path fp_dir;
    fs::path scan;
    fs::path marker;
    fs::path db_path;
    std::string package_id;
    std::unique_ptr<plugin::PluginManager> manager;
    std::unique_ptr<api::StagedImporter> importer;

    void stage(LibraryFixture& fixture, const std::string& name, const std::string& sql)
    {
        db = fixture.db.get();
        matching_store = &fixture.matching_store;
        root = fixture.temp.path() / name;
        sym_dir = root / "symbols";
        fp_dir = root / "footprints";
        fs::create_directories(sym_dir);
        fs::create_directories(fp_dir);
        marker = fixture.temp.path() / (name + "_runs.txt");
        db_path = fixture.temp.path() / "test.db";
        REQUIRE(fs::exists(db_path));
        package_id = lcsc01_register_package(*fixture.db, "LCSC", sym_dir.string(), fp_dir.string());
        scan = fixture.temp.path() / ("plugins_" + name);
        write(scan / "stub" / "manifest.json", STUB_PLUGIN_MANIFEST);
        write(scan / "stub" / "plugin.py", fpstatus_mutating_stub(marker, db_path, sql));
        manager = std::make_unique<plugin::PluginManager>(std::vector<fs::path>{scan});
        manager->discover();
        importer = std::make_unique<api::StagedImporter>(*fixture.db, *manager, matching_store);
    }

    /// 换一份插件实现（同一个扫描目录、同一个计数文件）。
    /// 先销毁旧导入器再换管理器：导入器持有管理器引用，不能留下悬空引用。
    void rewrite(const std::string& sql)
    {
        importer.reset();
        write(scan / "stub" / "plugin.py", fpstatus_mutating_stub(marker, db_path, sql));
        manager = std::make_unique<plugin::PluginManager>(std::vector<fs::path>{scan});
        manager->discover();
        importer = std::make_unique<api::StagedImporter>(*db, *manager, matching_store);
    }
};
}  // namespace

TEST_CASE_FIXTURE(LibraryFixture, "FPSTATUS keeps case-sensitive footprint identity")
{
    // 库里叫 foo（lower/Pkg.pretty 下的真实文件），符号引用写 Pkg:Foo —— 不同身份，不能折叠大小写命中。
    // 两个大小写变体必须落在两个不同的 .pretty 目录：Windows 上同一物理路径只有一条
    // source_key（唯一索引），第二行会被 INSERT OR IGNORE 静默丢掉，那不是被测的「同名」场景。
    footprint_in("lower/Pkg.pretty", "foo", true, true, "Pkg");
    auto sym = symbol();
    set_reference(sym.id(), "Pkg:Foo");
    auto folded = fpstatus_probe(*this, sym.id());
    CHECK(folded.resolution.status == services::FootprintStatus::NotFound);
    CHECK(folded.resolution.reason == std::string(services::fp_reason::kNoMatch));
    CHECK(folded.resolution.footprint_id.empty());
    CHECK_FALSE(folded.json["has_footprint"].get<bool>());

    // 精确的那一行进来以后：Pkg:Foo 唯一定位到它，不是「同名歧义」。
    // 两行的物理来源互不相同（lower/upper 两个真实目录，footprint_lib_name 都是 Pkg），
    // 大小写差异只体现在 KiCad 引用身份上，不掺进文件系统层面的同一路径
    auto exact_row = footprint_in("upper/Pkg.pretty", "Foo", true, true, "Pkg");
    auto exact = fpstatus_probe(*this, sym.id());
    CHECK(exact.resolution.status == services::FootprintStatus::Available);
    CHECK(exact.resolution.footprint_id == exact_row.id());
    CHECK(exact.resolution.resolved_reference == "Pkg:Foo");

    // 库名也只认精确：pkg:Foo 不等于 Pkg:Foo
    set_reference(sym.id(), "pkg:Foo");
    auto lib_case = fpstatus_probe(*this, sym.id());
    CHECK(lib_case.resolution.status == services::FootprintStatus::NotFound);
    CHECK(lib_case.resolution.footprint_id.empty());

    // 无前缀的裸名同样按精确名解析：只有 Foo 命中，没有第二个「同名」候选
    set_reference(sym.id(), "Foo");
    auto bare = fpstatus_probe(*this, sym.id());
    CHECK(bare.resolution.status == services::FootprintStatus::Available);
    CHECK(bare.resolution.footprint_id == exact_row.id());

    // 显式 UUID 关联必须与当前引用精确匹配：关联到 foo 的那条不能替 Pkg:Foo 作证
    set_reference(sym.id(), "Pkg:Foo");
    std::string lower_id;
    {
        auto session = db->session();
        auto rows = storage::FootprintRepository(session).find_all();
        REQUIRE(rows.has_value());
        for (const auto& row : *rows)
            if (row.name() == "foo") lower_id = row.id();
    }  // 会话必须先释放：db->session() 不可重入，link_footprint 内部还会再取一个
    REQUIRE_FALSE(lower_id.empty());
    link_footprint(sym.id(), lower_id);
    link_footprint(sym.id(), exact_row.id());
    auto pinned = fpstatus_probe(*this, sym.id());
    CHECK(pinned.resolution.status == services::FootprintStatus::Available);
    CHECK(pinned.resolution.footprint_id == exact_row.id());
}

TEST_CASE_FIXTURE(LibraryFixture, "FPSTATUS treats a missing parent directory as a stale file and caches repeated checks")
{
    // 父路径是普通文件：/blocker/Child.kicad_mod 既不是「查不动」，也不是可用文件
    auto blocker = temp.path() / "blocker";
    write(blocker, "not a directory");
    auto broken_path = blocker / "Child.kicad_mod";
    footprint_row("Child", broken_path);
    auto sym = symbol();
    set_reference(sym.id(), "blocker:Child");
    auto broken = fpstatus_probe(*this, sym.id());
    CHECK(broken.resolution.status == services::FootprintStatus::Stale);
    CHECK(broken.resolution.reason == std::string(services::fp_reason::kMissingFile));

    // 同一批符号引用同一个缺失路径：FileCheckContext 只查一次。判定所需的
    // 「存在 / 是目录 / 是普通文件」全部来自那一次 status 的结果，判定里不查第二遍。
    // stat_calls 只统计 Context 内的显式 status（去重缓存生效的直接证据），
    // 不宣称整个进程的文件系统访问只有一次。
    auto missing_path = temp.path() / "Pkg.pretty" / "gone.kicad_mod";
    auto missing_row = footprint_row("Gone", missing_path);
    std::vector<core::Symbol> missing_syms;
    for (int i = 0; i < 3; ++i)
    {
        auto row = extra_symbol("R_missing" + std::to_string(i), "Pkg:Gone");
        link_footprint(row.id(), missing_row.id());
        missing_syms.push_back(row);
    }
    services::Snapshot snapshot;
    {
        auto session = db->session();
        auto loaded = services::load_snapshot(session);
        REQUIRE(loaded.has_value());
        snapshot = std::move(*loaded);
    }
    services::FileCheckContext files;
    for (const auto& row : missing_syms)
    {
        auto result = services::resolve_symbol(row, snapshot, files);
        CHECK(result.status == services::FootprintStatus::Stale);
        CHECK(result.reason == std::string(services::fp_reason::kMissingFile));
    }
    CHECK(files.stat_calls() == 1);  // 缺失路径同样走去重缓存
    // fresh=true 绕过去重：变更前复核必须看当前磁盘状态
    files.check(missing_path, true);
    CHECK(files.stat_calls() == 2);

    // 路径被目录替代也一样去重、一样是 stale/not_regular_file
    auto dir_path = temp.path() / "Pkg.pretty" / "Adir.kicad_mod";
    fs::create_directories(dir_path);
    auto dir_row = footprint_row("Adir", dir_path);
    std::vector<core::Symbol> dir_syms;
    for (int i = 0; i < 3; ++i)
    {
        auto row = extra_symbol("R_directory" + std::to_string(i), "Pkg:Adir");
        link_footprint(row.id(), dir_row.id());
        dir_syms.push_back(row);
    }
    // 这一组的行/关联是上一份快照之后才写进去的：必须重新加载快照。否则关联的 UUID
    // 不在快照里，解析只能走到 not_found，测不到「目录替代」这条路径
    services::Snapshot dir_snapshot;
    {
        auto session = db->session();
        auto loaded = services::load_snapshot(session);
        REQUIRE(loaded.has_value());
        dir_snapshot = std::move(*loaded);
    }
    services::FileCheckContext dir_files;
    for (const auto& row : dir_syms)
    {
        auto result = services::resolve_symbol(row, dir_snapshot, dir_files);
        CHECK(result.status == services::FootprintStatus::Stale);
        CHECK(result.reason == std::string(services::fp_reason::kNotRegularFile));
    }
    CHECK(dir_files.stat_calls() == 1);
}

TEST_CASE_FIXTURE(LibraryFixture, "FPSTATUS keeps database read failures as DbError through bind and bind-model")
{
    auto sym = symbol();
    auto old = footprint_in("Pkg.pretty", "Old", true, true);
    auto next = footprint_in("Pkg.pretty", "Next", true, true);
    auto model = model_file("bind.step", true);
    link_footprint(sym.id(), old.id(), "imported");
    const std::string source_before = read(file);
    const int links_before = count_rows(*db, "symbol_footprint_links");
    const int models_before = count_rows(*db, "footprint_model_links");
    const int operations_before = count_rows(*db, "import_operations");

    services::SymbolBindingManager manager(*db);
    g_denied_table = "footprints";
    {
        auto session = db->session();
        REQUIRE(sqlite3_set_authorizer(session.handle(), deny_table_read, nullptr) == SQLITE_OK);
    }
    auto refused = manager.assign_footprint(sym.id(), next.id());
    CHECK_FALSE(refused.has_value());
    if (!refused)
    {
        MESSAGE("assign_footprint error: ", refused.error().format_message());
        CHECK(refused.error().kind() == util::Error::Kind::DbError);
    }
    auto model_refused = manager.assign_model(old.id(), model.id());
    CHECK_FALSE(model_refused.has_value());
    if (!model_refused)
    {
        MESSAGE("assign_model error: ", model_refused.error().format_message());
        CHECK(model_refused.error().kind() == util::Error::Kind::DbError);
    }
    {
        auto session = db->session();
        sqlite3_set_authorizer(session.handle(), nullptr, nullptr);
    }
    g_denied_table.clear();

    // 拒绝必须零副作用：源字节、引用、两类关联、操作记录都不动
    CHECK(read(file) == source_before);
    CHECK(count_rows(*db, "symbol_footprint_links") == links_before);
    CHECK(count_rows(*db, "footprint_model_links") == models_before);
    CHECK(count_rows(*db, "import_operations") == operations_before);
    {
        auto session = db->session();
        auto row = storage::SymbolRepository(session).find_by_id(sym.id());
        REQUIRE(row.has_value());
        CHECK(row->footprint() == "Pkg:Old");
    }

    // 故障解除后同一个 manager 正常绑定
    auto assigned = manager.assign_footprint(sym.id(), next.id());
    if (!assigned) MESSAGE("assign after recovery: ", assigned.error().format_message());
    CHECK(assigned.has_value());
}

TEST_CASE_FIXTURE(LibraryFixture, "FPSTATUS staged reuse propagates a denied read and never runs the plugin")
{
    if (!audit_python_available())
    {
        WARN("python not available — staged reuse test skipped");
        return;
    }

    FpstatusReuse reuse;
    reuse.stage(*this, "fpstatus_denied", "");

    // 先正常导入一次，拿到真实可复用的封装行（计数文件此时 1 次执行）
    auto seeded = reuse.importer->run(lcsc01_request(reuse.package_id, "C921", "fpstatus-denied-seed"));
    if (!seeded) MESSAGE("seed import failed: ", seeded.error().format_message());
    REQUIRE(seeded.has_value());
    const std::string footprint_id = seeded->value("footprint_id", std::string(""));
    REQUIRE_FALSE(footprint_id.empty());
    REQUIRE(count_lines(reuse.marker) == 1);
    const int operations_before = count_rows(*db, "import_operations");

    auto request = lcsc01_request(reuse.package_id, "C922", "fpstatus-denied");
    request.footprint_mode = "reuse";
    request.footprint_id = footprint_id;

    g_denied_table = "footprints";
    {
        auto session = db->session();
        REQUIRE(sqlite3_set_authorizer(session.handle(), deny_table_read, nullptr) == SQLITE_OK);
    }
    auto denied = reuse.importer->run(request);
    CHECK_FALSE(denied.has_value());
    if (!denied)
    {
        MESSAGE("denied reuse error: ", denied.error().format_message());
        CHECK(denied.error().kind() == util::Error::Kind::DbError);
    }
    {
        auto session = db->session();
        sqlite3_set_authorizer(session.handle(), nullptr, nullptr);
    }
    g_denied_table.clear();

    // 读故障不是「封装不存在」：插件没有被调用，也没有留下操作记录
    CHECK(count_lines(reuse.marker) == 1);
    CHECK(count_rows(*db, "import_operations") == operations_before);

    // 故障解除后同一请求正常导入
    auto recovered = reuse.importer->run(request);
    if (!recovered) MESSAGE("reuse after recovery: ", recovered.error().format_message());
    CHECK(recovered.has_value());
    CHECK(count_lines(reuse.marker) == 2);
}

TEST_CASE_FIXTURE(LibraryFixture, "FPSTATUS a manager recovers from an index failure without a database change")
{
    auto fp = footprint_in("Pkg.pretty", "Part", true, true);
    const int footprints_before = count_rows(*db, "footprints");
    const int links_before = count_rows(*db, "symbol_footprint_links");
    const auto version_before = db->data_version();

    g_denied_table = "footprints";
    int deny_hits = 0;
    services::SymbolBindingManager manager(*db);  // 懒加载：构造期不读库
    {
        storage::DatabaseTestAccess::ScopedReadAuthorizer guard(
            *db,
            [](void* data, int action, const char* arg1, const char* arg2, const char* arg3,
               const char* arg4) -> int
            {
                const int decision = deny_table_read(nullptr, action, arg1, arg2, arg3, arg4);
                if (decision == SQLITE_DENY)
                    ++*static_cast<int*>(data);
                return decision;
            },
            &deny_hits);
        REQUIRE(guard.installed());
        auto denied = manager.search_footprints("");
        CHECK_FALSE(denied.has_value());
        if (!denied)
        {
            CHECK(denied.error().kind() == util::Error::Kind::DbError);
        }
    }
    CHECK(deny_hits > 0);
    g_denied_table.clear();

    // 同一个 manager：故障期间的失败不能变成永久 sticky（不写库、不换版本也要能恢复）
    auto recovered = manager.search_footprints("");
    if (!recovered) MESSAGE("search after recovery: ", recovered.error().format_message());
    REQUIRE(recovered.has_value());
    bool found = false;
    for (const auto& ref : *recovered)
        if (ref.id == fp.id()) found = true;
    CHECK(found);
    auto models = manager.search_models("");
    CHECK(models.has_value());

    CHECK(db->data_version() == version_before);
    CHECK(count_rows(*db, "footprints") == footprints_before);
    CHECK(count_rows(*db, "symbol_footprint_links") == links_before);
}

TEST_CASE_FIXTURE(LibraryFixture, "FPSTATUS staged reuse rejects a row renamed during the plugin run")
{
    if (!audit_python_available())
    {
        WARN("python not available — staged reuse test skipped");
        return;
    }

    FpstatusReuse reuse;
    reuse.stage(*this, "fpstatus_rename", "");
    auto seeded = reuse.importer->run(lcsc01_request(reuse.package_id, "C931", "fpstatus-rename-seed"));
    if (!seeded) MESSAGE("seed import failed: ", seeded.error().format_message());
    REQUIRE(seeded.has_value());
    const std::string footprint_id = seeded->value("footprint_id", std::string(""));
    REQUIRE_FALSE(footprint_id.empty());
    auto symbol_file = reuse.sym_dir / "LCSC.kicad_sym";
    REQUIRE(fs::exists(symbol_file));

    // 对照组：同样复用、但不改库 → 成功。用来证明后面的失败确实由「身份漂移」引起，
    // 而不是这条复用路径本身就走不通。
    auto control = lcsc01_request(reuse.package_id, "C932", "fpstatus-rename-control");
    control.footprint_mode = "reuse";
    control.footprint_id = footprint_id;
    auto control_result = reuse.importer->run(control);
    if (!control_result) MESSAGE("control reuse failed: ", control_result.error().format_message());
    REQUIRE(control_result.has_value());
    const std::string control_symbol = control_result->value("symbol_id", std::string(""));
    REQUIRE_FALSE(control_symbol.empty());
    REQUIRE(count_lines(reuse.marker) == 2);  // 桩每执行一次追加一行：种子 + 对照各一次

    const std::string symbol_before = read(symbol_file);
    const int operations_before = count_rows(*db, "import_operations");
    const int links_before = count_rows(*db, "symbol_footprint_links");
    const int symbols_before = count_rows(*db, "symbols");

    // 漂移组：插件执行期间把复用行的名字改掉（UUID、文件都没变）
    reuse.rewrite("UPDATE footprints SET name='RENAMED' WHERE id='" + footprint_id + "'");
    auto request = lcsc01_request(reuse.package_id, "C933", "fpstatus-rename-drift");
    request.footprint_mode = "reuse";
    request.footprint_id = footprint_id;
    auto drifted = reuse.importer->run(request);
    CHECK_FALSE(drifted.has_value());
    CHECK(count_lines(reuse.marker) == 3);  // 插件确实跑过（种子+对照+漂移），不是被前置检查拦下

    // 宿主持久副作用为零：符号源文件、关联、操作记录、符号行都不动
    CHECK(read(symbol_file) == symbol_before);
    CHECK(count_rows(*db, "import_operations") == operations_before);
    CHECK(count_rows(*db, "symbol_footprint_links") == links_before);
    CHECK(count_rows(*db, "symbols") == symbols_before);
    {
        auto session = db->session();
        auto row = storage::SymbolRepository(session).find_by_id(control_symbol);
        REQUIRE(row.has_value());
        CHECK(row->footprint() == "LCSC:STUBFP");
        auto links = storage::RelationshipRepository(session).find_symbol_link_rows(control_symbol);
        REQUIRE(links.has_value());
        REQUIRE(links->size() == 1);
        CHECK(links->front().footprint_id == footprint_id);
    }
    // 插件自己的外部改动不属于宿主要回滚的东西：改名照旧留在库里
    {
        auto session = db->session();
        auto row = storage::FootprintRepository(session).find_by_id(footprint_id);
        REQUIRE(row.has_value());
        CHECK(row->name() == "RENAMED");
    }
}

TEST_CASE_FIXTURE(LibraryFixture, "FPSTATUS staged reuse rejects a retargeted row during the plugin run")
{
    if (!audit_python_available())
    {
        WARN("python not available — staged reuse test skipped");
        return;
    }

    FpstatusReuse reuse;
    reuse.stage(*this, "fpstatus_retarget", "");
    auto seeded = reuse.importer->run(lcsc01_request(reuse.package_id, "C941", "fpstatus-retarget-seed"));
    if (!seeded) MESSAGE("seed import failed: ", seeded.error().format_message());
    REQUIRE(seeded.has_value());
    const std::string footprint_id = seeded->value("footprint_id", std::string(""));
    REQUIRE_FALSE(footprint_id.empty());
    auto symbol_file = reuse.sym_dir / "LCSC.kicad_sym";
    REQUIRE(fs::exists(symbol_file));

    auto control = lcsc01_request(reuse.package_id, "C942", "fpstatus-retarget-control");
    control.footprint_mode = "reuse";
    control.footprint_id = footprint_id;
    REQUIRE(reuse.importer->run(control).has_value());
    REQUIRE(count_lines(reuse.marker) == 2);  // 桩每执行一次追加一行：种子 + 对照各一次

    const std::string symbol_before = read(symbol_file);
    const int operations_before = count_rows(*db, "import_operations");
    const int links_before = count_rows(*db, "symbol_footprint_links");

    // 另一个真实可用的封装文件：把复用行的路径/来源键整体换过去（文件存在，
    // 但已经不是用户当初选中的那个来源）
    auto other_path = reuse.fp_dir / "Other.pretty" / "STUBFP.kicad_mod";
    write(other_path, "(footprint \"STUBFP\" (layer \"F.Cu\"))");
    const std::string other_key = storage::existing_source_key(other_path);
    REQUIRE_FALSE(other_key.empty());
    reuse.rewrite("UPDATE footprints SET library_path='" + other_path.string() +
                  "', source_key='" + other_key + "', footprint_lib_name='Other' WHERE id='" +
                  footprint_id + "'");

    auto request = lcsc01_request(reuse.package_id, "C943", "fpstatus-retarget-drift");
    request.footprint_mode = "reuse";
    request.footprint_id = footprint_id;
    auto drifted = reuse.importer->run(request);
    CHECK_FALSE(drifted.has_value());
    CHECK(count_lines(reuse.marker) == 3);  // 插件确实跑过（种子+对照+漂移），不是被前置检查拦下

    CHECK(read(symbol_file) == symbol_before);
    CHECK(count_rows(*db, "import_operations") == operations_before);
    CHECK(count_rows(*db, "symbol_footprint_links") == links_before);
    {
        // 外部的换源改动保留（不是宿主的回滚对象），但宿主没有提交指向旧引用的新关联
        auto session = db->session();
        auto row = storage::FootprintRepository(session).find_by_id(footprint_id);
        REQUIRE(row.has_value());
        CHECK(row->library_path() == other_path.string());
        CHECK(row->source_key() == other_key);
    }
}

TEST_CASE_FIXTURE(LibraryFixture, "FPSTATUS replays a recorded reuse after its database row was deleted")
{
    if (!audit_python_available())
    {
        WARN("python not available — staged replay test skipped");
        return;
    }

    FpstatusReuse reuse;
    reuse.stage(*this, "fpstatus_vanish", "");
    auto seeded = reuse.importer->run(lcsc01_request(reuse.package_id, "C951", "fpstatus-vanish-seed"));
    if (!seeded) MESSAGE("seed import failed: ", seeded.error().format_message());
    REQUIRE(seeded.has_value());
    const std::string footprint_id = seeded->value("footprint_id", std::string(""));
    REQUIRE_FALSE(footprint_id.empty());
    REQUIRE(count_lines(reuse.marker) == 1);

    auto request = lcsc01_request(reuse.package_id, "C952", "fpstatus-vanish");
    request.footprint_mode = "reuse";
    request.footprint_id = footprint_id;
    auto first = reuse.importer->run(request);
    if (!first) MESSAGE("reuse import failed: ", first.error().format_message());
    REQUIRE(first.has_value());
    CHECK_FALSE(first->value("replayed", false));
    const std::string symbol_id = first->value("symbol_id", std::string(""));
    REQUIRE_FALSE(symbol_id.empty());
    REQUIRE(count_lines(reuse.marker) == 2);
    const int operations = count_rows(*db, "import_operations");

    // 复用来源的 DB 行被删除（关联随外键级联），文件也不再是判定依据
    {
        auto session = db->session();
        REQUIRE(storage::FootprintRepository(session).remove(footprint_id).has_value());
        auto gone = storage::FootprintRepository(session).find_by_id(footprint_id);
        REQUIRE_FALSE(gone.has_value());
    }
    const int links_after_delete = count_rows(*db, "symbol_footprint_links");
    const int symbols_before = count_rows(*db, "symbols");

    // 同 operation_id 再次请求：历史成功回放，不重跑插件、不写库
    auto replay = reuse.importer->run(request);
    if (!replay) MESSAGE("replay failed: ", replay.error().format_message());
    REQUIRE(replay.has_value());
    CHECK(replay->value("replayed", false));
    CHECK(replay->value("symbol_id", std::string("")) == symbol_id);
    CHECK(count_lines(reuse.marker) == 2);  // 插件没有被执行
    CHECK(count_rows(*db, "import_operations") == operations);
    CHECK(count_rows(*db, "symbols") == symbols_before);
    CHECK(count_rows(*db, "symbol_footprint_links") == links_after_delete);

    // 新的操作请求拿同一个失效 UUID：必须拒绝，且不执行插件
    auto fresh = lcsc01_request(reuse.package_id, "C953", "fpstatus-vanish-new");
    fresh.footprint_mode = "reuse";
    fresh.footprint_id = footprint_id;
    auto rejected = reuse.importer->run(fresh);
    CHECK_FALSE(rejected.has_value());
    CHECK(count_lines(reuse.marker) == 2);
    CHECK(count_rows(*db, "import_operations") == operations);
}

TEST_CASE_FIXTURE(LibraryFixture, "FPSTATUS keeps the linked UUID when its file is gone but a twin exists")
{
    // 同库同名两条来源：明确关联的那条文件已被删除，另一条文件真实存在。
    // 身份由关联 UUID 钉死 —— 绝不能因为「另一个同名文件还在」就自动切过去。
    auto sym = symbol();
    auto gone = footprint_in("one/Pkg.pretty", "Part", false, false, "Pkg");
    auto twin = footprint_in("two/Pkg.pretty", "Part", true, true, "Pkg");
    link_footprint(sym.id(), gone.id());
    set_reference(sym.id(), "Pkg:Part");

    auto result = fpstatus_probe(*this, sym.id());
    CHECK(result.resolution.status == services::FootprintStatus::Stale);
    CHECK(result.resolution.reason == std::string(services::fp_reason::kMissingFile));
    CHECK(result.resolution.footprint_id == gone.id());  // 还是被选中的那一条
    CHECK(result.resolution.footprint_id != twin.id());
    CHECK_FALSE(result.json["has_footprint"].get<bool>());

    // 关联被换成真实存在的那条之后才可能是 available（是用户/导入改的关联，不是自动切换）
    link_footprint(sym.id(), twin.id());
    auto switched = fpstatus_probe(*this, sym.id());
    CHECK(switched.resolution.status == services::FootprintStatus::Ambiguous);
    CHECK(switched.resolution.footprint_id.empty());
}

TEST_CASE_FIXTURE(LibraryFixture, "FPSTATUS propagates a mid-read failure of the relationship tables")
{
    auto fp = footprint_in("Pkg.pretty", "Part", true, true);
    auto sym = symbol();
    link_footprint(sym.id(), fp.id());
    set_reference(sym.id(), "Pkg:Part");

    // 只在读到关联表时开中断：最终 step 以 SQLITE_INTERRUPT 结束（不是 SQLITE_DONE）。
    // 与「整表拒读」（prepare 失败）不同，这条路径证明的正是**读完之前出错**也不能
    // 被当成「表就这些行」—— 半截关联清单会被当成「这些符号没有关联」。
    {
        auto session = db->session();
        REQUIRE(sqlite3_set_authorizer(session.handle(), arm_interrupt_on_links_read, nullptr) ==
                SQLITE_OK);
        sqlite3_progress_handler(session.handle(), 1, interrupt_when_armed, nullptr);
        auto loaded = services::load_snapshot(session);
        sqlite3_progress_handler(session.handle(), 0, nullptr, nullptr);
        sqlite3_set_authorizer(session.handle(), nullptr, nullptr);
        CHECK_FALSE(loaded.has_value());
        if (!loaded)
        {
            MESSAGE("mid-read failure: ", loaded.error().format_message());
            CHECK(loaded.error().kind() == util::Error::Kind::DbError);
        }
    }
    // 故障解除后同一份数据照常读出（不是「空快照也算成功」）
    auto recovered = fpstatus_probe(*this, sym.id());
    CHECK(recovered.resolution.status == services::FootprintStatus::Available);
    CHECK(recovered.resolution.footprint_id == fp.id());
}

TEST_CASE_FIXTURE(LibraryFixture, "FPSTATUS footprint identity treats rename retarget and case drift as drift")
{
    auto row = footprint_in("one/Pkg.pretty", "Part", true, true, "Pkg");
    auto identity_of = [this](const std::string& id)
    {
        auto session = db->session();
        auto found = storage::FootprintRepository(session).find_by_id(id);
        REQUIRE(found.has_value());
        return services::capture_footprint_identity(*found);
    };
    auto mutate = [this](const std::string& id, const auto& apply)
    {
        auto session = db->session();
        auto found = storage::FootprintRepository(session).find_by_id(id);
        REQUIRE(found.has_value());
        apply(*found);
        REQUIRE(storage::FootprintRepository(session).update(*found).has_value());
    };
    const auto base = identity_of(row.id());
    // 同一行重新读：身份相等（这是提交前复核放行的唯一条件）
    CHECK(services::same_footprint_identity(base, identity_of(row.id())));

    // 改名：同 UUID、同文件、同来源也不是同一身份
    mutate(row.id(), [](core::Footprint& fp) { fp.set_name("Renamed"); });
    CHECK_FALSE(services::same_footprint_identity(base, identity_of(row.id())));
    mutate(row.id(), [](core::Footprint& fp) { fp.set_name("Part"); });
    CHECK(services::same_footprint_identity(base, identity_of(row.id())));

    // 换库名：引用前缀会跟着变
    mutate(row.id(), [](core::Footprint& fp) { fp.set_footprint_lib_name("Other"); });
    CHECK_FALSE(services::same_footprint_identity(base, identity_of(row.id())));
    mutate(row.id(), [](core::Footprint& fp) { fp.set_footprint_lib_name("Pkg"); });
    CHECK(services::same_footprint_identity(base, identity_of(row.id())));

    // 挪到另一份真实文件：路径与来源键一起变
    auto other = temp.path() / "Elsewhere.pretty" / "Part.kicad_mod";
    write(other, "(footprint \"Part\" (layer \"F.Cu\"))");
    mutate(row.id(),
           [&](core::Footprint& fp)
           {
               fp.set_library_path(utf8_text(other.u8string().c_str()));
               fp.set_source_key(storage::existing_source_key(other));
           });
    CHECK_FALSE(services::same_footprint_identity(base, identity_of(row.id())));

    // 只改名字大小写：KiCad 引用身份精确，大小写不同就是不同身份
    mutate(row.id(), [](core::Footprint& fp) { fp.set_name("part"); });
    CHECK_FALSE(services::same_footprint_identity(base, identity_of(row.id())));
}

TEST_CASE_FIXTURE(LibraryFixture, "FPSTATUS round-trips chinese footprint and model paths through bind and get")
{
    // 中文目录 + 中文封装名：路径文本是 UTF-8 契约，落盘、入库、读回都必须是同一串。
    // 模型放在同一个中文目录下（文件名保持 ASCII，引用文本走既有 path_util 解析）。
    // 文本一律用 u8 字面量构造：窄字面量的执行字符集取决于编译器，u8 才是 UTF-8 契约
    const auto utf8_lib = utf8_text(u8"中文库");
    const auto utf8_name = utf8_text(u8"封装");
    auto directory = temp.path() / fs::path(std::u8string(u8"中文库.pretty"));
    auto file_path = directory / fs::path(std::u8string(u8"封装.kicad_mod"));
    write(file_path, "(footprint \"" + utf8_name + "\" (layer \"F.Cu\") (model \"part.step\"))");
    write(directory / "part.step", "solid chinese");

    const auto utf8_path = utf8_text(file_path.u8string().c_str());

    core::Footprint fp;
    fp.set_name(utf8_name);
    fp.set_library_path(utf8_path);
    fp.set_footprint_lib_name(utf8_lib);
    fp.set_source_key(storage::existing_source_key(file_path));
    REQUIRE_FALSE(fp.source_key().empty());
    {
        auto session = db->session();
        auto inserted = storage::FootprintRepository(session).insert(fp);
        REQUIRE(inserted.has_value());
        // DB 往返：UTF-8 路径与名称逐字节回来
        auto stored = storage::FootprintRepository(session).find_by_id(inserted->id());
        REQUIRE(stored.has_value());
        CHECK(stored->library_path() == utf8_path);
        CHECK(stored->name() == utf8_name);
        CHECK(stored->footprint_lib_name() == utf8_lib);
        fp = *stored;
    }

    auto sym = symbol();
    set_reference(sym.id(), utf8_lib + ":" + utf8_name);
    auto readable = fpstatus_probe(*this, sym.id());
    CHECK(readable.resolution.status == services::FootprintStatus::Available);
    CHECK(readable.resolution.footprint_id == fp.id());
    CHECK(readable.resolution.resolved_reference == utf8_lib + ":" + utf8_name);

    // 绑定：中文封装路径必须真的被解析（读文件 + parser），写下的引用是 UTF-8
    services::SymbolBindingManager manager(*db);
    auto assigned = manager.assign_footprint(sym.id(), fp.id());
    if (!assigned) MESSAGE("chinese bind failed: ", assigned.error().format_message());
    REQUIRE(assigned.has_value());
    {
        auto session = db->session();
        auto updated = storage::SymbolRepository(session).find_by_id(sym.id());
        REQUIRE(updated.has_value());
        CHECK(updated->footprint() == utf8_lib + ":" + utf8_name);
        // 中文目录下的模型：文件路径按 UTF-8 落库，读回后仍是同一份文件
        auto models = storage::RelationshipRepository(session).find_models_for_footprint(fp.id());
        REQUIRE(models.has_value());
        REQUIRE(models->size() == 1);
        auto model = storage::Model3DRepository(session).find_by_id(models->front());
        REQUIRE(model.has_value());
        CHECK(storage::source_key(model->file_path()) ==
              storage::source_key(directory / "part.step"));
        CHECK(std::filesystem::is_regular_file(model->file_path()));
    }
    // 完整链路：manager.get 的展示字段同样带 UTF-8 引用与模型名
    auto binding = manager.get(sym.id());
    REQUIRE(binding.has_value());
    CHECK(binding->status == services::FootprintStatus::Available);
    CHECK(binding->footprint_id == fp.id());
    CHECK(binding->resolved_reference == utf8_lib + ":" + utf8_name);
    CHECK(binding->model_status == services::ModelStatus::Available);
    CHECK(binding->model_name == "part.step");
}

TEST_CASE_FIXTURE(LibraryFixture, "FPSTATUS binds a footprint whose model reference is also chinese")
{
    // 上一个用例把「目录」和「封装名」换成中文，但 3D 模型名仍是 ASCII 的 part.step：
    // 它证明不了「封装文本里的模型引用本身也是中文」这一段链路。这里文件名、引用文本、
    // 磁盘上的真实文件三者是同一串 UTF-8 中文名，模型必须真的被解析出来、入库并关联。
    // 文本一律用 u8 字面量：窄字面量的执行字符集取决于编译器，u8 才是 UTF-8 契约。
    const auto utf8_lib = utf8_text(u8"中文模型库");
    const auto utf8_name = utf8_text(u8"中文封装");
    const auto utf8_model = utf8_text(u8"模型.step");
    auto directory = temp.path() / fs::path(std::u8string(u8"中文模型库.pretty"));
    auto file_path = directory / fs::path(std::u8string(u8"中文封装.kicad_mod"));
    auto model_path = directory / fs::path(std::u8string(u8"模型.step"));
    write(file_path, "(footprint \"" + utf8_name + "\" (layer \"F.Cu\") (model \"" + utf8_model + "\"))");
    write(model_path, "solid chinese model");
    REQUIRE(fs::is_regular_file(model_path));

    const auto utf8_path = utf8_text(file_path.u8string().c_str());

    core::Footprint fp;
    fp.set_name(utf8_name);
    fp.set_library_path(utf8_path);
    fp.set_footprint_lib_name(utf8_lib);
    fp.set_source_key(storage::existing_source_key(file_path));
    REQUIRE_FALSE(fp.source_key().empty());
    {
        auto session = db->session();
        auto inserted = storage::FootprintRepository(session).insert(fp);
        REQUIRE(inserted.has_value());
        auto stored = storage::FootprintRepository(session).find_by_id(inserted->id());
        REQUIRE(stored.has_value());
        CHECK(stored->library_path() == utf8_path);
        CHECK(stored->name() == utf8_name);
        CHECK(stored->footprint_lib_name() == utf8_lib);
        fp = *stored;
    }   // 会话先释放：DbSession 不可重入，下面的 service 调用自己开会话

    auto sym = symbol();
    set_reference(sym.id(), utf8_lib + ":" + utf8_name);
    auto readable = fpstatus_probe(*this, sym.id());
    CHECK(readable.resolution.status == services::FootprintStatus::Available);
    CHECK(readable.resolution.footprint_id == fp.id());

    services::SymbolBindingManager manager(*db);
    auto assigned = manager.assign_footprint(sym.id(), fp.id());
    if (!assigned) MESSAGE("chinese model bind failed: ", assigned.error().format_message());
    REQUIRE(assigned.has_value());

    {
        auto session = db->session();
        auto updated = storage::SymbolRepository(session).find_by_id(sym.id());
        REQUIRE(updated.has_value());
        CHECK(updated->footprint() == utf8_lib + ":" + utf8_name);
        auto models = storage::RelationshipRepository(session).find_models_for_footprint(fp.id());
        REQUIRE(models.has_value());
        // 中文模型引用必须解析成真实文件并只关联一条：解析不到就是空关联，这里会红
        REQUIRE(models->size() == 1);
        auto model = storage::Model3DRepository(session).find_by_id(models->front());
        REQUIRE(model.has_value());
        CHECK(model->format() == "step");
        CHECK(storage::source_key(model->file_path()) == storage::source_key(model_path));
        CHECK(fs::is_regular_file(model->file_path()));
        // 名称原文：文件名逐字节还是那串 UTF-8 中文，不能变成 ? 或乱码
        CHECK(services::path_to_utf8(model->file_path().filename()) == utf8_model);
    }
    // 完整链路：manager.get 的展示名同样是原文，模型状态为可用
    auto binding = manager.get(sym.id());
    REQUIRE(binding.has_value());
    CHECK(binding->status == services::FootprintStatus::Available);
    CHECK(binding->footprint_id == fp.id());
    CHECK(binding->resolved_reference == utf8_lib + ":" + utf8_name);
    CHECK(binding->model_status == services::ModelStatus::Available);
    CHECK(binding->model_name == utf8_model);
}

// ============================================================
// U03 —— 图标/颜色的显式字段校验：只校验这次真正写下去的字段
// 约束同 FIX04：只用 fixture 的临时目录与临时数据库；单例注册表绑到临时
// 配置文件，用例结束由 RegistrySnapshot 连定义带路径一起还原。
// ============================================================

namespace
{
/// UTF-8 字节数（图标上限按字节算，不按字符算）
std::size_t u03_bytes(const std::string& text) { return text.size(); }
}  // namespace

TEST_CASE_FIXTURE(LibraryFixture, "U03 icon and color validation only applies to explicitly written fields")
{
    RegistrySnapshot restore;
    auto& reg = core::TypeRegistry::instance();
    auto path = temp.path() / "u03_fields.json";
    // 历史配置：三位缩写色值在今天的新规则下非法，但它早就在用户文件里 ——
    // 加载不能拒绝，改名也不能顺手把它改掉
    write(path, R"({"types":[{"id":"Legacy","name":"Legacy","icon":"x","color":"#fff"}]})");
    REQUIRE(reg.load_component_types(path.string()));
    std::string before = read(path);

    // 只改名：图标/颜色原样保留，文件里也还在
    core::TypePatch rename;
    rename.name = "LegacyRenamed";
    REQUIRE(reg.update_component_type_persistent("Legacy", rename).has_value());
    auto renamed = reg.find_component("Legacy");
    REQUIRE(renamed.has_value());
    CHECK(renamed->name == "LegacyRenamed");
    CHECK(renamed->icon == "x");
    CHECK(renamed->color == "#fff");
    auto renamed_disk = nlohmann::json::parse(read(path));
    REQUIRE(renamed_disk["types"].size() == 1);
    CHECK(renamed_disk["types"][0]["color"] == "#fff");

    std::string legacy_bytes = read(path);

    // 显式写非法颜色：整次更新拒绝，内存与文件一个字节都不动
    core::TypePatch bad_color;
    bad_color.color = "#fff";
    auto rejected = reg.update_component_type_persistent("Legacy", bad_color);
    REQUIRE_FALSE(rejected.has_value());
    CHECK(rejected.error().kind() == util::Error::Kind::ValidationError);
    CHECK(rejected.error().format_message().find("#RRGGBB") != std::string::npos);
    CHECK(read(path) == legacy_bytes);
    CHECK(reg.find_component("Legacy")->color == "#fff");

    // 其它非法形状同样拒绝：缺 #、长度不对、非十六进制
    for (const char* bad : {"red", "123456", "#12345", "#1234567", "#GGGGGG"})
    {
        core::TypePatch patch;
        patch.color = bad;
        CHECK_FALSE(reg.update_component_type_persistent("Legacy", patch).has_value());
    }
    CHECK(read(path) == legacy_bytes);

    // 合法颜色大小写皆可，落盘原样保留
    core::TypePatch upper;
    upper.color = "#AABBCC";
    REQUIRE(reg.update_component_type_persistent("Legacy", upper).has_value());
    CHECK(reg.find_component("Legacy")->color == "#AABBCC");
    core::TypePatch lower;
    lower.color = "#aabbcd";
    REQUIRE(reg.update_component_type_persistent("Legacy", lower).has_value());
    CHECK(reg.find_component("Legacy")->color == "#aabbcd");

    // 图标：emoji 与多字节中文都合法（按 UTF-8 字节计）
    const std::string icon_emoji = utf8_text(u8"↯");
    const std::string icon_chinese = utf8_text(u8"继电器");
    core::TypePatch emoji;
    emoji.icon = icon_emoji;
    REQUIRE(reg.update_component_type_persistent("Legacy", emoji).has_value());
    CHECK(reg.find_component("Legacy")->icon == icon_emoji);
    core::TypePatch chinese;
    chinese.icon = icon_chinese;
    REQUIRE(reg.update_component_type_persistent("Legacy", chinese).has_value());
    CHECK(reg.find_component("Legacy")->icon == icon_chinese);

    // 上限 64 字节：刚好 64 合法，65 拒绝且原因可读
    std::string at_limit(64, 'x');
    CHECK(u03_bytes(at_limit) == 64);
    core::TypePatch fits;
    fits.icon = at_limit;
    REQUIRE(reg.update_component_type_persistent("Legacy", fits).has_value());
    CHECK(reg.find_component("Legacy")->icon == at_limit);

    std::string too_long = at_limit + "y";
    CHECK(u03_bytes(too_long) == 65);
    core::TypePatch overflow;
    overflow.icon = too_long;
    auto overflow_result = reg.update_component_type_persistent("Legacy", overflow);
    REQUIRE_FALSE(overflow_result.has_value());
    CHECK(overflow_result.error().kind() == util::Error::Kind::ValidationError);
    CHECK(overflow_result.error().format_message().find("64") != std::string::npos);
    CHECK(u03_bytes(reg.find_component("Legacy")->icon) == 64);
    auto overflow_disk = nlohmann::json::parse(read(path));
    CHECK(overflow_disk["types"][0]["icon"] == at_limit);

    // 显式空串 = 清空：合法，且只清显式给出的那一个字段
    core::TypePatch clear_icon;
    clear_icon.icon = "";
    REQUIRE(reg.update_component_type_persistent("Legacy", clear_icon).has_value());
    CHECK(reg.find_component("Legacy")->icon.empty());
    CHECK(reg.find_component("Legacy")->color == "#aabbcd");
    core::TypePatch clear_color;
    clear_color.color = "";
    REQUIRE(reg.update_component_type_persistent("Legacy", clear_color).has_value());
    CHECK(reg.find_component("Legacy")->color.empty());

    // 重启等价：从同一份临时配置重建，名称/图标/颜色按最后一次写入读回
    core::TypePatch final_patch;
    final_patch.name = icon_chinese;
    final_patch.icon = icon_emoji;
    final_patch.color = "#123456";
    REQUIRE(reg.update_component_type_persistent("Legacy", final_patch).has_value());
    reg.load_component_types_json(R"({"types":[{"name":"Reset"}]})");
    REQUIRE(reg.load_component_types(path.string()));
    auto rebuilt = reg.find_component("Legacy");
    REQUIRE(rebuilt.has_value());
    CHECK(rebuilt->id == "Legacy");
    CHECK(rebuilt->name == icon_chinese);
    CHECK(rebuilt->icon == icon_emoji);
    CHECK(rebuilt->color == "#123456");
    CHECK(read(path) != before);
}

TEST_CASE_FIXTURE(LibraryFixture, "U03 adding a type validates icon and color before the file is touched")
{
    RegistrySnapshot restore;
    auto& reg = core::TypeRegistry::instance();
    auto path = temp.path() / "u03_add.json";
    write(path, R"({"types":[{"id":"Keep","name":"Keep","icon":"k","color":"#111111"}]})");
    REQUIRE(reg.load_component_types(path.string()));
    std::string bytes = read(path);
    std::string snapshot = fix04_types_json(reg.component_types());

    // 新增：非法颜色/超长图标一律拒绝，文件与内存保持原样
    core::TypeEntry bad_color;
    bad_color.name = "BadColor";
    bad_color.color = "#12345";
    auto color_result = reg.add_component_type_persistent(bad_color);
    REQUIRE_FALSE(color_result.has_value());
    CHECK(color_result.error().kind() == util::Error::Kind::ValidationError);
    CHECK(read(path) == bytes);

    core::TypeEntry bad_icon;
    bad_icon.name = "BadIcon";
    bad_icon.icon = std::string(65, 'x');
    auto icon_result = reg.add_component_type_persistent(bad_icon);
    REQUIRE_FALSE(icon_result.has_value());
    CHECK(icon_result.error().format_message().find("64") != std::string::npos);
    CHECK(read(path) == bytes);
    CHECK(fix04_types_json(reg.component_types()) == snapshot);
    CHECK_FALSE(reg.find_component("BadColor").has_value());
    CHECK_FALSE(reg.find_component("BadIcon").has_value());
    CHECK_FALSE(reg.component_by_name("BadColor").has_value());

    // 合法新增：ID 由后端生成（custom: 前缀），图标/颜色原样落盘
    const std::string name_chinese = utf8_text(u8"继电器");
    const std::string icon_emoji = utf8_text(u8"↯");
    core::TypeEntry good;
    good.name = name_chinese;
    good.icon = icon_emoji;
    good.color = "#123456";
    auto added = reg.add_component_type_persistent(good);
    REQUIRE(added.has_value());
    CHECK(added->starts_with("custom:"));

    // 写盘失败（.tmp 被占）：内存与文件都不动，报错不能假成功
    std::string after_add = read(path);
    std::string after_snapshot = fix04_types_json(reg.component_types());
    fs::create_directories(path.string() + ".tmp");
    core::TypeEntry blocked;
    blocked.name = "Blocked";
    blocked.icon = icon_emoji;
    blocked.color = "#abcdef";
    CHECK_FALSE(reg.add_component_type_persistent(blocked).has_value());
    core::TypePatch blocked_patch;
    blocked_patch.icon = "o";
    CHECK_FALSE(reg.update_component_type_persistent(*added, blocked_patch).has_value());
    CHECK(read(path) == after_add);
    CHECK(fix04_types_json(reg.component_types()) == after_snapshot);
    CHECK(reg.find_component(*added).has_value());  // 名字不是身份，ID 才是
    CHECK_FALSE(reg.component_by_name("Blocked").has_value());
    fs::remove_all(path.string() + ".tmp");

    // 重启等价：新增条目的名称/图标/颜色都在文件里
    reg.load_component_types_json(R"({"types":[{"name":"Reset"}]})");
    REQUIRE(reg.load_component_types(path.string()));
    auto rebuilt = reg.find_component(*added);
    REQUIRE(rebuilt.has_value());
    CHECK(rebuilt->name == name_chinese);
    CHECK(rebuilt->icon == icon_emoji);
    CHECK(rebuilt->color == "#123456");
    CHECK(reg.find_component("Keep")->icon == "k");
}

TEST_CASE_FIXTURE(LibraryFixture, "U03 loading a config without icons never rewrites or invents the user file")
{
    RegistrySnapshot restore;
    auto& reg = core::TypeRegistry::instance();
    auto path = temp.path() / "u03_seed.json";
    // 分发种子式的旧配置：Varistor 只有 id/name，没有图标与颜色
    const std::string relay_icon = utf8_text(u8"⏻");
    const std::string varistor_name = utf8_text(u8"压敏电阻");
    // 拼接时 icon 的值正好是 relay_icon：多写一个引号会得到 "icon":""⏻"（语法无效）
    write(path, R"({"types":[{"id":"Varistor","name":"Varistor"},{"id":"Relay","name":"Relay","icon":")" +
                  relay_icon + R"(","color":"#FF9500"}]})");
    std::string bytes = read(path);

    REQUIRE(reg.load_component_types(path.string()));
    // 加载绝不写回：缺图标就是空，不猜一个值补上去
    CHECK(read(path) == bytes);
    auto varistor = reg.find_component("Varistor");
    REQUIRE(varistor.has_value());
    CHECK(varistor->icon.empty());
    CHECK(varistor->color.empty());
    auto relay = reg.find_component("Relay");
    REQUIRE(relay.has_value());
    CHECK(relay->icon == relay_icon);
    CHECK(relay->color == "#FF9500");

    // 只改 Varistor 的名称：仍然不写 icon/color（省略字段 = 保持原值）
    core::TypePatch rename;
    rename.name = varistor_name;
    REQUIRE(reg.update_component_type_persistent("Varistor", rename).has_value());
    auto renamed = reg.find_component("Varistor");
    REQUIRE(renamed.has_value());
    CHECK(renamed->name == varistor_name);
    CHECK(renamed->icon.empty());
    CHECK(renamed->color.empty());
    auto on_disk = nlohmann::json::parse(read(path));
    bool found = false;
    for (const auto& item : on_disk["types"])
    {
        if (item.value("id", "") != "Varistor") continue;
        found = true;
        CHECK_FALSE(item.contains("icon"));
        CHECK_FALSE(item.contains("color"));
        CHECK(item["name"] == varistor_name);
    }
    CHECK(found);
    // Relay 的图标/颜色没有被这次写入弄丢
    bool relay_kept = false;
    for (const auto& item : on_disk["types"])
    {
        if (item.value("id", "") != "Relay") continue;
        relay_kept = true;
        CHECK(item["icon"] == relay_icon);
        CHECK(item["color"] == "#FF9500");
    }
    CHECK(relay_kept);
}

// ============================================================
// U04-0：类型来源只能是「真实 Reference 属性」
// 只加红测试，不改产品；全部调用当前已存在的生产入口 ——
//   ClassificationService::classify_all（/api/classify 走的同一个内核）、
//   ImportPipeline 的 symbols_from → execute（普通导入）、
//   StagedImporter::run（暂存导入，真实 Python 桩）。
// 目标语义：reference 只认实际 property("reference")，不认名称或 reference_prefix
// 派生值；已有类型（内置/custom/未注册历史 ID）保护，只有空/Unknown 才可补。
// 每条红都是独立断言，不靠 REQUIRE 提前 return；旧用例一个都不改。
// ============================================================

TEST_CASE_FIXTURE(LibraryFixture, "U04-0 classification needs a real reference property instead of the name or prefix")
{
    auto root = temp.path() / "u04_classify_source";
    auto sym_dir = root / "symbols";
    auto target = sym_dir / "Source.kicad_sym";
    write(target, "(kicad_symbol_lib (version 20231120) (generator KiCad_Forge)\n)\n");
    auto library_id = audit_register_user_library(*db, target, sym_dir, root / "footprints");

    // reference 传空串 = 这一行没有真实 Reference 属性，只有旧的前缀列
    auto insert = [&](const std::string& name, const std::string& prefix,
                      const std::string& reference, const std::string& type)
    {
        core::Symbol part;
        part.set_name(name);
        part.set_reference_prefix(prefix);
        if (!reference.empty())
            part.set_property("reference", reference);
        part.component_type_id = type;
        fix02_add_pins(part, 2);
        return fix02_insert_symbol(*db, library_id, part);
    };

    // 红：名称/前缀不是位号来源 —— 没有真实 Reference 的行必须保持未分类
    const std::string no_reference_r = insert("U04NoRefR123", "R", "", "Unknown");
    const std::string no_reference_led = insert("U04NoRefLED123", "LED", "", "Unknown");
    // 绿对照：真有 Reference 属性的同类输入按位号补类型
    const std::string real_reference = insert("U04RealRefR", "R", "R", "Unknown");
    // 绿对照：已有类型（custom / 未注册历史 ID）即使位号认得出也必须原样保留
    const std::string custom_type = insert("U04CustomRefR", "R", "R", "custom:local-only");
    const std::string legacy_type = insert("U04LegacyRefR", "R", "R", "LegacyRawId");

    // 输入前提：两条红输入确实没有 property("reference")，前缀是它仅有的「依据」
    {
        auto session = db->session();
        storage::SymbolRepository repo(session);
        auto no_ref_row = repo.find_by_id(no_reference_r);
        REQUIRE(no_ref_row.has_value());
        REQUIRE_FALSE(no_ref_row->property("reference").has_value());
        CHECK(no_ref_row->reference_prefix() == "R");
        CHECK(no_ref_row->component_type_id == "Unknown");
        auto led_row = repo.find_by_id(no_reference_led);
        REQUIRE(led_row.has_value());
        REQUIRE_FALSE(led_row->property("reference").has_value());
        CHECK(led_row->reference_prefix() == "LED");
    }

    // 会话已释放：分类服务自己取会话（同一线程嵌套 session 会死锁）
    services::ClassificationService service(db.get(), &matching_store);
    auto summary = service.classify_all();
    if (!summary)
        MESSAGE("classify_all failed: ", summary.error().format_message());
    REQUIRE(summary.has_value());
    MESSAGE("classification: total=", summary->total, " matched=", summary->matched,
            " type_updated=", summary->type_updated);

    CHECK(fix02_stored_type(*db, no_reference_r) == "Unknown");   // 红：当前按前缀 R 落 Resistor
    CHECK(fix02_stored_type(*db, no_reference_led) == "Unknown"); // 红：当前按前缀 LED 落 LED
    CHECK(fix02_stored_type(*db, real_reference) == "Resistor");  // 绿：真实 Reference=R
    CHECK(fix02_stored_type(*db, custom_type) == "custom:local-only"); // 绿：已知 custom 保护
    CHECK(fix02_stored_type(*db, legacy_type) == "LegacyRawId");       // 绿：历史 Raw ID 保护
    CHECK(summary->type_updated == 1);   // 只有真正带 Reference 属性的那一行被写回
}

// ------------------------------------------------------------
// U04-0 0B：真实 Reference 属性要胜过对不上的前缀列（未来默认可编辑规则
// ^R[0-9?]*$ 的集成输入）。旧缓存列与真实属性不一致时，只能读属性。
// ------------------------------------------------------------
TEST_CASE_FIXTURE(LibraryFixture, "U04-0 classification reads the stored reference property even when the prefix disagrees")
{
    auto root = temp.path() / "u04_classify_explicit";
    auto sym_dir = root / "symbols";
    auto target = sym_dir / "Explicit.kicad_sym";
    write(target, "(kicad_symbol_lib (version 20231120) (generator KiCad_Forge)\n)\n");
    auto library_id = audit_register_user_library(*db, target, sym_dir, root / "footprints");

    core::Symbol part;
    part.set_name("U04ExplicitReference");
    part.set_reference_prefix("U");          // 旧列：与真实属性故意不一致
    part.set_property("reference", "R?");    // 真实属性原文（带 ?）
    part.component_type_id = "Unknown";
    fix02_add_pins(part, 2);
    const std::string symbol_id = fix02_insert_symbol(*db, library_id, part);

    // 输入前提：属性原文 R? 在、前缀仍是 U
    {
        auto session = db->session();
        auto row = storage::SymbolRepository(session).find_by_id(symbol_id);
        REQUIRE(row.has_value());
        auto reference = row->property("reference");
        REQUIRE(reference.has_value());
        REQUIRE(*reference == "R?");              // 原文往返，没有被规范化成 R
        REQUIRE(row->reference_prefix() == "U");
        REQUIRE(row->component_type_id == "Unknown");
    }

    services::ClassificationService service(db.get(), &matching_store);
    auto summary = service.classify_all();
    if (!summary)
        MESSAGE("classify_all failed: ", summary.error().format_message());
    REQUIRE(summary.has_value());
    MESSAGE("classification: total=", summary->total, " matched=", summary->matched,
            " type_updated=", summary->type_updated);

    CHECK(fix02_stored_type(*db, symbol_id) == "Resistor");  // 红：当前读前缀 U，仍是 Unknown
    CHECK(summary->type_updated == 1);                       // 红：当前一条都没补
}

// ------------------------------------------------------------
// U04-0 0C：普通首次导入不许按名字给文件补出一个 Reference。
// 文件里只有 Value、没有 Reference 属性；解析器仍会按名字取前缀（根因证据，
// 不作最终断言，解析器本轮不改），但类型匹配不能采用它。
// ------------------------------------------------------------
TEST_CASE_FIXTURE(LibraryFixture, "U04-0 ordinary import does not invent a reference for a symbol without one")
{
    auto root = temp.path() / "u04_import_no_reference";
    auto sym_dir = root / "symbols";
    auto target = sym_dir / "NoReference.kicad_sym";
    write(target, R"KICAD((kicad_symbol_lib (version 20231120)
  (symbol "R123" (property "Value" "R123"))))KICAD");

    // 真实 parser 先确认输入前提：文件里没有 Reference 属性
    auto parsed = parser::SymbolLibParser::parse(target);
    if (!parsed)
        MESSAGE("parse failed: ", parsed.error().format_message());
    REQUIRE(parsed.has_value());
    REQUIRE(parsed->items.size() == 1);
    REQUIRE_FALSE(parsed->items.front().property("reference").has_value());
    MESSAGE("parser derived prefix='", parsed->items.front().reference_prefix(),
            "' from the symbol name (root cause evidence, not an assertion)");

    services::ImportPipeline pipe(*db, nullptr, false, &matching_store);
    auto imported = pipe | services::symbols_from{sym_dir.string(), ""} | services::execute;
    MESSAGE("import: symbols=", imported.symbols, " skipped=", imported.skipped);
    REQUIRE(imported.symbols == 1);

    {
        auto session = db->session();
        auto row = storage::SymbolRepository(session).find_by_name("R123");
        if (!row)
            MESSAGE("symbol read failed: ", row.error().format_message());
        REQUIRE(row.has_value());
        MESSAGE("imported R123: prefix='", row->reference_prefix(), "' type='",
                row->component_type_id, "'");
        CHECK(row->component_type_id == "Unknown");   // 红：当前按名字前缀落 Resistor
        REQUIRE_FALSE(row->property("reference").has_value());  // 导入没有替文件编出 Reference
    }
}

// ------------------------------------------------------------
// U04-0 0C 绿对照：同样的名字，文件里真写了 Reference R? 就必须按它补类型。
// ------------------------------------------------------------
TEST_CASE_FIXTURE(LibraryFixture, "U04-0 ordinary import matches the real reference property")
{
    auto root = temp.path() / "u04_import_real_reference";
    auto sym_dir = root / "symbols";
    auto target = sym_dir / "RealReference.kicad_sym";
    write(target, R"KICAD((kicad_symbol_lib (version 20231120)
  (symbol "R123" (property "Reference" "R?") (property "Value" "R123"))))KICAD");

    auto parsed = parser::SymbolLibParser::parse(target);
    REQUIRE(parsed.has_value());
    REQUIRE(parsed->items.size() == 1);
    auto reference = parsed->items.front().property("reference");
    REQUIRE(reference.has_value());
    CHECK(*reference == "R?");

    services::ImportPipeline pipe(*db, nullptr, false, &matching_store);
    auto imported = pipe | services::symbols_from{sym_dir.string(), ""} | services::execute;
    MESSAGE("import: symbols=", imported.symbols, " skipped=", imported.skipped);
    REQUIRE(imported.symbols == 1);

    {
        auto session = db->session();
        auto row = storage::SymbolRepository(session).find_by_name("R123");
        if (!row)
            MESSAGE("symbol read failed: ", row.error().format_message());
        REQUIRE(row.has_value());
        auto stored_reference = row->property("reference");
        REQUIRE(stored_reference.has_value());
        CHECK(*stored_reference == "R?");
        CHECK(row->component_type_id == "Resistor");   // 绿：真实 Reference 命中默认位号规则
    }
}

// ------------------------------------------------------------
// U04-0 0D：普通导入的「已有 Unknown 行」在来源更新后要重新按新来源补类型。
// 第一次 Reference=U → Unknown；第二次同路径改 Reference=R?、Value=v2，
// mtime 推进 2 秒（不 sleep、不删快照）后同一条 pipeline 再导入。
// 已知类型保护变体（OpAmp）是绿对照。
// ------------------------------------------------------------
TEST_CASE_FIXTURE(LibraryFixture, "U04-0 an ordinary source update fills a still unknown type")
{
    auto root = temp.path() / "u04_import_update";
    auto sym_dir = root / "symbols";
    auto target = sym_dir / "Switchable.kicad_sym";
    write(target, R"KICAD((kicad_symbol_lib (version 20231120)
  (symbol "U04Switchable" (property "Reference" "U") (property "Value" "v1"))
  (symbol "U04Protected" (property "Reference" "U") (property "Value" "v1"))))KICAD");

    auto load = [&](const std::string& name)
    {
        auto session = db->session();
        auto row = storage::SymbolRepository(session).find_by_name(name);
        if (!row)
            MESSAGE("symbol read failed: ", row.error().format_message());
        REQUIRE(row.has_value());
        return *row;
    };

    services::ImportPipeline first_pipe(*db, nullptr, false, &matching_store);
    auto first = first_pipe | services::symbols_from{sym_dir.string(), ""} | services::execute;
    MESSAGE("first import: symbols=", first.symbols, " skipped=", first.skipped);
    REQUIRE(first.symbols == 1);

    const core::Symbol switchable_before = load("U04Switchable");
    const core::Symbol protected_before = load("U04Protected");
    // 输入前提：Reference U 推不出具体类型，两条都落 Unknown
    REQUIRE(switchable_before.component_type_id == "Unknown");
    REQUIRE(protected_before.component_type_id == "Unknown");
    REQUIRE(switchable_before.default_value() == "v1");
    auto first_reference = switchable_before.property("reference");
    REQUIRE(first_reference.has_value());
    REQUIRE(*first_reference == "U");

    // 已知类型保护对照：人工定成 OpAmp 的行不能被来源更新改掉
    REQUIRE(db->execute("UPDATE symbols SET component_type = 'OpAmp' WHERE id = '" +
                        protected_before.id() + "'")
                .has_value());

    // 源文件真的变了（Reference U→R?、Value v1→v2），并把 mtime 推进 2 秒：
    // 靠真实 mtime 触发重导，不 sleep、不删导入快照
    write(target, R"KICAD((kicad_symbol_lib (version 20231120)
  (symbol "U04Switchable" (property "Reference" "R?") (property "Value" "v2"))
  (symbol "U04Protected" (property "Reference" "R?") (property "Value" "v2"))))KICAD");
    fs::last_write_time(target, fs::last_write_time(target) + std::chrono::seconds(2));

    services::ImportPipeline second_pipe(*db, nullptr, false, &matching_store);
    auto second = second_pipe | services::symbols_from{sym_dir.string(), ""} | services::execute;
    MESSAGE("second import: symbols=", second.symbols, " skipped=", second.skipped);
    REQUIRE(second.symbols == 1);   // 没有被 mtime 快照跳过

    const core::Symbol switchable_after = load("U04Switchable");
    const core::Symbol protected_after = load("U04Protected");
    // 来源字段确实更新了、UUID 没变
    CHECK(switchable_after.id() == switchable_before.id());
    CHECK(protected_after.id() == protected_before.id());
    REQUIRE(switchable_after.default_value() == "v2");
    auto updated_reference = switchable_after.property("reference");
    REQUIRE(updated_reference.has_value());
    REQUIRE(*updated_reference == "R?");

    CHECK(switchable_after.component_type_id == "Resistor");  // 红：当前更新分支保留 Unknown
    CHECK(protected_after.component_type_id == "OpAmp");      // 绿：已知类型保护
}

// ------------------------------------------------------------
// U04-0 绿控制：真实 Reference 属性经 repo insert/find/update 原文往返；
// 只调 set_reference_prefix 不会产生 Reference 属性（它不是真实来源）。
// ------------------------------------------------------------
TEST_CASE_FIXTURE(LibraryFixture, "U04-0 the stored reference property survives repository round trips")
{
    auto root = temp.path() / "u04_repo_roundtrip";
    auto sym_dir = root / "symbols";
    auto target = sym_dir / "RoundTrip.kicad_sym";
    write(target, "(kicad_symbol_lib (version 20231120) (generator KiCad_Forge)\n)\n");
    auto library_id = audit_register_user_library(*db, target, sym_dir, root / "footprints");

    core::Symbol part;
    part.set_name("U04RoundTrip");
    part.set_reference_prefix("R");          // 只有前缀列，没有真实属性
    part.component_type_id = "Unknown";
    fix02_add_pins(part, 2);
    const std::string symbol_id = fix02_insert_symbol(*db, library_id, part);

    {
        auto session = db->session();
        storage::SymbolRepository repo(session);
        auto row = repo.find_by_id(symbol_id);
        REQUIRE(row.has_value());
        CHECK(row->reference_prefix() == "R");
        REQUIRE_FALSE(row->property("reference").has_value());   // 前缀不是真实来源
        row->set_property("reference", "C?");                    // 写入真实属性（原文带 ?）
        row->set_reference_prefix("U");                          // 前缀列与属性故意不一致
        REQUIRE(repo.update(*row).has_value());
    }

    {
        auto session = db->session();
        auto row = storage::SymbolRepository(session).find_by_id(symbol_id);
        REQUIRE(row.has_value());
        auto reference = row->property("reference");
        REQUIRE(reference.has_value());
        CHECK(*reference == "C?");                  // 原文往返，不被规范化成 C
        CHECK(row->reference_prefix() == "U");      // 前缀是独立列，不覆盖真实属性
        CHECK(row->component_type_id == "Unknown"); // 仓储往返不改类型
    }
}

// ------------------------------------------------------------
// U04-0 0E：暂存导入的漏匹配 —— 产物带真实 Reference R? 的新符号也要补类型。
// 局部复制共享桩、只把产物 Reference 换成 R?（查找替换必须命中，不改共享常量），
// 由真实 StagedImporter 新建。
// ------------------------------------------------------------
TEST_CASE_FIXTURE(LibraryFixture, "U04-0 staged import matches the real reference of a new symbol")
{
    if (!audit_python_available())
    {
        WARN("python not available — staged import test skipped");
        return;
    }

    // 局部复制 LCSC01 桩：只改产物的 Reference 属性，共享常量原样不动
    std::string script = LCSC01_STUB_PLUGIN_PY;
    const std::string needle = "(property \"Reference\" \"U\")";
    const std::string replacement = "(property \"Reference\" \"R?\")";
    REQUIRE(count_occurrences(script, needle) == 1);
    script.replace(script.find(needle), needle.size(), replacement);

    auto root = temp.path() / "u04_staged_new";
    auto sym_dir = root / "symbols";
    auto fp_dir = root / "footprints";
    fs::create_directories(sym_dir);
    fs::create_directories(fp_dir);
    auto package_id = lcsc01_register_package(*db, "U04PKG", sym_dir.string(), fp_dir.string());

    auto scan = temp.path() / "plugins_u04_staged_new";
    write(scan / "stub" / "manifest.json", STUB_PLUGIN_MANIFEST);
    write(scan / "stub" / "plugin.py", script);
    plugin::PluginManager manager({scan});
    manager.discover();

    api::StagedImporter importer(*db, manager, &matching_store);
    auto request = lcsc01_request(package_id, "C901", "u04-staged-new");
    auto result = importer.run(request);
    if (!result)
        MESSAGE("staged import failed: ", result.error().format_message());
    REQUIRE(result.has_value());
    CHECK(result->value("ok", false));

    const std::string symbol_id = result->value("symbol_id", std::string(""));
    REQUIRE_FALSE(symbol_id.empty());
    {
        auto session = db->session();
        auto row = storage::SymbolRepository(session).find_by_id(symbol_id);
        if (!row)
            MESSAGE("symbol read failed: ", row.error().format_message());
        REQUIRE(row.has_value());
        auto reference = row->property("reference");
        if (!reference)
            MESSAGE("staged row has no reference property (premise for the red assertion)");
        REQUIRE(reference.has_value());
        CHECK(*reference == "R?");                     // 产物里的真实 Reference 原样落库
        CHECK(row->component_type_id == "Resistor");   // 红：当前暂存路径不推断 → Unknown
    }
}

// ------------------------------------------------------------
// U04-0 0E 绿对照：产物没有 Reference 属性的新符号保持未分类（不许按名字猜）。
// ------------------------------------------------------------
TEST_CASE_FIXTURE(LibraryFixture, "U04-0 staged import without a real reference stays unknown")
{
    if (!audit_python_available())
    {
        WARN("python not available — staged import test skipped");
        return;
    }

    // 局部复制：删掉产物的 Reference 属性（含前导空格），共享常量原样不动
    std::string script = LCSC01_STUB_PLUGIN_PY;
    const std::string needle = " (property \"Reference\" \"U\")";
    REQUIRE(count_occurrences(script, needle) == 1);
    script.replace(script.find(needle), needle.size(), "");

    auto root = temp.path() / "u04_staged_no_reference";
    auto sym_dir = root / "symbols";
    auto fp_dir = root / "footprints";
    fs::create_directories(sym_dir);
    fs::create_directories(fp_dir);
    auto package_id = lcsc01_register_package(*db, "U04PKG2", sym_dir.string(), fp_dir.string());

    auto scan = temp.path() / "plugins_u04_staged_no_reference";
    write(scan / "stub" / "manifest.json", STUB_PLUGIN_MANIFEST);
    write(scan / "stub" / "plugin.py", script);
    plugin::PluginManager manager({scan});
    manager.discover();

    api::StagedImporter importer(*db, manager, &matching_store);
    auto request = lcsc01_request(package_id, "C902", "u04-staged-noref");
    auto result = importer.run(request);
    if (!result)
        MESSAGE("staged import failed: ", result.error().format_message());
    REQUIRE(result.has_value());
    CHECK(result->value("ok", false));

    const std::string symbol_id = result->value("symbol_id", std::string(""));
    REQUIRE_FALSE(symbol_id.empty());
    {
        auto session = db->session();
        auto row = storage::SymbolRepository(session).find_by_id(symbol_id);
        REQUIRE(row.has_value());
        // 绿：没有真实 Reference 就没有可匹配的来源，保持 Unknown（名字前缀不作数）
        CHECK_FALSE(row->property("reference").has_value());
        CHECK(row->component_type_id == "Unknown");
    }
}

// ------------------------------------------------------------
// U04-0 0E：暂存导入的旧 Unknown 行在同源更新后也要按新的最终来源补类型。
// 第一次产物 Reference=U（同 provider/external_id 建行），局部脚本换成 R? 后
// 用新 operation_id 再导入：UUID 不变、来源属性更新，类型应为 Resistor。
// ------------------------------------------------------------
TEST_CASE_FIXTURE(LibraryFixture, "U04-0 staged import refills an unknown type after the source changes")
{
    if (!audit_python_available())
    {
        WARN("python not available — staged import test skipped");
        return;
    }

    std::string script = LCSC01_STUB_PLUGIN_PY;
    const std::string needle = "(property \"Reference\" \"U\")";
    const std::string replacement = "(property \"Reference\" \"R?\")";
    REQUIRE(count_occurrences(script, needle) == 1);
    const auto needle_at = script.find(needle);

    auto root = temp.path() / "u04_staged_update";
    auto sym_dir = root / "symbols";
    auto fp_dir = root / "footprints";
    fs::create_directories(sym_dir);
    fs::create_directories(fp_dir);
    auto package_id = lcsc01_register_package(*db, "U04PKG3", sym_dir.string(), fp_dir.string());

    auto scan = temp.path() / "plugins_u04_staged_update";
    write(scan / "stub" / "manifest.json", STUB_PLUGIN_MANIFEST);
    write(scan / "stub" / "plugin.py", script);   // 第一版：Reference=U
    plugin::PluginManager manager({scan});
    manager.discover();

    api::StagedImporter importer(*db, manager, &matching_store);
    auto request = lcsc01_request(package_id, "C903", "u04-staged-update-1");
    auto first = importer.run(request);
    if (!first)
        MESSAGE("first staged import failed: ", first.error().format_message());
    REQUIRE(first.has_value());
    const std::string symbol_id = first->value("symbol_id", std::string(""));
    REQUIRE_FALSE(symbol_id.empty());
    {
        auto session = db->session();
        auto row = storage::SymbolRepository(session).find_by_id(symbol_id);
        REQUIRE(row.has_value());
        auto reference = row->property("reference");
        REQUIRE(reference.has_value());
        REQUIRE(*reference == "U");                       // 输入前提：产物 Reference=U
        REQUIRE(row->component_type_id == "Unknown");     // 输入前提：新行落 Unknown
    }

    // 同 provider/external_id、新 operation_id，局部脚本产物换成 Reference=R?
    script.replace(needle_at, needle.size(), replacement);
    write(scan / "stub" / "plugin.py", script);

    auto update = request;
    update.operation_id = "u04-staged-update-2";
    auto second = importer.run(update);
    if (!second)
        MESSAGE("second staged import failed: ", second.error().format_message());
    REQUIRE(second.has_value());
    CHECK(second->value("symbol_id", std::string("")) == symbol_id);   // 同一行、UUID 不变
    {
        auto session = db->session();
        auto row = storage::SymbolRepository(session).find_by_id(symbol_id);
        REQUIRE(row.has_value());
        auto reference = row->property("reference");
        REQUIRE(reference.has_value());
        REQUIRE(*reference == "R?");                      // 来源属性确实更新了
        CHECK(row->component_type_id == "Resistor");      // 红：当前保留 Unknown
    }
}

namespace
{
void lcsc_check_integrity_and_fks(storage::Database& db)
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

std::string make_barrier_lcsc_plugin(const fs::path& entered_file, const fs::path& release_file,
                                     const fs::path& count_file, const fs::path& fail_file,
                                     const std::string& gate_lcsc_id)
{
    auto esc = [](const fs::path& p) {
        std::string s = storage::path_to_utf8(p);
        std::string out;
        for (char c : s)
        {
            if (c == '\\') out += "\\\\";
            else if (c == '"') out += "\\\"";
            else out.push_back(c);
        }
        return out;
    };
    return std::string(R"(import json, os, sys, time
from pathlib import Path

ENTERED = Path(")") + esc(entered_file) + R"(")
RELEASE = Path(")" + esc(release_file) + R"(")
COUNT_FILE = Path(")" + esc(count_file) + R"(")
FAIL_FILE = Path(")" + esc(fail_file) + R"(")
GATE_ID = ")" + gate_lcsc_id + R"("

action = sys.argv[1]
args = json.loads(sys.argv[2])
lcsc_id = args["lcsc_id"]

with open(COUNT_FILE, "a", encoding="utf-8") as cf:
    cf.write(lcsc_id + "\n")

if lcsc_id == GATE_ID:
    ENTERED.write_text("entered", encoding="utf-8")
    deadline = time.monotonic() + 10.0
    while not RELEASE.exists() and time.monotonic() < deadline:
        time.sleep(0.01)

if FAIL_FILE.exists():
    print(json.dumps({"ok": False, "error": "injected plugin failure"}))
    sys.exit(0)

staging = Path(args["staging_dir"])
sym_name = f"Part_{lcsc_id}"
fp_name = f"FP_{lcsc_id}"
(staging / "part.kicad_sym").write_text(f"""(kicad_symbol_lib (version 20231120)
  (symbol "{sym_name}"
    (property "Reference" "U")
    (property "Value" "{sym_name}")
    (property "Footprint" "")
    (symbol "{sym_name}_1_1"
      (pin passive line (at 0 0 0) (length 2.54) (name "1") (number "1"))
    )
  )
)
""", encoding="utf-8")

manifest = {
    "protocol": "staged-import-v1",
    "lcsc_id": lcsc_id,
    "symbols": [{"name": sym_name, "file": "part.kicad_sym"}],
}
if args.get("footprint_choice", {}).get("mode") != "reuse":
    (staging / "part.kicad_mod").write_text(
        f'(footprint "{fp_name}" (pad "1" smd rect (at 0 0) (size 1 1) (layers "F.Cu")))\n',
        encoding="utf-8")
    manifest["footprint"] = {"name": fp_name, "file": "part.kicad_mod"}
(staging / "manifest.json").write_text(json.dumps(manifest), encoding="utf-8")
print(json.dumps({"ok": True}))
)";
}

int count_plugin_calls(const fs::path& count_file, const std::string& lcsc_id)
{
    std::ifstream in(count_file);
    std::string line;
    int n = 0;
    while (std::getline(in, line))
    {
        if (!line.empty() && line.back() == '\r')
            line.pop_back();
        if (line == lcsc_id)
            ++n;
    }
    return n;
}
}  // namespace

TEST_CASE_FIXTURE(LibraryFixture, "PHASE2 R5 concurrent same operation_id returns in-progress without queueing or double conversion, different IDs run concurrently, failure releases ID, and reopen replays")
{
    if (!audit_python_available())
    {
        WARN("python not available — staged import test skipped");
        return;
    }

    const auto root = temp.path() / "phase2_r5_concurrent";
    const auto sym_dir = root / "symbols";
    const auto fp_dir = root / "footprints";
    fs::create_directories(sym_dir);
    fs::create_directories(fp_dir);
    const auto package_id = lcsc01_register_package(*db, "Phase2R5Pkg", sym_dir.string(), fp_dir.string());

    const auto entered = root / "entered.flag";
    const auto release = root / "release.flag";
    const auto count_file = root / "calls.log";
    const auto fail_file = root / "fail.flag";

    const auto scan = root / "plugins";
    write(scan / "stub" / "manifest.json", STUB_PLUGIN_MANIFEST);
    write(scan / "stub" / "plugin.py",
          make_barrier_lcsc_plugin(entered, release, count_file, fail_file, "C5001"));
    plugin::PluginManager manager({scan});
    manager.discover();

    plugin::TaskService tasks;
    auto req1 = lcsc01_request(package_id, "C5001", "phase2-op-same");
    req1.expected_target = api::StagedImporter::TargetSnapshot{
        .name = "Phase2R5Pkg",
        .symbol_path = sym_dir.string(),
        .footprint_path = fp_dir.string(),
        .enabled = true,
        .locked = false,
        .is_protected = false,
    };

    auto t1 = tasks.submit(
        req1.plugin_id, req1.action, true,
        api::make_staged_import_task_runner(req1, manager, *db, &matching_store),
        std::nullopt, false, true);
    REQUIRE(t1.ok);

    // 等待首个任务真正进入慢插件 staging 阶段
    const auto wait_deadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
    while (!fs::exists(entered) && std::chrono::steady_clock::now() < wait_deadline)
        std::this_thread::yield();
    REQUIRE(fs::exists(entered));

    // 同一 operation_id 的第二个并发提交：已接收任务走任务结果（非 HTTP 429），立即失败返回进行中、不排队、不执行插件
    auto t2 = tasks.submit(
        req1.plugin_id, req1.action, true,
        api::make_staged_import_task_runner(req1, manager, *db, &matching_store),
        std::nullopt, false, true);
    REQUIRE(t2.ok);
    auto r2 = tasks.wait_terminal(t2.task_id);
    REQUIRE(r2.has_value());
    CHECK(r2->state == plugin::TaskState::Failed);
    REQUIRE(r2->result.has_value());
    CHECK(r2->result->value("code", std::string()) == "operation_in_progress");
    CHECK(r2->result->value("operation_id", std::string()) == "phase2-op-same");
    CHECK(count_plugin_calls(count_file, "C5001") == 1);

    // 不同 operation_id 仍可并发执行并完成（此时 t1 仍在 staging 暂停）
    auto req_other = lcsc01_request(package_id, "C5002", "phase2-op-other");
    req_other.symbol_library_mode = "new";
    req_other.symbol_library_name = "OtherSub";
    auto t_other = tasks.submit(
        req_other.plugin_id, req_other.action, true,
        api::make_staged_import_task_runner(req_other, manager, *db, &matching_store),
        std::nullopt, false, true);
    REQUIRE(t_other.ok);
    auto r_other = tasks.wait_terminal(t_other.task_id);
    REQUIRE(r_other.has_value());
    CHECK(r_other->state == plugin::TaskState::Succeeded);
    CHECK(count_plugin_calls(count_file, "C5002") == 1);

    // 放行首个任务 -> 成功且仅转换一次
    write(release, "go");
    auto r1 = tasks.wait_terminal(t1.task_id);
    REQUIRE(r1.has_value());
    REQUIRE(r1->state == plugin::TaskState::Succeeded);
    REQUIRE(r1->result.has_value());
    CHECK(count_plugin_calls(count_file, "C5001") == 1);
    const auto committed_rev = r1->result->value("data_revision", int64_t(-1));
    CHECK(committed_rev > 0);

    // 已提交同摘要回放：返回 replayed=true 且不再跑插件；异摘要拒绝
    api::StagedImporter importer(*db, manager, &matching_store);
    auto replay = importer.run(req1);
    REQUIRE(replay.has_value());
    CHECK(replay->value("replayed", false));
    CHECK(replay->value("data_revision", int64_t(-1)) == committed_rev);
    CHECK(count_plugin_calls(count_file, "C5001") == 1);

    auto diff_digest = req1;
    diff_digest.external_id = "C5099";
    auto conflict = importer.run(diff_digest);
    REQUIRE(conflict.has_value());
    CHECK_FALSE(conflict->value("ok", true));
    CHECK(conflict->value("code", std::string()) == "operation_conflict");

    // 首次失败释放登记：同 operation_id 修复后重试成功
    write(fail_file, "fail");
    auto req_retry = lcsc01_request(package_id, "C5003", "phase2-op-fail-then-retry");
    req_retry.symbol_library_mode = "new";
    req_retry.symbol_library_name = "RetrySub";
    auto first_fail = importer.run(req_retry);
    CHECK_FALSE(first_fail.has_value());
    fs::remove(fail_file);
    auto second_ok = importer.run(req_retry);
    REQUIRE(second_ok.has_value());
    CHECK(second_ok->value("ok", false));
    CHECK_FALSE(second_ok->value("replayed", false));

    lcsc_check_integrity_and_fks(*db);
    tasks.shutdown_all();

    // 失联/重启回放：重开同一文件库，旧 operation_id 仍能回放原结果
    const fs::path db_file = db->path();
    db.reset();
    auto reopened = storage::Database::open(db_file, std::string(""));
    REQUIRE(reopened.has_value());
    db = std::move(*reopened);
    api::StagedImporter reopened_importer(*db, manager, &matching_store);
    auto after_reopen = reopened_importer.run(req1);
    REQUIRE(after_reopen.has_value());
    CHECK(after_reopen->value("replayed", false));
    CHECK(after_reopen->value("data_revision", int64_t(-1)) == committed_rev);
    CHECK(count_plugin_calls(count_file, "C5001") == 1);
    lcsc_check_integrity_and_fks(*db);
}

TEST_CASE_FIXTURE(LibraryFixture, "PHASE2 R5 R13 noop verification, PK conflict safe recovery, and uncertain via production task runner")
{
    if (!audit_python_available())
    {
        WARN("python not available — staged import test skipped");
        return;
    }

    const auto root = temp.path() / "phase2_r5_r13";
    const auto sym_dir = root / "symbols";
    const auto fp_dir = root / "footprints";
    fs::create_directories(sym_dir);
    fs::create_directories(fp_dir);
    const auto package_id = lcsc01_register_package(*db, "Phase2R13Pkg", sym_dir.string(), fp_dir.string());

    const auto scan = root / "plugins";
    write(scan / "stub" / "manifest.json", STUB_PLUGIN_MANIFEST);
    write(scan / "stub" / "plugin.py", LCSC01_STUB_PLUGIN_PY);
    plugin::PluginManager manager({scan});
    manager.discover();

    api::StagedImporter importer(*db, manager, &matching_store);

    // 1. 首次提交成功 + 同源新 operation_id 走 noop（不增版）
    auto req_initial = lcsc01_request(package_id, "C6001", "phase2-noop-1");
    auto first = importer.run(req_initial);
    REQUIRE(first.has_value());
    const int64_t rev_after_first = db->data_version();

    auto req_noop = lcsc01_request(package_id, "C6001", "phase2-noop-2");
    auto noop = importer.run(req_noop);
    REQUIRE(noop.has_value());
    CHECK(noop->value("noop", false));
    CHECK(noop->value("data_revision", int64_t(-1)) == rev_after_first);
    CHECK(db->data_version() == rev_after_first);

    // 2. 主键冲突安全收尾再读记录（P1 ⑧）：
    //    让 preflight 与 file_mutations(prepared) 事务正常提交、目标文件完成磁盘发布后，
    //    在业务事务 BEGIN IMMEDIATE 执行前由独立第二连接抢插同主键 import_operations，
    //    真正触发 SQLite SQLITE_CONSTRAINT_PRIMARYKEY -> 触发文件安全补偿还原 -> 重读返回 conflict。
    auto req_pk = lcsc01_request(package_id, "C6002", "phase2-pk-conflict");
    {
        const auto pk_scan = root / "pk_plugins";
        write(pk_scan / "stub" / "manifest.json", STUB_PLUGIN_MANIFEST);
        const std::string pk_script =
            "import json, sys\n"
            "from pathlib import Path\n"
            "args = json.loads(sys.argv[2])\n"
            "staging = Path(args['staging_dir'])\n"
            "(staging / 'p.kicad_sym').write_text("
            "'(kicad_symbol_lib (version 20231120) (symbol \"PKPart\" "
            "(property \"Reference\" \"U\") (property \"Value\" \"PKPart\") "
            "(property \"Footprint\" \"\") (symbol \"PKPart_1_1\" "
            "(pin passive line (at 0 0 0) (length 2.54) (name \"1\") (number \"1\")))))')\n"
            "(staging / 'p.kicad_mod').write_text('(footprint \"PKFP\" (pad \"1\" smd rect (at 0 0) (size 1 1) (layers \"F.Cu\")))')\n"
            "(staging / 'manifest.json').write_text(json.dumps({"
            "'protocol':'staged-import-v1','lcsc_id':args['lcsc_id'],"
            "'symbols':[{'name':'PKPart','file':'p.kicad_sym'}],"
            "'footprint':{'name':'PKFP','file':'p.kicad_mod'}}))\n"
            "print(json.dumps({'ok':True}))\n";
        write(pk_scan / "stub" / "plugin.py", pk_script);
        plugin::PluginManager pk_mgr({pk_scan});
        pk_mgr.discover();

        const fs::path sym_file = sym_dir / "LCSC.kicad_sym";
        const std::string sym_before = read(sym_file);
        const int symbols_before = count_rows(*db, "symbols");

        struct RealPkRace
        {
            fs::path db_path;
            std::atomic<bool> prepared_seen{false};
            std::atomic<bool> injected{false};
            std::atomic<bool> insert_ok{false};
            std::atomic<int> pk_insert_attempts{0};

            static int on_trace(unsigned mask, void* ctx, void* stmt_ptr, void* expanded)
            {
                if ((mask & SQLITE_TRACE_STMT) == 0 || !ctx)
                    return 0;
                auto* self = static_cast<RealPkRace*>(ctx);
                const char* text = stmt_ptr ? sqlite3_sql(static_cast<sqlite3_stmt*>(stmt_ptr))
                                            : static_cast<const char*>(expanded);
                if (!text)
                    return 0;
                const std::string_view sql(text);
                if (sql.find("INSERT INTO file_mutations") != std::string_view::npos)
                {
                    self->prepared_seen.store(true, std::memory_order_release);
                    return 0;
                }
                if (self->prepared_seen.load(std::memory_order_acquire) &&
                    sql.find("BEGIN IMMEDIATE") != std::string_view::npos &&
                    !self->injected.exchange(true, std::memory_order_acq_rel))
                {
                    // 此时 prepared 已提交且新文件已发布到目标路径，业务事务尚未取得 SQLite 写锁：
                    // 由独立第二连接抢先插入同 operation_id，迫使业务事务真正命中主键冲突。
                    sqlite3* ext = nullptr;
                    if (sqlite3_open_v2(storage::path_to_utf8(self->db_path).c_str(), &ext,
                                        SQLITE_OPEN_READWRITE, nullptr) == SQLITE_OK)
                    {
                        sqlite3_busy_timeout(ext, 3000);
                        const int rc = sqlite3_exec(
                            ext,
                            "INSERT INTO import_operations(id,request_digest,result_json) "
                            "VALUES('phase2-pk-conflict','different-digest','{\"ok\":true}')",
                            nullptr, nullptr, nullptr);
                        self->insert_ok.store(rc == SQLITE_OK, std::memory_order_release);
                        sqlite3_close(ext);
                    }
                    return 0;
                }
                if (self->injected.load(std::memory_order_acquire) &&
                    sql.find("INSERT INTO import_operations") != std::string_view::npos)
                {
                    self->pk_insert_attempts.fetch_add(1, std::memory_order_relaxed);
                }
                return 0;
            }
        } pk_race{db->path()};

        storage::DatabaseTestAccess::with_write_handle(*db, [&](sqlite3* h) {
            REQUIRE(sqlite3_trace_v2(h, SQLITE_TRACE_STMT, &RealPkRace::on_trace, &pk_race) ==
                    SQLITE_OK);
        });
        struct ClearTrace
        {
            storage::Database* db;
            ~ClearTrace()
            {
                storage::DatabaseTestAccess::with_write_handle(*db, [](sqlite3* h) {
                    sqlite3_trace_v2(h, 0, nullptr, nullptr);
                });
            }
        } clear_trace{db.get()};

        api::StagedImporter pk_importer(*db, pk_mgr, &matching_store);
        req_pk.expected_target = api::StagedImporter::TargetSnapshot{
            .name = "Phase2R13Pkg",
            .symbol_path = sym_dir.string(),
            .footprint_path = fp_dir.string(),
            .enabled = true,
            .locked = false,
            .is_protected = false,
        };
        auto pk_res = pk_importer.run(req_pk);
        CHECK(pk_race.prepared_seen.load());
        CHECK(pk_race.injected.load());
        CHECK(pk_race.insert_ok.load());
        CHECK(pk_race.pk_insert_attempts.load() == 1);  // 证明业务事务确实执行到 INSERT 并撞上 PK 冲突

        REQUIRE(pk_res.has_value());
        CHECK_FALSE(pk_res->value("ok", true));
        CHECK(pk_res->value("code", std::string()) == "operation_conflict");
        // 文件安全补偿还原与数据库回滚完整，无残留 file_mutations
        CHECK(read(sym_file) == sym_before);
        CHECK(count_rows(*db, "symbols") == symbols_before);
        CHECK(count_rows(*db, "file_mutations") == 0);
        CHECK_FALSE(fs::exists(fp_dir / "LCSC.pretty" / "PKFP.kicad_mod"));
        lcsc_check_integrity_and_fks(*db);
    }

    // 3. R13: 经生产链路 make_staged_import_task_runner + TaskService 注入 WAL hook 提交后报错，
    //    验证任务仅发布一次终态：Failed 且 uncertain=true，且写连接停写。
    {
        struct WalFailCtx
        {
            std::atomic<int> calls{0};
            std::atomic<bool> armed{false};
        } wal_ctx;

        {
            auto session = db->session();
            sqlite3_wal_hook(
                session.handle(),
                [](void* ctx, sqlite3*, const char*, int) -> int {
                    auto* c = static_cast<WalFailCtx*>(ctx);
                    const int n = c->calls.fetch_add(1) + 1;
                    // 第 1 次是 prepared 日志提交，第 2 次是业务 + applied 事务提交 -> 注入提交后 IOERR
                    if (c->armed.load() && n >= 2)
                        return SQLITE_IOERR;
                    return SQLITE_OK;
                },
                &wal_ctx);
        }
        wal_ctx.armed.store(true);

        std::mutex obs_mtx;
        int terminal_events = 0;
        plugin::TaskService tasks(nullptr, plugin::TaskLimits{}, [&](const plugin::TaskUpdate& u) {
            if (plugin::task_state_is_terminal(u.state))
            {
                std::lock_guard lock(obs_mtx);
                ++terminal_events;
            }
        });

        auto req_unc = lcsc01_request(package_id, "C6003", "phase2-uncertain-op");
        auto submitted = tasks.submit(
            req_unc.plugin_id, req_unc.action, true,
            api::make_staged_import_task_runner(req_unc, manager, *db, &matching_store),
            std::nullopt, false, true);
        REQUIRE(submitted.ok);
        auto record = tasks.wait_terminal(submitted.task_id);

        {
            auto session = db->session();
            sqlite3_wal_hook(session.handle(), nullptr, nullptr);
        }

        REQUIRE(record.has_value());
        CHECK(record->state == plugin::TaskState::Failed);
        CHECK(record->uncertain);
        CHECK(db->writer_halted());
        {
            std::lock_guard lock(obs_mtx);
            CHECK(terminal_events == 1);
        }
        tasks.shutdown_all();
    }
}

namespace
{
void phase2_lcsc_check_db_healthy(storage::Database& db)
{
    auto session = db.session();
    sqlite3_stmt* st = nullptr;
    REQUIRE(sqlite3_prepare_v2(session.handle(), "PRAGMA integrity_check", -1, &st, nullptr) ==
            SQLITE_OK);
    REQUIRE(sqlite3_step(st) == SQLITE_ROW);
    const auto* text = reinterpret_cast<const char*>(sqlite3_column_text(st, 0));
    CHECK(std::string(text ? text : "") == "ok");
    sqlite3_finalize(st);
    st = nullptr;
    REQUIRE(sqlite3_prepare_v2(session.handle(), "PRAGMA foreign_key_check", -1, &st, nullptr) ==
            SQLITE_OK);
    CHECK(sqlite3_step(st) == SQLITE_DONE);
    sqlite3_finalize(st);
}
}  // namespace

TEST_CASE_FIXTURE(LibraryFixture, "PHASE2 Staged import rechecks the operation before creating target directories")
{
    REQUIRE(audit_python_available());
    const auto root = temp.path() / "concurrent_commit";
    const auto owner = lcsc01_register_package(*db, "Conflict", (root / "sym").string(),
                                               (root / "fp").string());
    auto plugins = lcsc01_plugins(temp.path() / "plugins_racing");
    api::StagedImporter importer(*db, *plugins, &matching_store);
    auto request = lcsc01_request(owner, "C764", "racing-record");
    api::StagedImporter::RunHooks hooks;
    hooks.on_phase = [&](const auto& phase) {
        if (phase == "committing")
            REQUIRE(db->execute("INSERT INTO import_operations(id,request_digest,result_json) "
                                "VALUES('racing-record','different','{}')").has_value());
    };
    auto result = importer.run(request, hooks);
    REQUIRE_FALSE(result.has_value());
    CHECK(result.error().message().find("different request") != std::string::npos);
    CHECK_FALSE(fs::exists(root / "sym"));
    CHECK_FALSE(fs::exists(root / "fp"));
    CHECK(count_rows(*db, "file_mutations") == 0);
    CHECK(count_rows(*db, "symbols") == 0);
    CHECK(count_rows(*db, "import_operations") == 1);

    // 验证只读查询辅助函数 get_import_operation 命中刚写入的记录且未命中返回 nullopt
    auto existing_op = api::get_import_operation(*db, "racing-record");
    REQUIRE(existing_op.has_value());
    REQUIRE(existing_op->has_value());
    CHECK(**existing_op == "{}");
    auto missing_op = api::get_import_operation(*db, "absent-record");
    REQUIRE(missing_op.has_value());
    CHECK_FALSE(missing_op->has_value());

    phase2_lcsc_check_db_healthy(*db);
}

TEST_CASE_FIXTURE(LibraryFixture, "PHASE2 Staged noop rejects a package locked at the commit boundary")
{
    REQUIRE(audit_python_available());
    const auto root = temp.path() / "locked_noop";
    auto owner = lcsc01_register_package(*db, "Noop", (root / "sym").string(),
                                         (root / "fp").string());
    auto plugins = lcsc01_plugins(temp.path() / "plugins_noop_lock");
    api::StagedImporter importer(*db, *plugins, &matching_store);
    auto request = lcsc01_request(owner, "C762", "seed-before-lock");
    REQUIRE(importer.run(request).has_value());
    request.operation_id = "locked-noop";
    api::StagedImporter::RunHooks hooks;
    hooks.on_phase = [&](const auto& phase) {
        if (phase == "committing")
            REQUIRE(db->execute("UPDATE component_libraries SET locked=1").has_value());
    };
    auto result = importer.run(request, hooks);
    CHECK_FALSE(result.has_value());
    CHECK(audit_scalar_int(*db, "SELECT COUNT(*) FROM import_operations WHERE id='locked-noop'") == 0);
    phase2_lcsc_check_db_healthy(*db);
}

TEST_CASE_FIXTURE(LibraryFixture, "PHASE2 FPSTATUS model assignment rechecks package locks in the writing session")
{
    auto fp = footprint_in("User.pretty", "Part", true, true);
    auto other = footprint_in("User.pretty2", "Other", true, true);
    auto model = model_file("manual.step");
    auto next = model_file("other.step");
    services::SymbolBindingManager manager(*db);
    REQUIRE(manager.assign_model(fp.id(), model.id()).has_value());
    auto owner = lcsc01_register_package(*db, "Locked", (temp.path() / "sym").string(),
                                         (temp.path() / "User.pretty").string());

    // P1 ③ 确定性交错：第二连接在 assign_model 进入 BEGIN IMMEDIATE 之前瞬间提交 locked=1，
    // 事务内重读权限必须拒绝替换链接并保留原链接。
    {
        U04B1SourceRace race(*db, db->path(),
                             "UPDATE component_libraries SET locked = 1 WHERE id = '" + owner + "'",
                             U04B1SourceRace::TracePoint::BeforeWrite);
        auto refused = manager.assign_model(fp.id(), next.id());
        race.finish_join();
        REQUIRE_FALSE(race.handshake_timeout);
        REQUIRE(race.worker_ok);
        REQUIRE_FALSE(refused.has_value());
        CHECK(refused.error().message().find("locked") != std::string::npos);
    }

    REQUIRE(manager.assign_model(other.id(), next.id()).has_value());
    {
        auto session = db->session();
        auto links = storage::RelationshipRepository(session).find_models_for_footprint(fp.id());
        REQUIRE(links.has_value());
        REQUIRE(links->size() == 1);
        CHECK(links->front() == model.id());
    }
    phase2_lcsc_check_db_healthy(*db);
}

TEST_CASE_FIXTURE(LibraryFixture, "PHASE2 P0-1 staged import rejects concurrent modification or deletion of .kicad_mod after initial noop baseline")
{
    REQUIRE(audit_python_available());
    const auto root = temp.path() / "p0_1_fp_drift";
    const auto sym_dir = root / "sym";
    const auto fp_dir = root / "fp";
    const auto owner = lcsc01_register_package(*db, "DriftPkg", sym_dir.string(), fp_dir.string());
    auto plugins = lcsc01_plugins(temp.path() / "plugins_p0_1");
    api::StagedImporter importer(*db, *plugins, &matching_store);

    // 1. 先正常导入一次，生成 LCSC.kicad_sym 与 LCSC.pretty/*.kicad_mod
    auto seed_req = lcsc01_request(owner, "C701", "p0-1-seed");
    auto seeded = importer.run(seed_req);
    REQUIRE(seeded.has_value());

    // 找到生成的 .kicad_mod 文件路径
    fs::path fp_file;
    {
        auto session = db->session();
        auto fp_row = storage::FootprintRepository(session).find_by_id(
            seeded->value("footprint_id", std::string()));
        REQUIRE(fp_row.has_value());
        fp_file = services::path_from_utf8(fp_row->library_path());
    }
    REQUIRE(fs::is_regular_file(fp_file));

    SUBCASE("concurrent modification after noop baseline is rejected without overwriting editor changes")
    {
        auto req = lcsc01_request(owner, "C701", "p0-1-modified");
        req.expected_target = api::StagedImporter::TargetSnapshot{
            .name = "DriftPkg",
            .symbol_path = sym_dir.string(),
            .footprint_path = fp_dir.string(),
            .enabled = true,
            .locked = false,
            .is_protected = false,
        };
        const std::string editor_bytes =
            "(footprint \"EDITED_BY_USER\" (layer \"F.Cu\") (pad \"1\" smd rect))\n";
        api::StagedImporter::RunHooks hooks;
        hooks.on_phase = [&](const auto& phase) {
            if (phase == "committing")
                write(fp_file, editor_bytes);
        };
        auto res = importer.run(req, hooks);
        REQUIRE(res.has_value());
        CHECK_FALSE(res->value("ok", true));
        CHECK(res->value("code", std::string()) == "footprint_changed");
        // 绝不覆盖并发编辑者的修改
        CHECK(read(fp_file) == editor_bytes);
        CHECK(audit_scalar_int(*db, "SELECT COUNT(*) FROM import_operations WHERE id='p0-1-modified'") == 0);
        phase2_lcsc_check_db_healthy(*db);
    }

    SUBCASE("concurrent deletion after noop baseline is rejected without recreating deleted file")
    {
        auto req = lcsc01_request(owner, "C701", "p0-1-deleted");
        req.expected_target = api::StagedImporter::TargetSnapshot{
            .name = "DriftPkg",
            .symbol_path = sym_dir.string(),
            .footprint_path = fp_dir.string(),
            .enabled = true,
            .locked = false,
            .is_protected = false,
        };
        api::StagedImporter::RunHooks hooks;
        hooks.on_phase = [&](const auto& phase) {
            if (phase == "committing")
                fs::remove(fp_file);
        };
        auto res = importer.run(req, hooks);
        REQUIRE(res.has_value());
        CHECK_FALSE(res->value("ok", true));
        CHECK(res->value("code", std::string()) == "footprint_changed");
        // 绝不重建已删除文件
        CHECK_FALSE(fs::exists(fp_file));
        CHECK(audit_scalar_int(*db, "SELECT COUNT(*) FROM import_operations WHERE id='p0-1-deleted'") == 0);
        phase2_lcsc_check_db_healthy(*db);
    }

    SUBCASE("concurrent thread holding SourcePathLockGuard modifies .kicad_mod on noop path without overwrite")
    {
        using namespace std::chrono_literals;
        auto req = lcsc01_request(owner, "C701", "p0-1-locked-noop-mod");
        req.expected_target = api::StagedImporter::TargetSnapshot{
            .name = "DriftPkg",
            .symbol_path = sym_dir.string(),
            .footprint_path = fp_dir.string(),
            .enabled = true,
            .locked = false,
            .is_protected = false,
        };
        const std::string editor_bytes =
            "(footprint \"LOCKED_THREAD_EDIT\" (layer \"F.Cu\") (pad \"1\" smd rect))\n";
        const std::string fp_key = storage::source_key(fp_file);
        const auto contentions_before = io::source_path_lock_contention_count();

        std::promise<void> in_committing, lock_acquired;
        std::thread editor([&] {
            REQUIRE(in_committing.get_future().wait_for(5s) == std::future_status::ready);
            auto lock_guard = io::acquire_source_path_lock(fp_key);
            lock_acquired.set_value();
            // 确定性等待 StagedImporter 在同一源锁上发生真实阻塞竞争
            const auto end = std::chrono::steady_clock::now() + 5s;
            while (io::source_path_lock_contention_count() <= contentions_before &&
                   std::chrono::steady_clock::now() < end)
                std::this_thread::yield();
            write(fp_file, editor_bytes);
        });

        api::StagedImporter::RunHooks hooks;
        hooks.on_phase = [&](const auto& phase) {
            if (phase == "committing")
            {
                in_committing.set_value();
                REQUIRE(lock_acquired.get_future().wait_for(5s) == std::future_status::ready);
            }
        };
        auto res = importer.run(req, hooks);
        editor.join();

        CHECK(io::source_path_lock_contention_count() > contentions_before);
        REQUIRE(res.has_value());
        CHECK_FALSE(res->value("ok", true));
        CHECK(res->value("code", std::string()) == "footprint_changed");
        CHECK(read(fp_file) == editor_bytes);
        CHECK(audit_scalar_int(*db, "SELECT COUNT(*) FROM import_operations WHERE id='p0-1-locked-noop-mod'") == 0);
        phase2_lcsc_check_db_healthy(*db);
    }

    SUBCASE("concurrent thread holding SourcePathLockGuard deletes .kicad_mod on non-empty write path without recreation")
    {
        using namespace std::chrono_literals;
        // C702 生成新符号 STUB_C702（非 noop，走第 7 步真实写入），但复用同一目标 STUBFP.kicad_mod 路径
        auto req = lcsc01_request(owner, "C702", "p0-1-locked-write-del");
        req.expected_target = api::StagedImporter::TargetSnapshot{
            .name = "DriftPkg",
            .symbol_path = sym_dir.string(),
            .footprint_path = fp_dir.string(),
            .enabled = true,
            .locked = false,
            .is_protected = false,
        };
        const std::string fp_key = storage::source_key(fp_file);
        const auto contentions_before = io::source_path_lock_contention_count();

        std::promise<void> in_committing, lock_acquired;
        std::thread editor([&] {
            REQUIRE(in_committing.get_future().wait_for(5s) == std::future_status::ready);
            auto lock_guard = io::acquire_source_path_lock(fp_key);
            lock_acquired.set_value();
            const auto end = std::chrono::steady_clock::now() + 5s;
            while (io::source_path_lock_contention_count() <= contentions_before &&
                   std::chrono::steady_clock::now() < end)
                std::this_thread::yield();
            fs::remove(fp_file);
        });

        api::StagedImporter::RunHooks hooks;
        hooks.on_phase = [&](const auto& phase) {
            if (phase == "committing")
            {
                in_committing.set_value();
                REQUIRE(lock_acquired.get_future().wait_for(5s) == std::future_status::ready);
            }
        };
        auto res = importer.run(req, hooks);
        editor.join();

        CHECK(io::source_path_lock_contention_count() > contentions_before);
        // 第 7 步在源锁内检测到相对首次基线的漂移（文件已被删），拒绝提交且绝不重建文件
        if (res.has_value())
            CHECK_FALSE(res->value("ok", true));
        else
            CHECK_FALSE(res.error().message().empty());
        CHECK_FALSE(fs::exists(fp_file));
        CHECK(audit_scalar_int(*db, "SELECT COUNT(*) FROM symbols WHERE name='STUB_C702'") == 0);
        CHECK(audit_scalar_int(*db, "SELECT COUNT(*) FROM import_operations WHERE id='p0-1-locked-write-del'") == 0);
        phase2_lcsc_check_db_healthy(*db);
    }
}

TEST_CASE_FIXTURE(LibraryFixture, "PHASE2 P0-2 legacy /api/plugins/execute and /api/tasks share staged reset drain and post-try_enter_commit protection")
{
    using namespace std::chrono_literals;
    REQUIRE(audit_python_available());
    const auto root = temp.path() / "p0_2_routes";
    const auto sym_dir = root / "sym";
    const auto fp_dir = root / "fp";
    const auto entered = root / "entered.flag";
    const auto release = root / "release.flag";
    fs::create_directories(sym_dir);
    fs::create_directories(fp_dir);
    const auto owner = lcsc01_register_package(*db, "RouteResetPkg", sym_dir.string(), fp_dir.string());

    // 慢插件：进入 staging 后写 entered.flag，等待 release.flag 或被取消
    const auto plugin_scan = root / "plugins";
    write(plugin_scan / "stub" / "manifest.json", R"JSON({
  "id": "stub.lcsc",
  "name": "Stub LCSC",
  "version": "1.0.0",
  "actions": [ { "id": "import", "name": "Import", "protocol": "staged-import-v1", "cancelable": true } ]
})JSON");
    auto esc = [](const fs::path& p) {
        std::string s = storage::path_to_utf8(p);
        std::string out;
        for (char c : s) {
            if (c == '\\') out += "\\\\";
            else if (c == '"') out += "\\\"";
            else out.push_back(c);
        }
        return out;
    };
    const std::string script =
        "import json, sys, time\n"
        "from pathlib import Path\n"
        "args = json.loads(sys.argv[2])\n"
        "entered = Path(\"" + esc(entered) + "\")\n"
        "release = Path(\"" + esc(release) + "\")\n"
        "entered.write_text('1')\n"
        "deadline = time.monotonic() + 8.0\n"
        "while not release.exists() and time.monotonic() < deadline:\n"
        "    time.sleep(0.01)\n"
        "staging = Path(args['staging_dir'])\n"
        "lcsc = args.get('lcsc_id', 'C9001')\n"
        "(staging / 'p.kicad_sym').write_text("
        "'(kicad_symbol_lib (version 20231120) (symbol \"' + lcsc + '\" "
        "(property \"Reference\" \"U\") (property \"Value\" \"' + lcsc + '\") "
        "(property \"Footprint\" \"\") (symbol \"' + lcsc + '_1_1\" "
        "(pin passive line (at 0 0 0) (length 2.54) (name \"1\") (number \"1\")))))')\n"
        "(staging / 'p.kicad_mod').write_text('(footprint \"FP_' + lcsc + '\" (pad \"1\" smd rect (at 0 0) (size 1 1) (layers \"F.Cu\")))')\n"
        "(staging / 'manifest.json').write_text(json.dumps({"
        "'protocol':'staged-import-v1','lcsc_id':lcsc,"
        "'symbols':[{'name':lcsc,'file':'p.kicad_sym'}],"
        "'footprint':{'name':'FP_' + lcsc,'file':'p.kicad_mod'}}))\n"
        "print(json.dumps({'ok':True}))\n";
    write(plugin_scan / "stub" / "plugin.py", script);

    plugin::PluginManager pm({plugin_scan});
    pm.discover();
    plugin::TaskService tasks(nullptr, plugin::TaskLimits{});
    api::ImportManager mgr(*db, nullptr, &matching_store);
    mgr.attach_task_service(&tasks);

    util::ConfigStore cfg_store((temp.path() / "p02_config.json").string());
    httplib::Server srv;
    api::register_plugin_routes(srv, &pm, *db);
    api::register_plugin_task_routes(srv, &tasks, &pm, *db, &cfg_store, &matching_store);
    api::register_settings_routes(srv, *db, &mgr, &cfg_store);
    const int port = srv.bind_to_any_port("127.0.0.1");
    REQUIRE(port > 0);
    std::thread srv_thread([&] { srv.listen_after_bind(); });
    srv.wait_until_ready();

    bool cleaned_up = false;
    auto cleanup_server = [&] {
        if (cleaned_up)
            return;
        cleaned_up = true;
        srv.stop();
        if (srv_thread.joinable())
            srv_thread.join();
        tasks.shutdown_all();
        mgr.attach_task_service(nullptr);
    };
    struct ServerCleanupGuard
    {
        decltype(cleanup_server)& fn;
        ~ServerCleanupGuard() noexcept { fn(); }
    } server_cleanup_guard{cleanup_server};

    // 通过旧同步路由 POST /api/plugins/execute?id=stub.lcsc 发起暂存导入
    const nlohmann::json body1 = {
        {"action", "import"},
        {"lcsc_id", "C9001"},
        {"operation_id", "p0-2-legacy-1"},
        {"target_component_library_id", owner},
        {"footprint_choice", {{"mode", "new"}}},
    };
    auto exec1 = std::async(std::launch::async, [&] {
        httplib::Client cli("127.0.0.1", port);
        cli.set_read_timeout(15, 0);
        return cli.Post("/api/plugins/execute?id=stub.lcsc", body1.dump(), "application/json");
    });

    const auto wait_end = std::chrono::steady_clock::now() + 8s;
    while (!fs::exists(entered) && exec1.wait_for(0s) != std::future_status::ready &&
           std::chrono::steady_clock::now() < wait_end)
        std::this_thread::yield();
    if (!fs::exists(entered))
    {
        std::string diag = "exec1 not ready";
        if (exec1.wait_for(1s) == std::future_status::ready)
        {
            auto early = exec1.get();
            diag = "status=" + std::to_string(early ? early->status : -1) +
                   " body=" + (early ? early->body : std::string("<null>"));
        }
        MESSAGE("P0-2 diag: ", diag);
        FAIL("stub plugin never created entered.flag: ", diag);
    }
    REQUIRE(fs::exists(entered));

    // 额外登记一个带确定性放行闸门的暂存任务，防止 exec1 进程被 reset 快速终止后提前恢复准入，
    // 确保两条路由的拒新断言稳定发生在 reset_in_progress 窗口内（绝不靠时序碰运气）
    std::promise<void> hold_entered, release_drain;
    auto release_drain_f = release_drain.get_future().share();
    auto hold_sub = tasks.submit(
        "stub.lcsc", "import", /*cancelable=*/true,
        [&](plugin::TaskService::Context& ctx) -> util::Result<nlohmann::json> {
            hold_entered.set_value();
            release_drain_f.wait_for(8s);
            if (ctx.cancelled())
                return std::unexpected(
                    util::Error::make<util::Error::Kind::PluginError>("Drain hold cancelled"));
            return nlohmann::json{{"ok", true}};
        },
        std::nullopt, false, /*blocks_db_reset=*/true);
    REQUIRE(hold_sub.ok);
    REQUIRE(hold_entered.get_future().wait_for(5s) == std::future_status::ready);

    // 并发触发 reset：必须先关准入、拒绝新的 /api/plugins/execute 与 /api/tasks 暂存提交并排空旧任务，清空后无旧任务写回
    auto reset_future = std::async(std::launch::async, [&] {
        return mgr.reset_database(api::ResetOptions{.restart_after_reset = false});
    });
    const auto reset_wait = std::chrono::steady_clock::now() + 5s;
    while (!mgr.is_reset_in_progress() && std::chrono::steady_clock::now() < reset_wait)
        std::this_thread::yield();
    REQUIRE(mgr.is_reset_in_progress());

    // 重置期间旧路由 /api/plugins/execute 提交新暂存任务必须被拒（reset_in_progress）
    const nlohmann::json body2 = {
        {"action", "import"},
        {"lcsc_id", "C9002"},
        {"operation_id", "p0-2-legacy-rejected"},
        {"target_component_library_id", owner},
        {"footprint_choice", {{"mode", "new"}}},
    };
    httplib::Client cli2("127.0.0.1", port);
    auto exec2 = cli2.Post("/api/plugins/execute?id=stub.lcsc", body2.dump(), "application/json");
    REQUIRE(exec2 != nullptr);
    auto j2 = nlohmann::json::parse(exec2->body);
    CHECK_FALSE(j2.value("ok", true));
    CHECK(j2.value("error_code", std::string()) == "reset_in_progress");

    // 重置期间主路由 POST /api/tasks 提交新暂存任务也必须被拒（HTTP 409 reset_in_progress）
    const nlohmann::json task_body = {
        {"plugin_id", "stub.lcsc"},
        {"action", "import"},
        {"args",
         {{"lcsc_id", "C9003"},
          {"operation_id", "p0-2-task-rejected"},
          {"target_component_library_id", owner},
          {"footprint_choice", {{"mode", "new"}}}}},
    };
    auto task_rej = cli2.Post("/api/tasks", task_body.dump(), "application/json");
    REQUIRE(task_rej != nullptr);
    CHECK(task_rej->status == 409);
    auto j_task_rej = nlohmann::json::parse(task_rej->body);
    CHECK(j_task_rej.value("error_code", std::string()) == "reset_in_progress");

    // 放行旧任务脚本与排空闸门使其快速退出 -> reset 完成且清空后 0 条旧写回
    write(release, "1");
    release_drain.set_value();
    auto r1 = exec1.get();
    auto reset_report = reset_future.get();
    cleanup_server();

    REQUIRE(r1 != nullptr);
    auto j1 = nlohmann::json::parse(r1->body);
    CHECK_FALSE(j1.value("ok", true));
    REQUIRE(reset_report.ok);
    CHECK(reset_report.cleared);
    CHECK(count_rows(*db, "symbols") == 0);
    CHECK(count_rows(*db, "footprints") == 0);

    // 验证跨过 hooks.try_enter_commit 后，即便 reset 并发触发 DB staged drain，也不会误取消已进入提交期的任务
    {
        fs::remove(entered);
        api::StagedImporter importer(*db, pm, &matching_store);
        auto req_commit = lcsc01_request(owner, "C9004", "p0-2-post-commit-gate");
        std::promise<void> in_commit_p, release_commit_p;
        auto release_commit_f = release_commit_p.get_future().share();
        api::StagedImporter::RunHooks hooks;
        hooks.try_enter_commit = [&] {
            // 模拟 TaskService::Context::try_enter_commit 成功返回 true
            return true;
        };
        hooks.on_phase = [&](const std::string& phase) {
            if (phase == "committing")
            {
                in_commit_p.set_value();
                release_commit_f.wait_for(5s);
            }
        };
        auto committing_future = std::async(std::launch::async, [&] {
            return importer.run(req_commit, hooks);
        });
        REQUIRE(in_commit_p.get_future().wait_for(8s) == std::future_status::ready);

        // 此时任务已越过 try_enter_commit 进入 committing；并发发起 reset 必须等待其完成真实提交，绝不误取消
        auto reset2_future = std::async(std::launch::async, [&] {
            return mgr.reset_database(api::ResetOptions{.restart_after_reset = false});
        });
        const auto w2 = std::chrono::steady_clock::now() + 3s;
        while (!mgr.is_reset_in_progress() && std::chrono::steady_clock::now() < w2)
            std::this_thread::yield();
        REQUIRE(mgr.is_reset_in_progress());

        release_commit_p.set_value();
        auto commit_res = committing_future.get();
        auto reset2_res = reset2_future.get();
        REQUIRE(commit_res.has_value());
        CHECK(commit_res->value("ok", false));
        REQUIRE(reset2_res.ok);
        CHECK(reset2_res.cleared);
        // 清空发生在真实终态之后，最终数据表仍为 0，操作记录保留
        CHECK(count_rows(*db, "symbols") == 0);
        CHECK(audit_scalar_int(*db, "SELECT COUNT(*) FROM import_operations WHERE id='p0-2-post-commit-gate'") == 1);
    }
    phase2_lcsc_check_db_healthy(*db);
}

TEST_CASE_FIXTURE(LibraryFixture, "PHASE2 P1-1-evict TaskService keeps unfinished terminal observer record under max_retained=1 until reset drains it")
{
    using namespace std::chrono_literals;
    REQUIRE(audit_python_available());
    const auto root = temp.path() / "p1_1_evict";
    const auto sym_dir = root / "sym";
    const auto fp_dir = root / "fp";
    fs::create_directories(sym_dir);
    fs::create_directories(fp_dir);
    const auto owner = lcsc01_register_package(*db, "EvictPkg", sym_dir.string(), fp_dir.string());

    const auto plugin_scan = root / "plugins";
    write(plugin_scan / "stub" / "manifest.json", R"JSON({
  "id": "stub.lcsc",
  "name": "Stub LCSC",
  "version": "1.0.0",
  "actions": [
    { "id": "import", "name": "Import", "protocol": "staged-import-v1", "cancelable": true },
    { "id": "ping", "name": "Ping", "cancelable": false }
  ]
})JSON");
    write(plugin_scan / "stub" / "plugin.py", R"PY(
import json, os, sys
action = sys.argv[1] if len(sys.argv) > 1 else ""
args = json.loads(sys.argv[2]) if len(sys.argv) > 2 else {}
if action == "ping":
    print(json.dumps({"ok": True, "pong": True}))
    sys.exit(0)
staging = args.get("staging_dir", "")
os.makedirs(staging, exist_ok=True)
lcsc = args.get("lcsc_id", "C9101")
sym_path = os.path.join(staging, "p.kicad_sym")
fp_path = os.path.join(staging, "p.kicad_mod")
with open(sym_path, "w", encoding="utf-8") as f:
    f.write('(kicad_symbol_lib (version 20231120) (symbol "' + lcsc + '" (property "Reference" "U") (property "Value" "' + lcsc + '") (property "Footprint" "") (symbol "' + lcsc + '_1_1" (pin passive line (at 0 0 0) (length 2.54) (name "1") (number "1")))))')
with open(fp_path, "w", encoding="utf-8") as f:
    f.write('(footprint "FP_' + lcsc + '" (pad "1" smd rect (at 0 0) (size 1 1) (layers "F.Cu")))')
with open(os.path.join(staging, "manifest.json"), "w", encoding="utf-8") as f:
    json.dump({"protocol": "staged-import-v1", "lcsc_id": lcsc, "symbols": [{"name": lcsc, "file": "p.kicad_sym"}], "footprint": {"name": "FP_" + lcsc, "file": "p.kicad_mod"}}, f)
print(json.dumps({"ok": True}))
)PY");

    plugin::PluginManager pm({plugin_scan});
    pm.discover();

    std::promise<void> in_committing_cb, release_committing_cb;
    auto release_committing_f = release_committing_cb.get_future().share();
    std::atomic<bool> released_committing{false};
    auto release_committing_once = [&]() noexcept {
        if (!released_committing.exchange(true))
        {
            try { release_committing_cb.set_value(); } catch (...) {}
        }
    };

    std::promise<void> in_terminal_cb, release_terminal_cb;
    auto release_cb_f = release_terminal_cb.get_future().share();
    std::atomic<bool> released_cb{false};
    auto release_once = [&]() noexcept {
        if (!released_cb.exchange(true))
        {
            try { release_terminal_cb.set_value(); } catch (...) {}
        }
    };
    struct CbReleaseGuard
    {
        decltype(release_committing_once)& fn_commit;
        decltype(release_once)& fn_term;
        ~CbReleaseGuard() noexcept
        {
            fn_commit();
            fn_term();
        }
    } cb_release_guard{release_committing_once, release_once};

    std::atomic<bool> blocked_committing_once{false};
    std::atomic<bool> blocked_once{false};
    plugin::TaskLimits limits;
    limits.max_retained = 1;
    plugin::TaskService tasks(
        nullptr, limits,
        [&](const plugin::TaskUpdate& u) {
            if (u.phase == plugin::TaskPhase::Committing && !blocked_committing_once.exchange(true))
            {
                in_committing_cb.set_value();
                release_committing_f.wait_for(8s);
            }
            if (u.state == plugin::TaskState::Succeeded && !blocked_once.exchange(true))
            {
                in_terminal_cb.set_value();
                release_cb_f.wait_for(8s);
            }
        });

    api::ImportManager mgr(*db, nullptr, &matching_store);
    mgr.attach_task_service(&tasks);

    util::ConfigStore cfg_store((temp.path() / "p11_evict_cfg.json").string());
    httplib::Server srv;
    api::register_plugin_routes(srv, &pm, *db);
    api::register_plugin_task_routes(srv, &tasks, &pm, *db, &cfg_store, &matching_store);
    api::register_settings_routes(srv, *db, &mgr, &cfg_store);
    const int port = srv.bind_to_any_port("127.0.0.1");
    REQUIRE(port > 0);
    std::thread srv_thread([&] { srv.listen_after_bind(); });
    srv.wait_until_ready();
    struct ServerGuard
    {
        httplib::Server& s;
        std::thread& t;
        plugin::TaskService& ts;
        api::ImportManager& im;
        ~ServerGuard() noexcept
        {
            s.stop();
            if (t.joinable())
                t.join();
            ts.shutdown_all();
            im.attach_task_service(nullptr);
        }
    } server_guard{srv, srv_thread, tasks, mgr};

    httplib::Client cli("127.0.0.1", port);
    cli.set_read_timeout(15, 0);

    // 1. 经真实 HTTP POST /api/tasks 提交暂存导入任务 1，先阻塞在 Committing 阶段
    const nlohmann::json import_body = {
        {"plugin_id", "stub.lcsc"},
        {"action", "import"},
        {"args",
         {{"lcsc_id", "C9101"},
          {"operation_id", "p1-1-evict-op"},
          {"target_component_library_id", owner},
          {"footprint_choice", {{"mode", "new"}}}}},
    };
    auto r1 = cli.Post("/api/tasks", import_body.dump(), "application/json");
    REQUIRE(r1 != nullptr);
    REQUIRE(r1->status == 200);
    const std::string task1_id = nlohmann::json::parse(r1->body)["task_id"].get<std::string>();
    REQUIRE(in_committing_cb.get_future().wait_for(8s) == std::future_status::ready);

    // 1a. Committing 阻塞期间短截止 reset 必须超时且未清库，并恢复准入
    auto commit_timeout_rep = mgr.reset_database(
        api::ResetOptions{.drain_timeout = 80ms, .restart_after_reset = false});
    CHECK_FALSE(commit_timeout_rep.ok);
    CHECK_FALSE(commit_timeout_rep.cleared);
    CHECK_FALSE(mgr.is_reset_in_progress());

    // 放行 Committing -> 任务 1 提交落库并进入终态观察者回调阻塞（worker_completed=false）
    release_committing_once();
    REQUIRE(in_terminal_cb.get_future().wait_for(8s) == std::future_status::ready);
    CHECK(count_rows(*db, "symbols") == 1);

    // 2. 在任务 1 终态回调未返回期间，经真实 HTTP 提交任务 2（ping）并等其完成以触发 max_retained=1 淘汰
    const nlohmann::json ping_body = {
        {"plugin_id", "stub.lcsc"},
        {"action", "ping"},
        {"args", nlohmann::json::object()},
    };
    auto r2 = cli.Post("/api/tasks", ping_body.dump(), "application/json");
    REQUIRE(r2 != nullptr);
    REQUIRE(r2->status == 200);
    const std::string task2_id = nlohmann::json::parse(r2->body)["task_id"].get<std::string>();
    auto t2_done = tasks.wait_terminal(task2_id);
    REQUIRE(t2_done.has_value());
    CHECK(t2_done->state == plugin::TaskState::Succeeded);

    // 任务 1 尚未完成终态观察者回调（worker_completed==false），绝不能被 max_retained=1 挤出 tasks_
    auto check_t1 = cli.Get(("/api/tasks/" + task1_id).c_str());
    REQUIRE(check_t1 != nullptr);
    CHECK(check_t1->status == 200);

    // 3. 终态观察者阻塞期间短截止 reset 必须超时且未清库（证明记录未被挤出且仍阻止 reset 清库）
    auto term_timeout_rep = mgr.reset_database(
        api::ResetOptions{.drain_timeout = 80ms, .restart_after_reset = false});
    CHECK_FALSE(term_timeout_rep.ok);
    CHECK_FALSE(term_timeout_rep.cleared);
    CHECK_FALSE(mgr.is_reset_in_progress());
    CHECK(count_rows(*db, "symbols") == 1);

    // 4. 放行任务 1 终态观察者回调 -> worker_completed 置真并补跑淘汰清理 -> 后续 reset 重试成功清库
    release_once();
    auto reset_report = mgr.reset_database(api::ResetOptions{.restart_after_reset = false});
    REQUIRE(reset_report.ok);
    CHECK(reset_report.cleared);
    CHECK(count_rows(*db, "symbols") == 0);

    // worker_completed 置真后已补执行淘汰清理：较旧的任务 1 已被裁剪，较新的任务 2 保留
    auto after_t1 = cli.Get(("/api/tasks/" + task1_id).c_str());
    REQUIRE(after_t1 != nullptr);
    CHECK(after_t1->status == 404);
    auto after_t2 = cli.Get(("/api/tasks/" + task2_id).c_str());
    REQUIRE(after_t2 != nullptr);
    CHECK(after_t2->status == 200);

    phase2_lcsc_check_db_healthy(*db);
}

