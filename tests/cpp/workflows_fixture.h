#pragma once
#include <doctest/doctest.h>
#include "../support/database_test_access.h"
#include "../support/test_environment.h"
#include "classifier/type_matching.h"
#include "core/db/database.h"
#include "core/db/source_key.h"
#include "core/db/source_key_migration.h"
#include "core/io/source_mutation.h"
#include "core/model/type_registry.h"
#include "core/repo/repositories.h"
#include "core/io/parser/symbol_lib_parser.h"
#include "core/io/parser/footprint_parser.h"
#include "core/io/sexpr/dom/dom.h"
#include "core/io/sexpr/dom/dom_builder.h"
#include "interface/api/import_manager.h"
#include "interface/api/import_orchestrator.h"
#include "interface/api/staged_import.h"
#include "interface/api/type_matching.h"
#include "interface/api/type_mutation.h"
#include "plugin/plugin_manager.h"
#include "interface/service/library/binding.h"
#include "interface/service/library/footprint_resolver.h"
#include "interface/api/footprint_status_json.h"
#include "interface/service/library/service.h"
#include "interface/service/classification/service.h"
#include "interface/service/library/source_policy.h"
#include "core/io/sexpr/text_util.h"
#include <spdlog/sinks/callback_sink.h>
#include <spdlog/sinks/null_sink.h>
#include <nlohmann/json.hpp>
#include <algorithm>
#include <atomic>
#include <barrier>
#include <chrono>
#include <cctype>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <exception>
#include <expected>
#include <fstream>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <set>
#include <thread>
#include <unordered_map>
#include <vector>
#include <sqlite3.h>
#ifdef _WIN32
// LCSC01-N 用官方 API 构造悬空链接：MinGW libstdc++ 的 create_symlink 在 Windows
// 上未实现，只能落到 Win32。NOMINMAX/LEAN_AND_MEAN 防止污染标准库与工程头。
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#ifndef SYMBOLIC_LINK_FLAG_ALLOW_UNPRIVILEGED_CREATE
#define SYMBOLIC_LINK_FLAG_ALLOW_UNPRIVILEGED_CREATE 0x2
#endif
#endif

namespace
{
namespace fs = std::filesystem;
using namespace kforge;

std::string read(const fs::path& path)
{
    std::ifstream in(path, std::ios::binary);
    return {std::istreambuf_iterator<char>(in), {}};
}
void write(const fs::path& path, std::string_view text)
{
    fs::create_directories(path.parent_path());
    std::ofstream out(path, std::ios::binary);
    out << text;
    REQUIRE(out.good());
}
constexpr std::string_view source = R"((kicad_symbol_lib (version 20231120)
  (symbol "R" (property "Reference" "R") (property "Footprint" "Pkg:Old"))))";

/// 定义在本文件末尾的 U04-A 段落（同一个匿名命名空间，无名命名空间按 TU 唯一）：
/// 用内存 JSON 装载全部内置元件类型，不读用户数据目录、不调用 TypeRegistry::build。
void u04a_load_full_registry();
int audit_scalar_int(storage::Database& db, const std::string& sql);

struct RegistrySnapshot
{
    std::vector<core::TypeEntry> components = core::TypeRegistry::instance().component_types();
    std::string component_path = core::TypeRegistry::instance().component_types_path();
    ~RegistrySnapshot()
    {
        auto dump = [](const std::vector<core::TypeEntry>& entries)
        {
            nlohmann::json array = nlohmann::json::array();
            for (const auto& entry : entries)
            {
                nlohmann::json item;
                item["id"] = entry.id;
                item["name"] = entry.name;
                item["icon"] = entry.icon;
                item["color"] = entry.color;
                array.push_back(std::move(item));
            }
            nlohmann::json root;
            root["types"] = std::move(array);
            return root.dump();
        };
        auto& registry = core::TypeRegistry::instance();
        registry.load_component_types_json(dump(components));
        registry.bind_component_types_path(component_path);
    }
};

struct LibraryFixture
{
    test_support::TempDirectory temp;
    test_support::RestoreDefaultLogger restore;
    RegistrySnapshot registry_restore;
    classifier::TypeMatchingStore matching_store;
    fs::path matching_config = temp.path() / "component_type_matching.json";
    std::unique_ptr<storage::Database> db;
    fs::path file = temp.path() / "symbols" / "test.kicad_sym";
    LibraryFixture()
    {
        spdlog::set_default_logger(std::make_shared<spdlog::logger>(
            "data-test", std::make_shared<spdlog::sinks::null_sink_mt>()));
        // 完整内置元件表显式来自内存：默认种子引用的类型必须在案，
        // 不依赖前序用例或用户数据目录里的注册表状态（RegistrySnapshot 负责还原）。
        u04a_load_full_registry();
        write(matching_config, read(fs::path(KFORGE_TEST_PROJECT_ROOT) / "config/component_type_matching.json"));
        REQUIRE(matching_store.load(matching_config.string()).has_value());
        REQUIRE(matching_store.acquire_business_snapshot().has_value());
        auto opened = storage::Database::open(temp.path() / "test.db");
        REQUIRE(opened.has_value());
        db = std::move(*opened);
        REQUIRE(db->execute("DELETE FROM component_libraries").has_value());
        write(file, source);
    }
    std::string group(bool locked = false, bool official = false)
    {
        storage::ComponentLibraryRepository::ComponentLibrary lib;
        lib.name = "Test";
        lib.symbol_path = file.parent_path().string();
        lib.locked = locked;
        lib.is_protected = official;
        auto session = db->session();
        auto result = storage::ComponentLibraryRepository(session).insert(lib);
        REQUIRE(result.has_value());
        return result->id;
    }
    core::Symbol symbol(const std::string& owner = "")
    {
        core::LibraryMeta meta;
        meta.name = "test";
        meta.file_path = file;
        meta.component_library_id = owner;
        auto session = db->session();
        auto lib = storage::LibraryRepository(session).insert(meta);
        REQUIRE(lib.has_value());
        core::Symbol sym;
        sym.set_name("R");
        sym.set_library_id(lib->id);
        sym.set_footprint("Pkg:Old");
        auto result = storage::SymbolRepository(session).insert(sym);
        REQUIRE(result.has_value());
        return *result;
    }
    core::Footprint footprint(std::string name, std::string model = "")
    {
        auto path = temp.path() / "Pkg.pretty" / (name + ".kicad_mod");
        auto text = "(footprint \"" + name + "\"";
        if (!model.empty())
        {
            write(path.parent_path() / model, "test model");
            text += " (model \"" + model + "\")";
        }
        write(path, text + ")");
        core::Footprint fp;
        fp.set_name(name);
        fp.set_library_path(path.string());
        auto session = db->session();
        auto result = storage::FootprintRepository(session).insert(fp);
        REQUIRE(result.has_value());
        return *result;
    }
    auto import(bool write_ids = false, std::string owner = "")
    {
        services::ImportPipeline pipe(*db, nullptr, write_ids, &matching_store);
        return pipe | services::symbols_from{file.parent_path().string(), owner} | services::execute;
    }

    // ---- FPSTATUS 辅助：真实文件 + 显式库名/来源键，覆盖「旧行/新行」两种落库形态 ----

    /// 登记一个封装：目录名给 .pretty 库名，写不写真实文件由调用方决定
    core::Footprint footprint_in(const std::string& library_dir, const std::string& name,
                                 bool write_file = true, bool with_source_key = false,
                                 const std::string& schema_name = "")
    {
        auto path = temp.path() / library_dir / (name + ".kicad_mod");
        if (write_file)
            write(path, "(footprint \"" + name + "\" (layer \"F.Cu\"))");
        core::Footprint fp;
        fp.set_name(name);
        fp.set_library_path(path.string());
        fp.set_footprint_lib_name(schema_name.empty() ? fs::path(library_dir).stem().string()
                                                      : schema_name);
        if (with_source_key)
            fp.set_source_key(storage::existing_source_key(path));
        auto session = db->session();
        auto result = storage::FootprintRepository(session).insert(fp);
        REQUIRE(result.has_value());
        return *result;
    }

    /// 直接登记一条封装行（路径/来源键完全由调用方给，用来造陈旧来源）
    core::Footprint footprint_row(const std::string& name, const fs::path& path,
                                  const std::string& source_key = "")
    {
        core::Footprint fp;
        fp.set_name(name);
        fp.set_library_path(path.string());
        fp.set_footprint_lib_name(path.parent_path().stem().string());
        fp.set_source_key(source_key);
        auto session = db->session();
        auto result = storage::FootprintRepository(session).insert(fp);
        REQUIRE(result.has_value());
        return *result;
    }

    core::Model3D model_file(const std::string& name, bool write_file = true)
    {
        auto path = temp.path() / "models" / name;
        if (write_file)
            write(path, "solid fpstatus");
        core::Model3D model;
        model.set_file_path(path);
        model.set_format("step");
        auto session = db->session();
        auto result = storage::Model3DRepository(session).insert(model);
        REQUIRE(result.has_value());
        return *result;
    }

    void link_footprint(const std::string& sym_id, const std::string& fp_id,
                        const std::string& link_type = "manual")
    {
        auto session = db->session();
        auto linked =
            storage::RelationshipRepository(session).link_symbol_to_footprint(sym_id, fp_id, link_type);
        REQUIRE(linked.has_value());
    }

    void link_model(const std::string& fp_id, const std::string& model_id)
    {
        auto session = db->session();
        auto linked =
            storage::RelationshipRepository(session).link_footprint_to_model(fp_id, model_id, "explicit");
        REQUIRE(linked.has_value());
    }

    void set_reference(const std::string& sym_id, const std::string& reference)
    {
        auto session = db->session();
        storage::SymbolRepository repo(session);
        auto sym = repo.find_by_id(sym_id);
        if (!sym)
        {
            MESSAGE("set_reference lookup failed for [", sym_id, "]: ", sym.error().format_message());
        }
        REQUIRE(sym.has_value());        sym->set_footprint(reference);
        REQUIRE(repo.update(*sym).has_value());
    }

    /// FPSTATUS：造第 2..n 个符号。symbols 表有 UNIQUE(library_id,name)，
    /// 同库同名的第二次 INSERT OR IGNORE 会被静默丢弃并返回一个库里不存在的 id，
    /// 所以这里每次用唯一名字，并且回查确认行真的写进去了。
    core::Symbol extra_symbol(const std::string& name, const std::string& footprint_ref)
    {
        core::LibraryMeta meta;
        meta.name = "test";
        meta.file_path = file;
        auto session = db->session();
        auto lib = storage::LibraryRepository(session).insert(meta);
        REQUIRE(lib.has_value());
        core::Symbol sym;
        sym.set_name(name);
        sym.set_library_id(lib->id);
        sym.set_footprint(footprint_ref);
        auto result = storage::SymbolRepository(session).insert(sym);
        REQUIRE(result.has_value());
        auto stored = storage::SymbolRepository(session).find_by_id(result->id());
        REQUIRE(stored.has_value());
        return *stored;
    }

    /// 与读接口同路：同一 session 取符号 + 快照，释放会话后解析
    services::Resolution resolve(const std::string& sym_id)
    {
        core::Symbol sym;
        services::Snapshot snapshot;
        {
            auto session = db->session();
            auto row = storage::SymbolRepository(session).find_by_id(sym_id);
            REQUIRE(row.has_value());
            sym = *row;
            auto loaded = services::load_snapshot(session);
            REQUIRE(loaded.has_value());
            snapshot = std::move(*loaded);
        }
        services::FileCheckContext files;
        return services::resolve_symbol(sym, snapshot, files);
    }
};
}

namespace
{
/// 直接数一张表的行数（测试里查恢复日志的残渣）
int count_rows(storage::Database& db, const std::string& table)
{
    auto session = db.session();
    int count = -1;
    sqlite3_stmt* stmt = nullptr;
    std::string sql = "SELECT COUNT(*) FROM " + table;
    if (sqlite3_prepare_v2(session.handle(), sql.c_str(), -1, &stmt, nullptr) == SQLITE_OK &&
        sqlite3_step(stmt) == SQLITE_ROW)
    {
        count = sqlite3_column_int(stmt, 0);
    }
    sqlite3_finalize(stmt);
    return count;
}

void insert_mutation_log(storage::Database& db, const std::string& id, const std::string& state,
                         const std::string& plan)
{
    auto session = db.session();
    sqlite3_stmt* stmt = nullptr;
    REQUIRE(sqlite3_prepare_v2(session.handle(),
                               "INSERT INTO file_mutations(id,state,plan_json) VALUES(?1,?2,?3)",
                               -1, &stmt, nullptr) == SQLITE_OK);
    sqlite3_bind_text(stmt, 1, id.c_str(), -1, SQLITE_TRANSIENT);
    sqlite3_bind_text(stmt, 2, state.c_str(), -1, SQLITE_TRANSIENT);
    sqlite3_bind_text(stmt, 3, plan.c_str(), -1, SQLITE_TRANSIENT);
    REQUIRE(sqlite3_step(stmt) == SQLITE_DONE);
    sqlite3_finalize(stmt);
}
}  // namespace

namespace
{
// 最小 staged-import-v1 插件：只往暂存目录写文件。
// 符号名带零件号（不同零件不撞名），Stamp 用暂存目录名 ——
// 同一个零件重跑时内容必然不同，用来验证「同源更新是替换不是追加」。
const char* STUB_PLUGIN_PY = R"PY(
import json, os, sys
action = sys.argv[1] if len(sys.argv) > 1 else ""
args = json.loads(sys.argv[2]) if len(sys.argv) > 2 else {}
staging = args.get("staging_dir", "")
os.makedirs(staging, exist_ok=True)
lcsc = args.get("lcsc_id", "")
# 尾缀 X 只是换个来源编号，转换出的符号名相同 —— 用来构造「异源同名」
base = lcsc[:-1] if lcsc.endswith("X") else lcsc
name = "STUB_" + base
stamp = os.path.basename(staging.rstrip("/\\"))
symbol = ('(symbol "%s" (property "Reference" "U") (property "Footprint" "old:fp")'
          ' (property "Stamp" "%s"))') % (name, stamp)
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
print(json.dumps({"ok": True}))
)PY";

int count_occurrences(const std::string& text, const std::string& needle)
{
    int count = 0;
    for (auto at = text.find(needle); at != std::string::npos; at = text.find(needle, at + 1))
        count++;
    return count;
}

const char* STUB_PLUGIN_MANIFEST = R"JSON({
  "id": "stub.lcsc",
  "name": "Stub LCSC",
  "version": "1.0.0",
  "actions": [ { "id": "import", "name": "Import", "protocol": "staged-import-v1" } ]
})JSON";
}  // namespace

namespace
{
/// 读取单个标量（断言/诊断 DB 列）；失败返回 -1 让断言直接暴露
int audit_scalar_int(storage::Database& db, const std::string& sql)
{
    auto session = db.session();
    sqlite3_stmt* stmt = nullptr;
    int value = -1;
    if (sqlite3_prepare_v2(session.handle(), sql.c_str(), -1, &stmt, nullptr) == SQLITE_OK &&
        sqlite3_step(stmt) == SQLITE_ROW)
    {
        value = sqlite3_column_int(stmt, 0);
    }
    sqlite3_finalize(stmt);
    return value;
}

/// 读取单个文本标量（断言未暴露给仓储的列，如 properties_json）；失败返回空串
std::string audit_scalar_text(storage::Database& db, const std::string& sql)
{
    auto session = db.session();
    sqlite3_stmt* stmt = nullptr;
    std::string value;
    if (sqlite3_prepare_v2(session.handle(), sql.c_str(), -1, &stmt, nullptr) == SQLITE_OK &&
        sqlite3_step(stmt) == SQLITE_ROW)
    {
        if (const unsigned char* text = sqlite3_column_text(stmt, 0))
            value.assign(reinterpret_cast<const char*>(text));
    }
    sqlite3_finalize(stmt);
    return value;
}

/// 符号当前挂着的全部封装关联（含关联类型）—— 直接看关系表，
/// 不用 find_footprint_for_symbol（多行时它返回哪一行是不确定的）
struct AuditLink
{
    std::string footprint_id;
    std::string link_type;
};

std::vector<AuditLink> audit_symbol_links(storage::Database& db, const std::string& symbol_id)
{
    auto session = db.session();
    std::vector<AuditLink> links;
    sqlite3_stmt* stmt = nullptr;
    if (sqlite3_prepare_v2(session.handle(),
                           "SELECT footprint_id, link_type FROM symbol_footprint_links "
                           "WHERE symbol_id = ?1",
                           -1, &stmt, nullptr) == SQLITE_OK)
    {
        sqlite3_bind_text(stmt, 1, symbol_id.c_str(), -1, SQLITE_TRANSIENT);
        while (sqlite3_step(stmt) == SQLITE_ROW)
        {
            const char* id = reinterpret_cast<const char*>(sqlite3_column_text(stmt, 0));
            const char* type = reinterpret_cast<const char*>(sqlite3_column_text(stmt, 1));
            links.push_back({id ? id : "", type ? type : ""});
        }
    }
    sqlite3_finalize(stmt);
    return links;
}

/// 在临时根里登记一个可写的用户库（元件库 + 库行），返回库 UUID
std::string audit_register_user_library(storage::Database& db, const fs::path& target,
                                        const fs::path& symbol_dir, const fs::path& footprint_dir)
{
    auto session = db.session();
    storage::ComponentLibraryRepository::ComponentLibrary group;
    group.name = "AuditUser";
    group.symbol_path = symbol_dir.string();
    group.footprint_path = footprint_dir.string();
    auto inserted_group = storage::ComponentLibraryRepository(session).insert(group);
    REQUIRE(inserted_group.has_value());
    core::LibraryMeta meta;
    meta.name = target.stem().string();
    meta.file_path = target;
    meta.component_library_id = inserted_group->id;
    auto inserted = storage::LibraryRepository(session).insert(meta);
    REQUIRE(inserted.has_value());
    return inserted->id;
}

bool audit_python_available()
{
    return std::system("python -c \"\" >NUL 2>&1") == 0;
}

// 桩产物带完整元数据：Value / Description / MPN、2 个 pin，封装 2 个 pad。
// 符号按 KiCad 8 的正常结构写：顶层 symbol + 单元 symbol，pin 用
// (pin <电气类型> line (at ...) (length ...) (name "..." (effects ...)) (number "..." (effects ...)))，
// 也就是 SymbolLibParser 必须能读回来的真实格式。
// 主机必须把这些解析结果落进数据库，而不是只留名字。
const char* AUDIT_META_PLUGIN_PY = R"PY(
import json, os, sys
args = json.loads(sys.argv[2]) if len(sys.argv) > 2 else {}
staging = args.get("staging_dir", "")
os.makedirs(staging, exist_ok=True)
fx = '(effects (font (size 1.27 1.27)))'
symbol = ('(symbol "U_LM358"\n'
          '  (pin_names (offset 0.127))\n'
          '  (exclude_from_sim no)\n'
          '  (in_bom yes)\n'
          '  (on_board yes)\n'
          '  (property "Reference" "U" (at -5.08 5.08 0) ' + fx + ')\n'
          '  (property "Value" "LM358-DR" (at 5.08 5.08 0) ' + fx + ')\n'
          '  (property "Footprint" "old:fp" (at 0 0 0) ' + fx + ' (hide yes))\n'
          '  (property "Datasheet" "https://example.invalid/lm358.pdf" (at 0 0 0) ' + fx + ' (hide yes))\n'
          '  (property "Description" "Dual op-amp, SOIC-8" (at 0 0 0) ' + fx + ' (hide yes))\n'
          '  (property "MPN" "LM358DR" (at 0 0 0) ' + fx + ' (hide yes))\n'
          '  (symbol "U_LM358_1_1"\n'
          '    (pin input line (at -7.62 -2.54 0) (length 2.54)\n'
          '      (name "IN+" ' + fx + ')\n'
          '      (number "1" ' + fx + '))\n'
          '    (pin output line (at 7.62 -5.08 180) (length 2.54)\n'
          '      (name "OUT" ' + fx + ')\n'
          '      (number "2" ' + fx + '))))')
with open(os.path.join(staging, "U_LM358.kicad_sym"), "w", encoding="utf-8") as f:
    f.write("(kicad_symbol_lib (version 20231120) (generator \"kicad_symbol_editor\")\n" + symbol + "\n)\n")
with open(os.path.join(staging, "AUDITFP2.kicad_mod"), "w", encoding="utf-8") as f:
    f.write('(footprint "AUDITFP2" (layer "F.Cu")\n'
            '  (pad "1" smd rect (at 0 0) (size 1 1))\n'
            '  (pad "2" smd rect (at 1 0) (size 1 1)))\n')
manifest = {"protocol": "staged-import-v1", "lcsc_id": args.get("lcsc_id", ""),
            "symbols": [{"name": "U_LM358", "file": "U_LM358.kicad_sym"}],
            "footprint": {"name": "AUDITFP2", "file": "AUDITFP2.kicad_mod"}}
with open(os.path.join(staging, "manifest.json"), "w", encoding="utf-8") as f:
    json.dump(manifest, f)
print(json.dumps({"ok": True}))
)PY";

// 复用封装的桩：两次调用的产物逐字节相同（不掺 staging 目录名/时间戳）——
// 这样「换了复用封装」的唯一差别就只是请求本身，而不是插件内容。
const char* AUDIT_REUSE_PLUGIN_PY = R"PY(
import json, os, sys
args = json.loads(sys.argv[2]) if len(sys.argv) > 2 else {}
staging = args.get("staging_dir", "")
os.makedirs(staging, exist_ok=True)
fx = '(effects (font (size 1.27 1.27)))'
symbol = ('(symbol "AUDIT_REUSE"\n'
          '  (property "Reference" "U" (at -5.08 5.08 0) ' + fx + ')\n'
          '  (property "Value" "AUDIT_REUSE" (at 5.08 5.08 0) ' + fx + ')\n'
          '  (property "Footprint" "old:fp" (at 0 0 0) ' + fx + ')\n'
          '  (symbol "AUDIT_REUSE_1_1"\n'
          '    (pin passive line (at 0 0 0) (length 2.54)\n'
          '      (name "P1" ' + fx + ')\n'
          '      (number "1" ' + fx + '))))')
with open(os.path.join(staging, "AUDIT_REUSE.kicad_sym"), "w", encoding="utf-8") as f:
    f.write("(kicad_symbol_lib (version 20231120) (generator \"kicad_symbol_editor\")\n" + symbol + "\n)\n")
manifest = {"protocol": "staged-import-v1", "lcsc_id": args.get("lcsc_id", ""),
            "symbols": [{"name": "AUDIT_REUSE", "file": "AUDIT_REUSE.kicad_sym"}]}
with open(os.path.join(staging, "manifest.json"), "w", encoding="utf-8") as f:
    json.dump(manifest, f)
print(json.dumps({"ok": True}))
)PY";

const char* AUDIT_META_MANIFEST = R"JSON({
  "id": "audit.meta",
  "name": "Audit Metadata Stub",
  "version": "1.0.0",
  "actions": [ { "id": "import", "name": "Import", "protocol": "staged-import-v1" } ]
})JSON";

const char* AUDIT_REUSE_MANIFEST = R"JSON({
  "id": "audit.reuse",
  "name": "Audit Reuse Stub",
  "version": "1.0.0",
  "actions": [ { "id": "import", "name": "Import", "protocol": "staged-import-v1" } ]
})JSON";
}  // namespace

namespace
{
/// 在临时库里落一个符号行（symbols.library_id 有外键，库行必须先存在）
std::string fix02_insert_symbol(storage::Database& db, const std::string& library_id,
                                const core::Symbol& part)
{
    core::Symbol row = part;
    row.set_library_id(library_id);
    if (row.Kicad_Forge_ID().empty())
        row.set_Kicad_Forge_ID(core::Symbol::compute_hash(row));
    auto session = db.session();
    auto inserted = storage::SymbolRepository(session).insert(row);
    if (!inserted)
        MESSAGE("symbol insert failed: ", inserted.error().format_message());
    REQUIRE(inserted.has_value());
    return inserted->id();
}

/// 给符号补 n 个引脚（构造真实符号形态；类型匹配不看引脚数）
void fix02_add_pins(core::Symbol& part, int count)
{
    for (int i = 1; i <= count; ++i)
    {
        core::PinDefinition pin;
        pin.number = std::to_string(i);
        pin.name = "P" + std::to_string(i);
        part.add_pin(std::move(pin));
    }
}

/// 读回符号当前的 component_type 列
std::string fix02_stored_type(storage::Database& db, const std::string& symbol_id)
{
    auto session = db.session();
    auto row = storage::SymbolRepository(session).find_by_id(symbol_id);
    if (!row)
        MESSAGE("symbol read failed: ", row.error().format_message());
    REQUIRE(row.has_value());
    return row->component_type_id;
}
}  // namespace

namespace
{
/// 类型定义的规范化文本（断言"内存没变"用）
std::string fix04_types_json(const std::vector<core::TypeEntry>& entries)
{
    nlohmann::json array = nlohmann::json::array();
    for (const auto& entry : entries)
    {
        nlohmann::json item;
        item["id"] = entry.id;
        item["name"] = entry.name;
        item["icon"] = entry.icon;
        item["color"] = entry.color;
        array.push_back(std::move(item));
    }
    return array.dump();
}

/// 两个线程自旋对齐后同时开工（不 sleep），返回时都已 join
template <typename First, typename Second>
void fix04_run_together(First first, Second second)
{
    std::atomic<bool> go{false};
    std::thread a([&]
                  {
                      while (!go.load(std::memory_order_acquire)) {}
                      first();
                  });
    std::thread b([&]
                  {
                      while (!go.load(std::memory_order_acquire)) {}
                      second();
                  });
    go.store(true, std::memory_order_release);
    a.join();
    b.join();
}
}  // namespace

namespace
{
/// 只登记元件库包（component_libraries 行），不预建符号库行 ——
/// 「空包首次导入」的前提
std::string lcsc01_register_package(storage::Database& db, const std::string& name,
                                    const std::string& symbol_path,
                                    const std::string& footprint_path, bool enabled = true)
{
    auto session = db.session();
    storage::ComponentLibraryRepository::ComponentLibrary group;
    group.name = name;
    group.symbol_path = symbol_path;
    group.footprint_path = footprint_path;
    group.enabled = enabled;
    auto inserted = storage::ComponentLibraryRepository(session).insert(group);
    REQUIRE(inserted.has_value());
    return inserted->id;
}

/// 直接改包的锁定标志（模拟用户在界面上锁库）
void lcsc01_lock_package(storage::Database& db, const std::string& id)
{
    auto session = db.session();
    auto row = storage::ComponentLibraryRepository(session).find_all();
    REQUIRE(row.has_value());
    for (const auto& group : *row)
    {
        if (group.id != id)
            continue;
        auto updated = group;
        updated.locked = true;
        REQUIRE(storage::ComponentLibraryRepository(session).update(updated).has_value());
        return;
    }
    FAIL("package not found: ", id);
}

/// 一个「元件库包模式」的请求骨架
api::StagedImporter::Request lcsc01_request(const std::string& package_id,
                                            const std::string& external_id,
                                            const std::string& operation_id)
{
    api::StagedImporter::Request request;
    request.plugin_id = "stub.lcsc";
    request.external_id = external_id;
    request.target_component_library_id = package_id;
    request.footprint_mode = "new";
    request.operation_id = operation_id;
    return request;
}

// LCSC01 专用桩：内容只由零件号决定（Stamp 用零件号，不用暂存目录名）。
// 通用桩的 Stamp 每次重跑都不同，那是给「同源更新是替换」用的；
// 元件库包模式要验证 no-op（同源 + 最终宿主输出一致），需要可复现的产物。
const char* LCSC01_STUB_PLUGIN_PY = R"PY(
import json, os, sys
args = json.loads(sys.argv[2]) if len(sys.argv) > 2 else {}
staging = args.get("staging_dir", "")
os.makedirs(staging, exist_ok=True)
lcsc = args.get("lcsc_id", "")
# 尾缀 X 只是换个来源编号，转换出的符号名相同 —— 用来构造「异源同名」
base = lcsc[:-1] if lcsc.endswith("X") else lcsc
name = "STUB_" + base
symbol = ('(symbol "%s" (property "Reference" "U") (property "Footprint" "old:fp")'
          ' (property "Stamp" "%s"))') % (name, base)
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
print(json.dumps({"ok": True}))
)PY";

/// 最小 staged-import-v1 插件环境（LCSC01 桩按编号产出可复现的符号名）。
/// PluginManager 不可拷贝/移动，用指针返回，调用方就地使用。
std::unique_ptr<plugin::PluginManager> lcsc01_plugins(const fs::path& scan)
{
    write(scan / "stub" / "manifest.json", STUB_PLUGIN_MANIFEST);
    write(scan / "stub" / "plugin.py", LCSC01_STUB_PLUGIN_PY);
    auto manager = std::make_unique<plugin::PluginManager>(std::vector<fs::path>{scan});
    manager->discover();
    return manager;
}
}  // namespace

namespace
{
using kforge::classifier::MatchEvidenceSource;
using kforge::classifier::MatchField;
using kforge::classifier::MatchSample;
using kforge::classifier::MatchStatus;
using kforge::classifier::TypeMatchingStore;

nlohmann::json u04a_rule(const std::string& id, const std::string& field, const std::string& pattern,
                         const std::string& type_id, int priority = 0, bool enabled = true,
                         bool case_sensitive = false)
{
    return nlohmann::json{{"id", id},
                          {"enabled", enabled},
                          {"field", field},
                          {"pattern", pattern},
                          {"case_sensitive", case_sensitive},
                          {"priority", priority},
                          {"type_id", type_id}};
}

nlohmann::json u04a_exception(const std::string& id, const std::string& field,
                              const std::string& key, const std::string& type_id, bool enabled = true)
{
    return nlohmann::json{
        {"id", id}, {"enabled", enabled}, {"field", field}, {"key", key}, {"type_id", type_id}};
}

std::string u04a_config(nlohmann::json rules, nlohmann::json exceptions = nlohmann::json::array(),
                        std::uint64_t revision = 0)
{
    nlohmann::json root{{"schema_version", 1},
                        {"revision", revision},
                        {"rules", std::move(rules)},
                        {"exceptions", std::move(exceptions)}};
    return root.dump(2);
}

/// 编译一份配置（不入仓储）；编译失败直接判用例失败。
std::shared_ptr<const classifier::MatchingSnapshot> u04a_snapshot(const std::string& json)
{
    auto snapshot = classifier::compile_matching_config(json);
    if (!snapshot)
        MESSAGE("compile failed: ", snapshot.error().format_message());
    REQUIRE(snapshot.has_value());
    return *snapshot;
}

/// 全部内置元件类型都登记在案：匹配配置校验的是「当前已加载的元件表」。
void u04a_load_full_registry()
{
    nlohmann::json types = nlohmann::json::array();
    for (int index = 0; index <= static_cast<int>(core::ComponentType::Unknown); ++index)
    {
        const char* id = core::builtin_component_id(static_cast<core::ComponentType>(index));
        types.push_back(nlohmann::json{{"id", id}, {"name", id}});
    }
    core::TypeRegistry::instance().load_component_types_json(nlohmann::json{{"types", types}}.dump());
}

/// U04-A 局部夹具：临时目录 + 临时配置路径 + 用完还原 TypeRegistry 单例。
struct U04AFixture
{
    test_support::TempDirectory temp;
    test_support::RestoreDefaultLogger restore;
    RegistrySnapshot registry;
    fs::path config = temp.path() / "component_type_matching.json";

    U04AFixture() { u04a_load_full_registry(); }
};

// ---------------- load/save 竞态的确定性屏障（测试专用） ----------------

/// 读取屏障：只截停「在自己的工作线程里武装过闸门」的读取。闸门按线程设置
/// （thread_local），所以主线程随后的 load/save 拿到真实结果后直接返回、不会被挡住；
/// 每个读者持有自己的闸门，放行与 join 互不影响 —— 「同样错误的第二次发布」这类用例
/// 需要两个各自独立的读者。限时等待只当死锁看门狗，不用「某操作若干毫秒还没完成」
/// 当正确性证据，也不 sleep 竞速。
struct ReadGate
{
    /// 读取器已经拿到真实结果之后调用：停在这里等本闸门被放行。
    void pause_after_read()
    {
        std::unique_lock lock(mutex_);
        paused_ = true;
        condition_.notify_all();
        condition_.wait(lock, [this] { return released_; });
    }

    bool wait_until_paused(std::chrono::milliseconds limit)
    {
        std::unique_lock lock(mutex_);
        return condition_.wait_for(lock, limit, [this] { return paused_ || released_; });
    }

    void release()
    {
        std::lock_guard lock(mutex_);
        released_ = true;
        condition_.notify_all();
    }

private:
    std::mutex mutex_;
    std::condition_variable condition_;
    bool paused_ = false;
    bool released_ = false;
};

/// 本线程的读取闸门：只有 PendingLoad 的工作线程会设置它，主线程永远是 nullptr。
thread_local ReadGate* u04a_read_gate = nullptr;

/// 工作线程范围内武装本线程的读取闸门；退出作用域（含异常展开）一定清掉。
struct ScopedReadGate
{
    explicit ScopedReadGate(ReadGate& gate) { u04a_read_gate = &gate; }
    ~ScopedReadGate() { u04a_read_gate = nullptr; }
    ScopedReadGate(const ScopedReadGate&) = delete;
    ScopedReadGate& operator=(const ScopedReadGate&) = delete;
};

/// 注入仓储的读取器：必须先把生产读取器的真实结果拿到手，再按本线程的闸门暂停；
/// 不另写一套读取语义，也不硬编码内容。
classifier::ConfigFileReadFn u04a_gated_reader()
{
    return [](const std::string& path)
    {
        classifier::ConfigFileReadResult result = classifier::read_matching_config_file(path);
        if (u04a_read_gate != nullptr)
            u04a_read_gate->pause_after_read();
        return result;
    };
}

/// 后台线程里跑一次真实 store.load。退出作用域先放行屏障再 join，
/// 所以断言失败（REQUIRE 抛异常）也不会留下等待中的线程或挂住整个进程。
struct PendingLoad
{
    PendingLoad(ReadGate& gate, classifier::TypeMatchingStore& store, std::string path)
        : gate_(gate), store_(store), path_(std::move(path)),
          worker_(
              [this]
              {
                  // 注意成员顺序：outcome_ 必须排在 worker_ 前面先构造好，
                  // 否则新线程可能在它构造完成之前就写进去。
                  ScopedReadGate armed(gate_);
                  try
                  {
                      outcome_.emplace(store_.load(path_));
                  }
                  catch (const std::exception& thrown)
                  {
                      // 意外异常也要落成可定位的结果，不能让它把整个测试进程 terminate 掉。
                      outcome_.emplace(std::unexpect,
                                       util::Error::make<util::Error::Kind::ServiceError>(
                                           std::string("load threw: ") + thrown.what()));
                  }
                  catch (...)
                  {
                      outcome_.emplace(std::unexpect, util::Error::make<util::Error::Kind::ServiceError>(
                                                          "load threw an unknown exception"));
                  }
              })
    {
    }

    ~PendingLoad()
    {
        gate_.release();
        if (worker_.joinable())
            worker_.join();
    }

    /// 提前收尾：放行屏障并等这一次 load 真正返回。
    void join()
    {
        gate_.release();
        if (worker_.joinable())
            worker_.join();
    }

    ReadGate& gate_;
    classifier::TypeMatchingStore& store_;
    std::string path_;
    std::optional<util::Result<void>> outcome_;  // 声明顺序即构造顺序：必须早于 worker_
    std::thread worker_;
};

/// 仓库里的分发种子路径。只认编译期给定的项目根：测试目标必须注入
/// KFORGE_TEST_PROJECT_ROOT（见 xmake.lua 的 test_data_integrity / 本文件顶部），
/// 这里只拼那一个确定路径 —— 不按当前工作目录、可执行文件位置或祖先目录搜索同名
/// 文件，也不碰用户数据目录。文件不在就返回空，由用例明确失败，不静默跳过。
fs::path u04a_project_seed_path()
{
    std::error_code error;
    const fs::path root = fs::weakly_canonical(fs::path(KFORGE_TEST_PROJECT_ROOT), error);
    if (error)
        return {};
    const fs::path candidate = root / "config" / "component_type_matching.json";
    // 明确核对返回的确实是「项目根/config/...」这一个位置，而不是别处找到的同名文件。
    const fs::path relative = candidate.lexically_relative(root);
    if (relative.empty() || *relative.begin() == fs::path(".."))
        return {};
    std::error_code exists_error;
    // 只接受普通文件：目录/坏路径不是「分发种子缺失」之外的东西，交给用例报错。
    if (!fs::is_regular_file(candidate, exists_error) || exists_error)
        return {};
    return candidate;
}

/// 临时切换当前工作目录，退出作用域（含断言抛出的异常展开）一定还原。
struct ScopedCurrentPath
{
    explicit ScopedCurrentPath(const fs::path& next)
    {
        std::error_code error;
        previous_ = fs::current_path(error);
        fs::current_path(next, error);
    }
    ~ScopedCurrentPath()
    {
        std::error_code error;
        fs::current_path(previous_, error);
    }
    ScopedCurrentPath(const ScopedCurrentPath&) = delete;
    ScopedCurrentPath& operator=(const ScopedCurrentPath&) = delete;

private:
    fs::path previous_;
};
}  // namespace

namespace
{

/// 内存里登记「全部内置 + 追加 custom 类型」；不写用户文件，RegistrySnapshot 负责还原。
void u04b1_register_types(const std::vector<std::string>& extra_ids)
{
    nlohmann::json types = nlohmann::json::array();
    for (int index = 0; index <= static_cast<int>(core::ComponentType::Unknown); ++index)
    {
        const char* id = core::builtin_component_id(static_cast<core::ComponentType>(index));
        types.push_back(nlohmann::json{{"id", id}, {"name", id}});
    }
    for (const auto& id : extra_ids)
        types.push_back(nlohmann::json{{"id", id}, {"name", id}});
    core::TypeRegistry::instance().load_component_types_json(nlohmann::json{{"types", types}}.dump());
}

/// 把规则写进临时配置文件并 reload 进局部 store；加载失败是夹具失败，不是业务红。
void u04b1_store_config(classifier::TypeMatchingStore& store, const fs::path& path,
                        nlohmann::json rules, nlohmann::json exceptions = nlohmann::json::array())
{
    write(path, u04a_config(std::move(rules), std::move(exceptions)));
    auto loaded = store.load(path.string());
    if (!loaded)
        MESSAGE("matching config load failed: ", loaded.error().format_message());
    REQUIRE(loaded.has_value());
}

/// 组装一条真实符号行：缓存前缀列与真实 Reference 属性分开给（nullopt = 没有该属性）。
core::Symbol u04b1_part(const std::string& name, const std::string& prefix,
                        std::optional<std::string> reference, const std::string& value = "",
                        const std::string& mpn = "", const std::string& type = "Unknown")
{
    core::Symbol part;
    part.set_name(name);
    part.set_reference_prefix(prefix);
    if (reference)
        part.set_property("reference", *reference);
    if (!value.empty())
        part.set_default_value(value);
    if (!mpn.empty())
        part.set_mpn(mpn);
    part.component_type_id = type;
    return part;
}

/// 直接执行一条 raw SQL（自己的短 session；调用方不得同时持有 session）
void u04b1_raw_exec(storage::Database& db, const std::string& sql)
{
    auto session = db.session();
    char* error = nullptr;
    const int rc = sqlite3_exec(session.handle(), sql.c_str(), nullptr, nullptr, &error);
    const std::string message = error ? error : std::string();
    sqlite3_free(error);
    if (rc != SQLITE_OK)
        MESSAGE("raw sql failed: ", message);
    REQUIRE(rc == SQLITE_OK);
}

/// 一列的原始读取结果：区分真 SQL NULL 与空串（空串和 NULL 不是一回事）
struct U04B1Column
{
    bool is_null = false;
    std::string text;
};

/// stmt 一 prepare 成功就交给 unique_ptr 接管：任何 REQUIRE 失败或字符串分配
/// 异常都会 finalize，不把句柄留给 Database::close/临时目录清理。
using U04B1Stmt = std::unique_ptr<sqlite3_stmt, decltype(&sqlite3_finalize)>;

U04B1Column u04b1_raw_column(storage::Database& db, const std::string& id,
                             const std::string& column)
{
    U04B1Column value;
    auto session = db.session();
    sqlite3_stmt* raw_stmt = nullptr;
    const int prepared = sqlite3_prepare_v2(
        session.handle(), ("SELECT " + column + " FROM symbols WHERE id = ?1").c_str(), -1,
        &raw_stmt, nullptr);
    U04B1Stmt stmt(raw_stmt, &sqlite3_finalize);
    REQUIRE(prepared == SQLITE_OK);
    REQUIRE(stmt != nullptr);
    REQUIRE(sqlite3_bind_text(stmt.get(), 1, id.c_str(), -1, SQLITE_TRANSIENT) == SQLITE_OK);
    REQUIRE(sqlite3_step(stmt.get()) == SQLITE_ROW);
    if (sqlite3_column_type(stmt.get(), 0) == SQLITE_NULL)
        value.is_null = true;
    else
    {
        const unsigned char* text = sqlite3_column_text(stmt.get(), 0);
        value.text = text ? reinterpret_cast<const char*>(text) : std::string();
    }
    return value;
}

/// 按 where 片段数 symbols 行（例如 "component_type = 'Resistor'"）
int u04b1_count_symbols(storage::Database& db, const std::string& where)
{
    auto session = db.session();
    sqlite3_stmt* raw_stmt = nullptr;
    const int prepared = sqlite3_prepare_v2(
        session.handle(), ("SELECT COUNT(*) FROM symbols WHERE " + where).c_str(), -1, &raw_stmt,
        nullptr);
    U04B1Stmt stmt(raw_stmt, &sqlite3_finalize);
    REQUIRE(prepared == SQLITE_OK);
    REQUIRE(stmt != nullptr);
    REQUIRE(sqlite3_step(stmt.get()) == SQLITE_ROW);
    return sqlite3_column_int(stmt.get(), 0);
}

/// 按名字取符号 id（缺行是夹具失败）
std::string u04b1_symbol_id(storage::Database& db, const std::string& name)
{
    auto session = db.session();
    auto row = storage::SymbolRepository(session).find_by_name(name);
    if (!row)
        MESSAGE("symbol lookup failed for [", name, "]: ", row.error().format_message());
    REQUIRE(row.has_value());
    return row->id();
}

/// 已记录的导入文件快照条数（普通导入是否消费/记录了源文件）。
/// 走产品仓储读，避免测试自己建表/假设表已存在。
int u04b1_imported_files(storage::Database& db)
{
    auto session = db.session();
    auto all = storage::ImportedFilesRepository(session).all();
    if (!all)
        MESSAGE("imported_files read failed: ", all.error().format_message());
    REQUIRE(all.has_value());
    return static_cast<int>(all->size());
}

/// 临时根里的真实用户库 + 符号行工厂（真实 repo、真实库行）
struct U04B1Library
{
    storage::Database& db;
    classifier::TypeMatchingStore& store;
    fs::path root;
    fs::path symbol_dir;
    fs::path target;
    std::string library_id;

    U04B1Library(storage::Database& database, classifier::TypeMatchingStore& matching,
                 const fs::path& temp_root, const std::string& stem)
        : db(database), store(matching), root(temp_root / ("u04b1_" + stem)),
          symbol_dir(root / "symbols"), target(symbol_dir / (stem + ".kicad_sym"))
    {
        write(target, "(kicad_symbol_lib (version 20231120) (generator KiCad_Forge)\n)\n");
        library_id = audit_register_user_library(db, target, symbol_dir, root / "footprints");
    }

    std::string insert(const core::Symbol& part)
    {
        return fix02_insert_symbol(db, library_id, part);
    }

    core::Symbol read(const std::string& symbol_id)
    {
        auto session = db.session();
        auto row = storage::SymbolRepository(session).find_by_id(symbol_id);
        if (!row)
            MESSAGE("symbol read failed: ", row.error().format_message());
        REQUIRE(row.has_value());
        return *row;
    }

    std::string find_id(const std::string& name)
    {
        auto session = db.session();
        auto row = storage::SymbolRepository(session).find_by_name(name);
        if (!row)
            MESSAGE("symbol lookup failed for [", name, "]: ", row.error().format_message());
        REQUIRE(row.has_value());
        return row->id();
    }
};

// ---------------- 组 10/11 夹具：官方 SQLITE_TRACE_STMT + 独立第二连接 ----------------
//
// 机制已由 U04-source-race-review 的官方 SQLite 探针验证：主连接在首个
// BEGIN IMMEDIATE 开始执行时回调，此时写锁尚未取得；回调只做有界握手，
// 第二连接（独立 handle、独立锁、1.5 秒 busy timeout）提交来源更新后回调返回。
// 回调里不执行 SQL、不碰应用 Database/session、不抛异常；所有清理走 RAII。
struct U04B1SourceRace
{
    enum class TracePoint { BeforeWrite, AfterReadPage };

    storage::Database& db;
    TracePoint point;
    fs::path db_path;
    std::string worker_sql;
    sqlite3* main_handle = nullptr;

    std::mutex mutex;
    std::condition_variable cv;
    bool armed = true;       // 只截停本轮第一个 BEGIN IMMEDIATE
    bool begin_seen = false;
    bool worker_done = false;
    bool released = false;
    bool handshake_timeout = false;
    bool worker_started = false;
    bool worker_ok = false;
    bool worker_timeout = false;
    /// 回调里发生 C++ 异常（mutex/CV 调用理论上可抛）：记录后立刻返回，
    /// 绝不把异常抛过 C ABI；外层在 join 之后 REQUIRE 它为空。
    bool callback_error = false;
    std::string worker_error;
    std::thread worker;

    static int on_trace(unsigned mask, void* context, void* stmt_ptr, void* expanded)
    {
        if (context == nullptr)
            return 0;
        auto* self = static_cast<U04B1SourceRace*>(context);
        const bool reading = self->point == TracePoint::AfterReadPage;
        if ((mask & (reading ? SQLITE_TRACE_PROFILE : SQLITE_TRACE_STMT)) == 0)
            return 0;
        try
        {
            // 语句原文：sqlite3_sql 给原始 SQL；sqlite3_exec 的展开文本作为兜底
            const char* text =
                stmt_ptr ? sqlite3_sql(static_cast<sqlite3_stmt*>(stmt_ptr)) : nullptr;
            if (text == nullptr && !reading)
                text = static_cast<const char*>(expanded);
            if (text == nullptr)
                return 0;
            std::unique_lock lock(self->mutex);
            if (!self->armed)
                return 0;
            const auto marker = reading ? " IN ('', 'Unknown') ORDER BY s.name, s.id LIMIT"
                                        : "BEGIN IMMEDIATE";
            if (std::string_view(text).find(marker) == std::string_view::npos)
                return 0;
            self->armed = false;
            self->begin_seen = true;
            self->cv.notify_all();
            if (!self->cv.wait_for(lock, std::chrono::seconds(3),
                                   [self] { return self->worker_done || self->released; }))
                self->handshake_timeout = true;   // 只记录：外层统一判失败
        }
        catch (...)
        {
            // 回调在 C ABI 边界内：只记录，不传播。读方在 join 之后才看这个标志。
            self->callback_error = true;
        }
        return 0;
    }

    U04B1SourceRace(storage::Database& database, const fs::path& path, std::string sql,
                    TracePoint trace_point = TracePoint::BeforeWrite)
        : db(database), point(trace_point), db_path(path), worker_sql(std::move(sql))
    {
        const auto trace =
            point == TracePoint::AfterReadPage ? SQLITE_TRACE_PROFILE : SQLITE_TRACE_STMT;
        if (point == TracePoint::AfterReadPage)
        {
            // AfterReadPage 绑定实际执行读快照的 reader 连接
            auto installed = storage::DatabaseTestAccess::with_read_handle(
                db, [&](sqlite3* handle) {
                    main_handle = handle;
                    REQUIRE(sqlite3_trace_v2(main_handle, trace, &U04B1SourceRace::on_trace,
                                             this) == SQLITE_OK);
                });
            REQUIRE(installed.has_value());
        }
        else
        {
            // BeforeWrite 绑定实际执行写事务的 writer 连接
            storage::DatabaseTestAccess::with_write_handle(db, [&](sqlite3* handle) {
                main_handle = handle;
                REQUIRE(sqlite3_trace_v2(main_handle, trace, &U04B1SourceRace::on_trace,
                                         this) == SQLITE_OK);
            });
        }
        try
        {
            worker = std::thread([this] { run_worker(); });
        }
        catch (...)
        {
            // 线程没建起来也不能留着带 this 的 trace context
            clear_trace_hook();
            throw;
        }
    }

    void clear_trace_hook() noexcept
    {
        if (main_handle == nullptr)
            return;
        if (point == TracePoint::AfterReadPage)
        {
            (void) storage::DatabaseTestAccess::with_read_handle(db, [](sqlite3* handle) {
                sqlite3_trace_v2(handle, 0, nullptr, nullptr);
            });
        }
        else
        {
            storage::DatabaseTestAccess::with_write_handle(db, [](sqlite3* handle) {
                sqlite3_trace_v2(handle, 0, nullptr, nullptr);
            });
        }
        main_handle = nullptr;
    }

    /// 显式完成本轮握手：放行等待中的 worker 并 join。只能在 service 返回之后调用 ——
    /// 正常路径此时 worker 早已 done（来源提交发生在真正的 BEGIN 继续之前）；
    /// service 没进 BEGIN 的错误路径也不会留下还在写状态的 worker。
    /// 返回后所有成员都可安全读取（join 建立 happens-before）。
    void finish_join()
    {
        {
            std::lock_guard lock(mutex);
            released = true;
        }
        cv.notify_all();
        if (worker.joinable())
            worker.join();
    }

    ~U04B1SourceRace()
    {
        clear_trace_hook();   // 先摘 trace
        finish_join();        // 断言失败也放行/回收
    }

    U04B1SourceRace(const U04B1SourceRace&) = delete;
    U04B1SourceRace& operator=(const U04B1SourceRace&) = delete;

    void run_worker()
    {
        {
            std::unique_lock lock(mutex);
            worker_started = true;
            if (!cv.wait_for(lock, std::chrono::seconds(3),
                             [this] { return begin_seen || released; }))
            {
                worker_timeout = true;
                return;
            }
            if (!begin_seen)
                return;   // 析构先放行：不再写
        }
        // 独立连接与错误缓冲都用轻量 RAII：任何分支（含提前 return）都释放，
        // 且都在结束前记录 done/error，外层 join 后读到的状态是完整的。
        bool ok = false;
        std::string error;
        {
            sqlite3* conn = nullptr;
            std::unique_ptr<sqlite3, decltype(&sqlite3_close)> conn_guard(nullptr, &sqlite3_close);
            if (sqlite3_open_v2(storage::path_to_utf8(db_path).c_str(), &conn,
                                SQLITE_OPEN_READWRITE, nullptr) != SQLITE_OK)
            {
                error = conn ? sqlite3_errmsg(conn) : std::string("open failed");
                if (conn != nullptr)
                    conn_guard.reset(conn);
            }
            else
            {
                conn_guard.reset(conn);
                sqlite3_busy_timeout(conn, 1500);   // 独立连接、有限等待，不用 sleep 碰运气
                char* raw_error = nullptr;
                std::unique_ptr<char, decltype(&sqlite3_free)> message(nullptr, &sqlite3_free);
                const int rc = sqlite3_exec(conn, worker_sql.c_str(), nullptr, nullptr, &raw_error);
                message.reset(raw_error);
                ok = rc == SQLITE_OK;
                if (!ok)
                    error = raw_error ? std::string(raw_error) : sqlite3_errmsg(conn);
                else if (point == TracePoint::AfterReadPage)
                {
                    // 第二连接真实推进主库持久化版本 kforge_data_revision
                    char* rev_err = nullptr;
                    const int rrc = sqlite3_exec(
                        conn, "UPDATE kforge_data_revision SET revision = revision + 1 WHERE id = 1",
                        nullptr, nullptr, &rev_err);
                    if (rrc != SQLITE_OK)
                    {
                        ok = false;
                        error = rev_err ? std::string(rev_err) : sqlite3_errmsg(conn);
                    }
                    sqlite3_free(rev_err);
                }
            }
        }
        {
            std::lock_guard lock(mutex);
            worker_ok = ok;
            worker_error = std::move(error);
            worker_done = true;
        }
        cv.notify_all();
    }
};

// ---------------- B01/B03/B04 共用的真实样本（复制 A 已实测值，不自选 pattern） ----------------

/// A 已实测的 evaluation_limit 组合：低优先级先真命中，高优先级重模式随后超限。
constexpr const char* kU04B1LimitPattern = "(*NO_AUTO_POSSESS)(*NO_START_OPT)^(a+)+$";
/// A 已实测的 PCRE2 RECURSELOOP 样本（pcre2test 实跑 -52，编译成功）。
constexpr const char* kU04B1ErrorPattern =
    "(*NO_START_OPT)(?(DEFINE)(?<A>(?&B)|a)(?<B>(?&A)|b))(?&A)";
/// 超限样本输入：30 个 'a' 加一个 '!'（^a+!$ 命中，同时触发重模式回溯预算）。
inline std::string u04b1_limit_subject() { return std::string(30, 'a') + "!"; }

int deny_import_sources_read(void*, int action, const char* arg1, const char*, const char*,
                             const char*)
{
    if (action == SQLITE_READ && arg1 != nullptr && std::string(arg1) == "import_sources")
        return SQLITE_DENY;
    return SQLITE_OK;
}

int deny_symbols_read(void*, int action, const char* arg1, const char*, const char*, const char*)
{
    if (action == SQLITE_READ && arg1 != nullptr && std::string(arg1) == "symbols")
        return SQLITE_DENY;
    return SQLITE_OK;
}

}  // namespace

