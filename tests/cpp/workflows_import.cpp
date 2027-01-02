#include "core/filesystem/digest.h"
#include "core/filesystem/identity.h"
#include "core/filesystem/path.h"
#include "workflows_fixture.h"
#include "core/io/sexpr/path_util.h"

#include <atomic>
#include <future>
#include <map>
#include <thread>

namespace
{

/// 已导入文件快照的完整副本（真实仓储读）—— force 前后逐项比对的基准
std::unordered_map<std::string, int64_t> u04b1_imported_map(storage::Database& db)
{
    auto session = db.session();
    auto all = storage::ImportedFilesRepository(session).all();
    if (!all)
        MESSAGE("imported_files read failed: ", all.error().format_message());
    REQUIRE(all.has_value());
    return *all;
}

/// 按文件名（路径末段）在快照里定位唯一键；缺失或同名多键都是夹具失败
std::string u04b1_snapshot_key_for(const std::unordered_map<std::string, int64_t>& map,
                                   const std::string& filename)
{
    std::string found;
    for (const auto& [key, value] : map)
    {
        (void)value;
        if (fs::path(key).filename() != filename)
            continue;
        if (!found.empty())
        {
            MESSAGE("duplicate snapshot key for ", filename, ": ", found, " and ", key);
            REQUIRE(found.empty());
        }
        found = key;
    }
    if (found.empty())
        MESSAGE("no snapshot key for ", filename);
    REQUIRE_FALSE(found.empty());
    return found;
}

/// 两份快照逐项相等：键集合与取值都要一致（只比条数会漏掉「清表后重建」）
void u04b1_check_snapshots_equal(const std::unordered_map<std::string, int64_t>& expected,
                                 const std::unordered_map<std::string, int64_t>& actual)
{
    CHECK(actual.size() == expected.size());
    for (const auto& [key, value] : expected)
    {
        const auto it = actual.find(key);
        const bool present = it != actual.end();
        if (!present)
            MESSAGE("snapshot lost: ", key);
        CHECK(present);
        if (present)
            CHECK(it->second == value);
    }
}

/// 读回一条符号行（缺行是夹具/前提失败）
core::Symbol u04b1_symbol_row(storage::Database& db, const std::string& symbol_id)
{
    auto session = db.session();
    auto row = storage::SymbolRepository(session).find_by_id(symbol_id);
    if (!row)
        MESSAGE("symbol read failed: ", row.error().format_message());
    REQUIRE(row.has_value());
    return *row;
}

}  // namespace

TEST_CASE_FIXTURE(LibraryFixture, "U04-B1 a bad config force import preserves cached source snapshots")
{
    group();   // 唯一启用的临时库：symbol_path 就是临时 symbols 目录
    util::ConfigStore config(temp.path() / "config.json");
    api::ImportManager manager(*db, &config, &matching_store);

    // 健康首导：真实来源进库、mtime 记账；保存 UUID、库数、字段与源字节作为基准
    auto first = manager.import_all({});
    MESSAGE("healthy first import: symbols=", first.symbols, " skipped=", first.skipped);
    REQUIRE(first.symbols == 1);
    std::string symbol_id;
    {
        auto session = db->session();
        auto syms = storage::SymbolRepository(session).find_all();
        REQUIRE(syms.has_value());
        REQUIRE(syms->size() == 1);
        symbol_id = syms->front().id();
    }
    REQUIRE(u04b1_imported_files(*db) == 1);
    const core::Symbol symbol_before = u04b1_symbol_row(*db, symbol_id);
    const std::string source_bytes = read(file);
    const int libraries_before = count_rows(*db, "libraries");
    const int symbols_before = count_rows(*db, "symbols");

    // 一条启用目录之外的停用来源：合法 .kicad_sym，用真实仓储记固定 mtime 123。
    // 没有任何启用库指向它，所以被清掉之后不会在本轮被重新导入写回 ——
    // 这让「整表被 DELETE」无法被启用目标的重导掩盖。
    const fs::path parked = temp.path() / "parked" / "Inactive.kicad_sym";
    write(parked, R"KICAD((kicad_symbol_lib (version 20231120)
  (symbol "U04B1Parked" (property "Reference" "U") (property "Value" "parked"))))KICAD");
    const std::string parked_bytes = read(parked);
    {
        auto session = db->session();
        auto recorded = storage::ImportedFilesRepository(session).upsert(parked.string(), 123);
        if (!recorded)
            MESSAGE("parked snapshot upsert failed: ", recorded.error().format_message());
        REQUIRE(recorded.has_value());
    }
    REQUIRE(u04b1_imported_files(*db) == 2);

    const std::unordered_map<std::string, int64_t> snapshots_before = u04b1_imported_map(*db);
    REQUIRE(snapshots_before.size() == 2);
    const std::string active_key = u04b1_snapshot_key_for(snapshots_before, "test.kicad_sym");
    const std::string parked_key = u04b1_snapshot_key_for(snapshots_before, "Inactive.kicad_sym");
    REQUIRE(snapshots_before.at(parked_key) == 123);   // 停用来源的固定值

    // 坏匹配配置：真实 load 失败、last-valid 仍可展示、业务领取被拒
    write(matching_config, "{ this is not a matching config");
    REQUIRE_FALSE(matching_store.load(matching_config.string()).has_value());
    REQUIRE_FALSE(matching_store.load_error().empty());
    REQUIRE(matching_store.current() != nullptr);
    REQUIRE_FALSE(matching_store.acquire_business_snapshot().has_value());

    SUBCASE("force with a bad config changes nothing at all")
    {
        auto forced = manager.import_all({.force = true});
        MESSAGE("bad force: symbols=", forced.symbols, " footprints=", forced.footprints,
                " skipped=", forced.skipped);
        CHECK(forced.symbols == 0);   // 红：坏配置下任何导入都必须先被拒绝

        // 快照逐项保留（含停用来源）：清表之后启用目标的重导写不回这条
        const auto snapshots_after = u04b1_imported_map(*db);
        u04b1_check_snapshots_equal(snapshots_before, snapshots_after);
        const auto parked_after = snapshots_after.find(parked_key);
        if (parked_after != snapshots_after.end())
            CHECK(parked_after->second == 123);
        const bool active_present = snapshots_after.find(active_key) != snapshots_after.end();
        if (!active_present)
            MESSAGE("active snapshot lost: ", active_key);
        CHECK(active_present);

        // DB 行、库数与源文件字节一个都不许动
        const core::Symbol symbol_after = u04b1_symbol_row(*db, symbol_id);
        CHECK(symbol_after.id() == symbol_before.id());
        CHECK(symbol_after.name() == symbol_before.name());
        CHECK(symbol_after.footprint() == symbol_before.footprint());
        CHECK(symbol_after.default_value() == symbol_before.default_value());
        CHECK(symbol_after.component_type_id == symbol_before.component_type_id);
        CHECK(symbol_after.library_id() == symbol_before.library_id());
        CHECK(count_rows(*db, "symbols") == symbols_before);
        CHECK(count_rows(*db, "libraries") == libraries_before);
        CHECK(read(file) == source_bytes);
        CHECK(read(parked) == parked_bytes);
    }

    SUBCASE("after reload the same source still skips on its cached mtime")
    {
        // 本子用例自己制造「坏 force 已经发生」的前提链：每次 SUBCASE 都是独立
        // fixture，不借用上一组的污染状态冒充干净前提。
        auto forced = manager.import_all({.force = true});
        MESSAGE("bad force before reload: symbols=", forced.symbols, " skipped=", forced.skipped);
        CHECK(forced.symbols == 0);
        const auto after_force = u04b1_imported_map(*db);
        const bool parked_kept = after_force.find(parked_key) != after_force.end();
        if (!parked_kept)
            MESSAGE("parked snapshot lost after the rejected force: ", parked_key);
        CHECK(parked_kept);   // 被拒的 force 不得消费旧快照

        // 修复配置 reload 后：同一来源、不改 mtime，非 force 必须按缓存跳过
        write(matching_config, read(fs::path(KFORGE_TEST_PROJECT_ROOT) / "config/component_type_matching.json"));
        REQUIRE(matching_store.load(matching_config.string()).has_value());
        REQUIRE(matching_store.acquire_business_snapshot().has_value());
        auto resumed = manager.import_all({});
        MESSAGE("reload rerun: symbols=", resumed.symbols, " skipped=", resumed.skipped);
        CHECK(resumed.symbols == 0);   // 红：坏 force 若吃掉快照，这里会重导
        CHECK(resumed.skipped == 1);
        CHECK(u04b1_count_symbols(*db, "name = 'R'") == 1);
        CHECK(read(file) == source_bytes);
    }
}

TEST_CASE_FIXTURE(LibraryFixture, "U04-B1 a healthy force import reimports unchanged sources under the same identity")
{
    group();
    util::ConfigStore config(temp.path() / "config.json");
    api::ImportManager manager(*db, &config, &matching_store);

    auto first = manager.import_all({});
    MESSAGE("healthy first import: symbols=", first.symbols, " skipped=", first.skipped);
    REQUIRE(first.symbols == 1);
    std::string symbol_id;
    {
        auto session = db->session();
        auto syms = storage::SymbolRepository(session).find_all();
        REQUIRE(syms.has_value());
        REQUIRE(syms->size() == 1);
        symbol_id = syms->front().id();
    }
    REQUIRE(u04b1_imported_files(*db) == 1);
    const core::Symbol symbol_before = u04b1_symbol_row(*db, symbol_id);
    const std::string source_bytes = read(file);
    const int libraries_before = count_rows(*db, "libraries");

    // 只改 DB 的 footprint：源文件与 mtime 都不动
    {
        auto session = db->session();
        auto row = storage::SymbolRepository(session).find_by_id(symbol_id);
        REQUIRE(row.has_value());
        core::Symbol changed = *row;
        changed.set_footprint("DB-only");
        auto updated = storage::SymbolRepository(session).update(changed);
        if (!updated)
            MESSAGE("DB-only update failed: ", updated.error().format_message());
        REQUIRE(updated.has_value());
    }

    // 非 force 对照：mtime 已缓存 -> 不解析、不写回，DB-only 保持
    auto rerun = manager.import_all({});
    MESSAGE("non-force rerun: symbols=", rerun.symbols, " skipped=", rerun.skipped);
    CHECK(rerun.symbols == 0);
    CHECK(rerun.skipped == 1);
    CHECK(u04b1_symbol_row(*db, symbol_id).footprint() == "DB-only");

    // force：忽略启用目标的已缓存 mtime，重新导出来源 -> 同 UUID、字段回源文件值。
    // 停用来源快照在健康 force 下允许保留也允许被清（force 语义只要求对启用目标
    // 忽略 mtime，不要求清无关来源全表），本用例不作断言。
    auto forced = manager.import_all({.force = true});
    MESSAGE("healthy force: symbols=", forced.symbols, " skipped=", forced.skipped);
    CHECK(forced.symbols == 1);
    const core::Symbol after = u04b1_symbol_row(*db, symbol_id);
    CHECK(after.id() == symbol_before.id());                    // UUID 保留
    CHECK(after.library_id() == symbol_before.library_id());    // 来源身份保留
    CHECK(after.name() == symbol_before.name());
    CHECK(after.footprint() == "Pkg:Old");                      // 源文件引用重新生效
    CHECK(count_rows(*db, "symbols") == 1);                     // 不产生重复行
    CHECK(count_rows(*db, "libraries") == libraries_before);    // 不新增库行
    CHECK(read(file) == source_bytes);                          // 未开 KF ID 写回，源字节不变
}

// ============================================================
// B08：共享 preview/apply 接口与结构化报告（B2 直接复用）
//   preview_all(draft = {}, detail_limit = 100) -> util::Result<Summary>
//   apply_all(expected_revision = {}) -> util::Result<ApplyReport>
// 两者与 classify_all 共用同一判定内核与同一批写回路径。
// ============================================================

TEST_CASE_FIXTURE(LibraryFixture, "U04-B1 preview reports decisions without writing and caps only the details")
{
    u04b1_register_types({"custom:selector"});
    // 明确 revision：预览与执行报告都要带上这次使用的保存配置版本
    write(matching_config,
          u04a_config(nlohmann::json::array({u04a_rule("b8-name", "name", "^B8HIT",
                                                       "custom:selector")}),
                      nlohmann::json::array(), 7));
    REQUIRE(matching_store.load(matching_config.string()).has_value());

    U04B1Library lib(*db, matching_store, temp.path(), "Preview");
    const std::string hit =
        lib.insert(u04b1_part("B8HIT_PART", "U", std::string("U"), "", "", "Unknown"));
    const std::string plain =
        lib.insert(u04b1_part("B8PLAIN", "U", std::string("U"), "", "", "Unknown"));
    const std::string known =
        lib.insert(u04b1_part("B8KNOWN", "U", std::string("U"), "", "", "OpAmp"));

    services::ClassificationService service(db.get(), &matching_store);
    auto preview = service.preview_all();
    if (!preview)
        MESSAGE("preview failed: ", preview.error().format_message());
    REQUIRE(preview.has_value());
    CHECK(preview->total == 3);              // 计数覆盖全部行
    CHECK(preview->matched == 1);            // 只有 B8HIT_PART 命中配置
    CHECK(preview->protected_count == 1);    // OpAmp 行受保护
    // 业务分区：受保护行不进 eligible 状态计数，六状态之和 + protected == total
    CHECK(preview->unmatched == 1);          // 红：当前先把全部行 evaluate 再独立计保护
    CHECK(preview->protected_count + preview->matched + preview->unmatched +
              preview->conflicts + preview->input_too_long + preview->evaluation_limited +
              preview->evaluation_errors ==
          preview->total);
    CHECK(preview->revision == 7);
    CHECK(preview->type_updated == 0);       // 预览不写
    CHECK(preview->results.size() == 3);
    CHECK(fix02_stored_type(*db, hit) == "Unknown");    // 纯读：一条类型都没写
    CHECK(fix02_stored_type(*db, plain) == "Unknown");
    CHECK(fix02_stored_type(*db, known) == "OpAmp");
    {
        auto session = db->session();
        auto snapshots = storage::ImportedFilesRepository(session).all();
        REQUIRE(snapshots.has_value());
        CHECK(snapshots->empty());           // 也不消费任何来源快照
    }

    // 明细上限只截 results，计数仍覆盖全部行（扫描不为上限提前停止）
    auto capped = service.preview_all({}, 1);
    REQUIRE(capped.has_value());
    CHECK(capped->results.size() == 1);
    CHECK(capped->total == 3);
    CHECK(capped->matched == 1);
    CHECK(capped->unmatched == 1);   // 截断明细不影响分区计数（受保护行仍不算 unmatched）

    // draft：调用方用真实核心严格编译的候选就是预览依据（尚未保存的配置）
    auto draft = u04a_snapshot(u04a_config(
        nlohmann::json::array({u04a_rule("b8-draft", "name", "^B8PLAIN$", "custom:selector")}),
        nlohmann::json::array(), 99));
    auto drafted = service.preview_all(draft);
    REQUIRE(drafted.has_value());
    CHECK(drafted->revision == 99);
    CHECK(drafted->matched == 1);
    CHECK(fix02_stored_type(*db, plain) == "Unknown");   // draft 预览同样只读
}

TEST_CASE_FIXTURE(LibraryFixture, "U04-B1 apply rejects a stale revision and reports the committed part")
{
    u04b1_register_types({"custom:selector"});

    SUBCASE("stale revision is rejected before any write")
    {
        write(matching_config,
              u04a_config(nlohmann::json::array({u04a_rule("b8-apply", "name", "^B8APPLY",
                                                           "custom:selector")}),
                          nlohmann::json::array(), 3));
        REQUIRE(matching_store.load(matching_config.string()).has_value());
        U04B1Library lib(*db, matching_store, temp.path(), "StaleRevision");
        const std::string row =
            lib.insert(u04b1_part("B8APPLY_ONE", "U", std::string("U"), "", "", "Unknown"));

        services::ClassificationService service(db.get(), &matching_store);
        auto stale = service.apply_all(2);
        if (stale)
            MESSAGE("stale apply unexpectedly succeeded: type_updated=", stale->summary.type_updated);
        CHECK_FALSE(stale.has_value());
        CHECK(fix02_stored_type(*db, row) == "Unknown");   // 任何写入之前就失败

        auto applied = service.apply_all(3);
        REQUIRE(applied.has_value());
        CHECK_FALSE(applied->error.has_value());
        CHECK(applied->summary.revision == 3);
        CHECK(applied->summary.type_updated == 1);
        CHECK(fix02_stored_type(*db, row) == "custom:selector");
    }

    SUBCASE("the failing current batch reports zero committed and rolls back")
    {
        write(matching_config,
              u04a_config(nlohmann::json::array({u04a_rule("b8-apply", "name", "^B8APPLY",
                                                           "custom:selector")}),
                          nlohmann::json::array(), 3));
        REQUIRE(matching_store.load(matching_config.string()).has_value());
        U04B1Library lib(*db, matching_store, temp.path(), "RolledBatch");
        const std::string first =
            lib.insert(u04b1_part("B8APPLY_A", "U", std::string("U"), "", "", "Unknown"));
        const std::string second =
            lib.insert(u04b1_part("B8APPLY_B", "U", std::string("U"), "", "", "Unknown"));
        u04b1_raw_exec(*db,
                       "CREATE TRIGGER b8_apply_block BEFORE UPDATE ON symbols WHEN NEW.id = '" +
                           second + "' BEGIN SELECT RAISE(ABORT, 'b8 apply blocked'); END");

        services::ClassificationService service(db.get(), &matching_store);
        auto rolled = service.apply_all({});
        REQUIRE(rolled.has_value());
        REQUIRE(rolled->error.has_value());
        MESSAGE("apply error: ", rolled->error->format_message());
        CHECK(rolled->error->format_message().find("0 committed") != std::string::npos);
        CHECK(rolled->summary.type_updated == 0);
        CHECK(fix02_stored_type(*db, first) == "Unknown");    // 批内先写成功的那条也回滚
        CHECK(fix02_stored_type(*db, second) == "Unknown");
        u04b1_raw_exec(*db, "DROP TRIGGER b8_apply_block");
    }

    SUBCASE("the 501st row fails after 500 committed")
    {
        write(matching_config,
              u04a_config(nlohmann::json::array({u04a_rule("b8-apply", "name", "^B8APPLY",
                                                           "custom:selector")}),
                          nlohmann::json::array(), 3));
        REQUIRE(matching_store.load(matching_config.string()).has_value());
        U04B1Library lib(*db, matching_store, temp.path(), "PartialBatch");
        for (int index = 1; index <= 500; ++index)
        {
            char name[32];
            std::snprintf(name, sizeof(name), "B8APPLY_%03d", index);
            lib.insert(u04b1_part(name, "U", std::string("U"), "", "", "Unknown"));
        }
        const std::string last =
            lib.insert(u04b1_part("B8APPLY_ZLAST", "U", std::string("U"), "", "", "Unknown"));
        u04b1_raw_exec(*db,
                       "CREATE TRIGGER b8_apply_last BEFORE UPDATE ON symbols WHEN NEW.id = '" +
                           last + "' BEGIN SELECT RAISE(ABORT, 'b8 apply last blocked'); END");

        services::ClassificationService service(db.get(), &matching_store);
        auto partial = service.apply_all({});
        REQUIRE(partial.has_value());
        REQUIRE(partial->error.has_value());
        MESSAGE("partial apply error: ", partial->error->format_message());
        CHECK(partial->error->format_message().find("500 committed") != std::string::npos);
        CHECK(partial->summary.type_updated == 500);          // 只计已提交的批
        // 写计划事实 vs 已提交批的真实写结果：501 条都在计划里，只有已提交的 500 条发布
        CHECK(partial->summary.would_update == 501);
        CHECK(partial->summary.unchanged == 0);
        CHECK(partial->summary.rolled_back == 1);             // 当前失败批只剩这一条候选
        CHECK(partial->summary.not_attempted == 0);           // 后面没有别的批
        CHECK(partial->summary.deleted == 0);
        CHECK(partial->summary.source_changed == 0);
        CHECK(partial->summary.cas_skipped == 0);
        CHECK(partial->summary.results.size() == 100);        // 明细上限仍是 100，第 501 条看不到
        int published_updated = 0;
        for (const auto& result : partial->summary.results)
            if (result.write_status == services::ClassificationService::WriteStatus::Updated)
                ++published_updated;
        CHECK(published_updated == 100);   // 明细只展示已提交批的 Updated，不展示未提交的写
        CHECK(u04b1_count_symbols(*db, "component_type = 'custom:selector'") == 500);
        CHECK(fix02_stored_type(*db, last) == "Unknown");     // 失败行原样
        u04b1_raw_exec(*db, "DROP TRIGGER b8_apply_last");
    }
}

// ------------------------------------------------------------
// B2-D1：类型删除必须保护匹配配置引用（当前/禁用条目）与仍被持有的旧快照。
// 回归事实：api::remove_component_type 已消费 TypeMatchingStore::ReferenceGuard
// （type_mutation.h），配置引用/旧快照租约会真实挡住持久化删除。
// ------------------------------------------------------------
TEST_CASE_FIXTURE(LibraryFixture,
                  "U04-B2 deletion: current and disabled rule or exception references block persistent deletion")
{
    auto& reg = core::TypeRegistry::instance();
    const fs::path type_file = temp.path() / "u04b2_delete_types.json";
    reg.bind_component_types_path(type_file.string());

    enum class RefKind
    {
        Rule,
        Exception,
    };
    RefKind kind = RefKind::Rule;
    bool enabled = true;
    SUBCASE("enabled rule")
    {
        kind = RefKind::Rule;
        enabled = true;
    }
    SUBCASE("disabled rule")
    {
        kind = RefKind::Rule;
        enabled = false;
    }
    SUBCASE("enabled exact exception")
    {
        kind = RefKind::Exception;
        enabled = true;
    }
    SUBCASE("disabled exact exception")
    {
        kind = RefKind::Exception;
        enabled = false;
    }

    // 完整注册表之上注册 custom 类型（id 留空由 Registry 生成），持久化到临时类型文件
    core::TypeEntry entry;
    entry.name = "U04B2Doomed";
    auto added = reg.add_component_type_persistent(entry);
    if (!added)
        MESSAGE("add_component_type_persistent failed: ", added.error().format_message());
    REQUIRE(added.has_value());
    const std::string type_id = *added;

    // 前提：DB 层零符号引用 —— 之后拒绝若发生，只能来自匹配配置引用
    {
        auto session = db->session();
        auto symbols = storage::SymbolRepository(session).count_by_component_type(type_id);
        if (!symbols)
            MESSAGE("count failed: ", symbols.error().format_message());
        REQUIRE(symbols.has_value());
        REQUIRE(*symbols == 0);
    }

    // 真实 save：只有一条 rule/exact 引用该类型，enabled 与否按 SUBCASE，
    // 不混入其他引用，避免掩盖 disabled 分支
    nlohmann::json rules = nlohmann::json::array();
    nlohmann::json exceptions = nlohmann::json::array();
    if (kind == RefKind::Rule)
        rules.push_back(u04a_rule("u04b2-only-ref", "reference", "^B2DOOMED-", type_id, 0, enabled));
    else
        exceptions.push_back(
            u04a_exception("u04b2-only-ref", "name", "B2DOOMED-KEY", type_id, enabled));
    auto saved = matching_store.save(u04a_config(std::move(rules), std::move(exceptions), 0), 0);
    if (!saved)
        MESSAGE("save failed: ", saved.error().format_message());
    REQUIRE(saved.has_value());

    const std::string type_bytes_before = read(type_file);
    const std::string config_bytes_before = read(matching_config);
    const std::string registry_json_before = fix04_types_json(reg.component_types());

    // A guard 先证明引用存在（disabled 也算）；删除必须在 guard 释放后进行，
    // 否则持配置锁调删除入口会自锁
    {
        auto guard = matching_store.acquire_reference_guard();
        if (!guard)
            MESSAGE("guard failed: ", guard.error().format_message());
        REQUIRE(guard.has_value());
        REQUIRE(guard->references(type_id));
    }

    auto attempt = api::remove_component_type(*db, type_id, &matching_store);
    if (!attempt)
        MESSAGE("remove failed: ", attempt.error().format_message());
    REQUIRE(attempt.has_value());
    CHECK(attempt->removed == false);   // 配置引用（含 disabled）挡住删除
    CHECK(attempt->references == 0);    // DB 层确实零引用，拒绝理由只能来自配置引用
    CHECK(attempt->matching_referenced);  // 拒删来自 guard 发现的配置引用
    CHECK_FALSE(attempt->reason.empty());

    // 类型文件、注册表、匹配配置一个都不能动
    CHECK(reg.find_component(type_id).has_value());
    CHECK(fix04_types_json(reg.component_types()) == registry_json_before);
    CHECK(read(type_file) == type_bytes_before);
    CHECK(read(matching_config) == config_bytes_before);
}

TEST_CASE_FIXTURE(LibraryFixture, "U04-B2 deletion: an old snapshot lease blocks deletion until released")
{
    auto& reg = core::TypeRegistry::instance();
    const fs::path type_file = temp.path() / "u04b2_lease_types.json";
    reg.bind_component_types_path(type_file.string());

    core::TypeEntry entry;
    entry.name = "U04B2Leased";
    auto added = reg.add_component_type_persistent(entry);
    if (!added)
        MESSAGE("add_component_type_persistent failed: ", added.error().format_message());
    REQUIRE(added.has_value());
    const std::string type_id = *added;

    {
        auto session = db->session();
        auto symbols = storage::SymbolRepository(session).count_by_component_type(type_id);
        REQUIRE(symbols.has_value());
        REQUIRE(*symbols == 0);
    }

    // 安装引用该类型的真实配置，再领一份旧快照持有
    auto installed = matching_store.save(
        u04a_config(
            nlohmann::json::array({u04a_rule("u04b2-lease", "name", "^B2LEASE-", type_id)}),
            nlohmann::json::array(), 0),
        0);
    if (!installed)
        MESSAGE("save failed: ", installed.error().format_message());
    REQUIRE(installed.has_value());
    auto old = matching_store.current();
    REQUIRE(old != nullptr);

    // 真实 save 移除引用（candidate revision 1 与 expected 1 一致）：
    // current 不再引用，但 old 仍持旧快照
    auto removed_ref = matching_store.save(
        u04a_config(
            nlohmann::json::array({u04a_rule("u04b2-plain", "reference", "^R[0-9?]*$", "Resistor")}),
            nlohmann::json::array(), 1),
        1);
    if (!removed_ref)
        MESSAGE("save without ref failed: ", removed_ref.error().format_message());
    REQUIRE(removed_ref.has_value());
    REQUIRE(matching_store.current() != nullptr);
    {
        const auto current_ids = matching_store.current()->referenced_type_ids();
        CHECK(std::find(current_ids.begin(), current_ids.end(), type_id) == current_ids.end());
    }

    const std::string type_bytes_before = read(type_file);
    const std::string config_bytes_before = read(matching_config);
    const std::string registry_json_at_block = fix04_types_json(reg.component_types());

    // A guard：旧快照仍被持有 → 引用必须仍受保护
    {
        auto guard = matching_store.acquire_reference_guard();
        if (!guard)
            MESSAGE("guard failed: ", guard.error().format_message());
        REQUIRE(guard.has_value());
        REQUIRE(guard->references(type_id));
    }

    auto blocked = api::remove_component_type(*db, type_id, &matching_store);
    if (!blocked)
        MESSAGE("remove failed: ", blocked.error().format_message());
    REQUIRE(blocked.has_value());
    CHECK(blocked->removed == false);   // 旧快照仍被持有 → 挡住删除
    CHECK(blocked->references == 0);    // current 已不引用，DB 也零引用
    CHECK(blocked->matching_referenced);  // 拒删来自 guard 发现的旧快照租约
    CHECK_FALSE(blocked->reason.empty());

    // 被拒后、释放租约前：类型必须原样存活（注册表 + 类型文件字节级不变），
    // 匹配配置原文也不能被删除入口动过
    CHECK(reg.find_component(type_id).has_value());
    CHECK(fix04_types_json(reg.component_types()) == registry_json_at_block);
    CHECK(read(type_file) == type_bytes_before);
    CHECK(read(matching_config) == config_bytes_before);

    // 释放旧快照（save 回执是 revision 数值不持快照；没有别的 shared_ptr 存旧快照）
    old.reset();

    auto retry = api::remove_component_type(*db, type_id, &matching_store);
    if (!retry.has_value())
        MESSAGE("retry after lease release: ", retry.error().format_message());
    CHECK(retry.has_value());   // 释放后必须成功，unexpected 即失败，不能只记日志
    if (retry.has_value())
    {
        CHECK(retry->removed);
        CHECK(retry->references == 0);
        CHECK_FALSE(retry->matching_referenced);  // 成功路径没有配置/租约引用
    }

    // 终态解析真实类型文件：目标 id 精确不在 types 数组，
    // 其余类型与 Registry 当前完整列表一一对应（不能拿 bytes != before 冒充持久删除）
    CHECK_FALSE(reg.find_component(type_id).has_value());
    CHECK(read(type_file) != type_bytes_before);
    const nlohmann::json file_doc = nlohmann::json::parse(read(type_file));
    REQUIRE(file_doc.contains("types"));
    REQUIRE(file_doc["types"].is_array());
    std::vector<std::string> file_ids;
    for (const auto& item : file_doc["types"])
    {
        REQUIRE(item.contains("id"));
        file_ids.push_back(item["id"].get<std::string>());
    }
    CHECK(std::find(file_ids.begin(), file_ids.end(), type_id) == file_ids.end());
    std::vector<std::string> registry_ids;
    for (const auto& entry : reg.component_types())
        registry_ids.push_back(entry.id);
    std::sort(file_ids.begin(), file_ids.end());
    std::sort(registry_ids.begin(), registry_ids.end());
    CHECK(file_ids == registry_ids);
    // 匹配配置原文一个字节都不能被删除入口改过
    CHECK(read(matching_config) == config_bytes_before);
}

// ------------------------------------------------------------
// B2-D2：删除保护的健康、独立性与交错控制。
//  * 坏/未 load 的匹配配置必须挡住元件删除（不能当「0 引用」放行），
//    封装类型删除不依赖匹配配置健康度；
//  * 健康且无引用的 custom 类型必须仍可真实删除；
//  * 保存一条引用与删除该类型必须被同一把配置锁串行化。
// ------------------------------------------------------------

namespace
{

/// 保存线程的存在性查询闸门：只有武装过它的线程（保存工作线程）会被截停，
/// 主线程的 load/重编译与删除线程的 guard 查询直接放行。
thread_local ReadGate* u04b2_existence_gate = nullptr;

/// 工作线程范围内武装本线程的存在性查询闸门；退出作用域（含异常展开）一定清掉。
struct U04B2ScopedExistenceGate
{
    explicit U04B2ScopedExistenceGate(ReadGate& gate) { u04b2_existence_gate = &gate; }
    ~U04B2ScopedExistenceGate() { u04b2_existence_gate = nullptr; }
    U04B2ScopedExistenceGate(const U04B2ScopedExistenceGate&) = delete;
    U04B2ScopedExistenceGate& operator=(const U04B2ScopedExistenceGate&) = delete;
};

/// 一次性启动通知：删除线程在调用真实 API 前置位，主线程看到后立即放行保存闸门。
/// 通知只证明线程已到调用前，不证明已取得 guard。
struct U04B2StartEvent
{
    void notify()
    {
        std::lock_guard lock(mutex_);
        started_ = true;
        condition_.notify_all();
    }
    bool wait(std::chrono::milliseconds limit)
    {
        std::unique_lock lock(mutex_);
        return condition_.wait_for(lock, limit, [this] { return started_; });
    }

private:
    std::mutex mutex_;
    std::condition_variable condition_;
    bool started_ = false;
};

/// 解析持久化类型文件里的全部 id：持久删除的终态用 id 集合核对，
/// 不能拿 bytes != before 冒充删除成功。
std::vector<std::string> u04b2_file_type_ids(const fs::path& file)
{
    const nlohmann::json doc = nlohmann::json::parse(read(file));
    REQUIRE(doc.contains("types"));
    REQUIRE(doc["types"].is_array());
    std::vector<std::string> ids;
    for (const auto& item : doc["types"])
    {
        REQUIRE(item.contains("id"));
        ids.push_back(item["id"].get<std::string>());
    }
    return ids;
}

std::vector<std::string> u04b2_registry_type_ids(const std::vector<core::TypeEntry>& entries)
{
    std::vector<std::string> ids;
    for (const auto& entry : entries)
        ids.push_back(entry.id);
    return ids;
}

}  // namespace

TEST_CASE_FIXTURE(LibraryFixture,
                  "U04-B2 deletion: unhealthy and unloaded config blocks component deletion")
{
    auto& reg = core::TypeRegistry::instance();
    const fs::path comp_file = temp.path() / "u04b2_sick_comp_types.json";
    reg.bind_component_types_path(comp_file.string());

    core::TypeEntry comp_entry;
    comp_entry.name = "U04B2SickComp";
    auto comp_added = reg.add_component_type_persistent(comp_entry);
    if (!comp_added)
        MESSAGE("add component failed: ", comp_added.error().format_message());
    REQUIRE(comp_added.has_value());
    const std::string comp_id = *comp_added;


    // 前提：目标真实在案（不能用失效路径/不存在的 type 产生假绿）、DB 层零符号引用
    REQUIRE(reg.find_component(comp_id).has_value());
    {
        auto session = db->session();
        auto symbols = storage::SymbolRepository(session).count_by_component_type(comp_id);
        REQUIRE(symbols.has_value());
        REQUIRE(*symbols == 0);
    }

    // 新的局部 store（不用 fixture 的健康通道）：
    //  先健康 load、再坏 JSON load —— load_error 未清除；或从未 load —— 无有效配置。
    classifier::TypeMatchingStore sick_store;
    const fs::path good_config = temp.path() / "u04b2_sick_good_matching.json";
    const fs::path bad_config = temp.path() / "u04b2_sick_bad_matching.json";
    SUBCASE("bad JSON load after a healthy one")
    {
        write(good_config, u04a_config(nlohmann::json::array(), nlohmann::json::array(), 0));
        REQUIRE(sick_store.load(good_config.string()).has_value());
        write(bad_config, "{\"revision\": 1, \"rules\": ");
        const auto bad_load = sick_store.load(bad_config.string());
        if (bad_load)
            MESSAGE("bad JSON load unexpectedly succeeded");
        REQUIRE_FALSE(bad_load.has_value());
        CHECK_FALSE(sick_store.load_error().empty());
    }
    SUBCASE("never-loaded local store")
    {
        CHECK_FALSE(sick_store.has_snapshot());
    }

    std::string good_bytes;
    std::string bad_bytes;
    if (fs::exists(good_config))
        good_bytes = read(good_config);
    if (fs::exists(bad_config))
        bad_bytes = read(bad_config);
    const std::string comp_bytes_before = read(comp_file);
    const std::string comp_json_before = fix04_types_json(reg.component_types());

    // 坏/未 load 配置不能被当成「0 引用」放行删除：真实入口必须 Result error 且理由指明匹配配置
    auto blocked = api::remove_component_type(*db, comp_id, &sick_store);
    if (blocked)
        MESSAGE("unexpected success with unhealthy matching config");
    REQUIRE_FALSE(blocked.has_value());
    CHECK(blocked.error().format_message().find("matching") != std::string::npos);

    // 元件侧一切原样：注册表、类型文件、DB 计数、匹配配置原文（含坏配置文件）
    CHECK(reg.find_component(comp_id).has_value());
    CHECK(fix04_types_json(reg.component_types()) == comp_json_before);
    CHECK(read(comp_file) == comp_bytes_before);
    if (!good_bytes.empty())
        CHECK(read(good_config) == good_bytes);
    if (!bad_bytes.empty())
        CHECK(read(bad_config) == bad_bytes);
    {
        auto session = db->session();
        auto symbols = storage::SymbolRepository(session).count_by_component_type(comp_id);
        REQUIRE(symbols.has_value());
        CHECK(*symbols == 0);
    }

}

TEST_CASE_FIXTURE(LibraryFixture, "U04-B2 deletion: healthy unreferenced custom types remain deletable")
{
    auto& reg = core::TypeRegistry::instance();
    const fs::path comp_file = temp.path() / "u04b2_free_comp_types.json";
    reg.bind_component_types_path(comp_file.string());

    core::TypeEntry comp_entry;
    comp_entry.name = "U04B2FreeComp";
    auto comp_added = reg.add_component_type_persistent(comp_entry);
    if (!comp_added)
        MESSAGE("add component failed: ", comp_added.error().format_message());
    REQUIRE(comp_added.has_value());
    const std::string comp_id = *comp_added;


    // 前提：当前配置健康且不含 custom 引用（guard 直接确认，无引用目标的旧租约）、DB 零符号引用
    {
        auto guard = matching_store.acquire_reference_guard();
        if (!guard)
            MESSAGE("guard failed: ", guard.error().format_message());
        REQUIRE(guard.has_value());
        CHECK_FALSE(guard->references(comp_id));
    }
    {
        auto session = db->session();
        auto symbols = storage::SymbolRepository(session).count_by_component_type(comp_id);
        REQUIRE(symbols.has_value());
        REQUIRE(*symbols == 0);
    }

    const std::string comp_bytes_before = read(comp_file);
    const std::string config_bytes_before = read(matching_config);

    auto comp_removed = api::remove_component_type(*db, comp_id, &matching_store);
    if (!comp_removed)
        MESSAGE("remove component failed: ", comp_removed.error().format_message());
    REQUIRE(comp_removed.has_value());
    CHECK(comp_removed->removed);
    CHECK(comp_removed->references == 0);
    CHECK_FALSE(comp_removed->matching_referenced);   // 成功路径没有配置/租约引用

    CHECK_FALSE(reg.find_component(comp_id).has_value());
    CHECK(read(comp_file) != comp_bytes_before);
    auto comp_file_ids = u04b2_file_type_ids(comp_file);
    CHECK(std::find(comp_file_ids.begin(), comp_file_ids.end(), comp_id) == comp_file_ids.end());
    auto comp_registry_ids = u04b2_registry_type_ids(reg.component_types());
    std::sort(comp_file_ids.begin(), comp_file_ids.end());
    std::sort(comp_registry_ids.begin(), comp_registry_ids.end());
    CHECK(comp_file_ids == comp_registry_ids);

    // 健康删除路径不能动匹配配置原文
    CHECK(read(matching_config) == config_bytes_before);
}

TEST_CASE_FIXTURE(LibraryFixture,
                  "U04-B2 deletion: saving a reference and deleting the type is serialized")
{
    auto& reg = core::TypeRegistry::instance();
    const fs::path type_file = temp.path() / "u04b2_race_types.json";
    reg.bind_component_types_path(type_file.string());

    core::TypeEntry entry;
    entry.name = "U04B2Raced";
    auto added = reg.add_component_type_persistent(entry);
    if (!added)
        MESSAGE("add failed: ", added.error().format_message());
    REQUIRE(added.has_value());
    const std::string type_id = *added;
    REQUIRE(reg.find_component(type_id).has_value());

    // DB 层零符号引用：之后删除拒绝若发生，只能来自新保存的匹配引用
    {
        auto session = db->session();
        auto symbols = storage::SymbolRepository(session).count_by_component_type(type_id);
        REQUIRE(symbols.has_value());
        REQUIRE(*symbols == 0);
    }

    const std::string type_bytes_before = read(type_file);
    const std::string registry_json_before = fix04_types_json(reg.component_types());

    // 局部 race_store：存在性查询先真查真实 Registry 拿到结果，之后才按闸门暂停
    //（暂停时只持保存自己的 store mutex，不持 Registry 锁）。只拦武装线程对 target 的首查。
    ReadGate existence_gate;
    constexpr auto kWatchdog = std::chrono::milliseconds(10000);
    std::atomic<int> target_calls{0};
    std::atomic<bool> target_paused{false};
    classifier::TypeMatchingStore race_store(
        [&](const std::string& queried) -> bool
        {
            const bool found = reg.find_component(queried).has_value();
            if (queried == type_id)
            {
                ++target_calls;
                bool expect_unpaused = false;
                if (u04b2_existence_gate != nullptr && found &&
                    target_paused.compare_exchange_strong(expect_unpaused, true))
                    existence_gate.pause_after_read();
            }
            return found;
        });

    // 初始配置为空：load 阶段不查 target、不碰闸门
    const fs::path race_config = temp.path() / "u04b2_race_matching.json";
    write(race_config, u04a_config(nlohmann::json::array(), nlohmann::json::array(), 0));
    REQUIRE(race_store.load(race_config.string()).has_value());
    const auto installed = race_store.current();
    REQUIRE(installed != nullptr);
    const std::uint64_t expected = installed->revision();

    // 候选：唯一一条引用 target 的规则、无 exceptions —— 这次 save 对 target 恰好查询一次
    const std::string candidate = u04a_config(
        nlohmann::json::array({u04a_rule("u04b2-race", "reference", "^RACE-", type_id)}),
        nlohmann::json::array(), expected);

    // 拥有两个工作线程的 RAII 所有者：任何 REQUIRE 失败/异常展开路径都先放行闸门再 join，
    // 正确实现不会被清理顺序挂住。声明顺序保证它先于 race_store 依赖销毁。
    struct RaceThreads
    {
        RaceThreads(ReadGate& gate, classifier::TypeMatchingStore& store, std::string candidate,
                    std::uint64_t expected)
            : gate(gate), store(store), candidate(std::move(candidate)), expected(expected),
              save_thread(
                  [this]
                  {
                      U04B2ScopedExistenceGate armed(this->gate);
                      try
                      {
                          save_outcome.emplace(this->store.save(this->candidate, this->expected));
                      }
                      catch (const std::exception& thrown)
                      {
                          save_outcome.emplace(std::unexpect,
                                               util::Error::make<util::Error::Kind::ServiceError>(
                                                   std::string("save threw: ") + thrown.what()));
                      }
                      catch (...)
                      {
                          save_outcome.emplace(std::unexpect,
                                               util::Error::make<util::Error::Kind::ServiceError>(
                                                   "save threw an unknown exception"));
                      }
                  })
        {
        }

        void start_delete(storage::Database& db, const std::string& id)
        {
            delete_thread = std::thread(
                [this, &db, &id]
                {
                    try
                    {
                        // 只是「即将调用真实 API」的通知，不证明已取得 guard
                        deletion_started.notify();
                        delete_outcome.emplace(api::remove_component_type(db, id, &store));
                    }
                    catch (const std::exception& thrown)
                    {
                        delete_outcome.emplace(std::unexpect,
                                               util::Error::make<util::Error::Kind::ServiceError>(
                                                   std::string("delete threw: ") + thrown.what()));
                    }
                    catch (...)
                    {
                        delete_outcome.emplace(std::unexpect,
                                               util::Error::make<util::Error::Kind::ServiceError>(
                                                   "delete threw an unknown exception"));
                    }
                });
        }

        void finish()
        {
            gate.release();
            if (save_thread.joinable())
                save_thread.join();
            if (delete_thread.joinable())
                delete_thread.join();
        }
        ~RaceThreads() { finish(); }

        ReadGate& gate;
        classifier::TypeMatchingStore& store;
        std::string candidate;
        std::uint64_t expected;
        U04B2StartEvent deletion_started;
        std::optional<util::Result<std::uint64_t>> save_outcome;  // 声明顺序：早于线程成员
        std::optional<util::Result<api::RemovalOutcome>> delete_outcome;
        std::thread save_thread;
        std::thread delete_thread;
    };

    RaceThreads race(existence_gate, race_store, candidate, expected);

    // 前提：保存已持配置锁、target 的真实存在性查询已返回 true 并在此暂停
    const bool save_paused = existence_gate.wait_until_paused(kWatchdog);
    if (!save_paused)
        MESSAGE("save thread never reached the gated existence query");
    REQUIRE(save_paused);

    // 删除线程通知「即将调用真实 API」后，主线程立即放行保存 ——
    // 不等删除完成才放行（正确实现会等 guard，等删除完成会互相等待而死锁）
    race.start_delete(*db, type_id);
    REQUIRE(race.deletion_started.wait(kWatchdog));
    race.finish();

    // 夹具证据：target 恰好被存在性查询一次且查得 true 后暂停（次数不是产品 API 契约）
    CHECK(target_calls.load() == 1);
    CHECK(target_paused.load());

    // 保存成功并推进 revision：新引用在删除判定之前已真实发布
    REQUIRE(race.save_outcome.has_value());
    if (!race.save_outcome->has_value())
        MESSAGE("save failed: ", race.save_outcome->error().format_message());
    REQUIRE(race.save_outcome->has_value());
    CHECK(**race.save_outcome == expected + 1);
    {
        const auto snapshot = race_store.current();
        REQUIRE(snapshot != nullptr);
        CHECK(snapshot->revision() == expected + 1);
        const auto& ids = snapshot->referenced_type_ids();
        CHECK(std::find(ids.begin(), ids.end(), type_id) != ids.end());
    }

    // 删除被 guard 拒绝：业务引用拒绝（removed=false），不接受 Result 错误伪装
    REQUIRE(race.delete_outcome.has_value());
    if (!race.delete_outcome->has_value())
        MESSAGE("delete errored: ", race.delete_outcome->error().format_message());
    CHECK(race.delete_outcome->has_value());
    if (race.delete_outcome->has_value())
    {
        const auto& outcome = **race.delete_outcome;
        CHECK(outcome.removed == false);
        CHECK(outcome.references == 0);      // DB 层确实零引用
        CHECK(outcome.matching_referenced);  // 拒删来自 guard 发现的新配置引用
        CHECK_FALSE(outcome.reason.empty());
    }

    // 类型与类型文件原样保留，DB 仍零引用
    CHECK(reg.find_component(type_id).has_value());
    CHECK(fix04_types_json(reg.component_types()) == registry_json_before);
    CHECK(read(type_file) == type_bytes_before);
    {
        auto session = db->session();
        auto symbols = storage::SymbolRepository(session).count_by_component_type(type_id);
        REQUIRE(symbols.has_value());
        CHECK(*symbols == 0);
    }

    // 两线程结束后，用默认真实 Registry 查询重新编译磁盘配置：有效且确实引用 target
    const std::string config_after = read(race_config);
    auto recompiled = classifier::compile_matching_config(config_after);
    if (!recompiled)
        MESSAGE("recompile failed: ", recompiled.error().format_message());
    REQUIRE(recompiled.has_value());
    CHECK((*recompiled)->revision() == expected + 1);
    {
        const auto& disk_ids = (*recompiled)->referenced_type_ids();
        CHECK(std::find(disk_ids.begin(), disk_ids.end(), type_id) != disk_ids.end());
    }
}

// ------------------------------------------------------------
// B09：普通导入的错误/告警通道与重试语义
// ------------------------------------------------------------

TEST_CASE_FIXTURE(LibraryFixture, "U04-B1 ordinary import reports discarded decisions as warnings without writing")
{
    std::string stem;
    std::string symbol_name;
    std::string value_text;
    std::string rule_id;
    std::string status_name;
    nlohmann::json rules = nlohmann::json::array();

    SUBCASE("evaluation limit")
    {
        stem = "WarnLimit";
        symbol_name = "U04B1WarnLimit";
        value_text = u04b1_limit_subject();
        rule_id = "b1-warn-limit-heavy";
        status_name = "evaluation_limit";
        rules = nlohmann::json::array(
            {u04a_rule("b1-warn-limit-first", "value", "^a+!$", "Capacitor", 0),
             u04a_rule(rule_id, "value", kU04B1LimitPattern, "Resistor", 100)});
    }
    SUBCASE("engine error")
    {
        stem = "WarnError";
        symbol_name = "U04B1WarnError";
        value_text = "x";
        rule_id = "b1-warn-error-recursive";
        status_name = "evaluation_error";
        rules = nlohmann::json::array(
            {u04a_rule("b1-warn-error-first", "value", "^x$", "Capacitor", 0),
             u04a_rule(rule_id, "value", kU04B1ErrorPattern, "Resistor", 100)});
    }

    u04b1_store_config(matching_store, matching_config, rules);
    U04B1Library lib(*db, matching_store, temp.path(), stem);
    write(lib.target, "(kicad_symbol_lib (version 20231120)\n  (symbol \"" + symbol_name +
                          "\" (property \"Reference\" \"R?\") (property \"Value\" \"" +
                          value_text + "\")))\n");

    services::ImportPipeline pipe(*db, nullptr, false, &matching_store);
    auto imported = pipe | services::symbols_from{lib.symbol_dir.string(), ""} | services::execute;
    MESSAGE("warning import: symbols=", imported.symbols, " errors=", imported.errors.size(),
            " warnings=", imported.warnings.size(),
            " limited=", imported.evaluation_limited, " engine_errors=", imported.evaluation_errors);
    REQUIRE(imported.symbols == 1);
    CHECK(imported.errors.empty());   // 超限/异常不是操作级失败
    if (stem == "WarnLimit")
    {
        CHECK(imported.evaluation_limited == 1);   // 独立计数
        CHECK(imported.evaluation_errors == 0);
    }
    else
    {
        CHECK(imported.evaluation_limited == 0);
        CHECK(imported.evaluation_errors == 1);
    }
    REQUIRE_FALSE(imported.warnings.empty());     // 不能只有「成功无提示」的外观
    const std::string warning = imported.warnings.front();
    INFO("warning: ", warning);
    CHECK(warning.find(rule_id) != std::string::npos);        // 规则 reason 带出来了
    CHECK(warning.find(status_name) != std::string::npos);    // 状态可解释
    // 作废的决策不写类型：新行仍是未分类占位
    const std::string symbol_id = lib.find_id(symbol_name);
    CHECK(fix02_stored_type(*db, symbol_id) == "Unknown");
    CHECK(u04b1_count_symbols(*db, "component_type = 'Resistor'") == 0);
}

TEST_CASE_FIXTURE(LibraryFixture, "U04-B1 a failed library import reports the error and retries on the unchanged source")
{
    auto dir = temp.path() / "b8_failed_import";
    write(dir / "Failed.kicad_sym",
          R"KICAD((kicad_symbol_lib (version 20231120)
  (symbol "B8Fail" (property "Reference" "R") (property "Value" "v1"))))KICAD");
    const std::string bytes = read(dir / "Failed.kicad_sym");

    u04b1_raw_exec(*db,
                   "CREATE TRIGGER b8_reject_insert BEFORE INSERT ON symbols "
                   "WHEN NEW.name = 'B8Fail' BEGIN SELECT RAISE(ABORT, 'b8 insert blocked'); END");

    auto run = [&]
    {
        services::ImportPipeline pipe(*db, nullptr, false, &matching_store);
        return pipe | services::symbols_from{dir.string(), ""} | services::execute;
    };

    auto failed = run();
    MESSAGE("failed import: symbols=", failed.symbols, " skipped=", failed.skipped,
            " failed=", failed.errors.size());
    CHECK(failed.symbols == 0);
    CHECK_FALSE(failed.ok());
    CHECK(failed.skipped == 0);                            // imp_failed 不能当 skipped
    REQUIRE_FALSE(failed.errors.empty());
    CHECK(failed.errors.front().find("b8 insert blocked") != std::string::npos);
    CHECK(u04b1_count_symbols(*db, "name = 'B8Fail'") == 0);
    CHECK(u04b1_imported_files(*db) == 0);                 // 回滚过的库不消费来源快照

    // 修好故障后同一份未改动的源必须能重试（mtime 与源字节都不动）
    u04b1_raw_exec(*db, "DROP TRIGGER b8_reject_insert");
    auto retried = run();
    MESSAGE("retry import: symbols=", retried.symbols, " skipped=", retried.skipped);
    CHECK(retried.ok());
    CHECK(retried.symbols == 1);
    CHECK(u04b1_count_symbols(*db, "name = 'B8Fail'") == 1);
    CHECK(read(dir / "Failed.kicad_sym") == bytes);
    {
        auto session = db->session();
        auto row = storage::SymbolRepository(session).find_by_name("B8Fail");
        REQUIRE(row.has_value());
        CHECK(row->component_type_id == "Resistor");       // 真实 Reference R 命中默认配置
    }
}

TEST_CASE_FIXTURE(LibraryFixture, "U04-B1 the footprint phase also counts and classifies symbol libraries")
{
    auto dir = temp.path() / "b8_fp_phase_symbols";
    write(dir / "Mixed.kicad_sym",
          R"KICAD((kicad_symbol_lib (version 20231120)
  (symbol "B8Mixed" (property "Reference" "R") (property "Value" "v1"))))KICAD");

    // 只有 footprints_from：目录里的符号库仍要走健康门、被导入并计数
    services::ImportPipeline pipe(*db, nullptr, false, &matching_store);
    auto r = pipe | services::footprints_from{dir.string()} | services::execute;
    MESSAGE("footprint phase: symbols=", r.symbols, " footprints=", r.footprints, " skipped=",
            r.skipped);
    CHECK(r.symbols == 1);        // Phase 2 的符号计数不能漏
    CHECK(r.footprints == 0);
    CHECK(r.ok());
    CHECK(r.matched == 1);
    CHECK(u04b1_count_symbols(*db, "name = 'B8Mixed'") == 1);
    CHECK(fix02_stored_type(*db, u04b1_symbol_id(*db, "B8Mixed")) == "Resistor");
}

TEST_CASE_FIXTURE(LibraryFixture, "U04-B1 bridges and the manager surface a bad matching config")
{
    U04B1Library lib(*db, matching_store, temp.path(), "Bridges");
    write(lib.target,
          R"KICAD((kicad_symbol_lib (version 20231120)
  (symbol "U04B1Bridge" (property "Reference" "R") (property "Value" "b1"))))KICAD");
    write(matching_config, "{ broken");
    REQUIRE_FALSE(matching_store.load(matching_config.string()).has_value());
    REQUIRE_FALSE(matching_store.acquire_business_snapshot().has_value());

    services::LibraryService bridge(db.get(), &matching_store);
    auto symbols = bridge.import_symbol_library(lib.symbol_dir);
    if (symbols)
        MESSAGE("symbol bridge unexpectedly succeeded: symbols=", *symbols);
    CHECK_FALSE(symbols.has_value());
    auto directory = bridge.import_directory(lib.symbol_dir);
    if (directory)
        MESSAGE("directory bridge unexpectedly succeeded: symbols=", directory->symbols);
    CHECK_FALSE(directory.has_value());
    // 纯 3D 模型不做元件类型匹配：models 桥的健康耦合断言不放在这里，
    // 已分离到 "U04-B1 model only imports do not require component matching rules"。
    CHECK(u04b1_count_symbols(*db, "name = 'U04B1Bridge'") == 0);

    api::ImportManager manager(*db, nullptr, &matching_store);
    auto managed = manager.import_directory(lib.symbol_dir.string());
    CHECK_FALSE(managed.ok());
    REQUIRE_FALSE(managed.errors.empty());
    CHECK(managed.errors.front().find("not healthy") != std::string::npos);
    CHECK(managed.symbols == 0);

    // 目录不存在同样是真实错误，不是「没有可导入的文件」。
    // 前提：先把配置恢复成健康状态（execute 的健康门先于目录检查，这是正确顺序，
    // 不能为了迁就夹具把目录检查挪到健康门之前）。
    write(matching_config, read(fs::path(KFORGE_TEST_PROJECT_ROOT) / "config/component_type_matching.json"));
    REQUIRE(matching_store.load(matching_config.string()).has_value());
    REQUIRE(matching_store.acquire_business_snapshot().has_value());
    auto missing = manager.import_directory((temp.path() / "no_such_dir").string());
    CHECK_FALSE(missing.ok());
    REQUIRE_FALSE(missing.errors.empty());
    CHECK(missing.errors.front().find("not found") != std::string::npos);
}

TEST_CASE_FIXTURE(LibraryFixture, "U04-B1 background import logs a real failure instead of claiming completion")
{
    group();   // 一个真实启用的临时库：后台线程确实有活要干
    util::ConfigStore config(temp.path() / "config.json");
    api::ImportManager manager(*db, &config, &matching_store);

    write(matching_config, "{ broken");
    REQUIRE_FALSE(matching_store.load(matching_config.string()).has_value());
    REQUIRE_FALSE(matching_store.acquire_business_snapshot().has_value());

    // 线程安全的日志捕获：读方在 join（stop_async）之后才读
    std::mutex log_mutex;
    std::vector<std::string> logs;
    auto sink = std::make_shared<spdlog::sinks::callback_sink_mt>(
        [&log_mutex, &logs](const spdlog::details::log_msg& message)
        {
            std::lock_guard lock(log_mutex);
            logs.emplace_back(message.payload.data(), message.payload.size());
        });
    auto logger = std::make_shared<spdlog::logger>("b1-capture", sink);
    logger->set_level(spdlog::level::trace);
    spdlog::set_default_logger(logger);

    manager.start_async();
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
    while (manager.is_running() && std::chrono::steady_clock::now() < deadline)
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    CHECK_FALSE(manager.is_running());    // 有界完成，不是挂住
    manager.stop_async();                 // join：之后读日志有 happens-before

    bool claimed_done = false;
    bool reported_failure = false;
    {
        std::lock_guard lock(log_mutex);
        for (const auto& line : logs)
        {
            if (line.find("Auto-import done") != std::string::npos) claimed_done = true;
            if (line.find("matching config is not healthy") != std::string::npos)
                reported_failure = true;
        }
    }
    // 读完立刻摘掉捕获 sink：后续析构/日志不再触碰这块局部缓冲
    spdlog::set_default_logger(std::make_shared<spdlog::logger>(
        "b1-capture-off", std::make_shared<spdlog::sinks::null_sink_mt>()));
    CHECK_FALSE(claimed_done);            // 坏配置不许输出完成
    CHECK(reported_failure);              // 实际错误消息必须在日志里
    CHECK(manager.orchestrator()->import_seq() == 0);   // 一行都没提交 → 不发布完成信号
    CHECK(u04b1_count_symbols(*db, "name = 'R'") == 0);  // 也没有偷偷写入
}

// ============================================================
// U04-B1 审查后的 tests-only 阶段：先证明新边界，不提前返工产品
//
// 只调用现有真实入口（ClassificationService / ImportPipeline / LibraryService /
// ImportManager）+ 真实 SQLite authorizer / trigger，不引用尚未存在的 DTO 字段。
// 全部临时目录与临时 DB；authorizer 回调只返回码并给计数器加一，不执行 SQL、
// 不断言、不抛异常；装/卸都走 RAII，REQUIRE 早退或异常也一定摘掉。
// ============================================================

namespace
{

/// SQL 字面量：单引号按 SQL 规则转义（不用 JSON 转义冒充 SQL 引用）
std::string u04b1_sql_literal(const std::string& text)
{
    std::string out = "'";
    for (const char c : text)
    {
        if (c == '\'')
            out += "''";
        else
            out += c;
    }
    out += "'";
    return out;
}

/// 真实 SQLite authorizer 的装/卸 RAII：借连接装 hook 后立刻释放 session，
/// 析构时无论正常结束、REQUIRE 早退还是异常都把回调摘掉。
struct U04B1Authorizer
{
    using Callback = int (*)(void*, int, const char*, const char*, const char*, const char*);

    sqlite3* handle = nullptr;
    std::atomic<int> hits{0};

    U04B1Authorizer(storage::Database& db, Callback callback)
    {
        auto session = db.session();   // 只用这条连接装 hook，随即释放
        handle = session.handle();
        REQUIRE(sqlite3_set_authorizer(handle, callback, &hits) == SQLITE_OK);
    }
    /// 显式摘钩（幂等）：需要「先 join 后台线程、再摘钩」时由调用方提前摘掉，
    /// 析构仍会兜底；hits 是普通计数器，摘钩后读依旧安全。
    void remove()
    {
        if (handle != nullptr)
        {
            sqlite3_set_authorizer(handle, nullptr, nullptr);
            handle = nullptr;
        }
    }
    ~U04B1Authorizer() { remove(); }
    U04B1Authorizer(const U04B1Authorizer&) = delete;
    U04B1Authorizer& operator=(const U04B1Authorizer&) = delete;
    U04B1Authorizer(U04B1Authorizer&&) = delete;
    U04B1Authorizer& operator=(U04B1Authorizer&&) = delete;
};

/// 只拒显式 BEGIN；COMMIT / ROLLBACK 与全部读写一律放行
int u04b1_deny_begin(void* ctx, int action, const char* arg1, const char*, const char*, const char*)
{
    if (action != SQLITE_TRANSACTION || arg1 == nullptr)
        return SQLITE_OK;
    if (std::string_view(arg1) != "BEGIN")
        return SQLITE_OK;
    static_cast<std::atomic<int>*>(ctx)->fetch_add(1, std::memory_order_relaxed);
    return SQLITE_DENY;
}

/// 只拒显式 COMMIT；ROLLBACK 必须放行，让真实 DbSession 析构完成回滚
int u04b1_deny_commit(void* ctx, int action, const char* arg1, const char*, const char*, const char*)
{
    if (action != SQLITE_TRANSACTION || arg1 == nullptr)
        return SQLITE_OK;
    if (std::string_view(arg1) != "COMMIT")
        return SQLITE_OK;
    static_cast<std::atomic<int>*>(ctx)->fetch_add(1, std::memory_order_relaxed);
    return SQLITE_DENY;
}

/// deny-once：只拒第一次显式 ROLLBACK（SQLITE_TRANSACTION，arg1 = "ROLLBACK"），
/// 随后放行所有 ROLLBACK，让真实 DbSession 析构的重试能清理事务。
/// callback 只做原子计数 + 返回码：无 SQL、无断言、不抛异常。
/// hits 语义：1 = 显式 ROLLBACK 被拒；2 = 析构重试被放行（事务已清理）。
int u04b1_deny_first_rollback(void* ctx, int action, const char* arg1, const char*,
                              const char*, const char*)
{
    if (action != SQLITE_TRANSACTION || arg1 == nullptr)
        return SQLITE_OK;
    if (std::string_view(arg1) != "ROLLBACK")
        return SQLITE_OK;
    auto* hits = static_cast<std::atomic<int>*>(ctx);
    if (hits->fetch_add(1, std::memory_order_relaxed) != 0)
        return SQLITE_OK;   // 第二次起放行：析构重试路径必须能清理
    return SQLITE_DENY;
}

/// 只拒 SAVEPOINT 的 ROLLBACK 控制（SQLITE_SAVEPOINT 动作）；
/// SAVEPOINT / RELEASE 与真事务 BEGIN/COMMIT/ROLLBACK 一律放行。
/// 出处：SQLite 官方 src/build.c 的 sqlite3Savepoint，az = {"BEGIN", "RELEASE", "ROLLBACK"}
/// —— ROLLBACK TO x 的 arg1 是 "ROLLBACK"，不是 SQL 文本 "ROLLBACK TO"；
/// 封装批的 SAVEPOINT 控制走 SQLITE_SAVEPOINT，不会错误计入 COMMIT 次数
int u04b1_deny_savepoint_rollback(void* ctx, int action, const char* arg1, const char*,
                                  const char*, const char*)
{
    if (action != SQLITE_SAVEPOINT || arg1 == nullptr)
        return SQLITE_OK;
    if (std::string_view(arg1) != "ROLLBACK")
        return SQLITE_OK;
    static_cast<std::atomic<int>*>(ctx)->fetch_add(1, std::memory_order_relaxed);
    return SQLITE_DENY;
}

/// 只拒 component_libraries 的读（启用库清单读不出来），其余读/写/事务全放行
int u04b1_deny_component_libraries_read(void* ctx, int action, const char* arg1, const char*,
                                        const char*, const char*)
{
    if (action != SQLITE_READ || arg1 == nullptr)
        return SQLITE_OK;
    if (std::string_view(arg1) != "component_libraries")
        return SQLITE_OK;
    static_cast<std::atomic<int>*>(ctx)->fetch_add(1, std::memory_order_relaxed);
    return SQLITE_DENY;
}

/// U04-B1 探针专用窄 helper：同一条连接上的双计数 hook —— sp_hits 独立拒
/// SAVEPOINT 的 ROLLBACK 控制，txn_hits 只拒第一次显式 ROLLBACK（析构重试放行）。
/// 两个计数互不影响，不复用/不改旧 helper 语义；callback 只做原子计数 +
/// 返回码：无 SQL、无断言、不抛异常；装/卸走 U04B1Authorizer 同一 RAII 模式。
struct U04B1DualDenyHook
{
    std::atomic<int> sp_hits{0};
    std::atomic<int> txn_hits{0};
    sqlite3* handle = nullptr;

    static int trampoline(void* ctx, int action, const char* arg1, const char*,
                          const char*, const char*)
    {
        auto* self = static_cast<U04B1DualDenyHook*>(ctx);
        if (action == SQLITE_SAVEPOINT)
        {
            if (arg1 != nullptr && std::string_view(arg1) == "ROLLBACK")
            {
                self->sp_hits.fetch_add(1, std::memory_order_relaxed);
                return SQLITE_DENY;
            }
            return SQLITE_OK;
        }
        if (action == SQLITE_TRANSACTION && arg1 != nullptr
            && std::string_view(arg1) == "ROLLBACK")
        {
            // 只拒第一次显式 ROLLBACK；DbSession 析构重试必须放行以清理事务
            return self->txn_hits.fetch_add(1, std::memory_order_relaxed) == 0
                       ? SQLITE_DENY
                       : SQLITE_OK;
        }
        return SQLITE_OK;
    }

    explicit U04B1DualDenyHook(storage::Database& db)
    {
        auto session = db.session();   // 只用这条连接装 hook，随即释放
        handle = session.handle();
        REQUIRE(sqlite3_set_authorizer(handle, &trampoline, this) == SQLITE_OK);
    }
    /// 显式摘钩（幂等）：业务调用结束后、任何 DB 检查之前由调用方摘掉，
    /// 析构全路径兜底
    void remove()
    {
        if (handle != nullptr)
        {
            sqlite3_set_authorizer(handle, nullptr, nullptr);
            handle = nullptr;
        }
    }
    ~U04B1DualDenyHook() { remove(); }
    U04B1DualDenyHook(const U04B1DualDenyHook&) = delete;
    U04B1DualDenyHook& operator=(const U04B1DualDenyHook&) = delete;
    U04B1DualDenyHook(U04B1DualDenyHook&&) = delete;
    U04B1DualDenyHook& operator=(U04B1DualDenyHook&&) = delete;
};

/// 在 preview 明细里按 symbol_id 取结果（缺失返回 nullptr，由调用方判夹具失败）
const services::ClassificationService::Result* u04b1_detail(
    const services::ClassificationService::Summary& summary, const std::string& symbol_id)
{
    for (const auto& item : summary.results)
        if (item.symbol_id == symbol_id)
            return &item;
    return nullptr;
}

/// 六个 eligible 决策状态之和（protected 是独立轴，不在这六个里面）
int u04b1_eligible_states(const services::ClassificationService::Summary& summary)
{
    return summary.matched + summary.unmatched + summary.conflicts + summary.input_too_long
           + summary.evaluation_limited + summary.evaluation_errors;
}

}  // namespace

// ------------------------------------------------------------
// C01：编译好的 draft 不能绕过 DB 预览的健康门
// draft 只替换求值快照，不替代「已保存配置健康」这一业务前提
// ------------------------------------------------------------
TEST_CASE_FIXTURE(LibraryFixture, "U04-B1 a compiled draft cannot bypass the database preview health gate")
{
    U04B1Library lib(*db, matching_store, temp.path(), "DraftGate");
    const std::string row = lib.insert(u04b1_part("U04B1DraftGate", "U", std::string("U")));

    // 真实核心严格编译的候选（未保存）：对这个来源结论唯一
    const auto draft = u04a_snapshot(u04a_config(
        nlohmann::json::array({u04a_rule("b1-draft-gate", "name", "^U04B1DraftGate$", "Resistor")}),
        nlohmann::json::array(), 42));
    const core::Symbol before = lib.read(row);
    const auto draft_decision = draft->evaluate(classifier::MatchSample::from_symbol(before));
    if (draft_decision.status != classifier::MatchStatus::Matched)
        MESSAGE("draft premise: ", classifier::match_status_name(draft_decision.status), " ",
                draft_decision.reason);
    REQUIRE(draft_decision.status == classifier::MatchStatus::Matched);   // 前提：候选合法
    REQUIRE(draft_decision.type_id == "Resistor");

    const int symbols_before = count_rows(*db, "symbols");
    const auto snapshots_before = u04b1_imported_map(*db);

    SUBCASE("a bad saved config still blocks a draft preview")
    {
        write(matching_config, "{ this is not a matching config");
        REQUIRE_FALSE(matching_store.load(matching_config.string()).has_value());
        REQUIRE(matching_store.current() != nullptr);   // last-valid 仍可用于展示
        REQUIRE_FALSE(matching_store.acquire_business_snapshot().has_value());

        services::ClassificationService service(db.get(), &matching_store);
        auto preview = service.preview_all(draft);
        if (preview)
            MESSAGE("bad-store draft preview unexpectedly succeeded: total=", preview->total,
                    " matched=", preview->matched, " type_updated=", preview->type_updated);
        CHECK_FALSE(preview.has_value());   // 红：draft 非空就整段跳过业务健康领取
        CHECK(fix02_stored_type(*db, row) == "Unknown");   // 预览不写类型
        CHECK(count_rows(*db, "symbols") == symbols_before);
        u04b1_check_snapshots_equal(snapshots_before, u04b1_imported_map(*db));
    }

    SUBCASE("a never loaded store rejects a draft preview")
    {
        // 显式局部 store：不 seed、不读 singleton、不借 fixture 的 last-valid
        classifier::TypeMatchingStore fresh;
        REQUIRE_FALSE(fresh.acquire_business_snapshot().has_value());

        services::ClassificationService service(db.get(), &fresh);
        auto preview = service.preview_all(draft);
        if (preview)
            MESSAGE("unloaded-store draft preview unexpectedly succeeded: total=",
                    preview->total);
        CHECK_FALSE(preview.has_value());   // 红：未 load 的 store 同样必须拒绝
        CHECK(fix02_stored_type(*db, row) == "Unknown");
        CHECK(count_rows(*db, "symbols") == symbols_before);
        u04b1_check_snapshots_equal(snapshots_before, u04b1_imported_map(*db));
    }
}

// ------------------------------------------------------------
// C02：protected 与 eligible 决策形成分区（受保护行不进六状态计数）
// ------------------------------------------------------------
TEST_CASE_FIXTURE(LibraryFixture, "U04-B1 protected rows are outside the eligible matching decision counts")
{
    SUBCASE("known rows are protected and stay outside the eligible counts")
    {
        write(matching_config,
              u04a_config(
                  nlohmann::json::array({u04a_rule("b1-partition", "reference", "^U$", "OpAmp")}),
                  nlohmann::json::array(), 11));
        REQUIRE(matching_store.load(matching_config.string()).has_value());

        U04B1Library lib(*db, matching_store, temp.path(), "Partition");
        const std::string known =
            lib.insert(u04b1_part("U04B1PartKnown", "U", std::string("U"), "", "", "OpAmp"));
        const std::string matched =
            lib.insert(u04b1_part("U04B1PartMatched", "U", std::string("U")));
        const std::string unmatched =
            lib.insert(u04b1_part("U04B1PartUnmatched", "U", std::string("R?")));

        // 前提：同一配置下核心对 known 行也会给出 OpAmp 候选 —— 服务必须保护它，
        // 而不是把它算成 eligible 候选
        const auto known_decision = matching_store.current()->evaluate(
            classifier::MatchSample::from_symbol(lib.read(known)));
        REQUIRE(known_decision.status == classifier::MatchStatus::Matched);
        REQUIRE(known_decision.type_id == "OpAmp");
        const auto unmatched_decision = matching_store.current()->evaluate(
            classifier::MatchSample::from_symbol(lib.read(unmatched)));
        REQUIRE(unmatched_decision.status == classifier::MatchStatus::Unmatched);

        services::ClassificationService service(db.get(), &matching_store);
        auto preview = service.preview_all();
        if (!preview)
            MESSAGE("preview failed: ", preview.error().format_message());
        REQUIRE(preview.has_value());
        MESSAGE("partition: total=", preview->total, " protected=", preview->protected_count,
                " matched=", preview->matched, " unmatched=", preview->unmatched,
                " limited=", preview->evaluation_limited);

        CHECK(preview->total == 3);
        CHECK(preview->protected_count == 1);   // 红：当前先求值全行、再独立累加保护计数
        CHECK(preview->matched == 1);
        CHECK(preview->unmatched == 1);         // 红：当前 protected 行也被算成 unmatched
        CHECK(preview->conflicts == 0);
        CHECK(preview->input_too_long == 0);
        CHECK(preview->evaluation_limited == 0);
        CHECK(preview->evaluation_errors == 0);
        CHECK(preview->protected_count + u04b1_eligible_states(*preview) == preview->total);
        CHECK(preview->type_updated == 0);      // 预览不写
        CHECK(fix02_stored_type(*db, known) == "OpAmp");
        CHECK(fix02_stored_type(*db, matched) == "Unknown");
        CHECK(fix02_stored_type(*db, unmatched) == "Unknown");

        const auto* known_detail = u04b1_detail(*preview, known);
        REQUIRE(known_detail != nullptr);
        CHECK(known_detail->status == "protected");   // 红：当前直接是核心状态名
        CHECK(known_detail->type_id == "OpAmp");      // 保护 = 显示原值，不是候选
        const auto* matched_detail = u04b1_detail(*preview, matched);
        REQUIRE(matched_detail != nullptr);
        CHECK(matched_detail->status == "matched");
        const auto* unmatched_detail = u04b1_detail(*preview, unmatched);
        REQUIRE(unmatched_detail != nullptr);
        CHECK(unmatched_detail->status == "unmatched");
    }

    SUBCASE("a known row with a limit-triggering value is not evaluated")
    {
        write(matching_config,
              u04a_config(nlohmann::json::array(
                              {u04a_rule("b1-partition-first", "value", "^a+!$", "Capacitor", 0),
                               u04a_rule("b1-partition-heavy", "value", kU04B1LimitPattern,
                                         "Resistor", 100)}),
                          nlohmann::json::array(), 12));
        REQUIRE(matching_store.load(matching_config.string()).has_value());

        U04B1Library lib(*db, matching_store, temp.path(), "PartitionLimit");
        const std::string known = lib.insert(u04b1_part("U04B1LimitKnown", "U", std::string("U"),
                                                        u04b1_limit_subject(), "", "OpAmp"));

        // 前提：核心单独求值这条输入确实超限（不是 unmatched，也不是引擎报错）
        const auto decision = matching_store.current()->evaluate(
            classifier::MatchSample::from_symbol(lib.read(known)));
        if (decision.status != classifier::MatchStatus::EvaluationLimit)
            MESSAGE("limit premise: ", classifier::match_status_name(decision.status), " ",
                    decision.reason);
        REQUIRE(decision.status == classifier::MatchStatus::EvaluationLimit);

        services::ClassificationService service(db.get(), &matching_store);
        auto preview = service.preview_all();
        REQUIRE(preview.has_value());
        CHECK(preview->total == 1);
        CHECK(preview->protected_count == 1);
        CHECK(preview->evaluation_limited == 0);   // 红：known 行不该跑无意义的重正则
        CHECK(fix02_stored_type(*db, known) == "OpAmp");
    }
}

// ------------------------------------------------------------
// C03：纯模型导入不做元件类型匹配 —— 坏 / 未 load 的元件规则不能阻止它
// ------------------------------------------------------------
TEST_CASE_FIXTURE(LibraryFixture, "U04-B1 model only imports do not require component matching rules")
{
    auto break_saved_config = [&]
    {
        write(matching_config, "{ this is not a matching config");
        REQUIRE_FALSE(matching_store.load(matching_config.string()).has_value());
        REQUIRE_FALSE(matching_store.acquire_business_snapshot().has_value());
    };

    SUBCASE("a bad saved config does not block a scan of real .step files")
    {
        const fs::path models_dir = temp.path() / "b1_models_bad";
        write(models_dir / "Part.step", "ISO-10303-21;\nEND-ISO-10303-21;\n");
        const std::string bytes = read(models_dir / "Part.step");
        break_saved_config();

        services::ImportPipeline pipe(*db, nullptr, false, &matching_store);
        auto r = pipe | services::models_from{models_dir.string()} | services::execute;
        MESSAGE("bad-store model scan: models=", r.models_3d, " errors=", r.errors.size(),
                " symbols=", r.symbols, " matched=", r.matched);
        CHECK(r.ok());            // 红：pending_models 也被当成健康门前提
        CHECK(r.errors.empty());
        CHECK(r.models_3d == 1);
        CHECK(r.matched == 0);
        CHECK(r.unmatched == 0);
        CHECK(r.conflicts == 0);
        CHECK(r.input_too_long == 0);
        CHECK(r.evaluation_limited == 0);
        CHECK(r.evaluation_errors == 0);
        CHECK(count_rows(*db, "symbols") == 0);
        CHECK(count_rows(*db, "component_libraries") == 0);

        // 仓储恰一行、路径正确、源文件 mtime 已记账。
        // 这些是被测产品的后置条件：产品失败时只报红，不用 REQUIRE 终止 case
        // （否则同 case 的 fresh / bridge 两个 SUBCASE 根本跑不到）；解引用一律 guard。
        {
            auto session = db->session();
            auto all = storage::Model3DRepository(session).find_all();
            if (!all)
                MESSAGE("model repository read failed: ", all.error().format_message());
            CHECK(all.has_value());
            if (all.has_value())
            {
                CHECK(all->size() == 1);
                if (!all->empty())
                    CHECK(fs::weakly_canonical(fs::path(all->front().file_path())) ==
                          fs::weakly_canonical(models_dir / "Part.step"));
            }
        }
        const auto snapshots = u04b1_imported_map(*db);
        CHECK(snapshots.size() == 1);
        // Part.step 恰一条快照、mtime 已记账：与原来同强度，缺键/重复键只报红不 REQUIRE
        int snapshot_count = 0;
        int64_t snapshot_mtime = -1;
        for (const auto& [key, value] : snapshots)
            if (fs::path(key).filename() == "Part.step")
            {
                ++snapshot_count;
                snapshot_mtime = value;
            }
        CHECK(snapshot_count == 1);
        CHECK(snapshot_mtime > 0);
        CHECK(read(models_dir / "Part.step") == bytes);   // 源字节不被改写
    }

    SUBCASE("a never loaded store does not block a scan of real .step files")
    {
        const fs::path models_dir = temp.path() / "b1_models_fresh";
        write(models_dir / "Part.step", "STEP-data");
        classifier::TypeMatchingStore fresh;   // 显式局部：不 seed
        REQUIRE_FALSE(fresh.acquire_business_snapshot().has_value());

        services::ImportPipeline pipe(*db, nullptr, false, &fresh);
        auto r = pipe | services::models_from{models_dir.string()} | services::execute;
        MESSAGE("fresh-store model scan: models=", r.models_3d, " errors=", r.errors.size());
        CHECK(r.ok());   // 红：未 load 的元件规则不该拦住纯模型
        CHECK(r.models_3d == 1);
        CHECK(count_rows(*db, "models_3d") == 1);
        CHECK(u04b1_imported_files(*db) == 1);
    }

    SUBCASE("the model bridge reports the count for an independent directory")
    {
        const fs::path models_dir = temp.path() / "b1_models_bridge";
        write(models_dir / "Bridge.step", "STEP-data");
        break_saved_config();

        services::LibraryService bridge(db.get(), &matching_store);
        auto scanned = bridge.scan_3d_models(models_dir);
        if (!scanned)
            MESSAGE("model bridge failed: ", scanned.error().format_message());
        CHECK(scanned.has_value());   // 红：整数桥把健康失败当 unexpected
        if (scanned.has_value())
            CHECK(*scanned == 1);
        CHECK(count_rows(*db, "models_3d") == 1);
    }
}

// ------------------------------------------------------------
// 附件 1：完整失败数量不能被 100 条明细上限截断
// ------------------------------------------------------------
TEST_CASE_FIXTURE(LibraryFixture, "U04-B1 import failure counts survive the 100 message cap")
{
    SUBCASE("101 rejected libraries keep the full error count")
    {
        auto dir = temp.path() / "b9_cap";
        for (int index = 0; index <= 100; ++index)
        {
            char name[32];
            std::snprintf(name, sizeof(name), "B9Fail_%03d", index);
            write(dir / (std::string(name) + ".kicad_sym"),
                  std::string("(kicad_symbol_lib (version 20231120)\n  (symbol \"") + name
                      + "\" (property \"Reference\" \"R\") (property \"Value\" \"v\")))\n");
        }
        write(dir / "B9Good.kicad_sym",
              "(kicad_symbol_lib (version 20231120)\n  (symbol \"B9Good\" (property \"Reference\" "
              "\"R\") (property \"Value\" \"v\")))\n");

        u04b1_raw_exec(*db,
                       "CREATE TRIGGER b9_reject_many BEFORE INSERT ON symbols "
                       "WHEN NEW.name LIKE 'B9Fail_%' "
                       "BEGIN SELECT RAISE(ABORT, 'b9 rejected library'); END");

        services::LibraryService libraries(db.get(), &matching_store);
        auto imported = libraries.import_directory(dir);
        if (!imported)
            MESSAGE("capped import failed: ", imported.error().format_message());
        REQUIRE(imported.has_value());   // 前提：1 个成功库已提交 → 部分成功形状成立
        MESSAGE("capped import: symbols=", imported->symbols, " errors=", imported->errors,
                " messages=", imported->messages.size(), " skipped=", imported->skipped);
        CHECK(imported->symbols == 1);
        CHECK(imported->errors == 101);   // 红：当前用 errors.size()，被明细上限截成 100
        CHECK(imported->failed_files == 101);   // 101 个没有提交的失败库文件，不是错误事件数
        CHECK(imported->messages.size() == 100);   // 明细仍受 100 条上限
        CHECK(imported->warnings == 0);            // 被拒库不产生告警：完整告警数就是 0
        CHECK_FALSE(imported->ok());
        CHECK(u04b1_count_symbols(*db, "name LIKE 'B9Fail_%'") == 0);
        CHECK(u04b1_count_symbols(*db, "name = 'B9Good'") == 1);
        CHECK(u04b1_imported_files(*db) == 1);
        u04b1_raw_exec(*db, "DROP TRIGGER b9_reject_many");
    }

    SUBCASE("101 limited inputs keep the decision count while details stay capped")
    {
        auto dir = temp.path() / "b9_limit";
        std::string text = "(kicad_symbol_lib (version 20231120)\n";
        for (int index = 0; index < 101; ++index)
        {
            char name[32];
            std::snprintf(name, sizeof(name), "B9Limit_%03d", index);
            text += std::string("  (symbol \"") + name
                    + "\" (property \"Reference\" \"R\") (property \"Value\" \""
                    + u04b1_limit_subject() + "\"))\n";
        }
        text += ")\n";
        write(dir / "B9Limit.kicad_sym", text);

        u04b1_store_config(matching_store, matching_config,
                           nlohmann::json::array(
                               {u04a_rule("b9-limit-first", "value", "^a+!$", "Capacitor", 0),
                                u04a_rule("b9-limit-heavy", "value", kU04B1LimitPattern,
                                          "Resistor", 100)}));

        services::ImportPipeline pipe(*db, nullptr, false, &matching_store);
        auto r = pipe | services::symbols_from{dir.string(), ""} | services::execute;
        MESSAGE("limit batch: symbols=", r.symbols, " limited=", r.evaluation_limited,
                " warnings=", r.warnings.size(), " errors=", r.errors.size());
        CHECK(r.symbols == 1);
        CHECK(r.ok());
        CHECK(r.errors.empty());
        CHECK(r.evaluation_limited == 101);   // 决策计数不受明细上限影响（绿对照）
        CHECK(r.evaluation_errors == 0);
        CHECK(r.warnings.size() == 100);      // 明细仍然受限
        CHECK(r.warning_count == 101);        // 完整告警事件数不受明细上限影响
        CHECK(r.error_count == 0);            // 求值受限不是错误
        CHECK(r.failed_files == 0);           // 库已提交：没有失败文件
        CHECK(u04b1_count_symbols(*db, "component_type = 'Unknown'") == 101);
        CHECK(u04b1_count_symbols(*db, "component_type = 'Resistor'") == 0);
    }

    SUBCASE("mixed errors and warnings keep both full counts in the merged messages")
    {
        auto dir = temp.path() / "b9_mixed";
        // 告警库：3 个求值受限的符号（真实 warning 事件）
        std::string text = "(kicad_symbol_lib (version 20231120)\n";
        for (int index = 0; index < 3; ++index)
        {
            text += std::string("  (symbol \"B9Warn_0") + std::to_string(index)
                    + "\" (property \"Reference\" \"R\") (property \"Value\" \""
                    + u04b1_limit_subject() + "\"))\n";
        }
        text += ")\n";
        write(dir / "B9Warn.kicad_sym", text);
        // 错误库：唯一符号的 INSERT 被拒 → 整库事务回滚
        write(dir / "B9Fail.kicad_sym",
              "(kicad_symbol_lib (version 20231120)\n  (symbol \"B9FailSym\" (property "
              "\"Reference\" \"R\") (property \"Value\" \"v\")))\n");
        u04b1_raw_exec(*db,
                       "CREATE TRIGGER b9_mixed_reject BEFORE INSERT ON symbols "
                       "WHEN NEW.name = 'B9FailSym' "
                       "BEGIN SELECT RAISE(ABORT, 'b9 mixed library rejected'); END");

        u04b1_store_config(matching_store, matching_config,
                           nlohmann::json::array(
                               {u04a_rule("b9-mix-first", "value", "^a+!$", "Capacitor", 0),
                                u04a_rule("b9-mix-heavy", "value", kU04B1LimitPattern,
                                          "Resistor", 100)}));

        services::LibraryService libraries(db.get(), &matching_store);
        auto imported = libraries.import_directory(dir);
        REQUIRE(imported.has_value());   // 告警库已提交 → 部分成功形状成立
        MESSAGE("mixed import: symbols=", imported->symbols, " errors=", imported->errors,
                " warnings=", imported->warnings, " failed_files=", imported->failed_files,
                " messages=", imported->messages.size());
        CHECK(imported->symbols == 1);
        CHECK(imported->errors == 1);        // 完整错误事件数
        CHECK(imported->warnings == 3);      // 完整告警事件数
        CHECK(imported->failed_files == 1);  // 回滚的失败库文件
        CHECK_FALSE(imported->ok());
        CHECK(imported->messages.size() == 4);           // 1 错误 + 3 告警全部保留
        CHECK(imported->messages.front().find("b9 mixed library rejected")
              != std::string::npos);                     // 错误在告警之前
        CHECK(u04b1_count_symbols(*db, "name = 'B9FailSym'") == 0);
        CHECK(u04b1_count_symbols(*db, "name LIKE 'B9Warn_%'") == 3);
        u04b1_raw_exec(*db, "DROP TRIGGER b9_mixed_reject");
    }
}

// ------------------------------------------------------------
// 附件 1c：真实跨 merged cap 的混合场景 —— 一个 101 求值受限符号的库（告警，
// 整库提交）+ 一个独立被 trigger 拒绝的库（错误，整库回滚），同目录一次
// 真实 LibraryService.import_directory：完整计数与 100 条明细上限并存，错误在前
// ------------------------------------------------------------
TEST_CASE_FIXTURE(LibraryFixture, "U04-B1 mixed import across the merged cap keeps full counts with the error first")
{
    auto dir = temp.path() / "b9_cap_mixed";
    // 告警库：101 个求值受限符号（真实 warning 事件），整库可提交
    std::string text = "(kicad_symbol_lib (version 20231120)\n";
    for (int index = 0; index < 101; ++index)
    {
        char name[32];
        std::snprintf(name, sizeof(name), "B9MixCap_%03d", index);
        text += std::string("  (symbol \"") + name
                + "\" (property \"Reference\" \"R\") (property \"Value\" \""
                + u04b1_limit_subject() + "\"))\n";
    }
    text += ")\n";
    write(dir / "B9MixLimit.kicad_sym", text);
    // 错误库：独立文件，唯一符号的 INSERT 被拒 → 整库事务回滚
    write(dir / "B9MixFail.kicad_sym",
          "(kicad_symbol_lib (version 20231120)\n  (symbol \"B9MixFailSym\" (property "
          "\"Reference\" \"R\") (property \"Value\" \"v\")))\n");

    u04b1_raw_exec(*db,
                   "CREATE TRIGGER b9_cap_mixed_reject BEFORE INSERT ON symbols "
                   "WHEN NEW.name = 'B9MixFailSym' "
                   "BEGIN SELECT RAISE(ABORT, 'b9 mixed cap library rejected'); END");

    // 与已验证的限额配置同形状：第一规则会先命中、再因超限作废，重规则触发求值受限
    u04b1_store_config(matching_store, matching_config,
                       nlohmann::json::array(
                           {u04a_rule("b9-capmix-first", "value", "^a+!$", "Capacitor", 0),
                            u04a_rule("b9-capmix-heavy", "value", kU04B1LimitPattern,
                                      "Resistor", 100)}));

    services::LibraryService libraries(db.get(), &matching_store);
    auto imported = libraries.import_directory(dir);
    if (!imported)
        MESSAGE("mixed cap import failed: ", imported.error().format_message());
    REQUIRE(imported.has_value());   // 前提：告警库已提交 → 部分成功形状成立
    MESSAGE("mixed cap import: symbols=", imported->symbols, " errors=", imported->errors,
            " warnings=", imported->warnings, " failed_files=", imported->failed_files,
            " messages=", imported->messages.size());
    CHECK(imported->symbols == 1);               // 告警库提交
    CHECK(imported->errors == 1);                // 完整错误事件数
    CHECK(imported->warnings == 101);            // 完整告警事件数，不受明细上限影响
    CHECK(imported->failed_files == 1);          // 回滚的失败库文件
    CHECK_FALSE(imported->ok());
    CHECK(imported->messages.size() == 100);     // merged cap：1 错误 + 前 99 条告警
    REQUIRE_FALSE(imported->messages.empty());   // front 的非空 guard：无明细不得解引用
    CHECK(imported->messages.front().find("b9 mixed cap library rejected")
          != std::string::npos);                 // 错误明细在前
    CHECK(u04b1_count_symbols(*db, "name LIKE 'B9MixCap_%'") == 101);
    CHECK(u04b1_count_symbols(*db, "component_type = 'Unknown'") == 101);
    CHECK(u04b1_count_symbols(*db, "name = 'B9MixFailSym'") == 0);   // 拒绝库未提交
    CHECK(u04b1_imported_files(*db) == 1);       // 只有告警库的 mtime 快照
    {
        const auto snapshots = u04b1_imported_map(*db);
        int fail_snapshots = 0;
        for (const auto& [key, value] : snapshots)
        {
            (void)value;
            if (fs::path(key).filename() == "B9MixFail.kicad_sym")
                ++fail_snapshots;
        }
        CHECK(fail_snapshots == 0);   // 拒绝库没有 mtime 快照
    }
    u04b1_raw_exec(*db, "DROP TRIGGER b9_cap_mixed_reject");
}

// ------------------------------------------------------------
// 附件 2：关联阶段 BEGIN 失败必须可见，并且可以去故障重试
// 无任何 pending 步骤：唯一显式 BEGIN 就是 Phase 4 关联事务
// ------------------------------------------------------------
TEST_CASE_FIXTURE(LibraryFixture, "U04-B1 link begin failure is an import error and can retry")
{
    const core::Symbol sym = symbol();   // 真实符号行：Footprint = Pkg:Old
    const std::string symbol_id = sym.id();
    const core::Footprint fp = footprint_in("Pkg.pretty", "Old", true, true);
    const std::string source_before = read(file);
    REQUIRE(count_rows(*db, "symbol_footprint_links") == 0);

    {
        U04B1Authorizer hook(*db, &u04b1_deny_begin);
        services::ImportPipeline pipe(*db, nullptr, false, &matching_store);
        auto r = pipe | services::execute;
        MESSAGE("denied begin: errors=", r.errors.size(), " symbols=", r.symbols);
        // 无 pending 步骤：Phase 4 关联事务是唯一显式 BEGIN（隐式事务不通知 authorizer）
        REQUIRE(hook.hits.load() == 1);   // 前提：关联事务真的尝试过一次 BEGIN
        CHECK_FALSE(r.ok());             // 红：当前 begin 失败只 log，result 仍是 ok
        CHECK_FALSE(r.errors.empty());
        if (!r.errors.empty())
        {
            MESSAGE("link begin error: ", r.errors.front());
            CHECK(r.errors.front().find("link phase") != std::string::npos);
            CHECK(r.errors.front().find("BEGIN") != std::string::npos);
        }
    }   // RAII 摘钩

    // 失败这一轮关系原样、源字节与符号行都没动
    CHECK(count_rows(*db, "symbol_footprint_links") == 0);
    CHECK(u04b1_symbol_row(*db, symbol_id).footprint() == "Pkg:Old");
    CHECK(read(file) == source_before);

    // 去故障后同一未改动来源重试：唯一关系真正建立
    services::ImportPipeline retry(*db, nullptr, false, &matching_store);
    auto after = retry | services::execute;
    MESSAGE("link retry: errors=", after.errors.size());
    CHECK(after.ok());
    CHECK(count_rows(*db, "symbol_footprint_links") == 1);
    {
        auto session = db->session();
        auto linked = storage::RelationshipRepository(session).find_footprint_for_symbol(symbol_id);
        REQUIRE(linked.has_value());
        REQUIRE(linked->has_value());
        CHECK(**linked == fp.id());
    }
}

// ------------------------------------------------------------
// 附件 3：FP 事务 COMMIT 失败不能报已导入的模型数量，也不能消费快照
// ------------------------------------------------------------
TEST_CASE_FIXTURE(LibraryFixture, "U04-B1 footprint commit failure discards model counts and snapshots")
{
    auto dir = temp.path() / "b9_commit";
    write(dir / "Part.step", "STEP-data-v1");
    write(dir / "Part.kicad_mod", "(footprint \"Part\" (layer \"F.Cu\") (model \"Part.step\"))");
    const std::string fp_bytes = read(dir / "Part.kicad_mod");
    const std::string step_bytes = read(dir / "Part.step");

    // 前提：真实 parser 确实解析出这条模型引用（不是无效格式让模型路径没被执行）
    auto parsed = parser::FootprintParser::parse(dir / "Part.kicad_mod");
    if (!parsed)
        MESSAGE("footprint parse failed: ", parsed.error().format_message());
    REQUIRE(parsed.has_value());
    REQUIRE(parsed->models_3d().size() == 1);
    REQUIRE_FALSE(parsed->models_3d().front().path.empty());

    CHECK(count_rows(*db, "footprints") == 0);
    CHECK(count_rows(*db, "models_3d") == 0);
    CHECK(count_rows(*db, "footprint_model_links") == 0);
    CHECK(u04b1_imported_files(*db) == 0);

    {
        U04B1Authorizer hook(*db, &u04b1_deny_commit);
        services::ImportPipeline pipe(*db, nullptr, false, &matching_store);
        auto r = pipe | services::footprints_from{dir.string()} | services::execute;
        MESSAGE("denied commit: footprints=", r.footprints, " models=", r.models_3d,
                " errors=", r.errors.size());
        // 一个封装目录 = 一个事务：批内只有第 1109 行的 COMMIT 是显式提交
        // （deferred mtime/模型子写共用同一 session，不产生第二个控制事务）
        REQUIRE(hook.hits.load() == 1);   // 前提：封装批的 COMMIT 真的被拒过一次
        CHECK_FALSE(r.ok());             // 红：错误必须可见
        CHECK_FALSE(r.errors.empty());
        if (!r.errors.empty())
        {
            MESSAGE("fp commit error: ", r.errors.front());
            CHECK(r.errors.front().find("commit") != std::string::npos);
        }
        CHECK(r.footprints == 0);
        CHECK(r.models_3d == 0);   // 红：COMMIT 前自增的 model_ref_imported_ 被当成已导入
    }

    // 事务整体回滚：四张表 0、两个源文件字节不变
    CHECK(count_rows(*db, "footprints") == 0);
    CHECK(count_rows(*db, "models_3d") == 0);
    CHECK(count_rows(*db, "footprint_model_links") == 0);
    CHECK(u04b1_imported_files(*db) == 0);
    CHECK(read(dir / "Part.kicad_mod") == fp_bytes);
    CHECK(read(dir / "Part.step") == step_bytes);

    // 去故障后同一未改动来源重试：1 FP / 1 模型 / 1 关系 / 两个来源快照
    services::ImportPipeline retry(*db, nullptr, false, &matching_store);
    auto after = retry | services::footprints_from{dir.string()} | services::execute;
    MESSAGE("fp retry: footprints=", after.footprints, " models=", after.models_3d,
            " errors=", after.errors.size());
    CHECK(after.ok());
    CHECK(after.footprints == 1);
    CHECK(after.models_3d == 1);
    CHECK(count_rows(*db, "footprints") == 1);
    CHECK(count_rows(*db, "models_3d") == 1);
    CHECK(count_rows(*db, "footprint_model_links") == 1);
    CHECK(u04b1_imported_files(*db) == 2);
    CHECK(read(dir / "Part.kicad_mod") == fp_bytes);
    CHECK(read(dir / "Part.step") == step_bytes);
}

// ------------------------------------------------------------
// 附件 4：FP 的 model / 关系 / mtime 子写失败不能被吞掉并消费来源
// 三个 SUBCASE 各装一个真实触发器（BEFORE INSERT，路径按 SQL 字面量转义）
// ------------------------------------------------------------
TEST_CASE_FIXTURE(LibraryFixture, "U04-B1 footprint subordinate write failures roll back and retry")
{
    auto dir = temp.path() / "b9_sub";
    write(dir / "Part.step", "STEP-data");
    write(dir / "Part.kicad_mod", "(footprint \"Part\" (layer \"F.Cu\") (model \"Part.step\"))");
    const std::string fp_bytes = read(dir / "Part.kicad_mod");
    const std::string step_bytes = read(dir / "Part.step");
    const std::string fp_path = (dir / "Part.kicad_mod").string();

    // 前提：真实 parser 解析出这条模型引用
    auto parsed = parser::FootprintParser::parse(dir / "Part.kicad_mod");
    REQUIRE(parsed.has_value());
    REQUIRE(parsed->models_3d().size() == 1);

    auto scenario = [&](const std::string& trigger_name, const std::string& trigger_sql,
                        const std::string& expected_text)
    {
        u04b1_raw_exec(*db, trigger_sql);
        {
            services::ImportPipeline pipe(*db, nullptr, false, &matching_store);
            auto r = pipe | services::footprints_from{dir.string()} | services::execute;
            MESSAGE("blocked subordinate write (", trigger_name, "): footprints=", r.footprints,
                    " models=", r.models_3d, " errors=", r.errors.size());
            CHECK_FALSE(r.ok());   // 红：当前子写失败被吞掉，Result 仍是 ok
            CHECK(r.footprints == 0);
            CHECK(r.models_3d == 0);
            bool mentioned = false;
            for (const auto& message : r.errors)
                if (message.find(expected_text) != std::string::npos)
                    mentioned = true;
            CHECK(mentioned);      // 失败必须出现在 errors 里
        }
        // 失败文件的封装 / 模型 / 关系 / 两个 mtime 都不提交，源字节不变
        CHECK(count_rows(*db, "footprints") == 0);
        CHECK(count_rows(*db, "models_3d") == 0);
        CHECK(count_rows(*db, "footprint_model_links") == 0);
        CHECK(u04b1_imported_files(*db) == 0);
        CHECK(read(dir / "Part.kicad_mod") == fp_bytes);
        CHECK(read(dir / "Part.step") == step_bytes);

        // 去故障后同一未改动来源的第一次重试必须真正提交
        u04b1_raw_exec(*db, "DROP TRIGGER " + trigger_name);
        services::ImportPipeline retry(*db, nullptr, false, &matching_store);
        auto after = retry | services::footprints_from{dir.string()} | services::execute;
        MESSAGE("retry after ", trigger_name, ": footprints=", after.footprints, " models=",
                after.models_3d, " errors=", after.errors.size());
        CHECK(after.ok());
        CHECK(after.footprints == 1);
        CHECK(after.models_3d == 1);
        CHECK(count_rows(*db, "footprints") == 1);
        CHECK(count_rows(*db, "models_3d") == 1);
        CHECK(count_rows(*db, "footprint_model_links") == 1);
        CHECK(u04b1_imported_files(*db) == 2);   // 封装 + 模型两个来源
        CHECK(read(dir / "Part.kicad_mod") == fp_bytes);
        CHECK(read(dir / "Part.step") == step_bytes);
    };

    SUBCASE("the footprint mtime insert is blocked")
    {
        scenario("b9_mtime_abort",
                 "CREATE TRIGGER b9_mtime_abort BEFORE INSERT ON imported_files "
                 "WHEN NEW.file_path = "
                     + u04b1_sql_literal(fp_path)
                     + " BEGIN SELECT RAISE(ABORT, 'b9 footprint mtime blocked'); END",
                 "b9 footprint mtime blocked");
    }

    SUBCASE("the model insert is blocked")
    {
        scenario("b9_model_abort",
                 "CREATE TRIGGER b9_model_abort BEFORE INSERT ON models_3d "
                 "BEGIN SELECT RAISE(ABORT, 'b9 model insert blocked'); END",
                 "b9 model insert blocked");
    }

    SUBCASE("the model link insert is blocked")
    {
        scenario("b9_link_abort",
                 "CREATE TRIGGER b9_link_abort BEFORE INSERT ON footprint_model_links "
                 "BEGIN SELECT RAISE(ABORT, 'b9 model link blocked'); END",
                 "b9 model link blocked");
    }
}

// ------------------------------------------------------------
// C04：被拒的模型 UPDATE 必须报错，且不能消费来源快照
// ------------------------------------------------------------
TEST_CASE_FIXTURE(LibraryFixture, "U04-B1 a rejected model update is reported and does not consume its source snapshot")
{
    auto dir = temp.path() / "b9_model_update";
    write(dir / "Part.step", "STEP-data-v1");
    const std::string changed_bytes = "STEP-data-v2 (different body)";

    // 健康首导：真实 model-only 导入一行 + 一份 mtime 快照
    services::ImportPipeline first(*db, nullptr, false, &matching_store);
    auto initial = first | services::models_from{dir.string()} | services::execute;
    MESSAGE("model first import: models=", initial.models_3d, " errors=", initial.errors.size());
    REQUIRE(initial.ok());
    REQUIRE(initial.models_3d == 1);
    REQUIRE(u04b1_imported_files(*db) == 1);

    std::string model_id;
    core::Model3D before;
    {
        auto session = db->session();
        auto all = storage::Model3DRepository(session).find_all();
        REQUIRE(all.has_value());
        REQUIRE(all->size() == 1);
        before = all->front();
        model_id = before.id();
    }
    const auto snapshots_before = u04b1_imported_map(*db);
    REQUIRE(snapshots_before.size() == 1);
    const std::string step_key = u04b1_snapshot_key_for(snapshots_before, "Part.step");
    const int64_t mtime_before = snapshots_before.at(step_key);

    // 源内容改变 + mtime 推进 2 秒（不 sleep），只挡这一行的 UPDATE
    write(dir / "Part.step", changed_bytes);
    fs::last_write_time(dir / "Part.step",
                        fs::last_write_time(dir / "Part.step") + std::chrono::seconds(2));
    u04b1_raw_exec(*db,
                   "CREATE TRIGGER b9_model_update_block BEFORE UPDATE ON models_3d "
                   "WHEN NEW.id = '" + model_id +
                       "' BEGIN SELECT RAISE(ABORT, 'review model update blocked'); END");

    services::ImportPipeline second(*db, nullptr, false, &matching_store);
    auto rejected = second | services::models_from{dir.string()} | services::execute;
    MESSAGE("rejected model update: models=", rejected.models_3d, " errors=",
            rejected.errors.size());
    CHECK_FALSE(rejected.ok());        // 红：repo.update 的 Result 被忽略，入口报成功
    CHECK(rejected.models_3d == 0);    // 红：失败不能计成已导入
    CHECK_FALSE(rejected.errors.empty());
    for (const auto& message : rejected.errors)
        MESSAGE("rejected update message: ", message);
    {
        bool update_reason_visible = false;
        for (const auto& message : rejected.errors)
            if (message.find("review model update blocked") != std::string::npos)
                update_reason_visible = true;
        CHECK(update_reason_visible);   // 具体触发器文本必须可见，不是笼统失败
    }
    CHECK(rejected.failed_files == 1);   // 真实来源文件失败计入 failed_files
    CHECK(rejected.error_count == 1);
    {
        auto session = db->session();
        auto row = storage::Model3DRepository(session).find_by_id(model_id);
        REQUIRE(row.has_value());
        CHECK(row->file_path() == before.file_path());
        CHECK(row->format() == before.format());
        CHECK(row->description() == before.description());
        CHECK(row->source() == before.source());
        CHECK(storage::Model3DRepository(session).count() == 1);
    }
    // 快照完整不变（失败不能消费来源），源字节也没被宿主改写
    const auto snapshots_after = u04b1_imported_map(*db);
    u04b1_check_snapshots_equal(snapshots_before, snapshots_after);
    const std::string after_key = u04b1_snapshot_key_for(snapshots_after, "Part.step");
    CHECK(snapshots_after.at(after_key) == mtime_before);
    CHECK(read(dir / "Part.step") == changed_bytes);

    // 去故障、mtime 不再变：同一来源的第一次重试真正更新并推进快照
    u04b1_raw_exec(*db, "DROP TRIGGER b9_model_update_block");
    services::ImportPipeline retry(*db, nullptr, false, &matching_store);
    auto retried = retry | services::models_from{dir.string()} | services::execute;
    MESSAGE("model update retry: models=", retried.models_3d, " errors=",
            retried.errors.size());
    CHECK(retried.ok());
    CHECK(retried.models_3d == 1);
    CHECK(count_rows(*db, "models_3d") == 1);
    const auto snapshots_final = u04b1_imported_map(*db);
    const std::string final_key = u04b1_snapshot_key_for(snapshots_final, "Part.step");
    CHECK(snapshots_final.at(final_key) > mtime_before);
    CHECK(read(dir / "Part.step") == changed_bytes);
}

// ------------------------------------------------------------
// C05：启用库读取失败不能被当成成功导入（同步入口 + 后台信号）
// ------------------------------------------------------------
TEST_CASE_FIXTURE(LibraryFixture, "U04-B1 a failed enabled library read is not a successful import")
{
    group();   // 一条真实启用库：读取失败必须是操作级错误，不能退化成空 pipeline
    util::ConfigStore config(temp.path() / "config.json");
    api::ImportManager manager(*db, &config, &matching_store);
    const int libraries_before = count_rows(*db, "component_libraries");

    SUBCASE("the synchronous import reports the read failure")
    {
        services::ImportPipeline::Result result;
        int hits = 0;
        {
            U04B1Authorizer hook(*db, &u04b1_deny_component_libraries_read);
            result = manager.import_all({});
            hits = hook.hits.load();   // 命中数在钩子作用域内取好，摘钩后不再依赖 hook
        }   // RAII 摘钩：下面的 rows / 快照查询不再被 deny-read 波及（否则恒返回 -1）
        MESSAGE("denied enabled-library read: errors=", result.errors.size(),
                " symbols=", result.symbols, " hits=", hits,
                " seq=", manager.orchestrator()->import_seq());
        REQUIRE(hits > 0);             // 前提：启用库读取真的被拒过
        CHECK_FALSE(result.ok());      // 红：读失败后仍执行空 pipeline 并报 ok
        CHECK_FALSE(result.errors.empty());
        CHECK(result.symbols == 0);
        // 一行都没提交 → 完成信号与数据版本不能推进
        CHECK(manager.orchestrator()->import_seq() == 0);
        CHECK(count_rows(*db, "symbols") == 0);
        CHECK(u04b1_imported_files(*db) == 0);
        CHECK(count_rows(*db, "component_libraries") == libraries_before);
    }

    SUBCASE("the background import does not claim success")
    {
        // 局部日志缓冲：捕获 sink 按引用持有它们。声明在最前 → 最后销毁，
        // 且下面的收尾顺序保证 default logger 与后台线程都先不碰这块缓冲。
        std::mutex log_mutex;
        std::vector<std::string> logs;

        auto sink = std::make_shared<spdlog::sinks::callback_sink_mt>(
            [&log_mutex, &logs](const spdlog::details::log_msg& message)
            {
                // 只拷贝 payload：不执行 SQL、不断言、不把异常丢给后台线程
                try
                {
                    std::lock_guard lock(log_mutex);
                    logs.emplace_back(message.payload.data(), message.payload.size());
                }
                catch (...)
                {
                }
            });
        auto capture = std::make_shared<spdlog::logger>("b1-enabled-capture", sink);
        capture->set_level(spdlog::level::trace);
        auto previous_logger = spdlog::default_logger();   // 夹具装的 null-sink logger
        spdlog::set_default_logger(capture);

        U04B1Authorizer hook(*db, &u04b1_deny_component_libraries_read);

        // 有界等待结束；REQUIRE 早退或异常也一样按序收尾：
        // 先停后台并 join → 再摘 authorizer → 最后恢复 logger（缓冲由外层次序兜底）
        struct HooksAndLoggerCleanup
        {
            api::ImportManager& manager;
            U04B1Authorizer& hook;
            std::shared_ptr<spdlog::logger> restore;
            ~HooksAndLoggerCleanup()
            {
                manager.stop_async();
                hook.remove();
                spdlog::set_default_logger(std::move(restore));
            }
        };
        bool finished_in_time = false;
        {
            HooksAndLoggerCleanup cleanup{manager, hook, previous_logger};
            manager.start_async();
            const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
            while (manager.is_running() && std::chrono::steady_clock::now() < deadline)
                std::this_thread::sleep_for(std::chrono::milliseconds(5));
            finished_in_time = !manager.is_running();
        }   // 到这里：后台已 join、deny-read 已摘、捕获 logger 已卸下

        const int hits = hook.hits.load();   // 清理之后的读：无并发写者
        CHECK(finished_in_time);             // 有界完成，不是挂住
        REQUIRE(hits > 0);                   // 前提：启用库读取真的被拒过（不假报业务红）

        bool claimed_done = false;
        bool reported_failure = false;
        {
            std::lock_guard lock(log_mutex);
            for (const auto& line : logs)
            {
                if (line.find("Auto-import done") != std::string::npos) claimed_done = true;
                if (line.find("cannot read enabled libraries") != std::string::npos)
                    reported_failure = true;
            }
        }
        CHECK(reported_failure);   // 真实错误信息必须出现在日志里（绿）
        CHECK_FALSE(claimed_done); // 红：读失败不许输出完成
        CHECK(manager.orchestrator()->import_seq() == 0);   // 红：一行都没提交
        CHECK(count_rows(*db, "symbols") == 0);
        CHECK(u04b1_imported_files(*db) == 0);
    }
}

// ============================================================
// U04-B1 返工：同源事实 DTO、写过程状态与每批事务边界
//
// 只调用真实入口（ClassificationService 的 preview_all / apply_all /
// classify_symbol）与真实核心快照、真实 SymbolRepository；断言全部来自被测产品
// 返回的 DTO 与 DB 实际内容，不复制匹配算法、不读用户数据目录。
// ============================================================

namespace
{

/// 明细里的写状态名（B2 的稳定映射键）；明细指针由调用方先判空
std::string u04b1_write_status_name(const services::ClassificationService::Result& result)
{
    return services::ClassificationService::write_status_name(result.write_status);
}

/// 结构化依据必须是核心决策的逐字段原样复制（source/id/field/text/priority/type_id）
void u04b1_check_evidence(const classifier::Decision& decision,
                          const services::ClassificationService::Result& result)
{
    REQUIRE(result.structured_evidence.size() == decision.evidence.size());
    for (std::size_t index = 0; index < decision.evidence.size(); ++index)
    {
        CHECK(result.structured_evidence[index].source == decision.evidence[index].source);
        CHECK(result.structured_evidence[index].id == decision.evidence[index].id);
        CHECK(result.structured_evidence[index].field == decision.evidence[index].field);
        CHECK(result.structured_evidence[index].text == decision.evidence[index].text);
        CHECK(result.structured_evidence[index].priority == decision.evidence[index].priority);
        CHECK(result.structured_evidence[index].type_id == decision.evidence[index].type_id);
    }
}

}  // namespace

// ------------------------------------------------------------
// R1-01：报告里的 raw / sample / candidate / 结构化依据来自同一次读快照
// ------------------------------------------------------------
TEST_CASE_FIXTURE(LibraryFixture, "U04-B1 the report carries the same-snapshot raw type, sample and evidence")
{
    u04b1_register_types({"custom:selector"});
    u04b1_store_config(
        matching_store, matching_config,
        nlohmann::json::array({u04a_rule("b1-rich-empty-ref", "reference", "^$", "TestPoint")}),
        nlohmann::json::array(
            {u04a_exception("b1-rich-exact-value", "value", " 10kµF ", "custom:selector")}));

    U04B1Library lib(*db, matching_store, temp.path(), "RichReport");
    // 原空白与 Unicode 原样保留：不 trim、不改大小写，model 是 MPN 而不是 3D 模型
    const std::string rich = lib.insert(
        u04b1_part("U04B1RichPart", "U", std::string(" R? "), " 10kµF ", "MPN-Ω-1", "Unknown"));
    // Reference 缺失（没有这个字段）与显式空串是两回事
    const std::string missing =
        lib.insert(u04b1_part("U04B1RichNoRef", "U", std::nullopt, "v1", "m1", "Unknown"));
    const std::string empty_ref =
        lib.insert(u04b1_part("U04B1RichEmptyRef", "U", std::string(), "v2", "m2", "Unknown"));

    const core::Symbol rich_row = lib.read(rich);
    REQUIRE(rich_row.component_type_id == "Unknown");
    const classifier::Decision rich_decision =
        matching_store.current()->evaluate(classifier::MatchSample::from_symbol(rich_row));
    if (rich_decision.status != classifier::MatchStatus::Matched)
        MESSAGE("rich premise: ", classifier::match_status_name(rich_decision.status), " ",
                rich_decision.reason);
    REQUIRE(rich_decision.status == classifier::MatchStatus::Matched);
    REQUIRE(rich_decision.type_id == "custom:selector");

    const core::Symbol missing_row = lib.read(missing);
    REQUIRE_FALSE(missing_row.property("reference").has_value());
    const core::Symbol empty_row = lib.read(empty_ref);
    REQUIRE(empty_row.property("reference").has_value());
    REQUIRE(empty_row.property("reference")->empty());
    const classifier::Decision empty_decision =
        matching_store.current()->evaluate(classifier::MatchSample::from_symbol(empty_row));
    REQUIRE(empty_decision.status == classifier::MatchStatus::Matched);
    REQUIRE(empty_decision.type_id == "TestPoint");

    const int symbols_before = count_rows(*db, "symbols");
    const auto snapshots_before = u04b1_imported_map(*db);

    services::ClassificationService service(db.get(), &matching_store);
    auto preview = service.preview_all();
    if (!preview)
        MESSAGE("preview failed: ", preview.error().format_message());
    REQUIRE(preview.has_value());
    MESSAGE("rich preview: total=", preview->total, " matched=", preview->matched,
            " would_update=", preview->would_update, " unchanged=", preview->unchanged);

    CHECK(preview->total == 3);
    CHECK(preview->protected_count == 0);
    CHECK(preview->matched == 2);
    CHECK(preview->unmatched == 1);
    CHECK(preview->conflicts == 0);
    CHECK(preview->input_too_long == 0);
    CHECK(preview->evaluation_limited == 0);
    CHECK(preview->evaluation_errors == 0);
    CHECK(preview->would_update == 2);
    CHECK(preview->unchanged == 0);
    CHECK(preview->type_updated == 0);                      // 预览不写
    CHECK(preview->deleted == 0);
    CHECK(preview->rolled_back == 0);
    CHECK(preview->not_attempted == 0);
    CHECK(preview->revision == matching_store.current()->revision());

    const auto* rich_detail = u04b1_detail(*preview, rich);
    REQUIRE(rich_detail != nullptr);
    CHECK(rich_detail->raw_type_id == "Unknown");   // 仓储原值，不是展示值
    CHECK(rich_detail->sample.name == rich_row.name());
    REQUIRE(rich_detail->sample.value.has_value());
    CHECK(*rich_detail->sample.value == " 10kµF ");         // 空白与 Unicode 原样
    REQUIRE(rich_detail->sample.model.has_value());
    CHECK(*rich_detail->sample.model == "MPN-Ω-1");         // model 是 MPN
    REQUIRE(rich_detail->sample.reference.has_value());
    CHECK(*rich_detail->sample.reference == " R? ");
    CHECK(rich_detail->candidate_type_id == "custom:selector");
    CHECK(rich_detail->type_id == "custom:selector");
    CHECK_FALSE(rich_detail->is_protected);
    CHECK(rich_detail->would_update);
    CHECK(rich_detail->status == "matched");
    CHECK(rich_detail->write_status == services::ClassificationService::WriteStatus::ReadOnly);
    CHECK(u04b1_write_status_name(*rich_detail) == "read_only");
    CHECK_FALSE(rich_detail->write_reason.empty());
    u04b1_check_evidence(rich_decision, *rich_detail);
    // 旧文本摘要继续兼容：条目 id 与类型都在，但不带可能超长的字段原文
    REQUIRE(rich_detail->evidence.size() == 1);
    CHECK(rich_detail->evidence.front().find("b1-rich-exact-value") != std::string::npos);
    CHECK(rich_detail->evidence.front().find("custom:selector") != std::string::npos);
    CHECK(rich_detail->evidence.front().find(" 10kµF ") == std::string::npos);

    const auto* missing_detail = u04b1_detail(*preview, missing);
    REQUIRE(missing_detail != nullptr);
    CHECK_FALSE(missing_detail->sample.reference.has_value());   // 缺失 = 没有这个字段
    CHECK(missing_detail->status == "unmatched");
    CHECK(missing_detail->candidate_type_id.empty());
    CHECK(missing_detail->structured_evidence.empty());
    CHECK_FALSE(missing_detail->would_update);
    CHECK(missing_detail->type_id == "Unknown");

    const auto* empty_detail = u04b1_detail(*preview, empty_ref);
    REQUIRE(empty_detail != nullptr);
    REQUIRE(empty_detail->sample.reference.has_value());         // 显式空串：字段存在
    CHECK(empty_detail->sample.reference->empty());
    CHECK(empty_detail->status == "matched");
    CHECK(empty_detail->candidate_type_id == "TestPoint");
    CHECK(empty_detail->would_update);

    CHECK(count_rows(*db, "symbols") == symbols_before);
    CHECK(fix02_stored_type(*db, rich) == "Unknown");
    CHECK(fix02_stored_type(*db, missing) == "Unknown");
    CHECK(fix02_stored_type(*db, empty_ref) == "Unknown");
    u04b1_check_snapshots_equal(snapshots_before, u04b1_imported_map(*db));
}

// ------------------------------------------------------------
// R1-02：保护行与丢弃的决策都不进写计划
// ------------------------------------------------------------
TEST_CASE_FIXTURE(LibraryFixture, "U04-B1 protected rows and discarded decisions stay outside the write plan")
{
    SUBCASE("known identities are protected without a candidate or evidence")
    {
        u04b1_register_types({"custom:selector"});
        u04b1_store_config(matching_store, matching_config,
                           nlohmann::json::array({u04a_rule("b1-prot-name", "name", "^U04B1Prot",
                                                            "Resistor")}));
        U04B1Library lib(*db, matching_store, temp.path(), "ProtectedRows");
        const std::string builtin =
            lib.insert(u04b1_part("U04B1ProtBuiltin", "U", std::string("U"), "", "", "OpAmp"));
        const std::string custom = lib.insert(
            u04b1_part("U04B1ProtCustom", "U", std::string("U"), "", "", "custom:selector"));
        const std::string raw =
            lib.insert(u04b1_part("U04B1ProtRaw", "U", std::string("U"), "", "", "LegacyRawId"));

        // 前提：同一配置下核心对这些已知行也会给出 Resistor 候选 —— 服务必须保护原值
        const auto builtin_decision = matching_store.current()->evaluate(
            classifier::MatchSample::from_symbol(lib.read(builtin)));
        REQUIRE(builtin_decision.status == classifier::MatchStatus::Matched);
        REQUIRE(builtin_decision.type_id == "Resistor");

        services::ClassificationService service(db.get(), &matching_store);
        auto preview = service.preview_all();
        if (!preview)
            MESSAGE("preview failed: ", preview.error().format_message());
        REQUIRE(preview.has_value());
        MESSAGE("protected preview: total=", preview->total, " protected=", preview->protected_count,
                " matched=", preview->matched, " unmatched=", preview->unmatched);

        CHECK(preview->total == 3);
        CHECK(preview->protected_count == 3);
        CHECK(preview->matched == 0);          // 保护行不进 eligible 计数
        CHECK(preview->unmatched == 0);
        CHECK(preview->conflicts == 0);
        CHECK(preview->evaluation_limited == 0);
        CHECK(preview->would_update == 0);
        CHECK(preview->unchanged == 0);
        CHECK(preview->type_updated == 0);
        CHECK(preview->protected_count + u04b1_eligible_states(*preview) == preview->total);

        const auto check_protected = [&](const std::string& id, const std::string& expected_type)
        {
            const auto* detail = u04b1_detail(*preview, id);
            REQUIRE(detail != nullptr);
            CHECK(detail->is_protected);
            CHECK(detail->status == "protected");
            CHECK(detail->raw_type_id == expected_type);
            CHECK(detail->type_id == expected_type);       // 展示原值，不是候选
            CHECK(detail->candidate_type_id.empty());      // 保护行没有候选
            CHECK(detail->structured_evidence.empty());    // 也没有伪造的命中依据
            CHECK(detail->evidence.empty());
            CHECK_FALSE(detail->would_update);
            CHECK(detail->write_status == services::ClassificationService::WriteStatus::ReadOnly);
        };
        check_protected(builtin, "OpAmp");
        check_protected(custom, "custom:selector");
        check_protected(raw, "LegacyRawId");
        CHECK(fix02_stored_type(*db, builtin) == "OpAmp");
        CHECK(fix02_stored_type(*db, custom) == "custom:selector");
        CHECK(fix02_stored_type(*db, raw) == "LegacyRawId");

        // 单符号路径与批量同一内核：同样是 protected、同样没有候选
        auto single = service.classify_symbol(builtin);
        REQUIRE(single.has_value());
        REQUIRE(single->size() >= 1);
        CHECK(single->front().is_protected);
        CHECK(single->front().status == "protected");
        CHECK(single->front().candidate_type_id.empty());
        CHECK(single->front().type_id == "OpAmp");
        CHECK(single->front().write_status == services::ClassificationService::WriteStatus::ReadOnly);
    }

    SUBCASE("a known row with a limit-triggering value is not evaluated")
    {
        u04b1_store_config(
            matching_store, matching_config,
            nlohmann::json::array(
                {u04a_rule("b1-prot-limit-first", "value", "^a+!$", "Capacitor", 0),
                 u04a_rule("b1-prot-limit-heavy", "value", kU04B1LimitPattern, "Resistor", 100)}));
        U04B1Library lib(*db, matching_store, temp.path(), "ProtectedLimit");
        const std::string known = lib.insert(u04b1_part("U04B1ProtLimit", "U", std::string("U"),
                                                        u04b1_limit_subject(), "", "OpAmp"));

        // 前提：核心单独求值这条输入确实超限 —— 保护行却不会跑它
        const auto decision = matching_store.current()->evaluate(
            classifier::MatchSample::from_symbol(lib.read(known)));
        if (decision.status != classifier::MatchStatus::EvaluationLimit)
            MESSAGE("limit premise: ", classifier::match_status_name(decision.status));
        REQUIRE(decision.status == classifier::MatchStatus::EvaluationLimit);

        services::ClassificationService service(db.get(), &matching_store);
        auto preview = service.preview_all();
        REQUIRE(preview.has_value());
        CHECK(preview->total == 1);
        CHECK(preview->protected_count == 1);
        CHECK(preview->matched == 0);
        CHECK(preview->evaluation_limited == 0);   // 保护行不跑无意义的 regex
        CHECK(preview->would_update == 0);
        const auto* detail = u04b1_detail(*preview, known);
        REQUIRE(detail != nullptr);
        CHECK(detail->status == "protected");
        REQUIRE(detail->sample.value.has_value());
        CHECK(*detail->sample.value == u04b1_limit_subject());   // 事实原样，只是不求值
        CHECK(fix02_stored_type(*db, known) == "OpAmp");
    }

    SUBCASE("discarded decisions keep no candidate and no write")
    {
        u04b1_store_config(
            matching_store, matching_config,
            nlohmann::json::array(
                {u04a_rule("b1-disc-conflict-a", "name", "^U04B1DiscConflict$", "Resistor", 0),
                 u04a_rule("b1-disc-conflict-b", "name", "^U04B1DiscConflict$", "Capacitor", 0),
                 u04a_rule("b1-disc-toolong", "name", "^U04B1DiscTooLong$", "Capacitor"),
                 u04a_rule("b1-disc-limit-first", "value", "^a+!$", "Capacitor", 0),
                 u04a_rule("b1-disc-limit-heavy", "value", kU04B1LimitPattern, "Resistor", 100)}));

        U04B1Library lib(*db, matching_store, temp.path(), "Discarded");
        const std::string conflict =
            lib.insert(u04b1_part("U04B1DiscConflict", "U", std::string("U")));
        const std::string too_long = lib.insert(
            u04b1_part("U04B1DiscTooLong", "U", std::string("U"), std::string(5000, 'x')));
        const std::string limited = lib.insert(
            u04b1_part("U04B1DiscLimit", "U", std::string("U"), u04b1_limit_subject()));

        // 前提：三种输入在核心里的状态就是 conflict / input_too_long / evaluation_limit
        const auto conflict_decision = matching_store.current()->evaluate(
            classifier::MatchSample::from_symbol(lib.read(conflict)));
        REQUIRE(conflict_decision.status == classifier::MatchStatus::Conflict);
        const auto long_decision = matching_store.current()->evaluate(
            classifier::MatchSample::from_symbol(lib.read(too_long)));
        REQUIRE(long_decision.status == classifier::MatchStatus::InputTooLong);
        const auto limit_decision = matching_store.current()->evaluate(
            classifier::MatchSample::from_symbol(lib.read(limited)));
        REQUIRE(limit_decision.status == classifier::MatchStatus::EvaluationLimit);

        const int symbols_before = count_rows(*db, "symbols");

        services::ClassificationService service(db.get(), &matching_store);
        auto preview = service.preview_all();
        REQUIRE(preview.has_value());
        MESSAGE("discarded preview: conflicts=", preview->conflicts,
                " too_long=", preview->input_too_long, " limited=", preview->evaluation_limited);
        CHECK(preview->total == 3);
        CHECK(preview->protected_count == 0);
        CHECK(preview->matched == 0);
        CHECK(preview->conflicts == 1);
        CHECK(preview->input_too_long == 1);
        CHECK(preview->evaluation_limited == 1);
        CHECK(preview->evaluation_errors == 0);
        CHECK(preview->would_update == 0);
        CHECK(preview->unchanged == 0);
        CHECK(preview->type_updated == 0);
        CHECK(preview->protected_count + u04b1_eligible_states(*preview) == preview->total);

        const auto* conflict_detail = u04b1_detail(*preview, conflict);
        REQUIRE(conflict_detail != nullptr);
        CHECK(conflict_detail->status == "conflict");
        CHECK(conflict_detail->candidate_type_id.empty());   // 冲突不替调用方选一个
        CHECK_FALSE(conflict_detail->would_update);
        u04b1_check_evidence(conflict_decision, *conflict_detail);   // 依据本身仍原样保留

        const auto* long_detail = u04b1_detail(*preview, too_long);
        REQUIRE(long_detail != nullptr);
        CHECK(long_detail->status == "input_too_long");
        CHECK(long_detail->candidate_type_id.empty());
        CHECK(long_detail->structured_evidence.empty());
        CHECK_FALSE(long_detail->would_update);

        const auto* limit_detail = u04b1_detail(*preview, limited);
        REQUIRE(limit_detail != nullptr);
        CHECK(limit_detail->status == "evaluation_limit");
        CHECK(limit_detail->candidate_type_id.empty());
        CHECK(limit_detail->structured_evidence.empty());
        CHECK_FALSE(limit_detail->would_update);

        for (const std::string& id : {conflict, too_long, limited})
            CHECK(fix02_stored_type(*db, id) == "Unknown");   // 丢弃的决策一条都不写
        CHECK(count_rows(*db, "symbols") == symbols_before);
    }

    SUBCASE("a matched candidate equal to the stored type is unchanged and never written")
    {
        u04b1_store_config(matching_store, matching_config,
                           nlohmann::json::array({u04a_rule("b1-same-unknown", "name",
                                                            "^U04B1SameUnknown$", "Unknown")}));
        U04B1Library lib(*db, matching_store, temp.path(), "SameUnknown");
        const std::string same =
            lib.insert(u04b1_part("U04B1SameUnknown", "U", std::string("U")));

        // 前提：核心确实 Matched，候选就是字面 Unknown（等于原值）
        const auto decision = matching_store.current()->evaluate(
            classifier::MatchSample::from_symbol(lib.read(same)));
        REQUIRE(decision.status == classifier::MatchStatus::Matched);
        REQUIRE(decision.type_id == "Unknown");

        services::ClassificationService service(db.get(), &matching_store);
        auto preview = service.preview_all();
        REQUIRE(preview.has_value());
        CHECK(preview->matched == 1);
        CHECK(preview->would_update == 0);   // 候选就是原值：不排入写计划
        CHECK(preview->unchanged == 1);
        CHECK(preview->type_updated == 0);
        const auto* detail = u04b1_detail(*preview, same);
        REQUIRE(detail != nullptr);
        CHECK(detail->status == "matched");
        CHECK(detail->raw_type_id == "Unknown");
        CHECK(detail->candidate_type_id == "Unknown");
        CHECK(detail->type_id == "Unknown");
        CHECK_FALSE(detail->would_update);
        CHECK(fix02_stored_type(*db, same) == "Unknown");

        auto applied = service.apply_all({});
        REQUIRE(applied.has_value());
        REQUIRE_FALSE(applied->error.has_value());
        CHECK(applied->summary.type_updated == 0);
        CHECK(applied->summary.would_update == 0);
        CHECK(applied->summary.unchanged == 1);
        CHECK(applied->summary.rolled_back == 0);
        CHECK(applied->summary.not_attempted == 0);
        const auto* applied_detail = u04b1_detail(applied->summary, same);
        REQUIRE(applied_detail != nullptr);
        CHECK(applied_detail->write_status ==
              services::ClassificationService::WriteStatus::Unchanged);
        CHECK(u04b1_write_status_name(*applied_detail) == "unchanged");
        CHECK(fix02_stored_type(*db, same) == "Unknown");   // 不做 type 写
    }
}

// ------------------------------------------------------------
// R1-03：apply 报告真实写过程状态（提交批 / 来源变化 / CAS 跳过 / 行已删除）
// ------------------------------------------------------------
TEST_CASE_FIXTURE(LibraryFixture, "U04-B1 apply publishes the real write status of every candidate")
{
    u04b1_store_config(matching_store, matching_config,
                       nlohmann::json::array({u04a_rule("b1-ws-name", "name", "^U04B1WS",
                                                        "Resistor")}));

    SUBCASE("a committed batch publishes updated")
    {
        U04B1Library lib(*db, matching_store, temp.path(), "WriteUpdated");
        const std::string first = lib.insert(u04b1_part("U04B1WSFirst", "U", std::string("U")));
        const std::string second = lib.insert(u04b1_part("U04B1WSSecond", "U", std::string("U")));

        services::ClassificationService service(db.get(), &matching_store);
        auto applied = service.apply_all({});
        if (!applied)
            MESSAGE("apply failed: ", applied.error().format_message());
        REQUIRE(applied.has_value());
        REQUIRE_FALSE(applied->error.has_value());
        CHECK(applied->summary.type_updated == 2);
        CHECK(applied->summary.would_update == 2);
        CHECK(applied->summary.unchanged == 0);
        CHECK(applied->summary.source_changed == 0);
        CHECK(applied->summary.cas_skipped == 0);
        CHECK(applied->summary.deleted == 0);
        CHECK(applied->summary.rolled_back == 0);
        CHECK(applied->summary.not_attempted == 0);
        for (const std::string& id : {first, second})
        {
            const auto* detail = u04b1_detail(applied->summary, id);
            REQUIRE(detail != nullptr);
            CHECK(detail->status == "matched");
            CHECK(detail->candidate_type_id == "Resistor");
            CHECK(detail->write_status == services::ClassificationService::WriteStatus::Updated);
            CHECK(u04b1_write_status_name(*detail) == "updated");
            CHECK_FALSE(detail->write_reason.empty());
        }
        CHECK(fix02_stored_type(*db, first) == "Resistor");
        CHECK(fix02_stored_type(*db, second) == "Resistor");
    }

    SUBCASE("a concurrent source change is reported as source_changed")
    {
        U04B1Library lib(*db, matching_store, temp.path(), "WriteSourceRace");
        const std::string row =
            lib.insert(u04b1_part("U04B1WSSource", "U", std::string("U"), "v1", "m1"));
        const core::Symbol before = lib.read(row);
        REQUIRE(before.component_type_id == "Unknown");
        REQUIRE(before.default_value() == "v1");
        const auto decision = matching_store.current()->evaluate(
            classifier::MatchSample::from_symbol(before));
        REQUIRE(decision.status == classifier::MatchStatus::Matched);
        REQUIRE(decision.type_id == "Resistor");

        // 真实 TRACE + 独立第二连接：来源更新发生在写事务 BEGIN 期间，回调只做有界握手
        U04B1SourceRace race(*db, db->path(),
                             "UPDATE symbols SET default_value = 'v2' WHERE id = " +
                                 u04b1_sql_literal(row));
        services::ClassificationService service(db.get(), &matching_store);
        auto applied = service.apply_all({});
        race.finish_join();
        REQUIRE_FALSE(race.callback_error);
        REQUIRE(race.worker_started);
        REQUIRE(race.begin_seen);
        REQUIRE_FALSE(race.worker_timeout);
        REQUIRE_FALSE(race.handshake_timeout);
        if (!race.worker_ok)
            MESSAGE("second connection failed: ", race.worker_error);
        REQUIRE(race.worker_ok);
        if (!applied)
            MESSAGE("apply failed: ", applied.error().format_message());
        REQUIRE(applied.has_value());
        REQUIRE_FALSE(applied->error.has_value());

        CHECK(applied->summary.type_updated == 0);
        CHECK(applied->summary.source_changed == 1);
        CHECK(applied->summary.cas_skipped == 0);
        CHECK(applied->summary.deleted == 0);
        CHECK(applied->summary.would_update == 1);   // 计划事实不随后来的来源改写

        const auto* detail = u04b1_detail(applied->summary, row);
        REQUIRE(detail != nullptr);
        CHECK(detail->write_status ==
              services::ClassificationService::WriteStatus::SourceChanged);
        CHECK(u04b1_write_status_name(*detail) == "source_changed");
        // 报告保留决定时的同源事实：sample/raw/candidate 都不被后来读出的来源改写
        CHECK(detail->raw_type_id == "Unknown");
        REQUIRE(detail->sample.value.has_value());
        CHECK(*detail->sample.value == "v1");
        CHECK(detail->candidate_type_id == "Resistor");
        CHECK(detail->status == "matched");
        u04b1_check_evidence(decision, *detail);

        // DB 的来源确实变了，类型保持原值（这一批没有写）
        const core::Symbol after = lib.read(row);
        CHECK(after.default_value() == "v2");
        CHECK(after.component_type_id == "Unknown");
    }

    SUBCASE("a concurrent type change is reported as cas_skipped")
    {
        U04B1Library lib(*db, matching_store, temp.path(), "WriteCasRace");
        const std::string row = lib.insert(u04b1_part("U04B1WSCas", "U", std::string("U")));
        REQUIRE(lib.read(row).component_type_id == "Unknown");

        // 只改类型列：四个来源字段没变，CAS 的期望原值已经对不上
        U04B1SourceRace race(*db, db->path(),
                             "UPDATE symbols SET component_type = 'Capacitor' WHERE id = " +
                                 u04b1_sql_literal(row));
        services::ClassificationService service(db.get(), &matching_store);
        auto applied = service.apply_all({});
        race.finish_join();
        REQUIRE_FALSE(race.callback_error);
        REQUIRE(race.worker_started);
        REQUIRE(race.begin_seen);
        REQUIRE_FALSE(race.worker_timeout);
        REQUIRE_FALSE(race.handshake_timeout);
        if (!race.worker_ok)
            MESSAGE("second connection failed: ", race.worker_error);
        REQUIRE(race.worker_ok);
        if (!applied)
            MESSAGE("apply failed: ", applied.error().format_message());
        REQUIRE(applied.has_value());
        REQUIRE_FALSE(applied->error.has_value());

        CHECK(applied->summary.type_updated == 0);
        CHECK(applied->summary.cas_skipped == 1);
        CHECK(applied->summary.source_changed == 0);
        CHECK(applied->summary.deleted == 0);

        const auto* detail = u04b1_detail(applied->summary, row);
        REQUIRE(detail != nullptr);
        CHECK(detail->write_status == services::ClassificationService::WriteStatus::CasSkipped);
        CHECK(u04b1_write_status_name(*detail) == "cas_skipped");
        CHECK(detail->raw_type_id == "Unknown");         // 决定时的原值
        CHECK(detail->candidate_type_id == "Resistor");
        CHECK(fix02_stored_type(*db, row) == "Capacitor");   // 并发写的值保留，没有被覆盖
    }

    SUBCASE("a candidate moved to another symbol library is skipped at write time")
    {
        U04B1Library before(*db, matching_store, temp.path(), "ScopeBefore");
        U04B1Library after(*db, matching_store, temp.path(), "ScopeAfter");
        const auto row = before.insert(u04b1_part("U04B1WSMove", "U", std::string("U")));
        U04B1SourceRace race(*db, db->path(),
            "UPDATE symbols SET library_id = " + u04b1_sql_literal(after.library_id)
            + " WHERE id = " + u04b1_sql_literal(row));
        services::ClassificationService service(db.get(), &matching_store);
        auto applied = service.apply_all({}, {.library_id = before.library_id});
        race.finish_join();
        REQUIRE(race.worker_ok);
        REQUIRE(applied.has_value());
        REQUIRE_FALSE(applied->error.has_value());
        CHECK(applied->summary.type_updated == 0);
        CHECK(applied->summary.would_update == 1);
        CHECK(applied->summary.out_of_scope == 1);
        CHECK(applied->summary.results.front().write_status ==
              services::ClassificationService::WriteStatus::OutOfScope);
        CHECK(after.read(row).library_id() == after.library_id);
        CHECK(after.read(row).component_type_id == "Unknown");
    }

    SUBCASE("a concurrently deleted row is reported as deleted")
    {
        U04B1Library lib(*db, matching_store, temp.path(), "WriteDeletedRace");
        const std::string row = lib.insert(u04b1_part("U04B1WSDeleted", "U", std::string("U")));

        U04B1SourceRace race(*db, db->path(),
                             "DELETE FROM symbols WHERE id = " + u04b1_sql_literal(row));
        services::ClassificationService service(db.get(), &matching_store);
        auto applied = service.apply_all({});
        race.finish_join();
        REQUIRE_FALSE(race.callback_error);
        REQUIRE(race.worker_started);
        REQUIRE(race.begin_seen);
        REQUIRE_FALSE(race.worker_timeout);
        REQUIRE_FALSE(race.handshake_timeout);
        if (!race.worker_ok)
            MESSAGE("second connection failed: ", race.worker_error);
        REQUIRE(race.worker_ok);
        if (!applied)
            MESSAGE("apply failed: ", applied.error().format_message());
        REQUIRE(applied.has_value());
        REQUIRE_FALSE(applied->error.has_value());

        // 删除行是跳过，不是错误：整批照常提交，只是这一条不算写
        CHECK(applied->summary.type_updated == 0);
        CHECK(applied->summary.deleted == 1);
        CHECK(applied->summary.source_changed == 0);
        CHECK(applied->summary.cas_skipped == 0);
        const auto* detail = u04b1_detail(applied->summary, row);
        REQUIRE(detail != nullptr);
        CHECK(detail->write_status == services::ClassificationService::WriteStatus::Deleted);
        CHECK(u04b1_write_status_name(*detail) == "deleted");
        CHECK(u04b1_count_symbols(*db, "id = " + u04b1_sql_literal(row)) == 0);
    }
}

// ------------------------------------------------------------
// R1-04：批边界 —— 当前批失败回滚、后续批未开始、BEGIN 被拒不算回滚
// ------------------------------------------------------------
TEST_CASE_FIXTURE(LibraryFixture, "U04-B1 a failed batch rolls back its candidates and leaves the rest not attempted")
{
    u04b1_store_config(matching_store, matching_config,
                       nlohmann::json::array({u04a_rule("b1-batch-name", "name", "^U04B1Batch",
                                                        "Resistor")}));
    U04B1Library lib(*db, matching_store, temp.path(), "BatchRollback");
    std::string first;
    for (int index = 1; index <= 500; ++index)
    {
        char name[32];
        std::snprintf(name, sizeof(name), "U04B1Batch%03d", index);
        const std::string id = lib.insert(u04b1_part(name, "U", std::string("U")));
        if (index == 1)
            first = id;
    }
    // 第 501 条落在第二批：第一批失败后它必须一条都没被尝试
    const std::string late = lib.insert(u04b1_part("U04B1BatchLate", "U", std::string("U")));
    u04b1_raw_exec(*db, "CREATE TRIGGER b1_r1_batch_block BEFORE UPDATE ON symbols WHEN NEW.id = '" +
                            first + "' BEGIN SELECT RAISE(ABORT, 'b1 batch blocked'); END");

    services::ClassificationService service(db.get(), &matching_store);
    auto failed = service.apply_all({});
    REQUIRE(failed.has_value());
    REQUIRE(failed->error.has_value());
    MESSAGE("batch rollback error: ", failed->error->format_message());
    CHECK(failed->error->format_message().find("0 committed") != std::string::npos);
    CHECK(failed->summary.total == 501);
    CHECK(failed->summary.would_update == 501);
    CHECK(failed->summary.type_updated == 0);
    CHECK(failed->summary.rolled_back == 500);    // 当前失败批的全部候选
    CHECK(failed->summary.not_attempted == 1);    // 后面那一批从未开始
    CHECK(failed->summary.deleted == 0);
    CHECK(failed->summary.source_changed == 0);
    CHECK(failed->summary.cas_skipped == 0);

    // 明细上限仍是 100：能看到的候选全是 RolledBack，绝不展示 Updated
    REQUIRE(failed->summary.results.size() == 100);
    for (const auto& result : failed->summary.results)
    {
        CHECK(result.write_status == services::ClassificationService::WriteStatus::RolledBack);
        CHECK(u04b1_write_status_name(result) == "rolled_back");
        CHECK(result.would_update);
        CHECK(result.candidate_type_id == "Resistor");   // 计划事实仍然如实
    }
    CHECK(u04b1_count_symbols(*db, "component_type = 'Resistor'") == 0);   // 整批真回滚
    CHECK(fix02_stored_type(*db, first) == "Unknown");
    CHECK(fix02_stored_type(*db, late) == "Unknown");
    u04b1_raw_exec(*db, "DROP TRIGGER b1_r1_batch_block");
}

TEST_CASE_FIXTURE(LibraryFixture, "U04-B1 a refused batch transaction is not attempted instead of rolled back")
{
    u04b1_store_config(matching_store, matching_config,
                       nlohmann::json::array({u04a_rule("b1-begin-name", "name", "^U04B1Begin",
                                                        "Resistor")}));
    U04B1Library lib(*db, matching_store, temp.path(), "BeginRefused");
    const std::string first = lib.insert(u04b1_part("U04B1BeginOne", "U", std::string("U")));
    const std::string second = lib.insert(u04b1_part("U04B1BeginTwo", "U", std::string("U")));
    const std::string third = lib.insert(u04b1_part("U04B1BeginThree", "U", std::string("U")));

    services::ClassificationService service(db.get(), &matching_store);
    {
        U04B1Authorizer hook(*db, &u04b1_deny_begin);
        auto refused = service.apply_all({});
        REQUIRE(refused.has_value());
        REQUIRE(refused->error.has_value());
        MESSAGE("refused begin error: ", refused->error->format_message());
        CHECK(hook.hits.load() == 1);   // 第一批 BEGIN 被拒后立即停止，没有继续尝试
        CHECK(refused->summary.would_update == 3);
        CHECK(refused->summary.type_updated == 0);
        CHECK(refused->summary.rolled_back == 0);      // 没有事务被开启，谈不上回滚
        CHECK(refused->summary.not_attempted == 3);    // 本批与后续候选都没开始
        CHECK(refused->summary.deleted == 0);
        for (const std::string& id : {first, second, third})
        {
            const auto* detail = u04b1_detail(refused->summary, id);
            REQUIRE(detail != nullptr);
            CHECK(detail->write_status ==
                  services::ClassificationService::WriteStatus::NotAttempted);
            CHECK(u04b1_write_status_name(*detail) == "not_attempted");
            CHECK_FALSE(detail->write_reason.empty());
        }
        CHECK(u04b1_count_symbols(*db, "component_type = 'Resistor'") == 0);
    }   // RAII 摘钩

    // 去故障重试：同一条判定内核与写回路径把三条都真的写上
    auto retried = service.apply_all({});
    REQUIRE(retried.has_value());
    REQUIRE_FALSE(retried->error.has_value());
    CHECK(retried->summary.type_updated == 3);
    CHECK(retried->summary.rolled_back == 0);
    CHECK(retried->summary.not_attempted == 0);
    CHECK(fix02_stored_type(*db, first) == "Resistor");
    CHECK(fix02_stored_type(*db, second) == "Resistor");
    CHECK(fix02_stored_type(*db, third) == "Resistor");
}

// ------------------------------------------------------------
// R1-05：明细上限 100 不影响计数（预览同样汇报真实的写计划）
// ------------------------------------------------------------
TEST_CASE_FIXTURE(LibraryFixture, "U04-B1 the default detail cap keeps the full decision counts")
{
    u04b1_store_config(matching_store, matching_config,
                       nlohmann::json::array({u04a_rule("b1-cap-name", "name", "^U04B1Cap",
                                                        "Resistor")}));
    U04B1Library lib(*db, matching_store, temp.path(), "DetailCap");
    for (int index = 1; index <= 105; ++index)
    {
        char name[32];
        std::snprintf(name, sizeof(name), "U04B1Cap%03d", index);
        lib.insert(u04b1_part(name, "U", std::string("U")));
    }

    services::ClassificationService service(db.get(), &matching_store);
    auto preview = service.preview_all();
    REQUIRE(preview.has_value());
    MESSAGE("cap preview: total=", preview->total, " matched=", preview->matched,
            " results=", preview->results.size(), " would_update=", preview->would_update);
    CHECK(preview->total == 105);
    CHECK(preview->matched == 105);
    CHECK(preview->would_update == 105);
    CHECK(preview->unchanged == 0);
    CHECK(preview->type_updated == 0);          // 预览不写库
    CHECK(preview->results.size() == 100);      // 明细上限仍是 100
    for (const auto& result : preview->results)
    {
        CHECK(result.status == "matched");
        CHECK(result.would_update);
        CHECK(result.is_protected == false);
        CHECK(result.write_status == services::ClassificationService::WriteStatus::ReadOnly);
    }
    CHECK(u04b1_count_symbols(*db, "component_type = 'Resistor'") == 0);
}

// ------------------------------------------------------------
// B9-06：SAVEPOINT 局部回滚 —— 两个封装一个成功一个失败，
// 共享模型去重，失败文件无半行/无 mtime，成功文件可提交
// ------------------------------------------------------------
TEST_CASE_FIXTURE(LibraryFixture, "U04-B1 savepoint keeps a failed footprint out of the committed batch and dedups the shared model")
{
    auto dir = temp.path() / "b9_partial";
    write(dir / "shared.step", "SHARED-STEP");
    write(dir / "Good.kicad_mod",
          "(footprint \"Good\" (layer \"F.Cu\") (model \"shared.step\"))");
    write(dir / "Bad.kicad_mod",
          "(footprint \"Bad\" (layer \"F.Cu\") (model \"shared.step\"))");
    const std::string bad_bytes = read(dir / "Bad.kicad_mod");

    u04b1_raw_exec(*db,
                   "CREATE TRIGGER b9_partial_bad BEFORE INSERT ON footprints "
                   "WHEN NEW.name = 'Bad' "
                   "BEGIN SELECT RAISE(ABORT, 'b9 partial bad footprint'); END");

    services::ImportPipeline pipe(*db, nullptr, false, &matching_store);
    auto r = pipe | services::footprints_from{dir.string()} | services::execute;
    MESSAGE("partial batch: footprints=", r.footprints, " models=", r.models_3d,
            " failed_files=", r.failed_files, " error_count=", r.error_count);
    CHECK_FALSE(r.ok());
    CHECK(r.footprints == 1);        // 成功文件已提交
    CHECK(r.models_3d == 1);         // 共享模型只创建一次
    CHECK(r.failed_files == 1);      // 失败文件如实验告
    CHECK(r.error_count == 1);
    {
        auto session = db->session();
        auto good = storage::FootprintRepository(session).find_by_name("Good");
        REQUIRE(good.has_value());
        auto links = storage::RelationshipRepository(session)
                         .find_models_for_footprint(good->id());
        REQUIRE(links.has_value());
        REQUIRE(links->size() == 1);
    }
    CHECK(count_rows(*db, "footprints") == 1);            // Bad 没有半行
    CHECK(count_rows(*db, "models_3d") == 1);             // 共享模型去重
    CHECK(count_rows(*db, "footprint_model_links") == 1);
    CHECK(u04b1_imported_files(*db) == 2);                // Good + shared.step
    {
        const auto snapshots = u04b1_imported_map(*db);
        bool bad_recorded = false;
        for (const auto& [key, value] : snapshots)
        {
            (void)value;
            if (fs::path(key).filename() == "Bad.kicad_mod")
                bad_recorded = true;
        }
        CHECK_FALSE(bad_recorded);   // 失败文件没有 mtime 快照
    }
    CHECK(read(dir / "Bad.kicad_mod") == bad_bytes);

    // 去故障后同一来源重试：Bad 真正提交，共享模型不重复创建也不重复计数
    u04b1_raw_exec(*db, "DROP TRIGGER b9_partial_bad");
    services::ImportPipeline retry(*db, nullptr, false, &matching_store);
    auto after = retry | services::footprints_from{dir.string()} | services::execute;
    MESSAGE("partial retry: footprints=", after.footprints, " models=", after.models_3d,
            " errors=", after.errors.size());
    CHECK(after.ok());
    CHECK(after.footprints == 1);
    CHECK(after.models_3d == 0);     // 共享模型未变，不重复计数
    CHECK(count_rows(*db, "footprints") == 2);
    CHECK(count_rows(*db, "footprint_model_links") == 2);
    CHECK(count_rows(*db, "models_3d") == 1);
    CHECK(u04b1_imported_files(*db) == 3);
}

// ------------------------------------------------------------
// B9-07：整批 COMMIT 被拒 —— 两个文件计数 0，failed_files == 2，
// 解除故障后同源第一次重试整批提交
// ------------------------------------------------------------
TEST_CASE_FIXTURE(LibraryFixture, "U04-B1 a rejected whole-batch commit reports two failed files with zero counts")
{
    auto dir = temp.path() / "b9_commit2";
    write(dir / "Left.kicad_mod", "(footprint \"Left\" (layer \"F.Cu\"))");
    write(dir / "Right.kicad_mod", "(footprint \"Right\" (layer \"F.Cu\"))");

    {
        U04B1Authorizer hook(*db, &u04b1_deny_commit);
        services::ImportPipeline pipe(*db, nullptr, false, &matching_store);
        auto r = pipe | services::footprints_from{dir.string()} | services::execute;
        MESSAGE("two-file commit denied: footprints=", r.footprints,
                " failed_files=", r.failed_files, " error_count=", r.error_count,
                " hits=", hook.hits.load());
        REQUIRE(hook.hits.load() == 1);   // 前提：整批唯一的显式 COMMIT 真的被拒过
        CHECK_FALSE(r.ok());
        CHECK(r.footprints == 0);        // 整批回滚：一条都不能算已导入
        CHECK(r.models_3d == 0);
        CHECK(r.failed_files == 2);      // 两个没有提交的来源文件
        CHECK(r.error_count == 1);       // 一个 COMMIT 错误事件，不按文件数虚增
        CHECK_FALSE(r.errors.empty());
        if (!r.errors.empty())
            CHECK(r.errors.front().find("commit") != std::string::npos);
    }
    CHECK(count_rows(*db, "footprints") == 0);
    CHECK(u04b1_imported_files(*db) == 0);

    // 解除故障：同源第一次重试整批提交
    services::ImportPipeline retry(*db, nullptr, false, &matching_store);
    auto after = retry | services::footprints_from{dir.string()} | services::execute;
    MESSAGE("whole-batch retry: footprints=", after.footprints, " errors=", after.errors.size());
    CHECK(after.ok());
    CHECK(after.footprints == 2);
    CHECK(count_rows(*db, "footprints") == 2);
    CHECK(u04b1_imported_files(*db) == 2);
}

// ------------------------------------------------------------
// B9-08：模型扫描的 INSERT / 快照写失败 —— 错误可见、不消费 mtime、
// 同内容同 mtime 的下一次运行可重试成功
// ------------------------------------------------------------
TEST_CASE_FIXTURE(LibraryFixture, "U04-B1 a blocked model insert or snapshot write keeps the scan failure visible and retryable")
{
    auto dir = temp.path() / "b9_model_scan";
    write(dir / "Fresh.step", "STEP-fresh");
    const std::string bytes = read(dir / "Fresh.step");
    const std::string step_path = (dir / "Fresh.step").string();

    auto scenario = [&](const std::string& trigger_name, const std::string& trigger_sql,
                        const std::string& expected_text)
    {
        u04b1_raw_exec(*db, trigger_sql);
        services::ImportPipeline pipe(*db, nullptr, false, &matching_store);
        auto r = pipe | services::models_from{dir.string()} | services::execute;
        MESSAGE("blocked model scan (", trigger_name, "): models=", r.models_3d,
                " failed_files=", r.failed_files, " error_count=", r.error_count);
        CHECK_FALSE(r.ok());
        CHECK(r.models_3d == 0);         // 失败不能计成已导入
        CHECK(r.failed_files == 1);      // 真实来源文件失败
        CHECK(r.error_count == 1);
        bool mentioned = false;
        for (const auto& message : r.errors)
            if (message.find(expected_text) != std::string::npos)
                mentioned = true;
        CHECK(mentioned);                // 具体触发器文本可见
        CHECK(count_rows(*db, "models_3d") == 0);
        CHECK(u04b1_imported_files(*db) == 0);   // mtime 未被消费
        CHECK(read(dir / "Fresh.step") == bytes);

        u04b1_raw_exec(*db, "DROP TRIGGER " + trigger_name);
        services::ImportPipeline retry(*db, nullptr, false, &matching_store);
        auto after = retry | services::models_from{dir.string()} | services::execute;
        MESSAGE("model scan retry (", trigger_name, "): models=", after.models_3d,
                " errors=", after.errors.size());
        CHECK(after.ok());
        CHECK(after.models_3d == 1);
        CHECK(count_rows(*db, "models_3d") == 1);
        CHECK(u04b1_imported_files(*db) == 1);
    };

    SUBCASE("the model row insert is blocked")
    {
        scenario("b9_model_insert_block",
                 "CREATE TRIGGER b9_model_insert_block BEFORE INSERT ON models_3d "
                 "BEGIN SELECT RAISE(ABORT, 'b9 model scan insert blocked'); END",
                 "b9 model scan insert blocked");
    }

    SUBCASE("the model snapshot write is blocked")
    {
        scenario("b9_model_mtime_block",
                 "CREATE TRIGGER b9_model_mtime_block BEFORE INSERT ON imported_files "
                 "WHEN NEW.file_path = " + u04b1_sql_literal(step_path) +
                     " BEGIN SELECT RAISE(ABORT, 'b9 model snapshot blocked'); END",
                 "b9 model snapshot blocked");
    }
}

// ------------------------------------------------------------
// B9-09：SAVEPOINT 控制失败 —— 子写原因与控制错误两个真实事件都在，
// 整批终止（不假继续），failed_files 如实，去故障后同源重试可提交
// ------------------------------------------------------------
TEST_CASE_FIXTURE(LibraryFixture, "U04-B1 a savepoint control failure keeps both the write reason and the control error")
{
    auto dir = temp.path() / "b9_spctl";
    write(dir / "Solo.kicad_mod", "(footprint \"Solo\" (layer \"F.Cu\"))");
    const std::string bytes = read(dir / "Solo.kicad_mod");
    u04b1_raw_exec(*db,
                   "CREATE TRIGGER b9_spctl_block BEFORE INSERT ON footprints "
                   "WHEN NEW.name = 'Solo' "
                   "BEGIN SELECT RAISE(ABORT, 'b9 savepoint sub blocked'); END");

    {
        U04B1Authorizer hook(*db, &u04b1_deny_savepoint_rollback);
        services::ImportPipeline pipe(*db, nullptr, false, &matching_store);
        auto r = pipe | services::footprints_from{dir.string()} | services::execute;
        MESSAGE("savepoint control denied: error_count=", r.error_count,
                " failed_files=", r.failed_files, " footprints=", r.footprints,
                " hits=", hook.hits.load());
        REQUIRE(hook.hits.load() == 1);   // 前提：SAVEPOINT 的 ROLLBACK 控制真的被拒过一次；
                                          // 夹具故障未触达时在此明确失败，不假报业务红
        CHECK_FALSE(r.ok());
        CHECK(r.footprints == 0);       // 整批终止，不假继续
        CHECK(r.error_count == 2);      // 写原因 + 控制原因两个真实事件
        CHECK(r.failed_files == 1);     // 整批回滚：该文件没有提交
        bool write_reason = false;
        bool control_reason = false;
        for (const auto& message : r.errors)
        {
            if (message.find("b9 savepoint sub blocked") != std::string::npos)
                write_reason = true;
            if (message.find("footprint import rolled back") != std::string::npos)
                control_reason = true;
        }
        CHECK(write_reason);       // 原子写原因没有被控制失败挤掉
        CHECK(control_reason);     // 控制错误事件也在
    }
    CHECK(count_rows(*db, "footprints") == 0);
    CHECK(u04b1_imported_files(*db) == 0);
    CHECK(read(dir / "Solo.kicad_mod") == bytes);

    // 去故障：同源第一次重试真正提交
    u04b1_raw_exec(*db, "DROP TRIGGER b9_spctl_block");
    services::ImportPipeline retry(*db, nullptr, false, &matching_store);
    auto after = retry | services::footprints_from{dir.string()} | services::execute;
    MESSAGE("savepoint retry: footprints=", after.footprints, " errors=", after.errors.size());
    CHECK(after.ok());
    CHECK(after.footprints == 1);
    CHECK(count_rows(*db, "footprints") == 1);
    CHECK(u04b1_imported_files(*db) == 1);
}

// ------------------------------------------------------------
// B9-10：共享模型 —— 同批两个健康 FP 指向同一个真实 Shared.step。
// 批内文件次序由解析完成序决定（不是文件名序），下面所有断言只依赖最终行为。
// ------------------------------------------------------------
TEST_CASE_FIXTURE(LibraryFixture, "U04-B1 two footprints share one committed model in a single batch")
{
    auto dir = temp.path() / "b9_share_ok";
    write(dir / "Shared.step", "SHARED-STEP-OK");
    write(dir / "First.kicad_mod",
          "(footprint \"First\" (layer \"F.Cu\") (model \"Shared.step\"))");
    write(dir / "Second.kicad_mod",
          "(footprint \"Second\" (layer \"F.Cu\") (model \"Shared.step\"))");
    const std::string first_bytes = read(dir / "First.kicad_mod");
    const std::string second_bytes = read(dir / "Second.kicad_mod");
    const std::string step_bytes = read(dir / "Shared.step");

    // 前提：两个文件的真实 parser 都解析出同一条 Shared.step 引用
    for (const char* name : {"First.kicad_mod", "Second.kicad_mod"})
    {
        auto parsed = parser::FootprintParser::parse(dir / name);
        if (!parsed)
            MESSAGE(name, " parse failed: ", parsed.error().format_message());
        REQUIRE(parsed.has_value());
        REQUIRE(parsed->models_3d().size() == 1);
        REQUIRE_FALSE(parsed->models_3d().front().path.empty());
    }

    services::ImportPipeline pipe(*db, nullptr, false, &matching_store);
    auto r = pipe | services::footprints_from{dir.string()} | services::execute;
    MESSAGE("shared ok batch: footprints=", r.footprints, " models=", r.models_3d,
            " errors=", r.errors.size());
    REQUIRE(r.ok());
    CHECK(r.footprints == 2);
    CHECK(r.models_3d == 1);          // 共享模型只创建一次，无论谁先处理
    CHECK(count_rows(*db, "footprints") == 2);
    CHECK(count_rows(*db, "models_3d") == 1);
    CHECK(count_rows(*db, "footprint_model_links") == 2);
    CHECK(u04b1_imported_files(*db) == 3);   // 两个封装 + Shared.step

    // 两个 FP 都链到同一个真实模型行，模型路径就是 Shared.step
    std::string shared_model_id;
    {
        auto session = db->session();
        for (const char* name : {"First", "Second"})
        {
            auto fp = storage::FootprintRepository(session).find_by_name(name);
            REQUIRE(fp.has_value());
            auto links = storage::RelationshipRepository(session)
                             .find_models_for_footprint(fp->id());
            REQUIRE(links.has_value());
            REQUIRE(links->size() == 1);
            auto model = storage::Model3DRepository(session).find_by_id(links->front());
            REQUIRE(model.has_value());
            CHECK(fs::weakly_canonical(fs::path(model->file_path())) ==
                  fs::weakly_canonical(dir / "Shared.step"));
            if (shared_model_id.empty())
                shared_model_id = model->id();
            CHECK(model->id() == shared_model_id);
        }
    }
    // 三个来源快照各恰一份（不靠键序，按文件名计数）
    const auto snapshots = u04b1_imported_map(*db);
    CHECK(snapshots.size() == 3);
    for (const char* name : {"First.kicad_mod", "Second.kicad_mod", "Shared.step"})
    {
        int count = 0;
        for (const auto& [key, value] : snapshots)
        {
            (void)value;
            if (fs::path(key).filename() == name)
                ++count;
        }
        CHECK(count == 1);
    }
    // 首次真实提交，源字节全部不变
    CHECK(read(dir / "First.kicad_mod") == first_bytes);
    CHECK(read(dir / "Second.kicad_mod") == second_bytes);
    CHECK(read(dir / "Shared.step") == step_bytes);
}

// ------------------------------------------------------------
// B9-11：关系阶段的晚失败 —— FP 插入与模型动作都放行，只有
// footprint_model_links 的 INSERT 被真实 trigger 拒（用 footprints.name 定位）。
// 早失败（BEFORE INSERT ON footprints）不能冒充这种暂存后的晚失败。
// 批内文件次序不定：所有断言按最终行为，两种次序都必须成立。
// ------------------------------------------------------------
TEST_CASE_FIXTURE(LibraryFixture, "U04-B1 a late link rejection keeps the healthy file and the shared model")
{
    auto dir = temp.path() / "b9_share_late";
    write(dir / "Shared.step", "SHARED-STEP-LATE");
    write(dir / "Good.kicad_mod",
          "(footprint \"Good\" (layer \"F.Cu\") (model \"Shared.step\"))");
    write(dir / "LateBad.kicad_mod",
          "(footprint \"LateBad\" (layer \"F.Cu\") (model \"Shared.step\"))");
    const std::string good_bytes = read(dir / "Good.kicad_mod");
    const std::string bad_bytes = read(dir / "LateBad.kicad_mod");
    const std::string step_bytes = read(dir / "Shared.step");

    // 故障只挂在关系阶段：不拦 footprints 的 INSERT，真实 trigger 按
    // footprints.name 关联定位 LateBad 的关系行
    u04b1_raw_exec(*db,
                   "CREATE TRIGGER b9_share_late_block BEFORE INSERT ON footprint_model_links "
                   "WHEN EXISTS (SELECT 1 FROM footprints "
                   "WHERE id = NEW.footprint_id AND name = 'LateBad') "
                   "BEGIN SELECT RAISE(ABORT, 'b9 late link blocked'); END");

    services::ImportPipeline pipe(*db, nullptr, false, &matching_store);
    auto r = pipe | services::footprints_from{dir.string()} | services::execute;
    MESSAGE("late link batch: footprints=", r.footprints, " models=", r.models_3d,
            " failed_files=", r.failed_files, " error_count=", r.error_count);
    CHECK_FALSE(r.ok());
    CHECK(r.error_count == 1);
    CHECK(r.failed_files == 1);       // LateBad 所在文件没有提交
    CHECK(r.footprints == 1);         // 只有 Good 提交
    CHECK(r.models_3d == 1);          // 共享模型由成功文件真实提交（两种次序同值）
    bool link_reason = false;
    for (const auto& message : r.errors)
        if (message.find("b9 late link blocked") != std::string::npos)
            link_reason = true;
    CHECK(link_reason);               // 关系阶段的具体触发器文本必须可见

    CHECK(count_rows(*db, "footprints") == 1);            // LateBad 没有半行
    CHECK(count_rows(*db, "models_3d") == 1);             // 共享模型恰一行
    CHECK(count_rows(*db, "footprint_model_links") == 1); // 只有 Good 的关系
    CHECK(u04b1_imported_files(*db) == 2);                // Good + Shared.step
    {
        auto session = db->session();
        auto good = storage::FootprintRepository(session).find_by_name("Good");
        REQUIRE(good.has_value());
        auto bad = storage::FootprintRepository(session).find_by_name("LateBad");
        CHECK_FALSE(bad.has_value());   // 被 rollback 的 FP 不可查
        auto links = storage::RelationshipRepository(session)
                         .find_models_for_footprint(good->id());
        REQUIRE(links.has_value());
        CHECK(links->size() == 1);
    }
    // LateBad 的封装快照没有提交，Shared.step 的快照在
    {
        const auto snapshots = u04b1_imported_map(*db);
        int bad_snapshots = 0;
        int step_snapshots = 0;
        for (const auto& [key, value] : snapshots)
        {
            (void)value;
            if (fs::path(key).filename() == "LateBad.kicad_mod")
                ++bad_snapshots;
            if (fs::path(key).filename() == "Shared.step")
                ++step_snapshots;
        }
        CHECK(bad_snapshots == 0);
        CHECK(step_snapshots == 1);
    }
    CHECK(read(dir / "Good.kicad_mod") == good_bytes);
    CHECK(read(dir / "LateBad.kicad_mod") == bad_bytes);
    CHECK(read(dir / "Shared.step") == step_bytes);

    // 去故障后同一来源的第一次重试：LateBad 真正提交，共享模型不重复
    u04b1_raw_exec(*db, "DROP TRIGGER b9_share_late_block");
    services::ImportPipeline retry(*db, nullptr, false, &matching_store);
    auto after = retry | services::footprints_from{dir.string()} | services::execute;
    MESSAGE("late link retry: footprints=", after.footprints, " models=", after.models_3d,
            " errors=", after.errors.size());
    CHECK(after.ok());
    CHECK(after.footprints == 1);
    CHECK(after.models_3d == 0);      // Shared.step 未变：不重复创建也不重复计数
    CHECK(count_rows(*db, "footprints") == 2);
    CHECK(count_rows(*db, "models_3d") == 1);
    CHECK(count_rows(*db, "footprint_model_links") == 2);
    CHECK(u04b1_imported_files(*db) == 3);
}

// ------------------------------------------------------------
// B9-12 回归：新模型事务的显式 ROLLBACK 失败必须成为第二个错误事件。
// 产品已修：模型 scan 的 rollback 结果照实上报，不再 (void) 丢弃；
// 本回归锁定 insert 原因与 rollback 控制原因都必须独立可见。
// ------------------------------------------------------------
TEST_CASE_FIXTURE(LibraryFixture,
                  "U04-B1 a denied explicit model rollback is a second error and the connection recovers")
{
    auto dir = temp.path() / "b9_model_txn";
    write(dir / "Solo.step", "STEP-TXN");
    const std::string bytes = read(dir / "Solo.step");
    CHECK(count_rows(*db, "models_3d") == 0);
    CHECK(u04b1_imported_files(*db) == 0);

    u04b1_raw_exec(*db,
                   "CREATE TRIGGER b9_txn_model_block BEFORE INSERT ON models_3d "
                   "BEGIN SELECT RAISE(ABORT, 'b9 txn model insert blocked'); END");

    {
        U04B1Authorizer hook(*db, &u04b1_deny_first_rollback);
        services::ImportPipeline pipe(*db, nullptr, false, &matching_store);
        auto r = pipe | services::models_from{dir.string()} | services::execute;
        hook.remove();   // 业务调用结束后先摘钩，再做任何 DB 检查
        MESSAGE("denied explicit rollback: error_count=", r.error_count,
                " failed_files=", r.failed_files, " models=", r.models_3d,
                " rollback_hits=", hook.hits.load());
        // 前提：第一次显式 ROLLBACK 被拒（hit 1），DbSession 析构的重试被放行（hit 2）
        REQUIRE(hook.hits.load() == 2);
        CHECK_FALSE(r.ok());
        CHECK(r.models_3d == 0);
        CHECK(r.failed_files == 1);
        bool insert_reason = false;
        for (const auto& message : r.errors)
            if (message.find("b9 txn model insert blocked") != std::string::npos)
                insert_reason = true;
        CHECK(insert_reason);           // insert 原因必须可见
        bool rollback_reason = false;   // 回归：rollback 控制原因必须独立可见
        for (const auto& message : r.errors)
            if (message.find("ROLLBACK") != std::string::npos
                && message.find("not authorized") != std::string::npos)
                rollback_reason = true;
        CHECK(rollback_reason);         // 真实 DbSession 文本："ROLLBACK: not authorized"
        // 回归：显式 rollback 的控制原因不再被 (void) 丢弃，error_count == 2
        CHECK(r.error_count == 2);
        // 连接已恢复自动提交：模型与快照都没有提交，源字节不变
        CHECK(count_rows(*db, "models_3d") == 0);
        CHECK(u04b1_imported_files(*db) == 0);
        {
            auto session = db->session();
            CHECK(sqlite3_get_autocommit(session.handle()) == 1);
        }
        CHECK(read(dir / "Solo.step") == bytes);
    }

    // 去故障后同 mtime 的第一次重试真正提交
    u04b1_raw_exec(*db, "DROP TRIGGER b9_txn_model_block");
    services::ImportPipeline retry(*db, nullptr, false, &matching_store);
    auto after = retry | services::models_from{dir.string()} | services::execute;
    MESSAGE("model txn retry: models=", after.models_3d, " errors=", after.errors.size());
    CHECK(after.ok());
    CHECK(after.models_3d == 1);
    CHECK(count_rows(*db, "models_3d") == 1);
    CHECK(u04b1_imported_files(*db) == 1);
}

// ------------------------------------------------------------
// U04-B1 探针 1：未变化模型扫描的 skipped 只留在扫描内部，不得透传进旧
// Result.skipped。旧口径只有符号/封装 skipped，模型 skip 只进内部日志。
// 回归事实：execute 曾真实新增 r.skipped += scan.skipped，第二次全
// unchanged 的重扫把旧计数污染成 1（U04-B1 红）。修复后该透传已删除，
// 本测试守护旧口径不被再次破坏。
// ------------------------------------------------------------
TEST_CASE_FIXTURE(LibraryFixture, "U04-B1 unchanged model scanning keeps the legacy skipped counter")
{
    auto dir = temp.path() / "u04b1_model_skip";
    write(dir / "Model.step", "STEP-SKIP");
    const std::string bytes = read(dir / "Model.step");
    CHECK(count_rows(*db, "models_3d") == 0);
    CHECK(u04b1_imported_files(*db) == 0);

    // 第一次：真实导入 1 个模型 + 1 条来源快照
    services::ImportPipeline first(*db, nullptr, false, &matching_store);
    auto r1 = first | services::models_from{dir.string()} | services::execute;
    MESSAGE("first model scan: models=", r1.models_3d, " skipped=", r1.skipped,
            " errors=", r1.errors.size());
    REQUIRE(r1.ok());
    REQUIRE(r1.models_3d == 1);
    REQUIRE(r1.skipped == 0);
    CHECK(count_rows(*db, "models_3d") == 1);
    CHECK(u04b1_imported_files(*db) == 1);

    // 第二个新 pipeline、同文件同 mtime：整目录 unchanged，只走内部 skip 日志
    services::ImportPipeline second(*db, nullptr, false, &matching_store);
    auto r2 = second | services::models_from{dir.string()} | services::execute;
    MESSAGE("unchanged rescan: models=", r2.models_3d, " skipped=", r2.skipped,
            " error_count=", r2.error_count, " failed_files=", r2.failed_files);
    CHECK(r2.ok());
    CHECK(r2.models_3d == 0);
    CHECK(r2.error_count == 0);
    CHECK(r2.failed_files == 0);
    CHECK(r2.skipped == 0);
    // DB / 快照 / 源字节都不动
    CHECK(count_rows(*db, "models_3d") == 1);
    CHECK(u04b1_imported_files(*db) == 1);
    CHECK(read(dir / "Model.step") == bytes);
}

// ------------------------------------------------------------
// U04-B1 探针 2：封装批的外层 ROLLBACK 失败必须成为第三个错误事件。
// 链条：子写被 trigger 拒（原因 1）→ ROLLBACK TO SAVEPOINT 被拒
// （原因 2，真实文本含 "ROLLBACK TO SAVEPOINT" + "not authorized"）→
// 外层显式 ROLLBACK 被拒（原因 3）。回归事实：pipeline.cpp 曾用 (void)
// session.rollback() 把原因 3 丢弃、只报 2（U04-B1 红）；修复后三个原因
// 各一个事件。析构重试放行后连接必须恢复自动提交，且不能永久拒所有 rollback。
// ------------------------------------------------------------
TEST_CASE_FIXTURE(LibraryFixture,
                  "U04-B1 a denied outer footprint rollback preserves all three causes")
{
    auto dir = temp.path() / "u04b1_fp_outer_rollback";
    write(dir / "Solo.kicad_mod", "(footprint \"Solo\")");
    const std::string bytes = read(dir / "Solo.kicad_mod");
    CHECK(count_rows(*db, "footprints") == 0);
    CHECK(u04b1_imported_files(*db) == 0);

    u04b1_raw_exec(*db,
                   "CREATE TRIGGER u04b1_fp_child_block BEFORE INSERT ON footprints "
                   "BEGIN SELECT RAISE(ABORT, 'u04-b1 fp child insert blocked'); END");

    {
        U04B1DualDenyHook hook(*db);
        services::ImportPipeline pipe(*db, nullptr, false, &matching_store);
        auto r = pipe | services::footprints_from{dir.string()} | services::execute;
        hook.remove();   // 业务调用结束后先摘钩，再做任何 DB 检查
        MESSAGE("outer fp rollback: error_count=", r.error_count,
                " failed_files=", r.failed_files, " footprints=", r.footprints,
                " sp_hits=", hook.sp_hits.load(), " txn_hits=", hook.txn_hits.load());
        // 前提：SAVEPOINT 回滚控制被拒 1 次；第一次显式 ROLLBACK 被拒，
        // DbSession 析构重试被放行（事务已清理）
        REQUIRE(hook.sp_hits.load() == 1);
        REQUIRE(hook.txn_hits.load() == 2);
        CHECK_FALSE(r.ok());
        CHECK(r.footprints == 0);
        CHECK(r.failed_files == 1);
        bool child_reason = false;
        bool savepoint_reason = false;
        bool outer_reason = false;
        for (const auto& message : r.errors)
        {
            if (message.find("u04-b1 fp child insert blocked") != std::string::npos)
                child_reason = true;
            if (message.find("ROLLBACK TO SAVEPOINT") != std::string::npos
                && message.find("not authorized") != std::string::npos)
                savepoint_reason = true;
            // 外层原因排除 SAVEPOINT 控制：DbSession 的显式 ROLLBACK 文本
            // 是 "ROLLBACK: not authorized"，不含 "ROLLBACK TO SAVEPOINT"
            if (message.find("ROLLBACK") != std::string::npos
                && message.find("not authorized") != std::string::npos
                && message.find("ROLLBACK TO SAVEPOINT") == std::string::npos)
                outer_reason = true;
        }
        CHECK(child_reason);      // 原因 1：trigger 拒绝的子写
        CHECK(savepoint_reason);  // 原因 2：SAVEPOINT 回滚控制失败
        // 回归事实：外层真实 ROLLBACK 的控制原因曾被 (void) 丢弃、error_count
        // 只有 2（U04-B1 红）；修复后原因 3 独立成事件，error_count==3
        CHECK(outer_reason);      // 原因 3：外层显式 ROLLBACK 控制失败
        CHECK(r.error_count == 3);
        // 连接已恢复自动提交：封装与快照都没有提交，源字节不变
        CHECK(count_rows(*db, "footprints") == 0);
        CHECK(u04b1_imported_files(*db) == 0);
        {
            auto session = db->session();
            CHECK(sqlite3_get_autocommit(session.handle()) == 1);
        }
        CHECK(read(dir / "Solo.kicad_mod") == bytes);
    }

    // 不能永久拒所有 rollback：去故障后同 source/mtime 的首次重试正常提交
    u04b1_raw_exec(*db, "DROP TRIGGER u04b1_fp_child_block");
    services::ImportPipeline retry(*db, nullptr, false, &matching_store);
    auto after = retry | services::footprints_from{dir.string()} | services::execute;
    MESSAGE("fp outer retry: footprints=", after.footprints, " errors=", after.errors.size());
    CHECK(after.ok());
    CHECK(after.footprints == 1);
    CHECK(count_rows(*db, "footprints") == 1);
    CHECK(u04b1_imported_files(*db) == 1);
}

// ------------------------------------------------------------
// U04-B1 探针 3：KF 写回后的快照刷新失败，rollback 控制原因不得丢失。
// 链条：符号库事务照常提交（symbols=1，原快照走 INSERT 放行），KF 宿主
// 写回真实发生（源出现 KF 属性），之后 record_file 的第二次 upsert 走
// conflict UPDATE 才被拒（原因 1，指定 trigger 文本）。回归事实：该路径
// 曾用 (void) session.rollback() 把真实 ROLLBACK 控制原因丢弃、只报 1
// （U04-B1 红）；修复后快照原因与 ROLLBACK 控制原因各一个事件，已提交
// 的来源不算失败。
// ------------------------------------------------------------
TEST_CASE_FIXTURE(LibraryFixture, "U04-B1 post-KF snapshot rollback failure preserves both errors")
{
    REQUIRE(read(file).find("Kicad_Forge_ID") == std::string::npos);   // 前提：源起初无 KF 属性
    auto owner = group(false, false);   // 未锁定用户库：KF 写回合法
    const std::string path_literal = u04b1_sql_literal(file.string());

    u04b1_raw_exec(*db,
                   "CREATE TRIGGER u04b1_kf_snapshot_block BEFORE UPDATE ON imported_files "
                   "WHEN NEW.file_path = " + path_literal + " "
                   "BEGIN SELECT RAISE(ABORT, 'u04-b1 kf snapshot refresh blocked'); END");

    std::string kf_id;
    core::Uuid symbol_id{};
    {
        U04B1Authorizer hook(*db, &u04b1_deny_first_rollback);
        auto r = import(true, owner);   // 真实 opt-in 写回路径
        hook.remove();   // 安全先摘钩，再做任何 DB / 文件检查
        MESSAGE("post-KF snapshot: symbols=", r.symbols, " error_count=", r.error_count,
                " failed_files=", r.failed_files, " rollback_hits=", hook.hits.load());
        // 前提：patch 确实发生（源已有 KF 属性且 parser 认得出非空 ID）；
        // rollback 只拒一次，析构重试放行
        REQUIRE(hook.hits.load() == 2);
        REQUIRE(read(file).find("Kicad_Forge_ID") != std::string::npos);
        auto patched = parser::SymbolLibParser::parse(file);
        REQUIRE(patched.has_value());
        REQUIRE(patched->items.size() == 1);
        REQUIRE_FALSE(patched->items.front().Kicad_Forge_ID().empty());
        kf_id = patched->items.front().Kicad_Forge_ID();
        {
            auto session = db->session();
            auto rows = storage::SymbolRepository(session).find_all();
            REQUIRE(rows.has_value());
            REQUIRE(rows->size() == 1);
            REQUIRE(rows->front().Kicad_Forge_ID() == kf_id);
            symbol_id = rows->front().id();   // 捕获真实 DB 主键，供 force retry 比对
        }

        // 符号库已提交：原 imported 快照在 INSERT 路径放行
        CHECK(r.symbols == 1);
        CHECK(u04b1_count_symbols(*db, "name = 'R'") == 1);
        CHECK(u04b1_imported_files(*db) == 1);
        // 已提交的来源不错误计为未提交
        CHECK(r.failed_files == 0);
        bool snapshot_reason = false;
        bool rollback_reason = false;
        for (const auto& message : r.errors)
        {
            if (message.find("u04-b1 kf snapshot refresh blocked") != std::string::npos)
                snapshot_reason = true;
            if (message.find("ROLLBACK") != std::string::npos
                && message.find("not authorized") != std::string::npos)
                rollback_reason = true;
        }
        CHECK(snapshot_reason);   // 原因 1：快照刷新被拒
        // 回归事实：record_file 的 (void) rollback 曾丢弃控制原因、error_count
        // 只有 1（U04-B1 红）；修复后原因 2 独立成事件，error_count==2
        CHECK(rollback_reason);   // 原因 2：该路径真实 ROLLBACK 控制失败
        CHECK(r.error_count == 2);
        {
            auto session = db->session();
            CHECK(sqlite3_get_autocommit(session.handle()) == 1);
        }
    }

    // 不能永久拒 rollback，也不假称源未改：去 trigger 后 force 重导第一次正常，
    // UUID / 文件字节 / 快照行数都不增
    u04b1_raw_exec(*db, "DROP TRIGGER u04b1_kf_snapshot_block");
    const std::string patched_bytes = read(file);
    services::ImportPipeline retry(*db, nullptr, false, &matching_store, /*force_reimport=*/true);
    auto after = retry | services::symbols_from{file.parent_path().string(), owner}
               | services::execute;
    MESSAGE("post-KF force retry: symbols=", after.symbols, " errors=", after.errors.size());
    CHECK(after.ok());
    {
        auto session = db->session();
        auto rows = storage::SymbolRepository(session).find_all();
        REQUIRE(rows.has_value());
        REQUIRE(rows->size() == 1);
        CHECK(rows->front().id() == symbol_id);           // UUID 稳定：重导不换主键
        CHECK(rows->front().Kicad_Forge_ID() == kf_id);   // KF ID 同时保持
    }
    CHECK(u04b1_count_symbols(*db, "name = 'R'") == 1);
    CHECK(u04b1_imported_files(*db) == 1);
    CHECK(read(file) == patched_bytes);   // 已写回的 KF patch 不被重导破坏
}

TEST_CASE_FIXTURE(LibraryFixture,
                  "U04-B2 staged: matching failures keep Unknown and are recorded as warnings")
{
    if (!audit_python_available())
    {
        WARN("python not available — staged import test skipped");
        return;
    }

    auto exercise = [&](MatchStatus expected_status, const nlohmann::json& rules,
                        const std::string& value, const std::string& mpn)
    {
        // 第一条 name 规则本身可命中；完整样本的异常必须作废该候选。
        core::Symbol name_only;
        name_only.set_name("STUB_C934");
        const auto first_rule = u04a_snapshot(u04a_config(nlohmann::json::array({rules.front()})));
        REQUIRE(first_rule->evaluate(MatchSample::from_symbol(name_only)).status
                == MatchStatus::Matched);
        REQUIRE(matching_store.save(u04a_config(rules), 0).has_value());
        REQUIRE(matching_store.acquire_business_snapshot().has_value());

        core::Symbol expected;
        expected.set_name("STUB_C934");
        expected.set_default_value(value);
        expected.set_mpn(mpn);
        expected.set_property("reference", "U");
        const auto decision = matching_store.current()->evaluate(MatchSample::from_symbol(expected));
        REQUIRE(decision.status == expected_status);
        REQUIRE(decision.type_id.empty());
        REQUIRE_FALSE(decision.reason.empty());
        if (expected_status == MatchStatus::Conflict)
            REQUIRE(decision.evidence.size() == 2);
        else
            REQUIRE(decision.evidence.empty());

        std::string script = LCSC01_STUB_PLUGIN_PY;
        const std::string fp_needle = "(property \"Footprint\" \"old:fp\")";
        REQUIRE(count_occurrences(script, fp_needle) == 1);
        const std::string properties = fp_needle + " (property \"Value\" \"" + value
                                       + "\") (property \"MPN\" \"" + mpn + "\")";
        script.replace(script.find(fp_needle), fp_needle.size(), properties);
        REQUIRE(count_occurrences(script, "%s") == 2);
        REQUIRE(count_occurrences(script, "% (name, base)") == 1);

        const auto root = temp.path() / "u04b2warnings";
        const auto sym_dir = root / "symbols";
        const auto fp_dir = root / "footprints";
        fs::create_directories(sym_dir);
        fs::create_directories(fp_dir);
        const auto package_id = lcsc01_register_package(
            *db, "U04B2Warnings", sym_dir.string(), fp_dir.string());
        const auto scan = temp.path() / "plugins_u04b2warnings";
        write(scan / "stub" / "manifest.json", STUB_PLUGIN_MANIFEST);
        write(scan / "stub" / "plugin.py", script);
        plugin::PluginManager manager({scan});
        manager.discover();
        api::StagedImporter importer(*db, manager, &matching_store);

        const auto request = lcsc01_request(package_id, "C934", "u04b2-warning-first");
        auto result = importer.run(request);
        if (!result)
            MESSAGE("staged warning import failed: ", result.error().format_message());
        REQUIRE(result.has_value());
        CHECK(result->value("ok", false));
        CHECK_FALSE(result->value("noop", false));
        REQUIRE(result->contains("warnings"));
        REQUIRE((*result)["warnings"].is_array());
        REQUIRE_FALSE((*result)["warnings"].empty());
        bool warning_has_status_and_reason = false;
        for (const auto& warning : (*result)["warnings"])
        {
            REQUIRE(warning.is_string());
            const auto message = warning.get<std::string>();
            if (message.find(classifier::match_status_name(expected_status)) != std::string::npos
                && message.find(decision.reason) != std::string::npos)
                warning_has_status_and_reason = true;
        }
        CHECK(warning_has_status_and_reason);

        const std::string symbol_id = result->value("symbol_id", std::string(""));
        const std::string footprint_id = result->value("footprint_id", std::string(""));
        REQUIRE_FALSE(symbol_id.empty());
        REQUIRE_FALSE(footprint_id.empty());
        const auto symbol_file = sym_dir / "LCSC.kicad_sym";
        const auto footprint_file = fp_dir / "LCSC.pretty" / "STUBFP.kicad_mod";
        REQUIRE(fs::exists(symbol_file));
        REQUIRE(fs::exists(footprint_file));
        const std::string symbol_bytes = read(symbol_file);
        const std::string footprint_bytes = read(footprint_file);
        CHECK(symbol_bytes.find(value) != std::string::npos);
        CHECK(symbol_bytes.find(mpn) != std::string::npos);
        std::string symbol_library_id;
        auto check_symbol = [&]
        {
            auto session = db->session();
            auto library = storage::LibraryRepository(session).find_by_source_key(
                storage::existing_source_key(symbol_file));
            REQUIRE(library.has_value());
            CHECK(library->component_library_id == package_id);
            auto row = storage::SymbolRepository(session).find_by_id(symbol_id);
            REQUIRE(row.has_value());
            CHECK(row->library_id() == library->id);
            if (symbol_library_id.empty())
                symbol_library_id = library->id;
            CHECK(row->library_id() == symbol_library_id);
            CHECK(row->name() == "STUB_C934");
            CHECK(row->default_value() == value);
            CHECK(row->mpn() == mpn);
            CHECK(row->component_type_id == "Unknown");
            const auto reference = row->property("reference");
            REQUIRE(reference.has_value());
            CHECK(*reference == "U");
            CHECK(row->footprint() == "LCSC:STUBFP");
            auto link = storage::RelationshipRepository(session).find_footprint_for_symbol(symbol_id);
            REQUIRE(link.has_value());
            REQUIRE(link->has_value());
            CHECK(**link == footprint_id);
            REQUIRE(storage::FootprintRepository(session).find_by_id(footprint_id).has_value());
        };
        check_symbol();
        REQUIRE(count_rows(*db, "symbol_footprint_links") == 1);
        REQUIRE(count_rows(*db, "import_sources") == 1);
        REQUIRE(count_rows(*db, "import_operations") == 1);
        CHECK(audit_scalar_text(*db,
                               "SELECT target_library_id FROM import_sources "
                               "WHERE external_id = 'C934'") == symbol_library_id);
        CHECK(audit_scalar_text(*db,
                               "SELECT symbol_id FROM import_sources "
                               "WHERE external_id = 'C934'") == symbol_id);
        const std::string source_digest = audit_scalar_text(
            *db, "SELECT content_digest FROM import_sources WHERE external_id = 'C934'");
        REQUIRE_FALSE(source_digest.empty());
        const std::string operation_digest = audit_scalar_text(
            *db, "SELECT request_digest FROM import_operations WHERE id = 'u04b2-warning-first'");
        REQUIRE_FALSE(operation_digest.empty());
        const std::string recorded_json = audit_scalar_text(
            *db, "SELECT result_json FROM import_operations WHERE id = 'u04b2-warning-first'");
        REQUIRE_FALSE(recorded_json.empty());
        CHECK(nlohmann::json::parse(recorded_json) == *result);
        const int libraries_before = count_rows(*db, "libraries");
        const int symbols_before = count_rows(*db, "symbols");
        const int footprints_before = count_rows(*db, "footprints");
        REQUIRE(libraries_before >= 0);
        REQUIRE(symbols_before >= 0);
        REQUIRE(footprints_before >= 0);

        write(scan / "stub" / "plugin.py",
              "raise RuntimeError(\"warning replay must not run the plugin\")\n");
        auto replay = importer.run(request);
        if (!replay)
            MESSAGE("staged warning replay failed: ", replay.error().format_message());
        REQUIRE(replay.has_value());
        CHECK(replay->value("replayed", false));
        nlohmann::json replay_core = *replay;
        replay_core.erase("replayed");
        CHECK(replay_core == *result);
        CHECK(read(symbol_file) == symbol_bytes);
        CHECK(read(footprint_file) == footprint_bytes);
        check_symbol();
        CHECK(count_rows(*db, "libraries") == libraries_before);
        CHECK(count_rows(*db, "symbols") == symbols_before);
        CHECK(count_rows(*db, "footprints") == footprints_before);
        CHECK(count_rows(*db, "symbol_footprint_links") == 1);
        CHECK(count_rows(*db, "import_sources") == 1);
        CHECK(count_rows(*db, "import_operations") == 1);
        CHECK(audit_scalar_text(*db,
                               "SELECT content_digest FROM import_sources "
                               "WHERE external_id = 'C934'") == source_digest);
        CHECK(audit_scalar_text(*db,
                               "SELECT request_digest FROM import_operations "
                               "WHERE id = 'u04b2-warning-first'") == operation_digest);
        CHECK(audit_scalar_text(*db,
                               "SELECT result_json FROM import_operations "
                               "WHERE id = 'u04b2-warning-first'") == recorded_json);
    };

    SUBCASE("conflict")
    {
        exercise(MatchStatus::Conflict,
                 nlohmann::json::array({
                     u04a_rule("u04b2-conflict-first", "name", "^STUB_C934$", "Resistor", 0),
                     u04a_rule("u04b2-conflict-second", "name", "^STUB_C934$", "Capacitor", 0)}),
                 "U04S_VALUE_v1", "U04S_MPN_v1");
    }
    SUBCASE("input-too-long")
    {
        exercise(MatchStatus::InputTooLong,
                 nlohmann::json::array({
                     u04a_rule("u04b2-long-name", "name", "^STUB_C934$", "Capacitor")}),
                 std::string(classifier::kMaxSourceFieldBytes + 1, 'a'), "U04S_MPN_v1");
    }
    SUBCASE("evaluation-limit")
    {
        exercise(MatchStatus::EvaluationLimit,
                 nlohmann::json::array({
                     u04a_rule("u04b2-limit-name", "name", "^STUB_C934$", "Capacitor", 0),
                     u04a_rule("u04b2-limit-model", "model",
                               "(*NO_AUTO_POSSESS)(*NO_START_OPT)^(a+)+$", "Resistor", 100)}),
                 "U04S_VALUE_v1", std::string(30, 'a') + "!");
    }
    SUBCASE("evaluation-error")
    {
        exercise(MatchStatus::EvaluationError,
                 nlohmann::json::array({
                     u04a_rule("u04b2-error-name", "name", "^STUB_C934$", "Capacitor", 0),
                     u04a_rule("u04b2-error-model", "model",
                               "(*NO_START_OPT)(?(DEFINE)(?<A>(?&B)|a)(?<B>(?&A)|b))(?&A)",
                               "Resistor", 100)}),
                 "U04S_VALUE_v1", "x");
    }
}

TEST_CASE_FIXTURE(LibraryFixture,
                  "U04-B2 staged: unchanged source is not reclassified after rules change")
{
    if (!audit_python_available())
    {
        WARN("python not available — staged import test skipped");
        return;
    }

    auto& registry = core::TypeRegistry::instance();
    registry.bind_component_types_path((temp.path() / "component_types.json").string());
    auto added = registry.add_component_type_persistent(
        core::TypeEntry{"", "U04B2Noop", "", ""});
    REQUIRE(added.has_value());
    const std::string custom = *added;
    REQUIRE(matching_store.save(u04a_config(nlohmann::json::array()), 0).has_value());

    const auto root = temp.path() / "u04b2noop";
    const auto sym_dir = root / "symbols";
    const auto fp_dir = root / "footprints";
    fs::create_directories(sym_dir);
    fs::create_directories(fp_dir);
    const auto package_id = lcsc01_register_package(
        *db, "U04B2Noop", sym_dir.string(), fp_dir.string());
    const auto scan = temp.path() / "plugins_u04b2noop";
    write(scan / "stub" / "manifest.json", STUB_PLUGIN_MANIFEST);
    write(scan / "stub" / "plugin.py", LCSC01_STUB_PLUGIN_PY);
    plugin::PluginManager manager({scan});
    manager.discover();
    api::StagedImporter importer(*db, manager, &matching_store);

    auto first = importer.run(lcsc01_request(package_id, "C935", "u04b2-noop-first"));
    if (!first)
        MESSAGE("first staged no-op import failed: ", first.error().format_message());
    REQUIRE(first.has_value());
    CHECK(first->value("ok", false));
    CHECK_FALSE(first->value("noop", false));
    REQUIRE(first->contains("warnings"));
    REQUIRE((*first)["warnings"].is_array());
    CHECK((*first)["warnings"].empty());
    const std::string symbol_id = first->value("symbol_id", std::string(""));
    const std::string footprint_id = first->value("footprint_id", std::string(""));
    REQUIRE_FALSE(symbol_id.empty());
    REQUIRE_FALSE(footprint_id.empty());
    const auto symbol_file = sym_dir / "LCSC.kicad_sym";
    const auto footprint_file = fp_dir / "LCSC.pretty" / "STUBFP.kicad_mod";
    REQUIRE(fs::exists(symbol_file));
    REQUIRE(fs::exists(footprint_file));
    const std::string symbol_bytes = read(symbol_file);
    const std::string footprint_bytes = read(footprint_file);
    std::optional<core::Symbol> original;
    std::string symbol_library_id;
    {
        auto session = db->session();
        auto row = storage::SymbolRepository(session).find_by_id(symbol_id);
        REQUIRE(row.has_value());
        original = *row;
        REQUIRE(original->component_type_id == "Unknown");
        auto library = storage::LibraryRepository(session).find_by_source_key(
            storage::existing_source_key(symbol_file));
        REQUIRE(library.has_value());
        CHECK(library->component_library_id == package_id);
        symbol_library_id = library->id;
        CHECK(original->library_id() == symbol_library_id);
        auto link = storage::RelationshipRepository(session).find_footprint_for_symbol(symbol_id);
        REQUIRE(link.has_value());
        REQUIRE(link->has_value());
        CHECK(**link == footprint_id);
    }
    REQUIRE(count_rows(*db, "symbol_footprint_links") == 1);
    REQUIRE(count_rows(*db, "import_sources") == 1);
    REQUIRE(count_rows(*db, "import_operations") == 1);
    const std::string source_digest = audit_scalar_text(
        *db, "SELECT content_digest FROM import_sources WHERE external_id = 'C935'");
    REQUIRE_FALSE(source_digest.empty());
    const std::string first_json = audit_scalar_text(
        *db, "SELECT result_json FROM import_operations WHERE id = 'u04b2-noop-first'");
    REQUIRE_FALSE(first_json.empty());
    CHECK(nlohmann::json::parse(first_json) == *first);
    const int libraries_before = count_rows(*db, "libraries");
    const int symbols_before = count_rows(*db, "symbols");
    const int footprints_before = count_rows(*db, "footprints");

    const auto revision = matching_store.current()->revision();
    REQUIRE(revision == 1);
    auto installed = matching_store.save(
        u04a_config(nlohmann::json::array({
                        u04a_rule("u04b2-noop-name", "name", "^STUB_C935$", custom)}),
                    nlohmann::json::array(), revision),
        revision);
    if (!installed)
        MESSAGE("no-op rule install failed: ", installed.error().format_message());
    REQUIRE(installed.has_value());
    CHECK(*installed == 2);
    const auto decision = matching_store.current()->evaluate(MatchSample::from_symbol(*original));
    REQUIRE(decision.status == MatchStatus::Matched);
    REQUIRE(decision.type_id == custom);

    // 来源产物完全相同，新 operation 只能记 no-op；规则改变不重分类。
    auto second = importer.run(lcsc01_request(package_id, "C935", "u04b2-noop-second"));
    if (!second)
        MESSAGE("second staged no-op import failed: ", second.error().format_message());
    REQUIRE(second.has_value());
    CHECK(second->value("ok", false));
    CHECK(second->value("noop", false));
    CHECK_FALSE(second->value("replayed", false));
    CHECK(second->value("symbol_id", std::string("")) == symbol_id);
    CHECK(second->value("footprint_id", std::string("")) == footprint_id);
    REQUIRE(second->contains("warnings"));
    REQUIRE((*second)["warnings"].is_array());
    CHECK((*second)["warnings"].empty());
    CHECK(read(symbol_file) == symbol_bytes);
    CHECK(read(footprint_file) == footprint_bytes);
    {
        auto session = db->session();
        auto row = storage::SymbolRepository(session).find_by_id(symbol_id);
        REQUIRE(row.has_value());
        CHECK(row->id() == original->id());
        CHECK(row->component_type_id == "Unknown");
        CHECK(row->library_id() == symbol_library_id);
        CHECK(row->name() == original->name());
        CHECK(row->default_value() == original->default_value());
        CHECK(row->mpn() == original->mpn());
        CHECK(row->property("reference") == original->property("reference"));
        CHECK(row->footprint() == original->footprint());
        auto link = storage::RelationshipRepository(session).find_footprint_for_symbol(symbol_id);
        REQUIRE(link.has_value());
        REQUIRE(link->has_value());
        CHECK(**link == footprint_id);
    }
    CHECK(count_rows(*db, "libraries") == libraries_before);
    CHECK(count_rows(*db, "symbols") == symbols_before);
    CHECK(count_rows(*db, "footprints") == footprints_before);
    CHECK(count_rows(*db, "symbol_footprint_links") == 1);
    CHECK(count_rows(*db, "import_sources") == 1);
    CHECK(count_rows(*db, "import_operations") == 2);
    CHECK(audit_scalar_text(*db,
                           "SELECT content_digest FROM import_sources "
                           "WHERE external_id = 'C935'") == source_digest);
    CHECK(audit_scalar_text(*db,
                           "SELECT target_library_id FROM import_sources "
                           "WHERE external_id = 'C935'") == symbol_library_id);
    CHECK(audit_scalar_text(*db,
                           "SELECT symbol_id FROM import_sources "
                           "WHERE external_id = 'C935'") == symbol_id);
    CHECK(audit_scalar_text(*db,
                           "SELECT result_json FROM import_operations "
                           "WHERE id = 'u04b2-noop-first'") == first_json);
    const std::string second_json = audit_scalar_text(
        *db, "SELECT result_json FROM import_operations WHERE id = 'u04b2-noop-second'");
    REQUIRE_FALSE(second_json.empty());
    CHECK(nlohmann::json::parse(second_json) == *second);
}

namespace
{
// 逐列保留真实仓储行（包括 SQL NULL），供只读/仅类型写回的持久化断言使用。
nlohmann::json u04b2_api_row(storage::Database& db, const std::string& id)
{
    auto session = db.session();
    sqlite3_stmt* raw = nullptr;
    const int prepared = sqlite3_prepare_v2(
        session.handle(), "SELECT * FROM symbols WHERE id = ?1", -1, &raw, nullptr);
    U04B1Stmt stmt(raw, &sqlite3_finalize);
    REQUIRE(prepared == SQLITE_OK);
    REQUIRE(stmt != nullptr);
    REQUIRE(sqlite3_bind_text(stmt.get(), 1, id.c_str(), -1, SQLITE_TRANSIENT) == SQLITE_OK);
    REQUIRE(sqlite3_step(stmt.get()) == SQLITE_ROW);
    auto out = nlohmann::json::object();
    for (int column = 0; column < sqlite3_column_count(stmt.get()); ++column)
    {
        const char* name = sqlite3_column_name(stmt.get(), column);
        if (sqlite3_column_type(stmt.get(), column) == SQLITE_NULL)
            out[name] = nullptr;
        else
        {
            const auto* text = sqlite3_column_text(stmt.get(), column);
            out[name] = std::string(reinterpret_cast<const char*>(text),
                                    sqlite3_column_bytes(stmt.get(), column));
        }
    }
    return out;
}

void u04b2_api_error(const nlohmann::json& result)
{
    REQUIRE(result.is_object());
    REQUIRE(result.contains("ok"));
    CHECK(result.at("ok") == false);
    REQUIRE(result.contains("error"));
    REQUIRE(result.at("error").is_string());
    CHECK_FALSE(result.at("error").get<std::string>().empty());
}

const nlohmann::json* u04b2_api_detail(const nlohmann::json& report, const std::string& id)
{
    REQUIRE(report.contains("details"));
    REQUIRE(report.at("details").is_array());
    for (const auto& detail : report.at("details"))
        if (detail.value("symbol_id", std::string()) == id)
            return &detail;
    return nullptr;
}
}  // namespace

TEST_CASE_FIXTURE(LibraryFixture, "U04-B2 API GET exposes healthy first-bad and last-valid config state")
{
    api::TypeMatchingContext context(*db, matching_store, matching_config.string());
    const std::string healthy_bytes = read(matching_config);
    const auto healthy = api::type_matching_get(context);
    REQUIRE(healthy.value("ok", false));
    CHECK(healthy.at("has_snapshot") == true);
    CHECK(healthy.at("load_error") == "");
    CHECK(healthy.at("revision") == 0);
    CHECK(healthy.at("rules") == nlohmann::json::parse(healthy_bytes).at("rules"));

    SUBCASE("first bad load has no published config")
    {
        classifier::TypeMatchingStore fresh;
        const auto path = temp.path() / "first_bad_matching.json";
        write(path, "{ first load is broken");
        REQUIRE_FALSE(fresh.load(path.string()).has_value());
        api::TypeMatchingContext first_bad(*db, fresh, path.string());
        const auto result = api::type_matching_get(first_bad);
        CHECK(result.at("ok") == false);
        CHECK(result.at("has_snapshot") == false);
        REQUIRE(result.at("load_error").is_string());
        CHECK_FALSE(result.at("load_error").get<std::string>().empty());
        CHECK_FALSE(result.contains("rules"));
        CHECK_FALSE(result.contains("revision"));
        CHECK(read(path) == "{ first load is broken");
    }
    SUBCASE("failed load exposes the last valid config with an error")
    {
        write(matching_config, "{ saved config is broken");
        REQUIRE_FALSE(matching_store.load(matching_config.string()).has_value());
        const auto result = api::type_matching_get(context);
        CHECK(result.at("ok") == false);
        CHECK(result.at("has_snapshot") == true);
        CHECK(result.at("revision") == healthy.at("revision"));
        CHECK(result.at("rules") == healthy.at("rules"));
        CHECK(result.at("exceptions") == healthy.at("exceptions"));
        CHECK_FALSE(result.at("load_error").get<std::string>().empty());
        CHECK(read(matching_config) == "{ saved config is broken");
    }
    CHECK(count_rows(*db, "symbols") == 0);
}

TEST_CASE_FIXTURE(LibraryFixture, "U04-B2 API save validates requests and persists config without classifying rows")
{
    U04B1Library lib(*db, matching_store, temp.path(), "ApiSave");
    const std::string id = lib.insert(u04b1_part("API_SAVE", "U", std::string(" R? "),
                                               " 10k ", "MPN-1"));
    const auto row_before = u04b2_api_row(*db, id);
    const auto snapshots_before = u04b1_imported_map(*db);
    const std::string source_before = read(lib.target);
    const std::string bytes_before = read(matching_config);
    const auto config = nlohmann::json::parse(u04a_config(nlohmann::json::array({
        u04a_rule("api-save-name", "name", "^API_SAVE$", "Resistor")})));
    api::TypeMatchingContext context(*db, matching_store, matching_config.string());
    const auto valid = nlohmann::json{{"config", config}, {"expected_revision", 0}};

    auto rejects_without_writing = [&](const nlohmann::json& request)
    {
        const auto result = api::type_matching_save(context, request);
        u04b2_api_error(result);
        CHECK(read(matching_config) == bytes_before);
        CHECK(matching_store.current()->revision() == 0);
        CHECK(u04b2_api_row(*db, id) == row_before);
    };
    for (const auto& root : nlohmann::json::array({nullptr, true, 4, "text", nlohmann::json::array()}))
        rejects_without_writing(root);
    rejects_without_writing(nlohmann::json::object());
    rejects_without_writing({{"config", config}});
    rejects_without_writing({{"expected_revision", 0}});
    auto unknown_key = valid;
    unknown_key["path"] = (temp.path() / "unapproved.json").string();
    rejects_without_writing(unknown_key);
    for (const auto& bad_revision : nlohmann::json::array(
             {-1, 0.5, true, classifier::kMaxSafeRevision + 1, nullptr, "0"}))
    {
        auto request = valid;
        request["expected_revision"] = bad_revision;
        rejects_without_writing(request);
    }
    auto stale = valid;
    stale["expected_revision"] = 1;
    rejects_without_writing(stale);
    for (const auto& bad_config : nlohmann::json::array(
             {nullptr, true, "{}", nlohmann::json::array()}))
    {
        auto request = valid;
        request["config"] = bad_config;
        rejects_without_writing(request);
    }
    for (const auto& invalid_rule : nlohmann::json::array({
             u04a_rule("api-bad-regex", "name", "(", "Resistor"),
             u04a_rule("api-bad-type", "name", "^API_SAVE$", "custom:not-registered")}))
    {
        auto request = valid;
        request["config"]["rules"] = nlohmann::json::array({invalid_rule});
        rejects_without_writing(request);
    }
    auto bad_config_revision = valid;
    bad_config_revision["config"]["revision"] = 1;
    rejects_without_writing(bad_config_revision);

    for (const auto* text : {"{", "[]", "null", "true", "1"})
        CHECK_FALSE(api::type_matching_parse_request_body(text).has_value());
    auto parsed = api::type_matching_parse_request_body(valid.dump());
    REQUIRE(parsed.has_value());
    const auto saved = api::type_matching_save(context, *parsed);
    REQUIRE(saved.value("ok", false));
    CHECK(saved.at("revision") == 1);
    CHECK(read(matching_config) != bytes_before);
    CHECK(nlohmann::json::parse(read(matching_config)).at("revision") == 1);
    const auto decision = matching_store.current()->evaluate(MatchSample::from_symbol(lib.read(id)));
    REQUIRE(decision.status == MatchStatus::Matched);
    CHECK(decision.type_id == "Resistor");
    CHECK(u04b2_api_row(*db, id) == row_before);
    CHECK(read(lib.target) == source_before);
    u04b1_check_snapshots_equal(snapshots_before, u04b1_imported_map(*db));
    const std::string saved_bytes = read(matching_config);
    u04b2_api_error(api::type_matching_save(context, valid));
    CHECK(read(matching_config) == saved_bytes);
    CHECK(u04b2_api_row(*db, id) == row_before);
}

TEST_CASE_FIXTURE(LibraryFixture, "U04-B2 API reload uses only its configured path and recovers a first bad load")
{
    classifier::TypeMatchingStore fresh;
    const auto configured = temp.path() / "reload" / "configured.json";
    const auto other = temp.path() / "reload" / "other.json";
    write(configured, "{ configured load is broken");
    const std::string good = u04a_config(nlohmann::json::array({
        u04a_rule("api-reloaded", "name", "^RESTORED$", "Resistor")}),
        nlohmann::json::array(), 9);
    write(other, good);
    api::TypeMatchingContext context(*db, fresh, configured.string());
    const auto first = api::type_matching_reload(context, nlohmann::json::object());
    u04b2_api_error(first);
    CHECK(first.at("has_snapshot") == false);
    CHECK_FALSE(first.at("load_error").get<std::string>().empty());
    for (const auto& body : nlohmann::json::array({
             nullptr, false, nlohmann::json::array(),
             nlohmann::json{{"path", other.string()}}, nlohmann::json{{"config", nlohmann::json::object()}}}))
    {
        u04b2_api_error(api::type_matching_reload(context, body));
        CHECK_FALSE(fresh.has_snapshot());
        CHECK(read(configured) == "{ configured load is broken");
        CHECK(read(other) == good);
    }
    write(configured, good);
    const auto restored = api::type_matching_reload(context, nlohmann::json::object());
    REQUIRE(restored.value("ok", false));
    CHECK(restored.at("has_snapshot") == true);
    CHECK(restored.at("load_error") == "");
    CHECK(restored.at("revision") == 9);
    CHECK(fresh.path() == configured.string());
    MatchSample sample;
    sample.name = "RESTORED";
    const auto decision = fresh.current()->evaluate(sample);
    REQUIRE(decision.status == MatchStatus::Matched);
    CHECK(decision.type_id == "Resistor");
    CHECK(read(configured) == good);
    CHECK(read(other) == good);
    CHECK(count_rows(*db, "symbols") == 0);
}

TEST_CASE_FIXTURE(LibraryFixture, "U04-B2 API sample preview preserves optional fields and drafts stay pure")
{
    u04b1_register_types({"custom:api-sample"});
    const auto draft = nlohmann::json::parse(u04a_config(
        nlohmann::json::array({u04a_rule("api-empty-reference", "reference", "^$", "TestPoint")}),
        nlohmann::json::array({u04a_exception("api-exact-value", "value", " 10kµF ",
                                             "custom:api-sample")})));
    write(matching_config, draft.dump());
    REQUIRE(matching_store.load(matching_config.string()).has_value());
    U04B1Library lib(*db, matching_store, temp.path(), "ApiSample");
    const std::string id = lib.insert(u04b1_part("API_DB_ROW", "R", std::string()));
    const auto row_before = u04b2_api_row(*db, id);
    const std::string file_before = read(lib.target);
    const std::string config_before = read(matching_config);
    const auto snapshots_before = u04b1_imported_map(*db);
    api::TypeMatchingContext context(*db, matching_store, matching_config.string());

    const auto empty = api::type_matching_preview(context, {{"sample", nlohmann::json::object()}});
    REQUIRE(empty.value("ok", false));
    CHECK(empty.at("mode") == "sample");
    CHECK(empty.at("source") == "saved");
    CHECK(empty.at("sample") == nlohmann::json::object());
    CHECK(empty.at("status") == "unmatched");
    CHECK_FALSE(empty.contains("summary"));
    CHECK_FALSE(empty.contains("details"));
    const auto explicit_empty = api::type_matching_preview(context, {{"sample", {{"reference", ""}}}});
    REQUIRE(explicit_empty.value("ok", false));
    CHECK(explicit_empty.at("status") == "matched");
    CHECK(explicit_empty.at("type_id") == "TestPoint");
    CHECK(explicit_empty.at("sample").at("reference") == "");
    REQUIRE(explicit_empty.at("structured_evidence").size() == 1);
    CHECK(explicit_empty.at("structured_evidence").front().at("text") == "");
    CHECK(explicit_empty.at("structured_evidence").front().at("field") == "reference");
    const auto exact = api::type_matching_preview(context, {{"sample", {{"value", " 10kµF "}}}});
    REQUIRE(exact.value("ok", false));
    CHECK(exact.at("status") == "matched");
    CHECK(exact.at("type_id") == "custom:api-sample");
    CHECK(exact.at("sample").at("value") == " 10kµF ");
    CHECK(exact.at("structured_evidence") == nlohmann::json::array({
        nlohmann::json{{"source", "exception"}, {"id", "api-exact-value"},
                       {"field", "value"}, {"text", " 10kµF "}, {"priority", 0},
                       {"type_id", "custom:api-sample"}}}));
    const auto trimmed = api::type_matching_preview(context, {{"sample", {{"value", "10kµF"}}}});
    REQUIRE(trimmed.value("ok", false));
    CHECK(trimmed.at("status") == "unmatched");
    for (const auto* field : {"name", "value", "model", "reference", "description", "keywords"})
        for (const auto& invalid : nlohmann::json::array({nullptr, 7, false}))
            u04b2_api_error(api::type_matching_preview(context,
                {{"sample", nlohmann::json{{field, invalid}}}}));
    for (const auto& invalid : nlohmann::json::array({nullptr, 7, nlohmann::json::array()}))
        u04b2_api_error(api::type_matching_preview(context, {{"sample", invalid}}));
    u04b2_api_error(api::type_matching_preview(context, {{"sample", {{"unexpected", "R"}}}}));
    CHECK(read(matching_config) == config_before);
    CHECK(u04b2_api_row(*db, id) == row_before);

    const std::string bad = "{ saved matching config is broken";
    write(matching_config, bad);
    REQUIRE_FALSE(matching_store.load(matching_config.string()).has_value());
    u04b2_api_error(api::type_matching_preview(context, {{"sample", nlohmann::json::object()}}));
    u04b2_api_error(api::type_matching_preview(context, nlohmann::json::object()));
    u04b2_api_error(api::type_matching_preview(context, {{"config", draft}}));
    const auto diagnostic = api::type_matching_preview(context,
        {{"config", draft}, {"sample", {{"value", " 10kµF "}}}});
    REQUIRE(diagnostic.value("ok", false));
    CHECK(diagnostic.at("mode") == "sample");
    CHECK(diagnostic.at("source") == "draft");
    CHECK(diagnostic.at("saved_healthy") == false);
    CHECK_FALSE(diagnostic.at("load_error").get<std::string>().empty());
    CHECK(diagnostic.at("status") == "matched");
    CHECK(diagnostic.at("type_id") == "custom:api-sample");
    CHECK(diagnostic.at("structured_evidence") == exact.at("structured_evidence"));
    CHECK(read(matching_config) == bad);
    CHECK(u04b2_api_row(*db, id) == row_before);
    CHECK(read(lib.target) == file_before);
    u04b1_check_snapshots_equal(snapshots_before, u04b1_imported_map(*db));
}

TEST_CASE_FIXTURE(LibraryFixture, "Classification retries the entire cursor scan after a revision change")
{
    U04B1Library lib(*db, matching_store, temp.path(), "CursorRevision");
    std::vector<std::string> ids;
    for (int i = 0; i < 520; ++i)
    {
        char name[32];
        std::snprintf(name, sizeof(name), "Cursor_%03d", i);
        ids.push_back(lib.insert(u04b1_part(name, "R", std::string("R"))));
    }
    const auto initial_revision = db->data_version();
    U04B1SourceRace race(*db, db->path(),
        "BEGIN; UPDATE symbols SET name = 'Z_Renamed' WHERE id = " + u04b1_sql_literal(ids[0])
        + "; DELETE FROM symbols WHERE id = " + u04b1_sql_literal(ids[1])
        + "; UPDATE symbols SET component_type = 'Capacitor' WHERE id = " + u04b1_sql_literal(ids[2])
        + "; INSERT INTO symbols(id,library_id,name,lib_id,properties_json)"
          " VALUES('cursor-new'," + u04b1_sql_literal(lib.library_id)
        + ",'A_New','A_New','{\"reference\":\"R\"}'); COMMIT;",
        U04B1SourceRace::TracePoint::AfterReadPage);

    services::ClassificationService service(db.get(), &matching_store);
    auto preview = service.preview_all({}, 100, {.library_id = lib.library_id});
    race.finish_join();
    REQUIRE_FALSE(race.handshake_timeout);
    REQUIRE(race.worker_ok);
    REQUIRE(preview.has_value());
    CHECK(preview->data_revision > initial_revision);
    CHECK(preview->total == 520);
    CHECK(preview->matched == 519);
    CHECK(preview->protected_count == 1);
    REQUIRE(preview->results.size() == 100);
    CHECK(preview->results.front().symbol_id == "cursor-new");
    CHECK(preview->results[1].symbol_id == ids[2]);
    CHECK(preview->results[1].is_protected);
    CHECK(!u04b1_detail(*preview, ids[0]));
    CHECK(!u04b1_detail(*preview, ids[1]));
}

TEST_CASE_FIXTURE(LibraryFixture, "Classification checks registered UUID scopes and reports the committed revision")
{
    U04B1Library first(*db, matching_store, temp.path() / "a", "SameName");
    U04B1Library second(*db, matching_store, temp.path() / "b", "SameName");
    U04B1Library empty(*db, matching_store, temp.path() / "c", "Empty");
    const auto a = first.insert(u04b1_part("SamePart", "R", std::string("R")));
    const auto b = second.insert(u04b1_part("SamePart", "R", std::string("R")));
    const auto protected_id = first.insert(u04b1_part("Existing", "R", std::string("R"),
                                                     "v", "m", "LegacyType"));
    const auto package = [&](const std::string& lib_id) {
        auto session = db->session();
        auto found = storage::LibraryRepository(session).find_all();
        REQUIRE(found.has_value());
        for (const auto& lib : *found)
            if (lib.id == lib_id) return lib.component_library_id;
        return std::string{};
    };
    const auto first_package = package(first.library_id);
    const auto second_package = package(second.library_id);
    REQUIRE_FALSE(first_package.empty());
    REQUIRE(first_package != second_package);
    api::TypeMatchingContext context(*db, matching_store, matching_config.string());
    const auto preview = api::type_matching_preview(context, {{"component_library_id", first_package}});
    REQUIRE(preview.value("ok", false));
    CHECK(preview.at("summary").at("total") == 2);
    CHECK(preview.at("summary").at("protected_count") == 1);
    CHECK(preview.at("data_revision") == db->data_version());
    CHECK(api::type_matching_preview(context, {{"library_id", empty.library_id}})
              .at("summary").at("total") == 0);
    CHECK(api::type_matching_preview(context, nlohmann::json::object()).at("summary").at("total") == 3);
    for (const auto& invalid : nlohmann::json::array({"", "unknown", nullptr, 12}))
        u04b2_api_error(api::type_matching_classify(context, {{"library_id", invalid}}));
    u04b2_api_error(api::type_matching_preview(context,
        {{"library_id", first.library_id}, {"component_library_id", second_package}}));
    u04b2_api_error(api::type_matching_preview(context,
        {{"library_id", first.library_id}, {"sample", nlohmann::json::object()}}));
    const auto applied = api::type_matching_apply(context, {{"expected_revision", 0},
        {"library_id", first.library_id}, {"component_library_id", first_package}});
    REQUIRE(applied.value("ok", false));
    CHECK(applied.at("summary").at("type_updated") == 1);
    CHECK(applied.at("instance_id") == storage::Database::instance_id());
    CHECK(applied.at("data_revision") == db->data_version());
    CHECK(first.read(a).component_type_id == "Resistor");
    CHECK(second.read(b).component_type_id == "Unknown");
    CHECK(first.read(protected_id).component_type_id == "LegacyType");
}

TEST_CASE_FIXTURE(LibraryFixture, "U04-B2 API database preview reports full counts and caps only its details")
{
    u04b1_register_types({"custom:api-kept", "custom:api-rich"});
    u04b1_store_config(matching_store, matching_config,
        nlohmann::json::array({u04a_rule("api-preview-name", "name", "^API_MATCH", "Resistor", 17)}),
        nlohmann::json::array({u04a_exception("api-preview-exact", "value", " 10kµF ",
                                             "custom:api-rich")}));
    U04B1Library lib(*db, matching_store, temp.path(), "ApiPreview");
    const std::string builtin = lib.insert(u04b1_part(
        "API_000_Builtin", "U", std::string("U"), "v", "m", "Capacitor"));
    const std::string custom = lib.insert(u04b1_part(
        "API_001_Custom", "U", std::string("U"), "v", "m", "custom:api-kept"));
    const std::string legacy = lib.insert(u04b1_part(
        "API_002_Legacy", "U", std::string("U"), "v", "m", "LegacyApiType"));
    const std::string rich = lib.insert(u04b1_part(
        "API_003_Rich", "U", std::string(" R? "), " 10kµF ", "MPN-Ω-1"));
    const std::string unmatched = lib.insert(u04b1_part(
        "API_004_Unmatched", "R", std::nullopt, "other", "other"));
    std::vector<std::string> matched_ids;
    for (int index = 1; index <= 105; ++index)
    {
        char name[32];
        std::snprintf(name, sizeof(name), "API_MATCH_%03d", index);
        matched_ids.push_back(lib.insert(u04b1_part(name, "U", std::string("U"))));
    }
    const auto rich_before = u04b2_api_row(*db, rich);
    const auto first_before = u04b2_api_row(*db, matched_ids.front());
    const std::string config_before = read(matching_config);
    const std::string file_before = read(lib.target);
    const auto snapshots_before = u04b1_imported_map(*db);
    api::TypeMatchingContext context(*db, matching_store, matching_config.string());
    const auto report = api::type_matching_preview(context, nlohmann::json::object());
    REQUIRE(report.value("ok", false));
    CHECK(report.at("mode") == "database");
    CHECK(report.at("source") == "saved");
    const nlohmann::json expected_summary{
        {"total", 110}, {"revision", 0}, {"protected_count", 3}, {"matched", 106},
        {"unmatched", 1}, {"conflicts", 0}, {"input_too_long", 0},
        {"evaluation_limited", 0}, {"evaluation_errors", 0}, {"would_update", 106},
        {"unchanged", 0}, {"type_updated", 0}, {"source_changed", 0}, {"cas_skipped", 0},
        {"deleted", 0}, {"out_of_scope", 0}, {"rolled_back", 0}, {"not_attempted", 0}};
    CHECK(report.at("summary") == expected_summary);
    REQUIRE(report.at("details").size() == 100);
    for (const auto& id : {builtin, custom, legacy})
    {
        const auto* detail = u04b2_api_detail(report, id);
        REQUIRE(detail != nullptr);
        CHECK(detail->at("status") == "protected");
        CHECK(detail->at("is_protected") == true);
        CHECK(detail->at("would_update") == false);
        CHECK(detail->at("candidate_type_id") == "");
        CHECK(detail->at("raw_type_id") == lib.read(id).component_type_id);
        CHECK(detail->at("write_status") == "read_only");
    }
    const auto* rich_detail = u04b2_api_detail(report, rich);
    REQUIRE(rich_detail != nullptr);
    CHECK(rich_detail->at("raw_type_id") == "Unknown");
    CHECK(rich_detail->at("sample") == nlohmann::json({
        {"name", "API_003_Rich"}, {"reference", " R? "},
        {"value", " 10kµF "}, {"model", "MPN-Ω-1"}, {"description", ""}}));
    CHECK(rich_detail->at("type_id") == "custom:api-rich");
    CHECK(rich_detail->at("candidate_type_id") == "custom:api-rich");
    CHECK(rich_detail->at("would_update") == true);
    CHECK(rich_detail->at("structured_evidence") == nlohmann::json::array({
        nlohmann::json{{"source", "exception"}, {"id", "api-preview-exact"},
                       {"field", "value"}, {"text", " 10kµF "}, {"priority", 0},
                       {"type_id", "custom:api-rich"}}}));
    const auto* rule_detail = u04b2_api_detail(report, matched_ids.front());
    REQUIRE(rule_detail != nullptr);
    CHECK(rule_detail->at("structured_evidence") == nlohmann::json::array({
        nlohmann::json{{"source", "rule"}, {"id", "api-preview-name"},
                       {"field", "name"}, {"text", "API_MATCH_001"}, {"priority", 17},
                       {"type_id", "Resistor"}}}));
    const auto* unmatched_detail = u04b2_api_detail(report, unmatched);
    REQUIRE(unmatched_detail != nullptr);
    CHECK(unmatched_detail->at("status") == "unmatched");
    CHECK_FALSE(unmatched_detail->at("sample").contains("reference"));
    for (const auto& detail : report.at("details"))
    {
        CHECK(detail.at("write_status") == "read_only");
        REQUIRE(detail.at("write_reason").is_string());
        CHECK_FALSE(detail.at("write_reason").get<std::string>().empty());
    }

    auto draft = nlohmann::json::parse(config_before);
    draft["revision"] = 23;
    draft["rules"].front()["type_id"] = "Capacitor";
    const auto drafted = api::type_matching_preview(context, {{"config", draft}});
    REQUIRE(drafted.value("ok", false));
    CHECK(drafted.at("source") == "draft");
    CHECK(drafted.at("summary").at("revision") == 23);
    CHECK(drafted.at("summary").at("matched") == 106);
    CHECK(drafted.at("summary").at("would_update") == 106);
    CHECK(drafted.at("summary").at("type_updated") == 0);
    const auto* drafted_rule = u04b2_api_detail(drafted, matched_ids.front());
    REQUIRE(drafted_rule != nullptr);
    CHECK(drafted_rule->at("candidate_type_id") == "Capacitor");
    CHECK(read(matching_config) == config_before);
    CHECK(matching_store.current()->revision() == 0);
    CHECK(u04b2_api_row(*db, rich) == rich_before);
    CHECK(u04b2_api_row(*db, matched_ids.front()) == first_before);
    CHECK(u04b1_count_symbols(*db, "component_type = 'Unknown'") == 107);
    CHECK(read(lib.target) == file_before);
    u04b1_check_snapshots_equal(snapshots_before, u04b1_imported_map(*db));
}

TEST_CASE_FIXTURE(LibraryFixture, "U04-B2 API apply uses saved revision and changes only eligible type columns")
{
    u04b1_register_types({"custom:api-kept", "custom:api-target"});
    u04b1_store_config(matching_store, matching_config,
        nlohmann::json::array({u04a_rule("api-apply-name", "name", "^API_APPLY", "custom:api-target")}));
    U04B1Library lib(*db, matching_store, temp.path(), "ApiApply");
    const std::vector<std::string> original_types{
        "Resistor", "custom:api-kept", "LegacyApiKept", "Unknown", ""};
    std::vector<std::string> ids;
    std::vector<nlohmann::json> rows_before;
    for (std::size_t index = 0; index < original_types.size(); ++index)
    {
        auto part = u04b1_part("API_APPLY_" + std::to_string(index), "Q", std::string(" U? "),
                              " raw value ", "MPN-Ω", original_types[index]);
        part.set_footprint("Pkg:Preserved");
        part.set_property("value_range", "preserved range");
        part.set_property("source_marker", "verbatim");
        ids.push_back(lib.insert(part));
        rows_before.push_back(u04b2_api_row(*db, ids.back()));
    }
    const auto snapshots_before = u04b1_imported_map(*db);
    const std::string file_before = read(lib.target);
    const std::string config_before = read(matching_config);
    api::TypeMatchingContext context(*db, matching_store, matching_config.string());
    const auto revision = matching_store.current()->revision();

    for (const auto& request : nlohmann::json::array({
             nlohmann::json::object(), nlohmann::json{{"expected_revision", revision + 1}},
             nlohmann::json{{"expected_revision", revision},
                            {"config", nlohmann::json::parse(config_before)}},
             nlohmann::json{{"expected_revision", revision}, {"sample", nlohmann::json::object()}}}))
    {
        u04b2_api_error(api::type_matching_apply(context, request));
        for (std::size_t index = 0; index < ids.size(); ++index)
            CHECK(u04b2_api_row(*db, ids[index]) == rows_before[index]);
    }

    bool legacy_api = false;
    SUBCASE("saved apply") {}
    SUBCASE("legacy classify") { legacy_api = true; }
    const auto report = legacy_api ? api::type_matching_classify(context)
                                   : api::type_matching_apply(context, {{"expected_revision", revision}});
    REQUIRE(report.value("ok", false));
    CHECK(report.at("source") == "saved");
    CHECK(report.at("summary").at("revision") == revision);
    CHECK(report.at("summary").at("total") == 5);
    CHECK(report.at("summary").at("protected_count") == 3);
    CHECK(report.at("summary").at("matched") == 2);
    CHECK(report.at("summary").at("would_update") == 2);
    CHECK(report.at("summary").at("type_updated") == 2);
    for (std::size_t index = 0; index < ids.size(); ++index)
    {
        auto after = u04b2_api_row(*db, ids[index]);
        auto before = rows_before[index];
        CHECK(after.at("component_type") == (index < 3 ? original_types[index] : "custom:api-target"));
        after.erase("component_type");
        before.erase("component_type");
        CHECK(after == before);
        const auto* detail = u04b2_api_detail(report, ids[index]);
        REQUIRE(detail != nullptr);
        CHECK(detail->at("raw_type_id") == original_types[index]);
        CHECK(detail->at("sample").at("reference") == " U? ");
        CHECK(detail->at("sample").at("value") == " raw value ");
        CHECK(detail->at("sample").at("model") == "MPN-Ω");
        CHECK(detail->at("write_status") == (index < 3 ? "not_eligible" : "updated"));
        CHECK(detail->at("is_protected") == (index < 3));
        CHECK(detail->at("would_update") == (index >= 3));
    }
    if (legacy_api)
    {
        CHECK(report.at("total") == 5);
        CHECK(report.at("matched") == 2);
        CHECK(report.at("type_updated") == 2);
        CHECK(report.at("results") == report.at("details"));
        for (const auto& result : report.at("results"))
            for (const auto* key : {"name", "type_id", "type"})
                CHECK(result.contains(key));
    }
    CHECK(read(matching_config) == config_before);
    CHECK(read(lib.target) == file_before);
    u04b1_check_snapshots_equal(snapshots_before, u04b1_imported_map(*db));
}

TEST_CASE_FIXTURE(LibraryFixture, "U04-B2 API apply and legacy classify retain a real partial batch report")
{
    u04b1_store_config(matching_store, matching_config,
        nlohmann::json::array({u04a_rule("api-partial-name", "name", "^API_PARTIAL_", "Resistor")}));
    U04B1Library lib(*db, matching_store, temp.path(), "ApiPartial");
    std::vector<std::string> ids;
    for (int index = 1; index <= 1001; ++index)
    {
        char name[32];
        std::snprintf(name, sizeof(name), "API_PARTIAL_%04d", index);
        ids.push_back(lib.insert(u04b1_part(name, "U", std::string(" U? "), " raw ", "MPN-1")));
    }
    REQUIRE(ids.size() == 1001);
    const auto first_before = u04b2_api_row(*db, ids.front());
    const auto failed_before = u04b2_api_row(*db, ids[500]);
    const auto last_before = u04b2_api_row(*db, ids.back());
    const std::string config_before = read(matching_config);
    const std::string file_before = read(lib.target);
    const auto snapshots_before = u04b1_imported_map(*db);
    u04b1_raw_exec(*db,
        "CREATE TRIGGER api_partial_block BEFORE UPDATE ON symbols WHEN NEW.id = "
        + u04b1_sql_literal(ids[500])
        + " BEGIN SELECT RAISE(ABORT, 'api partial second batch blocked'); END");
    api::TypeMatchingContext context(*db, matching_store, matching_config.string());
    bool legacy_api = false;
    SUBCASE("saved apply") {}
    SUBCASE("legacy classify") { legacy_api = true; }
    const auto report = legacy_api ? api::type_matching_classify(context)
        : api::type_matching_apply(context, {{"expected_revision", matching_store.current()->revision()}});
    u04b2_api_error(report);
    CHECK(report.at("error").get<std::string>().find("500 committed") != std::string::npos);
    CHECK(report.at("error").get<std::string>().find("api partial second batch blocked") != std::string::npos);
    CHECK(report.at("source") == "saved");
    const nlohmann::json expected_summary{
        {"total", 1001}, {"revision", 0}, {"protected_count", 0}, {"matched", 1001},
        {"unmatched", 0}, {"conflicts", 0}, {"input_too_long", 0},
        {"evaluation_limited", 0}, {"evaluation_errors", 0}, {"would_update", 1001},
        {"unchanged", 0}, {"type_updated", 500}, {"source_changed", 0}, {"cas_skipped", 0},
        {"deleted", 0}, {"out_of_scope", 0}, {"rolled_back", 500}, {"not_attempted", 1}};
    CHECK(report.at("summary") == expected_summary);
    REQUIRE(report.at("details").size() == 100);
    for (const auto& detail : report.at("details"))
    {
        CHECK(detail.at("status") == "matched");
        CHECK(detail.at("raw_type_id") == "Unknown");
        CHECK(detail.at("candidate_type_id") == "Resistor");
        CHECK(detail.at("would_update") == true);
        CHECK(detail.at("write_status") == "updated");
        CHECK_FALSE(detail.at("write_reason").get<std::string>().empty());
    }
    if (legacy_api)
    {
        CHECK(report.at("total") == 1001);
        CHECK(report.at("matched") == 1001);
        CHECK(report.at("type_updated") == 500);
        CHECK(report.at("results") == report.at("details"));
        for (const auto& result : report.at("results"))
            for (const auto* key : {"name", "type_id", "type"})
                CHECK(result.contains(key));
    }
    CHECK(u04b1_count_symbols(*db, "component_type = 'Resistor'") == 500);
    CHECK(u04b1_count_symbols(*db, "component_type = 'Unknown'") == 501);
    CHECK(fix02_stored_type(*db, ids.front()) == "Resistor");
    CHECK(fix02_stored_type(*db, ids[500]) == "Unknown");
    CHECK(fix02_stored_type(*db, ids.back()) == "Unknown");
    auto first_after = u04b2_api_row(*db, ids.front());
    auto first_source_before = first_before;
    first_after.erase("component_type");
    first_source_before.erase("component_type");
    CHECK(first_after == first_source_before);
    CHECK(u04b2_api_row(*db, ids[500]) == failed_before);
    CHECK(u04b2_api_row(*db, ids.back()) == last_before);
    CHECK(read(matching_config) == config_before);
    CHECK(read(lib.target) == file_before);
    u04b1_check_snapshots_equal(snapshots_before, u04b1_imported_map(*db));
    u04b1_raw_exec(*db, "DROP TRIGGER api_partial_block");
}

TEST_CASE_FIXTURE(LibraryFixture, "Classification details include library_id and component_library_id across preview, apply, classify, and single-symbol read")
{
    u04b1_store_config(matching_store, matching_config,
        nlohmann::json::array({u04a_rule("scope-meta-rule", "name", "^META_MATCH_", "Resistor")}));
    U04B1Library lib(*db, matching_store, temp.path(), "MetaLib");
    const std::string matched_id = lib.insert(u04b1_part("META_MATCH_1", "R", std::string("R?"), "10k", "MPN-1"));
    const std::string unmatched_id = lib.insert(u04b1_part("META_OTHER_1", "U", std::string("U?"), "X", "MPN-2"));
    const std::string protected_id = lib.insert(u04b1_part("META_KNOWN_1", "C", std::string("C?"), "1uF", "MPN-3", "Capacitor"));

    std::string expected_pkg_id;
    {
        auto session = db->session();
        auto libs = storage::LibraryRepository(session).find_all();
        REQUIRE(libs.has_value());
        auto it = std::find_if(libs->begin(), libs->end(),
            [&](const auto& item) { return item.id == lib.library_id; });
        REQUIRE(it != libs->end());
        expected_pkg_id = it->component_library_id;
    }

    services::ClassificationService service(db.get(), &matching_store);
    auto single = service.classify_symbol(unmatched_id);
    REQUIRE(single.has_value());
    REQUIRE(single->size() == 1);
    CHECK((*single)[0].library_id == lib.library_id);
    CHECK((*single)[0].component_library_id == expected_pkg_id);

    api::TypeMatchingContext context(*db, matching_store, matching_config.string());
    const auto preview = api::type_matching_preview(context, {{"library_id", lib.library_id}});
    REQUIRE(preview.value("ok", false));
    for (const auto& id : {matched_id, unmatched_id, protected_id})
    {
        const auto* detail = u04b2_api_detail(preview, id);
        REQUIRE(detail != nullptr);
        CHECK(detail->at("library_id") == lib.library_id);
        CHECK(detail->at("component_library_id") == expected_pkg_id);
    }

    const auto report = api::type_matching_classify(context, {{"library_id", lib.library_id}});
    REQUIRE(report.value("ok", false));
    for (const auto& id : {matched_id, unmatched_id, protected_id})
    {
        const auto* detail = u04b2_api_detail(report, id);
        REQUIRE(detail != nullptr);
        CHECK(detail->at("library_id") == lib.library_id);
        CHECK(detail->at("component_library_id") == expected_pkg_id);
    }
}

TEST_CASE_FIXTURE(LibraryFixture, "U08PIPE UTF8 single symbol file preserves source identity ownership and incremental snapshots")
{
    const auto directory = temp.path() / fs::path(std::u8string(u8"中文符号目录"));
    const auto selected = directory / fs::path(std::u8string(u8"开关元件.kicad_sym"));
    const auto neighbor = directory / fs::path(std::u8string(u8"不应导入.kicad_sym"));
    const auto selected_utf8 = services::path_to_utf8(selected);
    write(selected, source);
    write(neighbor, "(kicad_symbol_lib (version 20231120) "
                    "(symbol \"UnicodeNeighbor\" (property \"Reference\" \"U\")))");
    const bool native_opened = std::ifstream(selected, std::ios::binary).is_open();
    const bool narrow_opened = std::ifstream(selected.string(), std::ios::binary).is_open();
    INFO("UTF8 native path open=", native_opened, "; narrow path open=", narrow_opened,
         "; path string round trip=", fs::path(selected.string()) == selected);
    REQUIRE(native_opened);
    std::string owner;
    {
        auto session = db->session();
        storage::ComponentLibraryRepository::ComponentLibrary package;
        package.name = "UTF8SingleFile";
        package.symbol_path = selected_utf8;
        const auto inserted = storage::ComponentLibraryRepository(session).insert(package);
        REQUIRE(inserted.has_value());
        owner = inserted->id;
    }
    auto run = [&]
    {
        services::ImportPipeline pipe(*db, nullptr, false, &matching_store);
        return pipe | services::symbols_from{selected_utf8, owner} | services::execute;
    };
    std::vector<std::string> parse_messages;
    const auto first = [&]
    {
        test_support::RestoreDefaultLogger restore_logger;
        auto sink = std::make_shared<spdlog::sinks::callback_sink_mt>(
            [&](const spdlog::details::log_msg& message)
            {
                if (message.level >= spdlog::level::warn)
                    parse_messages.emplace_back(message.payload.data(), message.payload.size());
            });
        spdlog::set_default_logger(std::make_shared<spdlog::logger>("u08-utf8-import", sink));
        return run();
    }();
    for (const auto& message : parse_messages) MESSAGE(message);
    for (const auto& error : first.errors) MESSAGE(error);
    REQUIRE(first.ok());
    REQUIRE(first.symbols == 1);
    CHECK(audit_scalar_int(*db, "SELECT COUNT(*) FROM symbols WHERE name = 'R'") == 1);
    CHECK(audit_scalar_int(*db, "SELECT COUNT(*) FROM symbols WHERE name = 'UnicodeNeighbor'") == 0);
    CHECK(audit_scalar_text(*db, "SELECT file_path FROM libraries") == selected_utf8);
    std::string library_id;
    std::string symbol_id;
    {
        auto session = db->session();
        const auto libraries = storage::LibraryRepository(session).find_all();
        REQUIRE(libraries.has_value());
        REQUIRE(libraries->size() == 1);
        const auto& library = libraries->front();
        library_id = library.id;
        CHECK(library.component_library_id == owner);
        CHECK(library.name == services::path_to_utf8(selected.stem()));
        CHECK(library.file_path == selected);
        CHECK(fs::equivalent(library.file_path, selected));
        const auto canonical_utf8 = fs::weakly_canonical(selected).generic_u8string();
        std::string expected_key(canonical_utf8.begin(), canonical_utf8.end());
#ifdef _WIN32
        for (char& byte : expected_key)
            if (byte >= 'A' && byte <= 'Z') byte = static_cast<char>(byte - 'A' + 'a');
#endif
        CHECK(library.source_key == expected_key);
        CHECK(library.source_key == storage::existing_source_key(selected));
        const auto stored = storage::SymbolRepository(session).find_by_name("R");
        REQUIRE(stored.has_value());
        symbol_id = stored->id();
        CHECK(stored->library_id() == library_id);
        storage::ImportedFilesRepository snapshots(session);
        const auto snapshot = snapshots.find_mtime(selected_utf8);
        REQUIRE(snapshot.has_value());
        REQUIRE(snapshot->has_value());
        const auto all = snapshots.all();
        REQUIRE(all.has_value());
        REQUIRE(all->size() == 1);
        CHECK(all->contains(selected_utf8));
        CHECK_FALSE(all->contains(services::path_to_utf8(neighbor)));
    }
    const auto second = run();
    REQUIRE(second.ok());
    CHECK(second.symbols == 0);
    CHECK(second.skipped == 1);
    CHECK(audit_scalar_int(*db, "SELECT COUNT(*) FROM libraries") == 1);
    CHECK(audit_scalar_int(*db, "SELECT COUNT(*) FROM imported_files") == 1);
    auto session = db->session();
    const auto stored = storage::SymbolRepository(session).find_by_id(symbol_id);
    REQUIRE(stored.has_value());
    CHECK(stored->library_id() == library_id);
}

TEST_CASE_FIXTURE(LibraryFixture, "U08PIPE library counts use only grouped library ids and leave empty libraries at zero")
{
    const auto sym = symbol();
    std::string empty_id;
    {
        auto session = db->session();
        core::LibraryMeta meta;
        meta.name = "Empty";
        meta.file_path = temp.path() / "Empty.kicad_sym";
        const auto inserted = storage::LibraryRepository(session).insert(meta);
        REQUIRE(inserted.has_value());
        empty_id = inserted->id;
    }
    U04B1Authorizer hook(*db,
        [](void*, int action, const char* table, const char* column, const char*, const char*)
        {
            return action == SQLITE_READ && table && column
                       && std::string_view(table) == "symbols"
                       && std::string_view(column) == "properties_json" ? SQLITE_DENY : SQLITE_OK;
        });
    auto session = db->session();
    const auto counts = storage::SymbolRepository(session).count_by_library();
    REQUIRE(counts.has_value());
    REQUIRE(counts->contains(sym.library_id()));
    CHECK(counts->at(sym.library_id()) == 1);
    const auto empty = counts->find(empty_id);
    CHECK((empty == counts->end() ? 0 : empty->second) == 0);
}

TEST_CASE_FIXTURE(LibraryFixture, "U08PIPE incorrect confidence is repaired while manual relationships stay unchanged")
{
    const auto sym = symbol();
    const auto fp = footprint_in("Pkg.pretty", "Old", true, true);
    {
        auto session = db->session();
        REQUIRE(storage::RelationshipRepository(session)
                    .link_symbol_to_footprint(sym.id(), fp.id(), "imported", 0.5).has_value());
    }
    services::ImportPipeline pipe(*db, nullptr, false, &matching_store);
    CHECK((pipe | services::execute).ok());
    {
        auto session = db->session();
        const auto links = storage::RelationshipRepository(session).find_symbol_link_rows(sym.id());
        REQUIRE(links.has_value());
        REQUIRE(links->size() == 1);
        CHECK(links->front().confidence == 1.0);
        REQUIRE(storage::RelationshipRepository(session)
                    .link_symbol_to_footprint(sym.id(), fp.id(), "explicit", 0.6).has_value());
    }
    REQUIRE(db->execute("CREATE TRIGGER u08_manual_no_delete BEFORE DELETE ON symbol_footprint_links "
                        "BEGIN SELECT RAISE(ABORT, 'manual link must stay'); END").has_value());
    REQUIRE(db->execute("CREATE TRIGGER u08_manual_no_insert BEFORE INSERT ON symbol_footprint_links "
                        "BEGIN SELECT RAISE(ABORT, 'manual link must stay'); END").has_value());
    services::ImportPipeline retry(*db, nullptr, false, &matching_store);
    CHECK((retry | services::execute).ok());
    auto session = db->session();
    const auto links = storage::RelationshipRepository(session).find_symbol_link_rows(sym.id());
    REQUIRE(links.has_value());
    REQUIRE(links->size() == 1);
    CHECK(links->front().confidence == 0.6);
    CHECK(links->front().link_type == "explicit");
}

TEST_CASE_FIXTURE(LibraryFixture, "U08PIPE missing or wrong symbol root reports failure without linking")
{
    SUBCASE("missing directory") { file = temp.path() / "DoesNotExist"; }
    SUBCASE("wrong regular file")
    {
        file = temp.path() / "Wrong.txt";
        write(file, "not a symbol library");
    }
    bool linking = false;
    services::ImportPipeline pipe(*db, nullptr, false, &matching_store);
    pipe | services::symbols_from{file.string(), ""}
         | services::progress{[&](const std::string& phase, int, int) { linking |= phase == "linking"; }};
    const auto result = pipe | services::execute;
    CHECK_FALSE(result.ok());
    CHECK(result.error_count == 1);
    CHECK_FALSE(linking);
    CHECK(audit_scalar_int(*db, "SELECT COUNT(*) FROM imported_files") == 0);
}

TEST_CASE_FIXTURE(LibraryFixture, "U08PIPE iterator initialization errors remain visible after a directory disappears")
{
    const auto directory = temp.path() / "Vanishing";
    const auto part = directory / "Part.kicad_sym";
    write(part, source);
    int scans = 0;
    bool removed = false;
    services::ImportPipeline pipe(*db, nullptr, false, &matching_store);
    pipe | services::symbols_from{directory.string(), ""}
         | services::progress{[&](const std::string& phase, int completed, int)
           {
               if (phase != "scanning" || completed != 0 || ++scans != 2) return;
               // 删除两个已知的合成路径，让预检成功、iterator 初始化真实失败。
               removed = fs::remove(part) && fs::remove(directory);
           }};
    const auto result = pipe | services::execute;
    REQUIRE(removed);
    CHECK_FALSE(result.ok());
    REQUIRE_FALSE(result.errors.empty());
    CHECK(result.errors.front().find("cannot scan import directory") != std::string::npos);
    CHECK(audit_scalar_int(*db, "SELECT COUNT(*) FROM symbols") == 0);
    CHECK(audit_scalar_int(*db, "SELECT COUNT(*) FROM imported_files") == 0);
}

TEST_CASE_FIXTURE(LibraryFixture, "import progress reports parsed and processed source files before completion")
{
    write(file.parent_path() / "second.kicad_sym",
          R"((kicad_symbol_lib (version 20231120)
               (symbol "Q" (property "Reference" "Q"))
               (symbol "Q2" (property "Reference" "Q"))))");
    const auto fp_root = temp.path() / "footprints";
    write(fp_root / "Pkg.pretty" / "A.kicad_mod", "(footprint \"A\")");
    write(fp_root / "Pkg.pretty" / "B.kicad_mod", "(footprint \"B\")");
    const auto model_root = temp.path() / "models";
    write(model_root / "A.step", "test model");
    struct Event { std::string phase; int completed; int total; };
    std::vector<Event> events;
    bool parsed_before_write = false;
    bool footprints_parsed_before_write = false;
    auto on_progress = [&](const std::string& phase, int completed, int total)
    {
        events.push_back({phase, completed, total});
        if (phase == "symbols_parse" && completed == 1)
            parsed_before_write = count_rows(*db, "symbols") == 0;
        if (phase == "footprints_parse" && completed == 1)
            footprints_parsed_before_write = count_rows(*db, "footprints") == 0;
    };
    auto run = [&]
    {
        services::ImportPipeline pipe(*db, nullptr, false, &matching_store);
        return pipe | services::progress{on_progress}
                    | services::symbols_from{file.parent_path().string(), ""}
                    | services::footprints_from{fp_root.string()}
                    | services::models_from{model_root.string()} | services::execute;
    };
    auto saw = [&](std::string_view phase, int completed, int total)
    {
        return std::any_of(events.begin(), events.end(), [&](const auto& event)
        {
            return event.phase == phase && event.completed == completed && event.total == total;
        });
    };
    auto imported = run();
    REQUIRE(imported.ok());
    CHECK(imported.symbols == 2); // 两个库文件，数据库有三个元件条目
    CHECK(count_rows(*db, "symbols") == 3);
    CHECK(parsed_before_write);
    CHECK(footprints_parsed_before_write);
    CHECK(saw("scanning", 0, 0));
    CHECK(saw("symbols_parse", 1, 2));
    CHECK(saw("symbols_parse", 2, 2));
    CHECK(saw("symbols_import", 1, 2));
    CHECK(saw("symbols_import", 2, 2));
    CHECK(saw("footprints_parse", 1, 2));
    CHECK(saw("footprints_parse", 2, 2));
    CHECK(saw("footprints", 1, 2));
    CHECK(saw("footprints", 2, 2));
    CHECK(saw("models", 1, 1));
    CHECK(saw("linking", 0, 0));
    REQUIRE_FALSE(events.empty());
    CHECK(events.back().phase == "done");

    events.clear();
    auto skipped = run();
    REQUIRE(skipped.ok());
    CHECK(skipped.symbols == 0);
    CHECK(skipped.footprints == 0);
    CHECK(skipped.models_3d == 0);
    CHECK(saw("symbols_parse", 2, 2));
    CHECK(saw("symbols_import", 2, 2));
    CHECK(saw("footprints_parse", 2, 2));
    CHECK(saw("footprints", 2, 2));
    CHECK(saw("models", 1, 1));
    REQUIRE_FALSE(events.empty());
    CHECK(events.back().phase == "done");
}

TEST_CASE_FIXTURE(LibraryFixture, "import progress processed files do not become committed counts on rollback")
{
    write(file.parent_path() / "second.kicad_sym", source);
    const auto fp_root = temp.path() / "footprints";
    write(fp_root / "Pkg.pretty" / "A.kicad_mod", "(footprint \"A\")");
    write(fp_root / "Pkg.pretty" / "B.kicad_mod", "(footprint \"B\")");
    std::string terminal;
    int parsed = 0, written = 0, footprints = 0;
    services::ImportPipeline::Result result;
    {
        U04B1Authorizer deny_commit(*db, &u04b1_deny_commit);
        services::ImportPipeline pipe(*db, nullptr, false, &matching_store);
        pipe | services::progress{[&](const std::string& phase, int completed, int)
        {
            terminal = phase;
            if (phase == "symbols_parse") parsed = completed;
            if (phase == "symbols_import") written = completed;
            if (phase == "footprints") footprints = completed;
        }};
        result = pipe | services::symbols_from{file.parent_path().string(), ""}
                      | services::footprints_from{fp_root.string()} | services::execute;
    }
    CHECK(parsed == 2);
    CHECK(written == 2);
    CHECK(footprints == 2);
    CHECK(terminal == "failed");
    CHECK_FALSE(result.ok());
    CHECK(result.symbols == 0);
    CHECK(result.footprints == 0);
    CHECK(count_rows(*db, "symbols") == 0);
    CHECK(count_rows(*db, "footprints") == 0);
    CHECK(u04b1_imported_files(*db) == 0);
}

TEST_CASE_FIXTURE(LibraryFixture, "import progress cancellation stops before source writes")
{
    std::atomic<bool> cancel = false;
    std::string terminal;
    services::ImportPipeline pipe(*db, &cancel, false, &matching_store);
    pipe | services::progress{[&](const std::string& phase, int completed, int)
    {
        terminal = phase;
        if (phase == "symbols_parse" && completed == 1) cancel = true;
    }};
    auto result = pipe | services::symbols_from{file.parent_path().string(), ""}
                       | services::execute;
    CHECK(cancel.load());
    CHECK(terminal == "cancelled");
    CHECK(result.symbols == 0);
    CHECK(count_rows(*db, "symbols") == 0);
    CHECK(u04b1_imported_files(*db) == 0);
}

TEST_CASE_FIXTURE(LibraryFixture, "import retries sources removed after parsing without consuming a snapshot")
{
    fs::path source;
    std::string phase;
    SUBCASE("symbol library")
    {
        source = file;
        phase = "symbols_parse";
    }
    SUBCASE("footprint")
    {
        source = temp.path() / "Pkg.pretty" / "X.kicad_mod";
        write(source, "(footprint X)");
        phase = "footprints_parse";
    }
    const auto bytes = read(source);
    auto run = [&](bool remove) {
        services::ImportPipeline pipe(*db, nullptr, false, &matching_store);
        pipe | services::progress{[&](const std::string& current, int completed, int) {
            if (remove && current == phase && completed == 1) fs::remove(source);
        }};
        if (phase == "symbols_parse") pipe | services::symbols_from{source.string(), ""};
        else pipe | services::footprints_from{source.parent_path().string()};
        return pipe | services::execute;
    };
    auto failed = run(true);
    CHECK_FALSE(failed.ok());
    CHECK(u04b1_imported_files(*db) == 0);
    CHECK(count_rows(*db, "symbols") == 0);
    CHECK(count_rows(*db, "footprints") == 0);
    write(source, bytes);
    REQUIRE(run(false).ok());
    CHECK(u04b1_imported_files(*db) == 1);
}

TEST_CASE_FIXTURE(LibraryFixture, "changed footprint bytes cannot consume the replacement file timestamp")
{
    const auto dir = temp.path() / "Replaced.pretty";
    const auto path = dir / "One.kicad_mod";
    write(path, "(footprint One)");
    const auto stamp = fs::last_write_time(path);
    services::ImportPipeline pipe(*db, nullptr, false, &matching_store);
    pipe | services::progress{[&](const std::string& phase, int completed, int) {
        if (phase == "footprints_parse" && completed == 1)
        {
            std::ofstream replacement(path, std::ios::binary);
            replacement << "(footprint Two)";
            replacement.close();
            fs::last_write_time(path, stamp + std::chrono::seconds(2));
        }
    }};
    auto stale = pipe | services::footprints_from{dir.string()} | services::execute;
    CHECK_FALSE(stale.ok());
    CHECK(stale.failed_files == 1);
    CHECK(u04b1_imported_files(*db) == 0);
    CHECK(count_rows(*db, "footprints") == 0);
    services::ImportPipeline retry(*db, nullptr, false, &matching_store);
    REQUIRE((retry | services::footprints_from{dir.string()} | services::execute).ok());
    CHECK(audit_scalar_int(*db, "SELECT COUNT(*) FROM footprints WHERE name='Two'") == 1);
}

TEST_CASE_FIXTURE(LibraryFixture, "cancelling after the first footprint write rolls back the uncommitted batch")
{
    auto dir = temp.path() / "Cancel.pretty";
    write(dir / "One.kicad_mod", "(footprint One)");
    write(dir / "Two.kicad_mod", "(footprint Two)");
    std::atomic<bool> cancel = false;
    services::ImportPipeline pipe(*db, &cancel, false, &matching_store);
    pipe | services::progress{[&](const std::string& phase, int completed, int) {
        if (phase == "footprints" && completed == 1) cancel = true;
    }};
    auto result = pipe | services::footprints_from{dir.string()} | services::execute;
    REQUIRE(cancel.load());
    CHECK(result.footprints == 0);
    CHECK(count_rows(*db, "footprints") == 0);
    CHECK(u04b1_imported_files(*db) == 0);
}

TEST_CASE_FIXTURE(LibraryFixture, "import progress synchronous snapshots remain readable while database is busy")
{
    group();
    api::ImportOrchestrator orchestrator(*db, nullptr, &matching_store);
    CHECK(orchestrator.progress_snapshot().phase == "idle");
    for (int iteration = 0; iteration < 2; ++iteration)
    {
        std::optional<services::ImportPipeline::Result> result;
        std::exception_ptr exception;
        std::thread worker;
        bool was_running = false;
        api::ImportOrchestrator::ProgressSnapshot snapshot;
        {
            // 真正持住同一 DbSession，让任务在首次读库时等待；读取进度不能借连接。
            auto held = db->session();
            worker = std::thread([&]
            {
                try { result = orchestrator.run_now(); }
                catch (...) { exception = std::current_exception(); }
            });
            const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
            while (!orchestrator.is_running() && std::chrono::steady_clock::now() < deadline)
                std::this_thread::yield();
            was_running = orchestrator.is_running();
            snapshot = orchestrator.progress_snapshot();
        }
        worker.join(); // 断言前保证释放数据库锁且线程已收尾
        CHECK(was_running);
        CHECK(snapshot.phase == "scanning");
        CHECK(snapshot.completed == 0);
        CHECK(snapshot.total == 0);
        CHECK_FALSE(exception);
        REQUIRE(result.has_value());
        CHECK(result->ok());
        CHECK_FALSE(orchestrator.is_running());
        CHECK(orchestrator.progress_snapshot().phase == "done");
        CHECK(orchestrator.sym_count() == (iteration == 0 ? 1 : 0));
    }
    CHECK(count_rows(*db, "symbols") == 1);
    CHECK(orchestrator.import_seq() == 2);
}

TEST_CASE_FIXTURE(LibraryFixture, "import progress orchestrator has terminal states after cancellation and exceptions")
{
    const auto owner = group();
    api::ImportOrchestrator orchestrator(*db, nullptr, &matching_store);
    SUBCASE("background cancellation is observable without the database session")
    {
        std::thread stopper;
        bool cancellation_seen = false;
        api::ImportOrchestrator::ProgressSnapshot snapshot;
        {
            auto held = db->session();
            orchestrator.start();
            snapshot = orchestrator.progress_snapshot();
            stopper = std::thread([&] { orchestrator.stop(); });
            const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
            while (!orchestrator.cancel_requested() && std::chrono::steady_clock::now() < deadline)
                std::this_thread::yield();
            cancellation_seen = orchestrator.cancel_requested();
        }
        stopper.join();
        CHECK(cancellation_seen);
        CHECK(snapshot.phase == "scanning");
        CHECK_FALSE(orchestrator.is_running());
        CHECK(orchestrator.progress_snapshot().phase == "cancelled");
        CHECK(count_rows(*db, "symbols") == 0);
    }
    SUBCASE("synchronous model file path is rejected without throwing")
    {
        {
            auto session = db->session();
            auto libraries = storage::ComponentLibraryRepository(session).find_all();
            REQUIRE(libraries.has_value());
            for (auto& library : *libraries)
            {
                if (library.id != owner) continue;
                library.symbol_path.clear();
                // 模型源要求目录：普通文件应在导入前返回错误，不应抛异常。
                library.model_3d_path = file.string();
                REQUIRE(storage::ComponentLibraryRepository(session).update(library).has_value());
            }
        }
        services::ImportPipeline::Result result;
        CHECK_NOTHROW(result = orchestrator.run_now());
        CHECK_FALSE(result.ok());
        CHECK(result.error_count == 1);
        CHECK_FALSE(orchestrator.is_running());
        CHECK(orchestrator.progress_snapshot().phase == "failed");
        CHECK(orchestrator.import_seq() == 0);
        CHECK(orchestrator.sym_count() == 0);
    }
    SUBCASE("background matching configuration failure is terminal")
    {
        write(matching_config, "{}");
        REQUIRE_FALSE(matching_store.load(matching_config.string()).has_value());
        orchestrator.start();
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
        while (orchestrator.is_running() && std::chrono::steady_clock::now() < deadline)
            std::this_thread::yield();
        const bool finished = !orchestrator.is_running();
        orchestrator.stop();
        CHECK(finished);
        CHECK(orchestrator.progress_snapshot().phase == "failed");
        CHECK(orchestrator.import_seq() == 0);
    }
}

TEST_CASE_FIXTURE(LibraryFixture, "DERIVED import and reimport inherit metadata without sharing identity")
{
    const auto symbols = temp.path() / "derived_symbols";
    const auto target = symbols / "Derived.kicad_sym";
    const auto pretty = temp.path() / "Pkg.pretty";
    write(pretty / "A.kicad_mod", R"((footprint "A" (layer "F.Cu")))");
    write(pretty / "B.kicad_mod", R"((footprint "B" (layer "F.Cu")))");

    // 子符号故意排在基符号之前；重导只改基符号，子符号自身字节不变。
    const auto source_for = [](const std::string& footprint)
    {
        return std::string(R"KICAD((kicad_symbol_lib (version 20231120)
  (symbol "DerivedChild" (extends "DerivedBase")
    (property "Value" "ChildValue") (property "MPN" "ChildMPN"))
  (symbol "DerivedBase"
    (property "Reference" "R") (property "Value" "BaseValue")
    (property "Footprint" ")KICAD") + footprint + R"KICAD(")
    (property "Datasheet" "https://example.invalid/derived.pdf")
    (property "Description" "Inherited resistor")
    (property "CustomField" "Inherited custom value")
    (property "Kicad_Forge_ID" "KF-DERIVED-BASE")
    (property "Pre_Kicad_Forge_ID" "KF-DERIVED-BASE-PREVIOUS")
    (symbol "DerivedBase_1_1"
      (pin passive line (at 0 0 0) (length 2.54)
        (name "A") (number "1"))
      (pin passive line (at 5.08 0 180) (length 2.54)
        (name "B") (number "2"))
    )
  )
)
)KICAD";
    };
    write(target, source_for("Pkg:A"));

    const auto run = [&]
    {
        services::ImportPipeline pipe(*db, nullptr, false, &matching_store);
        pipe | services::symbols_from{symbols.string(), ""} |
            services::footprints_from{pretty.string()};
        return pipe | services::execute;
    };
    const auto load = [&](const std::string& name)
    {
        auto session = db->session();
        auto row = storage::SymbolRepository(session).find_by_name(name);
        if (!row)
            MESSAGE("derived symbol lookup failed: ", row.error().format_message());
        REQUIRE(row.has_value());
        return *row;
    };
    const auto footprint_id = [&](const std::string& name)
    {
        auto session = db->session();
        auto row = storage::FootprintRepository(session).find_by_name(name);
        REQUIRE(row.has_value());
        return row->id();
    };

    const auto first = run();
    REQUIRE(first.ok());
    REQUIRE(first.symbols == 1); // 计数单位是符号库文件，不是库内符号行。
    REQUIRE(first.footprints == 2);
    const auto base = load("DerivedBase");
    const auto before = load("DerivedChild");
    CHECK(before.id() != base.id());
    CHECK(before.reference_prefix() == "R");
    CHECK(before.property("reference") == std::optional<std::string>{"R"});
    CHECK(before.default_value() == "ChildValue");
    CHECK(before.mpn() == "ChildMPN");
    CHECK(before.footprint() == "Pkg:A");
    CHECK(before.datasheet() == "https://example.invalid/derived.pdf");
    CHECK(before.description() == "Inherited resistor");
    CHECK(before.property("CustomField") ==
          std::optional<std::string>{"Inherited custom value"});
    CHECK(before.component_type_id == "Resistor");
    REQUIRE(before.pins().size() == 2);
    CHECK(before.pins()[0].number == "1");
    CHECK(before.pins()[0].name == "A");
    CHECK(before.pins()[0].electrical_type == "passive");
    CHECK(before.pins()[1].number == "2");
    CHECK(base.Kicad_Forge_ID() == "KF-DERIVED-BASE");
    CHECK(before.Kicad_Forge_ID() == core::Symbol::compute_hash(before));
    CHECK(before.Kicad_Forge_ID() != base.Kicad_Forge_ID());
    CHECK(before.Pre_Kicad_Forge_ID().empty());
    auto links = audit_symbol_links(*db, before.id());
    REQUIRE(links.size() == 1);
    CHECK(links.front().footprint_id == footprint_id("A"));
    CHECK(links.front().link_type == "imported");

    const auto old_time = fs::last_write_time(target);
    write(target, source_for("Pkg:B"));
    fs::last_write_time(target, old_time + std::chrono::seconds(2));
    const auto second = run();
    REQUIRE(second.ok());
    REQUIRE(second.symbols == 1);
    const auto after = load("DerivedChild");
    CHECK(after.id() == before.id());
    CHECK(after.footprint() == "Pkg:B");
    CHECK(after.component_type_id == "Resistor");
    CHECK(after.default_value() == "ChildValue");
    CHECK(after.mpn() == "ChildMPN");
    CHECK(after.Kicad_Forge_ID() == core::Symbol::compute_hash(after));
    CHECK(after.Kicad_Forge_ID() != before.Kicad_Forge_ID());
    CHECK(after.Pre_Kicad_Forge_ID() == before.Kicad_Forge_ID());
    CHECK(after.Pre_Kicad_Forge_ID() != "KF-DERIVED-BASE-PREVIOUS");
    links = audit_symbol_links(*db, after.id());
    REQUIRE(links.size() == 1);
    CHECK(links.front().footprint_id == footprint_id("B"));
    CHECK(links.front().link_type == "imported");
}

TEST_CASE_FIXTURE(U04AFixture,
                  "U04-A description and keywords participate in matching, byte limits and sample JSON")
{
    using classifier::MatchField;
    using classifier::MatchSample;
    using classifier::MatchStatus;

    const std::string json = u04a_config(nlohmann::json::array({
        u04a_rule("by-name", "name", "^SIX_N$", "Resistor"),
        u04a_rule("by-value", "value", "^SIX_V$", "Capacitor"),
        u04a_rule("by-model", "model", "^SIX_M$", "Inductor"),
        u04a_rule("by-ref", "reference", "^U[0-9?]*$", "Diode"),
        u04a_rule("by-desc", "description", "I2C sensor", "Sensor"),
        u04a_rule("by-kw", "keywords", "flash memory", "Memory"),
    }));
    const auto snapshot = u04a_snapshot(json);

    core::Symbol symbol;
    symbol.set_name("SIX_N");
    symbol.set_default_value("SIX_V");
    symbol.set_mpn("SIX_M");
    symbol.set_property("reference", "U1");
    symbol.set_description("Low-power I2C sensor");
    symbol.set_property("keywords", "SPI Flash Memory");

    const MatchSample sample = MatchSample::from_symbol(symbol);
    REQUIRE(sample.description.has_value());
    CHECK(*sample.description == "Low-power I2C sensor");
    REQUIRE(sample.keywords.has_value());
    CHECK(*sample.keywords == "SPI Flash Memory");

    const auto conflict = snapshot->evaluate(sample);
    REQUIRE(conflict.status == MatchStatus::Conflict);
    CHECK(conflict.evidence.size() == 6);

    // 缺失 keywords 与显式空串不同
    core::Symbol no_kw;
    no_kw.set_name("BarePart");
    const MatchSample no_kw_sample = MatchSample::from_symbol(no_kw);
    CHECK_FALSE(no_kw_sample.keywords.has_value());
    REQUIRE(no_kw_sample.description.has_value());
    CHECK(no_kw_sample.description->empty());

    const auto empty_kw_snap = u04a_snapshot(
        u04a_config(nlohmann::json::array({u04a_rule("empty-kw", "keywords", "^$", "Memory")})));
    CHECK(empty_kw_snap->evaluate(no_kw_sample).status == MatchStatus::Unmatched);
    MatchSample explicit_empty_kw;
    explicit_empty_kw.keywords = std::string("");
    CHECK(empty_kw_snap->evaluate(explicit_empty_kw).type_id == "Memory");

    // description / keywords 同样受 4096 字节长度保护
    MatchSample long_desc;
    long_desc.description = std::string(classifier::kMaxSourceFieldBytes + 1, 'a');
    CHECK(snapshot->evaluate(long_desc).status == MatchStatus::InputTooLong);
    MatchSample long_kw;
    long_kw.keywords = std::string(classifier::kMaxSourceFieldBytes + 1, 'k');
    CHECK(snapshot->evaluate(long_kw).status == MatchStatus::InputTooLong);

    // API sample 解析与回显支持六个字段并拒绝非字符串 description / keywords
    const auto parsed_sample = api::type_matching_detail::sample({
        {"name", "N1"},
        {"value", "V1"},
        {"model", "M1"},
        {"reference", "U1"},
        {"description", "Low-power I2C sensor"},
        {"keywords", ""},
    });
    REQUIRE(parsed_sample.has_value());
    CHECK(parsed_sample->description == std::optional<std::string>("Low-power I2C sensor"));
    CHECK(parsed_sample->keywords == std::optional<std::string>(""));
    const nlohmann::json echoed = api::type_matching_sample_json(*parsed_sample);
    CHECK(echoed.at("description") == "Low-power I2C sensor");
    CHECK(echoed.at("keywords") == "");
    CHECK_FALSE(api::type_matching_detail::sample({{"description", 42}}).has_value());
    CHECK_FALSE(api::type_matching_detail::sample({{"keywords", nullptr}}).has_value());
}

TEST_CASE("U04 TypeRegistry::ensure_builtin_component_types adds the current built-ins while load remains strict")
{
    RegistrySnapshot registry_restore;
    test_support::TempDirectory temp;
    const fs::path types_file = temp.path() / "component_types.json";

    // Legacy built-ins through SCR + one user custom type + Unknown.
    nlohmann::json legacy_types = nlohmann::json::array();
    for (int idx = 0; idx <= static_cast<int>(core::ComponentType::SCR); ++idx)
    {
        const auto ct = static_cast<core::ComponentType>(idx);
        const char* id = core::builtin_component_id(ct);
        legacy_types.push_back({{"id", id}, {"name", id}, {"icon", "o"}, {"color", "#8E8E93"}});
    }
    legacy_types.push_back({{"id", "custom:legacy"}, {"name", "Legacy Custom"}, {"icon", "*"}, {"color", "#123456"}});
    legacy_types.push_back({{"id", "Unknown"}, {"name", "Unknown"}, {"icon", "○"}, {"color", "#8E8E93"}});
    write(types_file, nlohmann::json{{"types", legacy_types}}.dump(2));

    auto& reg = core::TypeRegistry::instance();
    REQUIRE(reg.load_component_types(types_file.string()));
    CHECK(reg.component_types().size() == 33);
    CHECK(reg.find_component("Microcontroller").has_value());
    CHECK_FALSE(reg.find_component("PowerManagement").has_value());

    CHECK(reg.ensure_builtin_component_types());
    CHECK_FALSE(reg.ensure_builtin_component_types());
    CHECK(reg.component_types().size() == 64);  // 63 current built-ins + custom:legacy
    CHECK(reg.find_component("PowerManagement").has_value());
    CHECK(reg.find_component("Simulation").has_value());
    CHECK(reg.find_component("OPTO").has_value());
    CHECK(reg.find_component("ADC").has_value());
    CHECK(reg.find_component("BUCKBOOST").has_value());
    CHECK(reg.find_component("custom:legacy").has_value());
    CHECK(reg.component_types().back().id == "Unknown");

    // Reload persisted file directly to confirm ensure_builtin_component_types wrote it out
    core::TypeRegistry::instance().load_component_types_json(R"({"types":[]})");
    REQUIRE(reg.load_component_types(types_file.string()));
    CHECK(reg.component_types().size() == 64);
    CHECK(reg.find_component("PowerManagement").has_value());
}

TEST_CASE("TypeRegistry retires DataConverter and VoltageRegulator entries during builtin upgrade")
{
    RegistrySnapshot registry_restore;
    test_support::TempDirectory temp;
    const fs::path types_file = temp.path() / "component_types.json";
    nlohmann::json types = nlohmann::json::array();
    for (int idx = 0; idx <= static_cast<int>(core::ComponentType::Simulation); ++idx)
    {
        const std::string id = core::builtin_component_id(static_cast<core::ComponentType>(idx));
        types.push_back({{"id", id}, {"name", id}, {"icon", "o"}, {"color", "#8E8E93"}});
    }
    // Historical built-in IDs are accepted from the old file so the upgrade can remove them.
    types.push_back({{"id", "DataConverter"}, {"name", "CONV"}, {"icon", "d"}, {"color", "#112233"}});
    types.push_back({{"id", "VoltageRegulator"}, {"name", "VREG"}, {"icon", "v"}, {"color", "#445566"}});
    types.push_back({{"id", "custom:legacy"}, {"name", "Legacy Custom"},
                     {"icon", "*"}, {"color", "#123456"}});
    types.push_back({{"id", "Unknown"}, {"name", "Unknown"}, {"icon", "○"},
                     {"color", "#8E8E93"}});
    write(types_file, nlohmann::json{{"types", types}}.dump(2));

    auto& registry = core::TypeRegistry::instance();
    REQUIRE(registry.load_component_types(types_file.string()));
    REQUIRE(registry.ensure_builtin_component_types());
    const auto custom = registry.find_component("custom:legacy");
    REQUIRE(custom.has_value());
    CHECK_FALSE(registry.find_component("DataConverter").has_value());
    CHECK_FALSE(registry.find_component("VoltageRegulator").has_value());
    CHECK_FALSE(core::is_builtin_component_id("DataConverter"));
    CHECK_FALSE(core::is_builtin_component_id("VoltageRegulator"));
    CHECK(registry.component_types().size() == 64);
    CHECK(registry.find_component("AnalogIC").has_value());
    CHECK(registry.find_component("PowerManagement").has_value());
    CHECK(custom->name == "Legacy Custom");

    const auto persisted = nlohmann::json::parse(read(types_file));
    const auto has_id = [&](std::string_view id) {
        for (const auto& entry : persisted.at("types"))
            if (entry.at("id") == id) return true;
        return false;
    };
    CHECK_FALSE(has_id("DataConverter"));
    CHECK_FALSE(has_id("VoltageRegulator"));
    CHECK(has_id("AnalogIC"));
    CHECK(has_id("PowerManagement"));
    CHECK(has_id("custom:legacy"));
    CHECK_FALSE(registry.ensure_builtin_component_types());
}

TEST_CASE_FIXTURE(LibraryFixture,
                  "KICAD default matching rules classify representative symbols and survive SQLite import round-trip")
{
    const auto snapshot = matching_store.current();
    REQUIRE(snapshot != nullptr);

    // Representative KiCad symbols across semantic description/keywords/reference rules
    struct SampleExpectation
    {
        const char* name;
        const char* ref;
        const char* desc;
        const char* kw;
        const char* expected_type;
    };
    const SampleExpectation cases[] = {
        {"STM32F405RGTx", "U", "ARM Cortex-M4 MCU, 1MB Flash, 192KB RAM, LQFP-64", "ARM Cortex-M4 STM32F4 STM32", "Microcontroller"},
        {"NE555P", "U", "Precision Timers, 555 compatible, PDIP-8", "single timer 555", "Timer"},
        {"ADS1115IDGS", "U", "Ultra-Small, Low-Power, I2C-Compatible, 860-SPS, 16-Bit ADC, VSSOP-10", "ADC 16bit I2C", "ADC"},
        {"DAC81416RHAR", "U", "16-Bit, Quad-Channel, SPI-Interface DAC", "DAC, voltage output", "DAC"},
        {"PC817A", "U", "Photocoupler, transistor output", "Optocoupler", "OPTO"},
        {"TPD4E05U06DQAR", "D", "4-Channel ESD Protection Array", "ESD, TVS", "ESD"},
        {"LMZ31710RVQR", "U", "10-A Power Module", "DC/DC power module", "PWRMOD"},
        {"TPL0102-100PWR", "U", "Dual Digital Potentiometer", "Digital Potentiometer", "POT"},
        {"TLV1117-33CDCYR", "U", "Low-Dropout Linear Regulator", "LDO", "LDO"},
        {"L7805CV", "U", "5V Linear Regulator", "Linear Regulator", "LINREG"},
        {"TPS56A37RPAR", "U", "Synchronous Buck Converter", "Buck regulator", "BUCK"},
        {"MT3608", "U", "Boost Converter", "Step-up regulator", "BOOST"},
        {"TPS63070RNMR", "U", "Buck-Boost Converter", "Buck-boost regulator", "BUCKBOOST"},
        {"REF5025AIDR", "U", "Precision Voltage Reference", "Voltage reference", "VREF"},
        {"W25Q128JVS", "U", "128Mb Serial Flash Memory, Standard/Dual/Quad SPI, SOIC-8", "SPI Flash", "Memory"},
        {"MAX485E", "U", "Half-Duplex RS-485/RS-422, 2.5Mbps, Slew-Rate-Limited Transceiver, SOIC-8", "RS485 RS422", "Interface"},
        {"ADuM1201ARZ", "U", "Dual-Channel Digital Isolator, 2500 Vrms, SOIC-8", "Digital Isolator", "Isolator"},
        {"BME280", "U", "3-in-1 environmental sensor: humidity, barometric pressure, ambient temperature", "humidity pressure temperature sensor", "Sensor"},
        {"IRLML6344", "Q", "30V Vds, 5A Id, N-Channel MOSFET, SOT-23", "N-Channel MOSFET", "MOSFET"},
        {"+3V3", "#PWR", "Power symbol creates a global label with name \"+3V3\"", "power-flag", "PowerSymbol"},
        {"MountingHole_Pad", "H", "Mounting Hole with connection", "mounting hole", "MountingHole"},
        {"R_SPICE", "R", "Resistor model for simulation", "simulation", "Simulation"},
    };
    for (const auto& item : cases)
    {
        classifier::MatchSample sample;
        sample.name = item.name;
        sample.value = item.name;
        sample.reference = item.ref;
        sample.description = item.desc;
        sample.keywords = item.kw;
        const auto decision = snapshot->evaluate(sample);
        if (decision.status != classifier::MatchStatus::Matched || decision.type_id != item.expected_type)
            MESSAGE("Unexpected classification for ", item.name, ": status=",
                    classifier::match_status_name(decision.status), " type=", decision.type_id,
                    " reason=", decision.reason);
        CHECK(decision.status == classifier::MatchStatus::Matched);
        CHECK(decision.type_id == item.expected_type);
    }

    // Bare U / IC without semantic fields still remain unmatched (no guessing)
    for (const char* generic_name : {"LM358", "CD4011", "R123", "LEDdriver", "CustomPart"})
    {
        classifier::MatchSample bare;
        bare.name = generic_name;
        bare.value = generic_name;
        bare.reference = "U";
        bare.description = "";
        CHECK(snapshot->evaluate(bare).status == classifier::MatchStatus::Unmatched);
    }

    // Real .kicad_sym -> ImportPipeline -> SQLite -> ClassificationService round-trip (including extends)
    const fs::path kicad_dir = temp.path() / "kicad_roundtrip";
    fs::create_directories(kicad_dir);
    const fs::path kicad_file = kicad_dir / "SampleLib.kicad_sym";
    write(kicad_file, R"KICAD((kicad_symbol_lib (version 20231120)
  (symbol "STM32F103C8Tx"
    (property "Reference" "U")
    (property "Value" "STM32F103C8Tx")
    (property "Description" "ARM Cortex-M3 MCU, 64KB flash, 20KB RAM, LQFP-48")
    (property "ki_keywords" "ARM Cortex-M3 STM32F1 STM32")
  )
  (symbol "STM32F103CBTx" (extends "STM32F103C8Tx")
    (property "Value" "STM32F103CBTx")
    (property "Description" "ARM Cortex-M3 MCU, 128KB flash, 20KB RAM, LQFP-48")
  )
))KICAD");

    services::ImportPipeline pipe(*db, nullptr, false, &matching_store);
    auto imported = pipe | services::symbols_from{kicad_dir.string(), ""} | services::execute;
    REQUIRE(imported.ok());
    CHECK(imported.symbols == 1);

    auto session = db->session();
    storage::SymbolRepository repo(session);
    auto parent = repo.find_by_name("STM32F103C8Tx");
    REQUIRE(parent.has_value());
    CHECK(parent->description() == "ARM Cortex-M3 MCU, 64KB flash, 20KB RAM, LQFP-48");
    CHECK(parent->property("keywords") == std::optional<std::string>("ARM Cortex-M3 STM32F1 STM32"));
    CHECK(parent->component_type_id == "Microcontroller");

    auto child = repo.find_by_name("STM32F103CBTx");
    REQUIRE(child.has_value());
    CHECK(child->description() == "ARM Cortex-M3 MCU, 128KB flash, 20KB RAM, LQFP-48");
    CHECK(child->property("keywords") == std::optional<std::string>("ARM Cortex-M3 STM32F1 STM32"));
    CHECK(child->component_type_id == "Microcontroller");
}

TEST_CASE_FIXTURE(U04AFixture, "Distributed generic rules classify engineering terms without part-number shortcuts")
{
    TypeMatchingStore store;
    REQUIRE(store.load(config.string(), u04a_project_seed_path().string()).has_value());
    const auto snapshot = store.current();
    for (const auto& [text, expected] : std::vector<std::pair<std::string, std::string>>{
             {"Three-terminal Off-line PWM Switch", "PowerManagement"},
             {"Energy-Efficient, Accurate CV/CC Switcher for Adapters and Chargers", "PowerManagement"},
             {"Automatic Capacitor Discarger", "PowerManagement"},
             {"2048x9 CMOS Asynchronous FIFO, DIP-28", "Memory"},
             {"Full Speed Quad Channel USB UART/FIFO", "Interface"},
             {"Single Board Computer", "Microcontroller"},
             {"100kHz to 1GHz RF Power Detector", "RF"},
             {"Current/power/voltage monitor", "Sensor"},
             {"Programmable cmos slic/codec with ringing/battery voltage generation", "Interface"},
             {"Programmable Delay Block, Noise Discriminator", "Timer"},
             {"X capacitor discharge IC", "PowerManagement"}})
    {
        CAPTURE(text);
        MatchSample description;
        description.description = text;
        MatchSample keyword;
        keyword.keywords = text;
        const auto decision = snapshot->evaluate(description);
        const auto keyword_decision = snapshot->evaluate(keyword);
        CHECK((decision.type_id == expected || keyword_decision.type_id == expected));
    }
    MatchSample name_only;
    name_only.name = "MAX9031AU";
    name_only.reference = "U";
    CHECK(snapshot->evaluate(name_only).type_id == "Comparator");

    // Comprehensive manufacturer coverage across TI, ADI, ST, HPM, WCH, 3PEAK, GM (共模半导体)
    struct VendorPartCase
    {
        const char* vendor;
        const char* part;
        const char* expected_type;
    };
    const VendorPartCase vendor_cases[] = {
        // TI (Texas Instruments)
        {"TI", "OPA180IDBVR", "OpAmp"},
        {"TI", "OPA2188AIDR", "OpAmp"},
        {"TI", "THS3491IRGTR", "OpAmp"},
        {"TI", "INA240A1PW", "OpAmp"},
        {"TI", "LMH6644MTX/NOPB", "OpAmp"},
        {"TI", "TLV7034RTER", "Comparator"},
        {"TI", "TLV3501AIDBVR", "Comparator"},
        {"TI", "LM393DR", "Comparator"},
        {"TI", "TPS56A37RPAR", "BUCK"},
        {"TI", "TPS63710DRR", "BUCKBOOST"},
        {"TI", "TPS7A2033PDBVR", "LDO"},
        {"TI", "TLV1117-33CDCYR", "LDO"},
        {"TI", "UCC256404BDDBR", "PowerManagement"},
        {"TI", "REF5025AIDR", "VREF"},
        {"TI", "LMZ31710RVQR", "PWRMOD"},
        {"TI", "BQ25792RQMR", "PowerManagement"},
        {"TI", "TPS259260DRCR", "PowerManagement"},
        {"TI", "TPS22919DCKR", "PowerManagement"},
        {"TI", "TPS3823-33DBVR", "PowerManagement"},
        {"TI", "TPS65987DDHRSHR", "PowerManagement"},
        {"TI", "LM74700QDBVRQ1", "PowerManagement"},
        {"TI", "ADS1115IDGSR", "ADC"},
        {"TI", "ADS41B49IRGZR", "ADC"},
        {"TI", "DAC81416RHAR", "DAC"},
        {"TI", "DAC904E/2K5", "DAC"},
        {"TI", "TMUX7212RUMR", "AnalogSwitch"},
        {"TI", "TMUX9616PTR", "AnalogSwitch"},
        {"TI", "TS5A3159ADBVR", "AnalogSwitch"},
        {"TI", "HD3SS3220IRNHR", "AnalogSwitch"},
        {"TI", "TXS0108ERKSR", "Interface"},
        {"TI", "SN74LVC1T45DBVR", "Interface"},
        {"TI", "TCAN1042HGVDR", "Interface"},
        {"TI", "THVD1450DR", "Interface"},
        {"TI", "TUSB8041RGCR", "Interface"},
        {"TI", "DP83867IRRGZR", "Interface"},
        {"TI", "TCA9548APWR", "Interface"},
        {"TI", "ISO7721FDR", "Isolator"},
        {"TI", "ISOW7841FDWER", "Isolator"},
        {"TI", "AMC1301DWVR", "Isolator"},
        {"TI", "UCC27511ADBVR", "Driver"},
        {"TI", "UCC21520ADWR", "Driver"},
        {"TI", "DRV8301DCAR", "Driver"},
        {"TI", "TPS92515HVQDGQRQ1", "Driver"},
        {"TI", "ULN2003ADR", "Driver"},
        {"TI", "TMP117AIDRVR", "Sensor"},
        {"TI", "INA226AIDGSR", "Sensor"},
        {"TI", "HDC2080DMBR", "Sensor"},
        {"TI", "OPT3001DNPR", "Sensor"},
        {"TI", "DRV5055A1QDBZR", "Sensor"},
        {"TI", "IWR6843ISK", "Sensor"},
        {"TI", "CDCM61002RHBR", "Timer"},
        {"TI", "LMK04828BISQE", "Timer"},
        {"TI", "TPL5010DDCR", "Timer"},
        {"TI", "NE555DR", "Timer"},
        {"TI", "MSP430FR5994IPNR", "Microcontroller"},
        {"TI", "MSPM0G3507SPTR", "Microcontroller"},
        {"TI", "TMS320F28379DZWTT", "Microcontroller"},
        {"TI", "TM4C1294NCPDTI3", "Microcontroller"},
        {"TI", "CC2652R1FRGZ", "Microcontroller"},
        {"TI", "AM3358BZCZ100", "Processor"},
        {"TI", "AM6442BSFFHAALV", "Processor"},
        {"TI", "TDA4VM88T5BALF", "Processor"},
        {"TI", "TMS320C6678ACYP25", "Processor"},
        {"TI", "CC1101RGPR", "RF"},
        {"TI", "TRF7970ARHBR", "RF"},
        {"TI", "TPA3116D2DAD", "AudioVideo"},
        {"TI", "PCM5102APWR", "AudioVideo"},
        {"TI", "TLV320AIC3104IRHBR", "AudioVideo"},
        {"TI", "TPL0102-100PWR", "POT"},
        {"TI", "XTR111AIDGQR", "AnalogIC"},
        {"TI", "SN74LVC1G08DCKR", "LogicGate"},
        {"TI", "CD4011BE", "LogicGate"},
        {"TI", "CSD18540Q5B", "MOSFET"},
        {"TI", "LMG3410R050", "MOSFET"},
        {"TI", "TPD4E05U06DQAR", "ESD"},
        {"TI", "TVS3300DRVR", "ESD"},

        // ADI (Analog Devices, incl. LT/LTC/LTM, Maxim MAX/DS, Hittite HMC, Trinamic TMC)
        {"ADI", "ADA4870ACPZ", "OpAmp"},
        {"ADI", "AD8605ARTZ-REEL7", "OpAmp"},
        {"ADI", "OP37GSZ", "OpAmp"},
        {"ADI", "AD620ARZ", "OpAmp"},
        {"ADI", "LT6231CS8", "OpAmp"},
        {"ADI", "LTC2057HVIMS8", "OpAmp"},
        {"ADI", "MAX44248ASA+", "OpAmp"},
        {"ADI", "ADCMP601BRJZ", "Comparator"},
        {"ADI", "LT1719CS8", "Comparator"},
        {"ADI", "MAX9031AUK+T", "Comparator"},
        {"ADI", "AD7616BSTZ", "ADC"},
        {"ADI", "AD5542ARZ", "DAC"},
        {"ADI", "AD9783BCPZ", "DAC"},
        {"ADI", "HMCAD1520", "ADC"},
        {"ADI", "LTC2378IMS-20", "ADC"},
        {"ADI", "MAX11100EUB+", "ADC"},
        {"ADI", "ADP7118AUJZ-5.0-R7", "LDO"},
        {"ADI", "ADM7150ARDZ-3.3", "LDO"},
        {"ADI", "ADR4525BRZ", "VREF"},
        {"ADI", "LT3045EDD", "LDO"},
        {"ADI", "LT3081ER#PBF", "LDO"},
        {"ADI", "LTM4644IY", "PWRMOD"},
        {"ADI", "MAX17504ATP+", "BUCK"},
        {"ADI", "ADM809LARTZ", "PowerManagement"},
        {"ADI", "LTC4282IUFD", "PowerManagement"},
        {"ADI", "LTC6811IG-1", "PowerManagement"},
        {"ADI", "ADBMS6830B", "PowerManagement"},
        {"ADI", "MAX17048G+T10", "PowerManagement"},
        {"ADI", "ADG1219BRJZ-REEL7", "AnalogSwitch"},
        {"ADI", "MAX4617CUE+", "AnalogSwitch"},
        {"ADI", "ADuM1201ARZ", "Isolator"},
        {"ADI", "ADM2587EBRWZ", "Isolator"},
        {"ADI", "LTM2881IV-3", "Isolator"},
        {"ADI", "MAX14483AAP+", "Isolator"},
        {"ADI", "ADM3485EARZ", "Interface"},
        {"ADI", "LTC2875HS8", "Interface"},
        {"ADI", "MAX3232ESE+", "Interface"},
        {"ADI", "MAX485ESA+", "Interface"},
        {"ADI", "ADXL345BCCZ", "Sensor"},
        {"ADI", "ADT7420UCPZ", "Sensor"},
        {"ADI", "AD5940BCBZ", "Sensor"},
        {"ADI", "ADE7953ACPZ", "Sensor"},
        {"ADI", "MAX30102EFD+", "Sensor"},
        {"ADI", "DS18B20+", "Sensor"},
        {"ADI", "ADF4351BCPZ", "RF"},
        {"ADI", "ADL5511ACPZ", "RF"},
        {"ADI", "AD9361BBCZ", "RF"},
        {"ADI", "HMC8410LP2FE", "RF"},
        {"ADI", "AD9528BCPZ", "Timer"},
        {"ADI", "AD9833BRMZ", "Timer"},
        {"ADI", "LTC6992CS6-1", "Timer"},
        {"ADI", "DS3231SN#", "Timer"},
        {"ADI", "AD5272BRMZ-20", "POT"},
        {"ADI", "AD637ARZ", "AnalogIC"},
        {"ADI", "ADAU1701JSTZ", "AudioVideo"},
        {"ADI", "ADV7611BSWZ", "AudioVideo"},
        {"ADI", "MAX98357AETE+", "AudioVideo"},
        {"ADI", "TMC2209-LA", "Driver"},
        {"ADI", "ADuM4135BRWZ", "Driver"},
        {"ADI", "MAX7219CWG+", "Driver"},
        {"ADI", "ADuCM360BCPZ128", "Microcontroller"},
        {"ADI", "MAX32660GTP+", "Microcontroller"},
        {"ADI", "ADSP-BF533SKBC600", "Processor"},
        {"ADI", "ADSP-21489KSWZ-4B", "Processor"},
        {"ADI", "LTC1563-2CGN", "Filter"},
        {"ADI", "DS2431+T&R", "Memory"},

        // ST (STMicroelectronics)
        {"ST", "STM32F405RGT6", "Microcontroller"},
        {"ST", "STM32H743VIT6", "Microcontroller"},
        {"ST", "STM32G474RET6", "Microcontroller"},
        {"ST", "STM32U575ZIT6Q", "Microcontroller"},
        {"ST", "STM8S103F3P6", "Microcontroller"},
        {"ST", "SPC560B50L5", "Microcontroller"},
        {"ST", "STM32MP157AAC3", "Processor"},
        {"ST", "STSAFE-A110", "Processor"},
        {"ST", "TSV912AIDT", "OpAmp"},
        {"ST", "TSZ122IST", "OpAmp"},
        {"ST", "TSC2011IST", "OpAmp"},
        {"ST", "TS391ILT", "Comparator"},
        {"ST", "TS3021ILT", "Comparator"},
        {"ST", "TS881ILT", "Comparator"},
        {"ST", "LD1117S33TR", "LDO"},
        {"ST", "LD39200DPUR", "LDO"},
        {"ST", "L7805CV", "LINREG"},
        {"ST", "L6981C33DR", "BUCK"},
        {"ST", "ST1S10PHR", "BUCK"},
        {"ST", "VIPER26LD", "PowerManagement"},
        {"ST", "TS431AILT", "VREF"},
        {"ST", "STM809LTR", "PowerManagement"},
        {"ST", "STEF01FTR", "PowerManagement"},
        {"ST", "STUSB4500QTR", "PowerManagement"},
        {"ST", "STPMIC1APQR", "PowerManagement"},
        {"ST", "VND5050AJTR-E", "PowerManagement"},
        {"ST", "STSPIN220", "Driver"},
        {"ST", "STDRIVE101", "Driver"},
        {"ST", "STGAP2S", "Driver"},
        {"ST", "L6234PD", "Driver"},
        {"ST", "L298N", "Driver"},
        {"ST", "VNH5019ATR-E", "Driver"},
        {"ST", "STP16CP05MTR", "Driver"},
        {"ST", "ST3485EBDR", "Interface"},
        {"ST", "ST3232EBDR", "Interface"},
        {"ST", "ST2378ETTR", "Interface"},
        {"ST", "STISO621W", "Isolator"},
        {"ST", "STG3157CTR", "AnalogSwitch"},
        {"ST", "LIS2DH12TR", "Sensor"},
        {"ST", "LSM6DSOXTR", "Sensor"},
        {"ST", "LPS22HBTR", "Sensor"},
        {"ST", "VL53L1CXV0FY/1", "Sensor"},
        {"ST", "MP34DT05TR-A", "Sensor"},
        {"ST", "M24C64-WMN6TP", "Memory"},
        {"ST", "M95256-WMN6TP", "Memory"},
        {"ST", "M41T62LC6F", "Timer"},
        {"ST", "ST25R3916-AQWT", "RF"},
        {"ST", "BLUENRG-M2SP", "RF"},
        {"ST", "BALF-NRG-02D3", "RF"},
        {"ST", "TDA7297", "AudioVideo"},
        {"ST", "TS4990IST", "AudioVideo"},
        {"ST", "EMIF02-USB03F2", "Filter"},
        {"ST", "STP55NF06L", "MOSFET"},
        {"ST", "SCT040N65G2V", "MOSFET"},
        {"ST", "MASTERGAN1", "MOSFET"},
        {"ST", "STGW40H65DFB", "Transistor"},
        {"ST", "STPS20H100CT", "Diode"},
        {"ST", "USBLC6-2SC6", "ESD"},
        {"ST", "SMBJ33A-TR", "ESD"},
        {"ST", "BTA16-600BWRG", "TRIAC"},
        {"ST", "TYN612TRG", "SCR"},

        // HPM (HPMicro / 先楫半导体)
        {"HPM", "HPM6750IVM1", "Microcontroller"},
        {"HPM", "HPM6360IPA1", "Microcontroller"},
        {"HPM", "HPM6280IPA1", "Microcontroller"},
        {"HPM", "HPM5361ICY1", "Microcontroller"},
        {"HPM", "HPM6880IVM1", "Microcontroller"},
        {"HPM", "HPM6E80IVM1", "Microcontroller"},

        // WCH (沁恒微电子)
        {"WCH", "CH32V003F4P6", "Microcontroller"},
        {"WCH", "CH32V203C8T6", "Microcontroller"},
        {"WCH", "CH32V307VCT6", "Microcontroller"},
        {"WCH", "CH32F103C8T6", "Microcontroller"},
        {"WCH", "CH32X035G8U6", "Microcontroller"},
        {"WCH", "CH32L103C8T6", "Microcontroller"},
        {"WCH", "CH573F", "Microcontroller"},
        {"WCH", "CH582M", "Microcontroller"},
        {"WCH", "CH592F", "Microcontroller"},
        {"WCH", "CH552G", "Microcontroller"},
        {"WCH", "CH569W", "Microcontroller"},
        {"WCH", "CH641P", "Microcontroller"},
        {"WCH", "CH340G", "Interface"},
        {"WCH", "CH341A", "Interface"},
        {"WCH", "CH343P", "Interface"},
        {"WCH", "CH347T", "Interface"},
        {"WCH", "CH9102F", "Interface"},
        {"WCH", "CH9121", "Interface"},
        {"WCH", "CH9141K", "Interface"},
        {"WCH", "CH9344L", "Interface"},
        {"WCH", "CH334R", "Interface"},
        {"WCH", "CH376S", "Interface"},
        {"WCH", "CH395Q", "Interface"},
        {"WCH", "CH182H", "Interface"},
        {"WCH", "CH382L", "Interface"},
        {"WCH", "CH438Q", "Interface"},
        {"WCH", "CH442E", "AnalogSwitch"},
        {"WCH", "CH446Q", "AnalogSwitch"},
        {"WCH", "CH483M", "AnalogSwitch"},
        {"WCH", "CH224K", "PowerManagement"},
        {"WCH", "CH217K", "PowerManagement"},
        {"WCH", "CH455G", "Driver"},
        {"WCH", "CH423S", "Driver"},

        // 3PEAK (思瑞浦)
        {"3PEAK", "TPA1864", "OpAmp"},
        {"3PEAK", "TPH2504-TR", "OpAmp"},
        {"3PEAK", "TP27-SR", "OpAmp"},
        {"3PEAK", "TP5552-VR", "OpAmp"},
        {"3PEAK", "TP181A1-CR", "OpAmp"},
        {"3PEAK", "TPA132Q-SR", "OpAmp"},
        {"3PEAK", "TPA5562Q", "OpAmp"},
        {"3PEAK", "TPA9361", "OpAmp"},
        {"3PEAK", "TPCMP231Q", "Comparator"},
        {"3PEAK", "TP1941-TR", "Comparator"},
        {"3PEAK", "TP2021A", "Comparator"},
        {"3PEAK", "TPA2031Q", "Comparator"},
        {"3PEAK", "TPC5120Q", "AnalogIC"},
        {"3PEAK", "TPC6160SQ", "AnalogIC"},
        {"3PEAK", "TPAFE51760", "AnalogIC"},
        {"3PEAK", "3PD5651E", "AnalogIC"},
        {"3PEAK", "3PA1030", "AnalogIC"},
        {"3PEAK", "TPL8031Q-S", "PowerManagement"},
        {"3PEAK", "TPL51200-S", "PowerManagement"},
        {"3PEAK", "TPL910A", "PowerManagement"},
        {"3PEAK", "TPR33-SO1R", "PowerManagement"},
        {"3PEAK", "TPR7025", "PowerManagement"},
        {"3PEAK", "TPP362070Q", "PowerManagement"},
        {"3PEAK", "TPQ50551Q", "PowerManagement"},
        {"3PEAK", "TPE15017", "PowerManagement"},
        {"3PEAK", "TPM6501Q", "PowerManagement"},
        {"3PEAK", "TPV809-L", "PowerManagement"},
        {"3PEAK", "TPV6823Q", "PowerManagement"},
        {"3PEAK", "TPK1031", "PowerManagement"},
        {"3PEAK", "TPS42S40Q", "PowerManagement"},
        {"3PEAK", "TPS14P50", "PowerManagement"},
        {"3PEAK", "TPS65R01Q", "PowerManagement"},
        {"3PEAK", "TPW20400QQ", "PowerManagement"},
        {"3PEAK", "TPB4056B", "PowerManagement"},
        {"3PEAK", "TPB76116-QP5R", "PowerManagement"},
        {"3PEAK", "TPB79818Q", "PowerManagement"},
        {"3PEAK", "TPW4053-SR", "AnalogSwitch"},
        {"3PEAK", "TPW3157A", "AnalogSwitch"},
        {"3PEAK", "TPT1051H", "Interface"},
        {"3PEAK", "TPT1042VQ", "Interface"},
        {"3PEAK", "TPT1021Q", "Interface"},
        {"3PEAK", "TPT485E", "Interface"},
        {"3PEAK", "TPT75176H", "Interface"},
        {"3PEAK", "TPT29606", "Interface"},
        {"3PEAK", "TPT7660F-SOFR", "Isolator"},
        {"3PEAK", "TPT7720-SOBR", "Isolator"},
        {"3PEAK", "TPA8001", "Isolator"},
        {"3PEAK", "TPA8101", "Isolator"},
        {"3PEAK", "TPM27524Q", "Driver"},
        {"3PEAK", "TPM8837C", "Driver"},
        {"3PEAK", "TPM2003C", "Driver"},
        {"3PEAK", "TPTMP75-SO1R", "Sensor"},
        {"3PEAK", "TPA626", "Sensor"},
        {"3PEAK", "TPAFE411", "Sensor"},
        {"3PEAK", "TPF632", "Filter"},
        {"3PEAK", "TPAEF0040", "Filter"},
        {"3PEAK", "TPL0401A", "POT"},
        {"3PEAK", "T74L1G08Q", "LogicGate"},
        {"3PEAK", "TPR8200", "Resistor"},
        {"3PEAK", "TPZS012N10S-TO1R", "MOSFET"},
        {"3PEAK", "TPZT3400", "MOSFET"},

        // GM (共模半导体 / GONGMOSEMI)
        {"GM", "GM1200ACPZ", "LDO"},
        {"GM", "GM1203AACPZ-1-R7", "LDO"},
        {"GM", "GM1206AUJZ-R7", "LDO"},
        {"GM", "GM1301ACPZ-R7", "LDO"},
        {"GM", "GM1402AUJZ-R7", "LDO"},
        {"GM", "GM1415ACPZ-R7", "LDO"},
        {"GM", "GM1501ACPZ", "LDO"},
        {"GM", "GM2400ACPZ-R7", "BUCK"},
        {"GM", "GM24061WBACP-1-R7", "BUCK"},
        {"GM", "GM2500ACPZ-R7", "BUCK"},
        {"GM", "GM2506ACPZ", "BUCK"},
        {"GM", "GM62002", "PWRMOD"},
        {"GM", "GM6403A", "PWRMOD"},
        {"GM", "GM6503L", "PWRMOD"},
        {"GM", "GM7210", "VREF"},
        {"GM", "GM7400", "VREF"},
        {"GM", "GM7401", "VREF"},
        {"GM", "GM3501", "ADC"},
        {"GM", "GM5201", "DAC"},
        {"GM", "GM4500", "OpAmp"},
        {"GM", "GM45002", "OpAmp"},
        {"GM", "GM45012", "OpAmp"},
        {"GM", "GM358", "OpAmp"},
        {"GM", "GM393", "Comparator"},
        {"GM", "GM809", "PowerManagement"},
    };
    for (const auto& vc : vendor_cases)
    {
        const std::string captured_vendor = vc.vendor;
        const std::string captured_part = vc.part;
        const std::string captured_expected_type = vc.expected_type;
        CAPTURE(captured_vendor);
        CAPTURE(captured_part);
        CAPTURE(captured_expected_type);
        MatchSample by_name;
        by_name.name = vc.part;
        by_name.reference = "U";
        const auto name_decision = snapshot->evaluate(by_name);
        CAPTURE(name_decision.type_id);
        CHECK(name_decision.status == MatchStatus::Matched);
        CHECK(name_decision.type_id == vc.expected_type);

        MatchSample by_model;
        by_model.name = "CustomSymbolName";
        by_model.model = vc.part;
        by_model.reference = "U";
        const auto model_decision = snapshot->evaluate(by_model);
        CAPTURE(model_decision.type_id);
        CHECK(model_decision.status == MatchStatus::Matched);
        CHECK(model_decision.type_id == vc.expected_type);
    }
    for (const auto& rule : snapshot->config().rules)
    {
        auto pattern = rule.pattern;
        std::transform(pattern.begin(), pattern.end(), pattern.begin(),
                       [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
        for (const auto* term : {"capzero", "greenpak", "spartan", "onion", "sla7042m",
                 "icoupler", "nexfet", "hexfet", "omnifet", "vipower", "proslic", "enc ethernet",
                 "ezradiopro", "trupwr", "twelite", "fv-1", "timerblox", "smartrectifier",
                 "linkswitch", "tinyswitch", "topswitch", "silent switcher"})
        {
            CAPTURE(rule.id);
            CAPTURE(term);
            CHECK(pattern.find(term) == std::string::npos);
        }
    }
}

TEST_CASE_FIXTURE(U04AFixture, "U04-A retired matching target IDs map to current fallback categories")
{
    const std::string legacy = u04a_config(
        nlohmann::json::array({u04a_rule("legacy-converter", "name", "^MIXED$", "DataConverter"),
                               u04a_rule("legacy-regulator", "name", "^REG$", "VoltageRegulator")}),
        nlohmann::json::array({u04a_exception("legacy-converter-ex", "name", "OLD_CONV", "DataConverter"),
                               u04a_exception("legacy-regulator-ex", "name", "OLD_VREG", "VoltageRegulator")}),
        0);

    auto parsed = classifier::parse_matching_config_json(legacy);
    REQUIRE(parsed.has_value());
    REQUIRE(parsed->rules.size() == 2);
    REQUIRE(parsed->exceptions.size() == 2);
    CHECK(parsed->rules[0].type_id == "AnalogIC");
    CHECK(parsed->rules[1].type_id == "PowerManagement");
    CHECK(parsed->exceptions[0].type_id == "AnalogIC");
    CHECK(parsed->exceptions[1].type_id == "PowerManagement");

    const std::string saved = classifier::matching_config_to_json(*parsed);
    CHECK(saved.find("DataConverter") == std::string::npos);
    CHECK(saved.find("VoltageRegulator") == std::string::npos);
    auto compiled = classifier::compile_matching_config(*parsed, classifier::registry_has_component_type);
    REQUIRE(compiled.has_value());

    MatchSample sample;
    sample.name = "OLD_CONV";
    CHECK((*compiled)->evaluate(sample).type_id == "AnalogIC");
    sample.name = "OLD_VREG";
    CHECK((*compiled)->evaluate(sample).type_id == "PowerManagement");
}


// ============================================================
// Phase 1 Acceptance: R10 — 普通导入与编辑相遇（同源提交/回滚 + 无关路径不阻塞）
// ============================================================
TEST_CASE_FIXTURE(LibraryFixture, "PHASE1 R10 concurrent edit and import serialize on the same source without importing uncommitted bytes")
{
    const auto owner = group(false, false);

    auto run_race = [&](bool edit_commits)
    {
        const fs::path target = temp.path() / (edit_commits ? "r10_commit" : "r10_rollback") /
                                "Race.kicad_sym";
        const std::string v1 =
            "(kicad_symbol_lib (version 20231120)\n"
            "  (symbol \"ORIG_SYM\" (property \"Reference\" \"R\") (property \"Footprint\" \"\"))\n)\n";
        const std::string v2 =
            "(kicad_symbol_lib (version 20231120)\n"
            "  (symbol \"EDITED_SYM\" (property \"Reference\" \"R\") (property \"Footprint\" \"\"))\n)\n";
        write(target, v1);

        // 先为该目录登记可写组件库，并完成初始导入
        std::string pkg_id;
        {
            auto session = db->session();
            storage::ComponentLibraryRepository::ComponentLibrary cl;
            cl.name = edit_commits ? "R10CommitPkg" : "R10RollbackPkg";
            cl.symbol_path = storage::path_to_utf8(target.parent_path());
            auto ins = storage::ComponentLibraryRepository(session).insert(cl);
            REQUIRE(ins.has_value());
            pkg_id = ins->id;
        }
        {
            services::ImportPipeline init_pipe(*db, nullptr, false, &matching_store);
            auto r0 = init_pipe | services::symbols_from{target.parent_path().string(), pkg_id} |
                      services::execute;
            REQUIRE(r0.ok());
            REQUIRE(r0.symbols == 1);
        }

        // 使用同步屏障精确证明是来源路径锁（而非 writer 锁）阻断并发导入读取未提交文件：
        // 1. import_thread 先完成入口 borrow_writer 与目录扫描，在 symbols_parse 回调处停在屏障（此时不持 DB 锁）；
        // 2. edit_thread 拿来源锁、写 prepared、将磁盘替换为 v2，并在进入 business 前/内挂起；
        // 3. 放行 import_thread 进入 parse_symbol_library -> 直接撞上来源锁（此时完全不碰 DB 锁）；
        // 4. 随后放行 edit_thread 提交或回滚，验证结果严格一致。
        std::mutex sync_mtx;
        std::condition_variable sync_cv;
        bool import_at_parse_barrier = false;
        bool release_import_parse = false;
        bool in_business = false;
        bool release_edit = false;
        std::atomic<bool> parse_finished{false};

        services::ImportPipeline::Result import_res;
        std::thread import_thread([&]
        {
            services::ImportPipeline pipe(*db, nullptr, false, &matching_store,
                                          /*force_reimport=*/true);
            import_res = pipe | services::symbols_from{target.parent_path().string(), pkg_id} |
                         services::progress{[&](const std::string& phase, int completed, int total)
                         {
                             if (phase == "symbols_parse" && completed == 0 && total > 0)
                             {
                                 {
                                     std::lock_guard lk(sync_mtx);
                                     import_at_parse_barrier = true;
                                 }
                                 sync_cv.notify_all();
                                 {
                                     std::unique_lock lk(sync_mtx);
                                     sync_cv.wait_for(lk, std::chrono::seconds(5),
                                                      [&] { return release_import_parse; });
                                 }
                             }
                             else if (phase == "symbols_parse" && total > 0 && completed >= total)
                             {
                                 parse_finished.store(true, std::memory_order_release);
                             }
                         }} |
                         services::execute;
        });

        {
            std::unique_lock lk(sync_mtx);
            REQUIRE(sync_cv.wait_for(lk, std::chrono::seconds(5),
                                     [&] { return import_at_parse_barrier; }));
        }

        // 此时 import_thread 已释放入口 DB 会话并停在 parse 屏障；启动 edit_thread 替换磁盘为 v2
        std::thread edit_thread([&]
        {
            io::SourceMutationService mutations(*db);
            (void) mutations.apply(
                {io::FileChange{.path = target,
                                .content = v2,
                                .expected_digest = io::content_digest(v1),
                                .owner = pkg_id}},
                [&](storage::DbSession& s) -> util::Result<void>
                {
                    {
                        std::lock_guard lk(sync_mtx);
                        in_business = true;
                    }
                    sync_cv.notify_all();
                    {
                        std::unique_lock lk(sync_mtx);
                        sync_cv.wait_for(lk, std::chrono::seconds(5), [&] { return release_edit; });
                    }
                    if (!edit_commits)
                        return std::unexpected(
                            util::Error::make<util::Error::Kind::ServiceError>("forced rollback"));
                    auto syms = storage::SymbolRepository(s).find_all();
                    if (!syms) return std::unexpected(syms.error());
                    for (auto sym : *syms)
                    {
                        if (sym.name() == "ORIG_SYM")
                        {
                            sym.set_name("EDITED_SYM");
                            if (auto u = storage::SymbolRepository(s).update(sym); !u)
                                return u;
                        }
                    }
                    return {};
                });
        });

        {
            std::unique_lock lk(sync_mtx);
            REQUIRE(sync_cv.wait_for(lk, std::chrono::seconds(5), [&] { return in_business; }));
        }
        // 磁盘已是未提交的 v2；记录来源锁竞争计数，放行 import_thread 并确定性等待其真实命中来源锁竞争点
        const std::uint64_t contentions_before = io::source_path_lock_contention_count();
        {
            std::lock_guard lk(sync_mtx);
            release_import_parse = true;
        }
        sync_cv.notify_all();
        const auto wait_deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
        while (io::source_path_lock_contention_count() == contentions_before &&
               std::chrono::steady_clock::now() < wait_deadline)
        {
            std::this_thread::yield();
        }
        // 确定性证明：并发导入线程确实已进入 parse_symbol_library 并阻塞在来源路径锁上，且未能读完未提交文件
        REQUIRE(io::source_path_lock_contention_count() > contentions_before);
        CHECK_FALSE(parse_finished.load(std::memory_order_acquire));

        {
            std::lock_guard lk(sync_mtx);
            release_edit = true;
        }
        sync_cv.notify_all();

        edit_thread.join();
        import_thread.join();

        for (const auto& e : import_res.errors)
            MESSAGE("R10 import error: ", e);
        CHECK(import_res.ok());
        if (edit_commits)
        {
            CHECK(read(target) == v2);
            CHECK(u04b1_count_symbols(*db, "name = 'EDITED_SYM'") == 1);
            CHECK(u04b1_count_symbols(*db, "name = 'ORIG_SYM'") == 0);
        }
        else
        {
            // 编辑回滚后：磁盘回到 v1，数据库绝不能出现未提交的 EDITED_SYM
            CHECK(read(target) == v1);
            CHECK(u04b1_count_symbols(*db, "name = 'ORIG_SYM'") == 1);
            CHECK(u04b1_count_symbols(*db, "name = 'EDITED_SYM'") == 0);
        }
        CHECK(count_rows(*db, "file_mutations") == 0);
        // 校验版本一致、integrity_check=ok、foreign_key_check=0 行
        {
            auto session = db->session();
            auto main_rev = session.current_revision();
            REQUIRE(main_rev.has_value());
            CHECK(*main_rev == db->data_version());
            sqlite3_stmt* st = nullptr;
            REQUIRE(sqlite3_prepare_v2(session.handle(), "PRAGMA integrity_check", -1, &st, nullptr) == SQLITE_OK);
            REQUIRE(sqlite3_step(st) == SQLITE_ROW);
            CHECK(std::string(reinterpret_cast<const char*>(sqlite3_column_text(st, 0))) == "ok");
            sqlite3_finalize(st);
            st = nullptr;
            REQUIRE(sqlite3_prepare_v2(session.handle(), "PRAGMA foreign_key_check", -1, &st, nullptr) == SQLITE_OK);
            CHECK(sqlite3_step(st) == SQLITE_DONE);
            sqlite3_finalize(st);
        }
    };

    SUBCASE("edit commits while import waits on source lock") { run_race(true); }
    SUBCASE("edit rolls back while import waits on source lock — no uncommitted bytes imported")
    {
        run_race(false);
    }

    SUBCASE("unrelated source import proceeds while another path has an in-flight prepared record")
    {
        const fs::path other_dir = temp.path() / "r10_unrelated";
        const fs::path other_file = other_dir / "Independent.kicad_sym";
        write(other_file,
              "(kicad_symbol_lib (version 20231120)\n"
              "  (symbol \"INDEP\" (property \"Reference\" \"R\") (property \"Footprint\" \"\"))\n)\n");
        // 另一路径存在正常在途的 prepared 日志，不应阻断无关来源导入
        insert_mutation_log(*db, "m-other-path-in-flight", "prepared",
                            "{\"operation\":\"m-other\",\"files\":[{\"path\":\"other.kicad_sym\","
                            "\"temp\":\"other.tmp\",\"backup\":\"other.bak\",\"existed\":true,"
                            "\"remove\":false,\"old_digest\":\"0123456789ABCDEF\","
                            "\"new_digest\":\"FEDCBA9876543210\"}]}");
        CHECK_FALSE(db->writer_halted());
        services::ImportPipeline pipe(*db, nullptr, false, &matching_store);
        auto res = pipe | services::symbols_from{other_dir.string(), owner} | services::execute;
        CHECK(res.ok());
        CHECK(res.symbols == 1);
        CHECK(u04b1_count_symbols(*db, "name = 'INDEP'") == 1);
    }

    SUBCASE("P0 #4 queued force-import cannot write import_link_state.dirty after prior writer halts uncertain")
    {
        const fs::path sym_dir = temp.path() / "p0_4_queued";
        write(sym_dir / "Queued.kicad_sym",
              "(kicad_symbol_lib (version 20231120)\n"
              "  (symbol \"QUEUED\" (property \"Reference\" \"R\") (property \"Footprint\" \"\"))\n)\n");
        // 先将 import_link_state.dirty 归零
        {
            auto s = db->session();
            REQUIRE(s.begin().has_value());
            REQUIRE(sqlite3_exec(s.handle(), "UPDATE import_link_state SET dirty=0 WHERE id=1",
                                 nullptr, nullptr, nullptr) == SQLITE_OK);
            REQUIRE(s.commit().has_value());
        }

        std::mutex mtx;
        std::condition_variable cv;
        bool writer_holding = false;
        bool finish_writer = false;

        // 线程 A 持 writer，并在放行后经真实 WAL hook 触发 uncertain 停写门禁
        std::thread holder([&]
        {
            auto s = db->session();
            REQUIRE(s.begin().has_value());
            REQUIRE(sqlite3_exec(s.handle(),
                                 "INSERT INTO libraries(id,name,file_path) VALUES('h-lib','H','')",
                                 nullptr, nullptr, nullptr) == SQLITE_OK);
            sqlite3_wal_hook(
                s.handle(),
                [](void*, sqlite3*, const char*, int) -> int { return SQLITE_IOERR; }, nullptr);
            {
                std::lock_guard lk(mtx);
                writer_holding = true;
            }
            cv.notify_all();
            {
                std::unique_lock lk(mtx);
                cv.wait_for(lk, std::chrono::seconds(5), [&] { return finish_writer; });
            }
            auto c = s.commit();
            sqlite3_wal_hook(s.handle(), nullptr, nullptr);
            CHECK_FALSE(c.has_value());
            CHECK(c.error().uncertain());
        });

        {
            std::unique_lock lk(mtx);
            REQUIRE(cv.wait_for(lk, std::chrono::seconds(5), [&] { return writer_holding; }));
        }

        // 线程 B 发起强制导入：入口时 writer 尚未 halted，确定性等待其真实命中 borrow_writer 竞争点
        const std::uint64_t writer_contentions_before = db->writer_lock_contentions();
        services::ImportPipeline::Result queued_res;
        std::thread queued_import([&]
        {
            services::ImportPipeline pipe(*db, nullptr, false, &matching_store,
                                          /*force_reimport=*/true);
            queued_res = pipe | services::symbols_from{sym_dir.string(), owner} | services::execute;
        });

        const auto wait_deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
        while (db->writer_lock_contentions() == writer_contentions_before &&
               std::chrono::steady_clock::now() < wait_deadline)
        {
            std::this_thread::yield();
        }
        // 确定性证明：排队强制导入已越过入口检查并阻塞在 borrow_writer 互斥锁上
        REQUIRE(db->writer_lock_contentions() > writer_contentions_before);
        {
            std::lock_guard lk(mtx);
            finish_writer = true;
        }
        cv.notify_all();
        holder.join();
        queued_import.join();

        CHECK(db->writer_halted());
        CHECK_FALSE(queued_res.ok());
        // 核心断言：排队的强制导入绝不可绕过停写门禁把 import_link_state.dirty 改回 1
        CHECK(audit_scalar_int(*db, "SELECT dirty FROM import_link_state WHERE id=1") == 0);
    }

    SUBCASE("P1 #5 footprint 3D model candidate drift between parse and write aborts without writing unlocked path")
    {
        const fs::path pretty = temp.path() / "DriftPkg.pretty";
        const fs::path model_root = temp.path() / "drift_models";
        const fs::path lower_model = model_root / "DriftPart.step";
        const fs::path higher_model = pretty / "DriftPart.step";
        write(lower_model, "ISO-10303-21;\n/* lower priority root */\n");
        const fs::path fp_file = pretty / "DriftFP.kicad_mod";
        write(fp_file,
              "(footprint \"DriftFP\" (layer \"F.Cu\")\n"
              "  (model \"DriftPart.step\" (offset (xyz 0 0 0)))\n)\n");

        // 在 parse 完成、write_footprint 开始前（footprints 进度回调 0/1）往高优先级目录抢建同名模型，制造候选漂移
        bool injected_drift = false;
        services::ImportPipeline pipe(*db, nullptr, false, &matching_store);
        auto first = pipe | services::footprints_from{pretty.string()} |
                     services::models_from{model_root.string()} |
                     services::progress{[&](const std::string& phase, int completed, int total)
                     {
                         if (!injected_drift && phase == "footprints" && completed == 0 && total > 0)
                         {
                             injected_drift = true;
                             write(higher_model, "ISO-10303-21;\n/* higher priority drift */\n");
                         }
                     }} |
                     services::execute;

        REQUIRE(injected_drift);
        CHECK_FALSE(first.ok());
        CHECK(first.footprints == 0);
        // 绝不能把未持来源锁的漂移模型 higher_model 写进 models_3d 或关联表
        CHECK(audit_scalar_int(*db, "SELECT COUNT(*) FROM footprints WHERE name='DriftFP'") == 0);
        CHECK(audit_scalar_int(*db, "SELECT COUNT(*) FROM footprint_model_links") == 0);
        {
            auto s = db->session();
            auto models = storage::Model3DRepository(s).find_all();
            REQUIRE(models.has_value());
            for (const auto& m : *models)
                CHECK(storage::source_key(m.file_path()) != storage::source_key(higher_model));
        }

        // 再次导入时新候选被正确锁定并干净落库
        services::ImportPipeline retry(*db, nullptr, false, &matching_store);
        auto second = retry | services::footprints_from{pretty.string()} |
                      services::models_from{model_root.string()} | services::execute;
        CHECK(second.ok());
        CHECK(second.footprints == 1);
        CHECK(audit_scalar_int(*db, "SELECT COUNT(*) FROM footprints WHERE name='DriftFP'") == 1);
        CHECK(audit_scalar_int(*db, "SELECT COUNT(*) FROM footprint_model_links") == 1);
    }
}

namespace
{
void phase3_check_db_clean(storage::Database& db)
{
    auto session = db.session();
    sqlite3* h = session.handle();
    {
        sqlite3_stmt* st = nullptr;
        REQUIRE(sqlite3_prepare_v2(h, "PRAGMA integrity_check", -1, &st, nullptr) == SQLITE_OK);
        REQUIRE(sqlite3_step(st) == SQLITE_ROW);
        const char* txt = reinterpret_cast<const char*>(sqlite3_column_text(st, 0));
        CHECK(std::string(txt ? txt : "") == "ok");
        CHECK(sqlite3_step(st) == SQLITE_DONE);
        sqlite3_finalize(st);
    }
    {
        sqlite3_stmt* st = nullptr;
        REQUIRE(sqlite3_prepare_v2(h, "PRAGMA foreign_key_check", -1, &st, nullptr) == SQLITE_OK);
        int violations = 0;
        int rc = SQLITE_OK;
        while ((rc = sqlite3_step(st)) == SQLITE_ROW)
            ++violations;
        sqlite3_finalize(st);
        CHECK(rc == SQLITE_DONE);
        CHECK(violations == 0);
    }
}
}  // namespace

TEST_CASE_FIXTURE(LibraryFixture, "PHASE3 3D model batch boundaries preserve UUIDs, revisions and mtimes")
{
    int n = 0;
    SUBCASE("0 models") { n = 0; }
    SUBCASE("1 model") { n = 1; }
    SUBCASE("255 models") { n = 255; }
    SUBCASE("256 models") { n = 256; }
    SUBCASE("257 models") { n = 257; }

    const auto root = temp.path() / "phase3_models_bounds";
    fs::create_directories(root);
    for (int i = 0; i < n; ++i)
        write(root / ("Part-" + std::to_string(i) + ".step"), "solid part");

    const auto start_rev = db->data_version();
    std::vector<int64_t> published;
    db->set_data_observer([&](int64_t rev) { published.push_back(rev); });

    int completed = -1;
    auto run = [&](bool force)
    {
        services::ImportPipeline pipe(*db, nullptr, false, &matching_store, force);
        completed = -1;
        pipe | services::progress{[&](const std::string& phase, int current, int total)
                                  {
                                      if (phase != "models")
                                          return;
                                      CHECK(total == n);
                                      CHECK(current == completed + 1);
                                      completed = current;
                                  }};
        return pipe | services::models_from{storage::path_to_utf8(root)} | services::execute;
    };

    const auto first = run(false);
    REQUIRE(first.ok());
    CHECK(first.models_3d == n);
    CHECK(first.failed_files == 0);
    CHECK(completed == n);
    CHECK(count_rows(*db, "models_3d") == n);
    CHECK(u04b1_imported_files(*db) == n);
    const int expected_batches = n == 0 ? 0 : (n <= 256 ? 1 : 2);
    CHECK(db->data_version() == start_rev + expected_batches);
    CHECK(static_cast<int>(published.size()) == expected_batches);
    db->set_data_observer(nullptr);

    auto read_identities = [&]
    {
        std::map<std::string, std::string> rows;
        auto session = db->session();
        auto models = storage::Model3DRepository(session).find_all();
        REQUIRE(models.has_value());
        for (const auto& m : *models)
            rows.emplace(storage::path_to_utf8(m.file_path()), m.id());
        return rows;
    };
    const auto initial_ids = read_identities();
    CHECK(static_cast<int>(initial_ids.size()) == n);

    const auto warm = run(false);
    CHECK(warm.ok());
    CHECK(warm.models_3d == 0);
    CHECK(warm.skipped == 0);  // IC-022: scan skipped stays internal, does not pollute Result.skipped
    CHECK(completed == n);
    CHECK(db->data_version() == start_rev + expected_batches);

    const auto forced = run(true);
    CHECK(forced.ok());
    CHECK(forced.models_3d == n);
    CHECK(completed == n);
    CHECK(read_identities() == initial_ids);
    CHECK(db->data_version() == start_rev + expected_batches);
    phase3_check_db_clean(*db);
}

TEST_CASE_FIXTURE(LibraryFixture, "PHASE3 3D model batch cancellation rolls back uncommitted batch and resumes cleanly")
{
    const auto root = temp.path() / "phase3_cancel_models";
    int total_models = 257;
    int cancel_at = 1;
    SUBCASE("cancel on first file") { cancel_at = 1; }
    SUBCASE("cancel right before first batch commit") { cancel_at = 256; }
    SUBCASE("cancel right after first batch commit") { cancel_at = 257; }
    SUBCASE("cancel right after final file release before pre-commit verification")
    {
        total_models = 4;
        cancel_at = 4;
    }

    for (int i = 0; i < total_models; ++i)
        write(root / (std::to_string(i) + ".step"), "solid");

    std::atomic<bool> stop{false};
    int completed = 0;
    std::string terminal;
    const auto start_rev = db->data_version();
    services::ImportPipeline pipe(*db, &stop, false, &matching_store);
    pipe | services::progress{[&](const std::string& phase, int current, int)
                              {
                                  if (phase == "models")
                                  {
                                      completed = current;
                                      if (current == cancel_at)
                                          stop.store(true);
                                  }
                                  terminal = phase;
                              }};
    const auto res = pipe | services::models_from{storage::path_to_utf8(root)} | services::execute;
    REQUIRE(stop.load());
    CHECK(terminal == "cancelled");
    CHECK(completed == cancel_at);
    const int expected_committed = (total_models == 257 && cancel_at == 257) ? 256 : 0;
    CHECK(res.models_3d == expected_committed);
    CHECK(res.failed_files == 0);
    CHECK(res.error_count == 0);
    CHECK(count_rows(*db, "models_3d") == expected_committed);
    CHECK(u04b1_imported_files(*db) == expected_committed);
    CHECK(db->data_version() == start_rev + (expected_committed > 0 ? 1 : 0));

    services::ImportPipeline resume(*db, nullptr, false, &matching_store);
    const auto resumed =
        resume | services::models_from{storage::path_to_utf8(root)} | services::execute;
    CHECK(resumed.ok());
    CHECK(resumed.models_3d == total_models - expected_committed);
    CHECK(count_rows(*db, "models_3d") == total_models);
    CHECK(u04b1_imported_files(*db) == total_models);
    phase3_check_db_clean(*db);
}

TEST_CASE_FIXTURE(LibraryFixture, "PHASE3 3D model batch isolates first middle last failures and retries same mtime")
{
    const auto root = temp.path() / "phase3_fail_models";
    bool fail_all = false;
    bool fail_rollback = false;
    SUBCASE("first middle and last fail") { fail_all = false; }
    SUBCASE("more than 100 failures bound error details") { fail_all = true; }
    SUBCASE("failed outer rollback stops before the next batch")
    {
        fail_all = true;
        fail_rollback = true;
    }

    for (int i = 0; i < 257; ++i)
        write(root / (std::to_string(i) + ".step"), "solid data");

    int attempts = 0;
    {
        auto session = db->session();
        REQUIRE(sqlite3_create_function(
                    session.handle(), "p3_attempt", 0, SQLITE_UTF8, &attempts,
                    [](sqlite3_context* ctx, int, sqlite3_value**)
                    {
                        sqlite3_result_int(ctx, ++*static_cast<int*>(sqlite3_user_data(ctx)));
                    },
                    nullptr, nullptr) == SQLITE_OK);
    }
    const std::string cond = fail_all ? "p3_attempt() > 0" : "p3_attempt() IN (1, 129, 257)";
    u04b1_raw_exec(*db, "CREATE TRIGGER p3_reject_models BEFORE INSERT ON models_3d WHEN " + cond +
                            " BEGIN SELECT RAISE(ABORT, 'blocked model'); END");

    auto run = [&]
    {
        services::ImportPipeline pipe(*db, nullptr, false, &matching_store);
        return pipe | services::models_from{storage::path_to_utf8(root)} | services::execute;
    };

    const auto start_rev = db->data_version();
    std::optional<U04B1Authorizer> deny;
    if (fail_rollback)
        deny.emplace(*db, &u04b1_deny_first_rollback);
    const auto first = run();
    if (deny)
    {
        deny->remove();
        CHECK(deny->hits.load() == 2);
    }
    {
        auto session = db->session();
        REQUIRE(sqlite3_create_function(session.handle(), "p3_attempt", 0, SQLITE_UTF8, nullptr,
                                        nullptr, nullptr, nullptr) == SQLITE_OK);
    }
    const int attempted = fail_rollback ? 256 : 257;
    CHECK(attempts == attempted);
    const int expected_failed = fail_all ? attempted : 3;
    CHECK_FALSE(first.ok());
    CHECK(first.failed_files == static_cast<std::uint64_t>(expected_failed));
    CHECK(first.error_count ==
          static_cast<std::uint64_t>(expected_failed + (fail_rollback ? 1 : 0)));
    CHECK(static_cast<int>(first.errors.size()) == std::min(100, expected_failed));
    CHECK(first.models_3d == attempted - expected_failed);
    CHECK(count_rows(*db, "models_3d") == attempted - expected_failed);
    CHECK(u04b1_imported_files(*db) == attempted - expected_failed);
    if (!fail_all)
        CHECK(db->data_version() > start_rev);  // IC-027: partial success advances revision
    else
        CHECK(db->data_version() == start_rev);

    // 保留原文件与同 mtime，移除触发器后仅重试未提交的文件
    u04b1_raw_exec(*db, "DROP TRIGGER p3_reject_models");
    const auto retried = run();
    CHECK(retried.ok());
    CHECK(retried.models_3d == expected_failed + (257 - attempted));
    CHECK(count_rows(*db, "models_3d") == 257);
    CHECK(u04b1_imported_files(*db) == 257);
    phase3_check_db_clean(*db);
}

TEST_CASE_FIXTURE(LibraryFixture, "PHASE3 3D model batch separates savepoint and outer transaction faults")
{
    const auto root = temp.path() / "phase3_fault_models";
    for (int i = 0; i < 4; ++i)
        write(root / (std::to_string(i) + ".step"), "content");

    struct Fault
    {
        int action = SQLITE_SAVEPOINT;
        std::string_view op = "BEGIN";
        int deny_at = 2;
        int hits = 0;
        int outer_rollbacks = 0;
        int sp_rollbacks = 0;
    } fault;
    bool fail_write = false;
    bool automatic = false;
    bool deny_begin = false;
    int expected_attempted = 2;

    SUBCASE("deny outer BEGIN stops at the first source")
    {
        fault.action = SQLITE_TRANSACTION;
        fault.op = "BEGIN";
        fault.deny_at = 1;
        deny_begin = true;
        expected_attempted = 1;
    }
    SUBCASE("deny second SAVEPOINT BEGIN") {}
    SUBCASE("deny second SAVEPOINT RELEASE") { fault.op = "RELEASE"; }
    SUBCASE("deny SAVEPOINT ROLLBACK after single-file write failure")
    {
        fault.op = "ROLLBACK";
        fault.deny_at = 1;
        fail_write = true;
    }
    SUBCASE("deny outer TRANSACTION COMMIT rolls back full batch")
    {
        fault.action = SQLITE_TRANSACTION;
        fault.op = "COMMIT";
        fault.deny_at = 1;
        expected_attempted = 4;
    }
    SUBCASE("SQLite RAISE(ROLLBACK) stops batch without redundant rollback")
    {
        automatic = true;
        fail_write = true;
        fault.op = "ROLLBACK";
    }

    if (fail_write)
    {
        u04b1_raw_exec(*db, "CREATE TRIGGER p3_second_bad BEFORE INSERT ON models_3d "
                            "WHEN (SELECT COUNT(*) FROM models_3d)=1 BEGIN SELECT RAISE(" +
                                std::string(automatic ? "ROLLBACK" : "ABORT") +
                                ", 'second model blocked'); END");
    }

    const auto start_rev = db->data_version();
    {
        auto session = db->session();
        REQUIRE(sqlite3_set_authorizer(
                    session.handle(),
                    [](void* state, int action, const char* op, const char*, const char*,
                       const char*)
                    {
                        auto& f = *static_cast<Fault*>(state);
                        if (!op)
                            return SQLITE_OK;
                        const std::string_view cmd(op);
                        if (action == SQLITE_TRANSACTION && cmd == "ROLLBACK")
                            ++f.outer_rollbacks;
                        if (action == SQLITE_SAVEPOINT && cmd == "ROLLBACK")
                            ++f.sp_rollbacks;
                        if (action == f.action && cmd == f.op && ++f.hits == f.deny_at)
                            return SQLITE_DENY;
                        return SQLITE_OK;
                    },
                    &fault) == SQLITE_OK);
    }

    int processed = 0;
    services::ImportPipeline pipe(*db, nullptr, false, &matching_store);
    pipe | services::progress{[&](const std::string& phase, int current, int)
                              {
                                  if (phase == "models")
                                      processed = current;
                              }};
    const auto res = pipe | services::models_from{storage::path_to_utf8(root)} | services::execute;

    {
        auto session = db->session();
        REQUIRE(sqlite3_set_authorizer(session.handle(), nullptr, nullptr) == SQLITE_OK);
        CHECK(sqlite3_get_autocommit(session.handle()) == 1);
    }

    CHECK_FALSE(res.ok());
    CHECK(res.models_3d == 0);
    CHECK(res.failed_files == static_cast<std::uint64_t>(expected_attempted));
    CHECK(processed == expected_attempted);
    CHECK(res.error_count == static_cast<std::uint64_t>(fail_write && !automatic ? 2 : 1));
    if (fail_write)
    {
        REQUIRE_FALSE(res.errors.empty());
        CHECK(res.errors.front().find("second model blocked") != std::string::npos);
    }
    CHECK(fault.hits == (automatic ? 0 : fault.deny_at));
    CHECK(fault.outer_rollbacks == (automatic || deny_begin ? 0 : 1));
    CHECK(fault.sp_rollbacks == (fail_write && !automatic ? 1 : 0));
    CHECK(db->data_version() == start_rev);
    CHECK(count_rows(*db, "models_3d") == 0);
    CHECK(u04b1_imported_files(*db) == 0);

    if (fail_write)
        u04b1_raw_exec(*db, "DROP TRIGGER p3_second_bad");

    services::ImportPipeline retry(*db, nullptr, false, &matching_store);
    const auto recovered =
        retry | services::models_from{storage::path_to_utf8(root)} | services::execute;
    CHECK(recovered.ok());
    CHECK(recovered.models_3d == 4);
    CHECK(count_rows(*db, "models_3d") == 4);
    CHECK(u04b1_imported_files(*db) == 4);
    phase3_check_db_clean(*db);
}

TEST_CASE_FIXTURE(LibraryFixture, "PHASE3 3D model UTF-8 paths, footprint refs, aliases, hardlinks and ambiguity")
{
    SUBCASE("UTF-8 Chinese path, footprint ref before scan, alias reuse, and duplicate UUID ambiguity")
    {
        const auto model_root = temp.path() / u8"模型目录";
        const auto pretty = temp.path() / u8"我的器件.pretty";
        const auto path = model_root / u8"混合Case.step";
        const auto fp = pretty / u8"引脚.kicad_mod";
        write(path, "solid");
        write(fp, "(footprint \"Part\" (layer \"F.Cu\") (model \"${KICAD10_3DMODEL_DIR}/混合Case.step\"))");

        int seeds = 0;
        SUBCASE("footprint ref precedes scan without double-counting") { seeds = 0; }
        SUBCASE("single registered non-canonical alias preserves UUID and stored path") { seeds = 1; }
        SUBCASE("two UUIDs pointing to same file report ambiguity even with exact match") { seeds = 2; }

        const auto alias = model_root / "." / path.filename();
        std::string original_id;
        if (seeds >= 1)
        {
            auto session = db->session();
            storage::Model3DRepository models(session);
            core::Model3D m;
            m.set_file_path(alias);
            m.set_format("step");
            auto ins = models.insert(m);
            REQUIRE(ins.has_value());
            original_id = ins->id();
            if (seeds == 2)
            {
                core::Model3D dup;
                dup.set_file_path(path);
                dup.set_format("step");
                REQUIRE(models.insert(dup).has_value());
            }
        }

        auto run = [&](bool force)
        {
            services::ImportPipeline pipe(*db, nullptr, false, &matching_store, force);
            return pipe | services::footprints_from{storage::path_to_utf8(pretty)} |
                   services::models_from{storage::path_to_utf8(model_root)} | services::execute;
        };

        const auto first = run(true);
        if (seeds == 2)
        {
            CHECK_FALSE(first.ok());
            CHECK(first.models_3d == 0);
            CHECK(first.footprints == 0);
            CHECK(first.failed_files == 2);
            CHECK(count_rows(*db, "models_3d") == 2);
            CHECK(count_rows(*db, "footprint_model_links") == 0);
            CHECK(u04b1_imported_files(*db) == 0);
            REQUIRE_FALSE(first.errors.empty());
            CHECK(first.errors.front().find("ambiguous") != std::string::npos);
            phase3_check_db_clean(*db);
            return;
        }

        if (!first.ok())
            MESSAGE(first.errors.front());
        REQUIRE(first.ok());
        CHECK(first.footprints == 1);
        CHECK(first.models_3d == 1);
        CHECK(count_rows(*db, "models_3d") == 1);
        CHECK(count_rows(*db, "footprint_model_links") == 1);
        const auto saved_utf8 = storage::path_to_utf8(seeds ? alias : fs::weakly_canonical(path));
        {
            auto session = db->session();
            auto model = storage::Model3DRepository(session).find_by_path(saved_utf8);
            REQUIRE(model.has_value());
            if (seeds)
                CHECK(model->id() == original_id);
            // Windows 折叠键绝不写回原路径
            CHECK(storage::path_to_utf8(model->file_path()) == saved_utf8);
            auto fps = storage::FootprintRepository(session).find_all();
            REQUIRE(fps.has_value());
            REQUIRE(fps->size() == 1);
            CHECK(fps->front().library_path() == storage::path_to_utf8(fp));
            CHECK(fps->front().footprint_lib_name() == "我的器件");
            auto links =
                storage::RelationshipRepository(session).find_models_for_footprint(fps->front().id());
            REQUIRE(links.has_value());
            REQUIRE(links->size() == 1);
            CHECK(links->front() == model->id());
        }
        const auto snapshots = u04b1_imported_map(*db);
        CHECK(snapshots.size() == 2);
        CHECK(snapshots.contains(saved_utf8));
        CHECK(snapshots.contains(storage::path_to_utf8(fp)));

        const auto warm = run(false);
        CHECK(warm.ok());
        CHECK(warm.models_3d == 0);
        CHECK(warm.footprints == 0);
        CHECK(warm.skipped == 1);
        phase3_check_db_clean(*db);
    }

    SUBCASE("hard link alias reuses single UUID and rejects duplicate UUIDs for same file")
    {
        const auto file = temp.path() / "phase3_hardlinks" / "Actual.step";
        auto first = model_file("original.step");
        fs::create_directories(file.parent_path());
        fs::create_hard_link(first.file_path(), file);
        REQUIRE(fs::equivalent(first.file_path(), file));

        bool ambiguous = false;
        SUBCASE("single physical model via hardlink") { ambiguous = false; }
        SUBCASE("two stored UUIDs on same physical model via hardlink")
        {
            ambiguous = true;
            auto session = db->session();
            core::Model3D dup;
            dup.set_file_path(file);
            dup.set_format("step");
            REQUIRE(storage::Model3DRepository(session).insert(dup).has_value());
        }

        services::ImportPipeline pipe(*db, nullptr, false, &matching_store);
        const auto res = pipe | services::models_from{storage::path_to_utf8(file.parent_path())} |
                         services::execute;
        CHECK(res.ok() == !ambiguous);
        CHECK(res.models_3d == (ambiguous ? 0 : 1));
        CHECK(res.failed_files == static_cast<std::uint64_t>(ambiguous ? 1 : 0));
        CHECK(count_rows(*db, "models_3d") == (ambiguous ? 2 : 1));
        const auto map = u04b1_imported_map(*db);
        CHECK(map.size() == static_cast<std::size_t>(ambiguous ? 0 : 1));
        if (!ambiguous)
            CHECK(map.contains(storage::path_to_utf8(first.file_path())));
        {
            auto session = db->session();
            auto stored = storage::Model3DRepository(session).find_by_id(first.id());
            REQUIRE(stored.has_value());
            CHECK(stored->file_path() == first.file_path());
        }
        if (!ambiguous)
        {
            // 同批硬链接与跨根重复扫描在 force=true 下也不重复计数
            const auto peer = file.parent_path() / "PeerHardlink.step";
            fs::create_hard_link(first.file_path(), peer);
            services::ImportPipeline forced(*db, nullptr, false, &matching_store, true);
            const auto f_res =
                forced | services::models_from{storage::path_to_utf8(file.parent_path())} |
                services::models_from{storage::path_to_utf8(first.file_path().parent_path())} |
                services::execute;
            CHECK(f_res.ok());
            CHECK(f_res.models_3d == 1);
            CHECK(count_rows(*db, "models_3d") == 1);
        }
        phase3_check_db_clean(*db);
    }
}

TEST_CASE_FIXTURE(LibraryFixture, "PHASE3 a replaced model cannot publish the old scan or its mtime")
{
    const auto root = temp.path() / "phase3_changing_model";
    struct Replacement
    {
        fs::path path;
        fs::path backup;
        fs::path incoming;
        bool in_place = false;
        fs::file_time_type original_stamp{};
        bool attempted = false;
        std::error_code error;

        void apply()
        {
            if (attempted)
                return;
            attempted = true;
            if (in_place)
            {
                // 原地等长覆写并恢复精确 mtime，保持同一 FileID / inode
                std::fstream f(path, std::ios::in | std::ios::out | std::ios::binary);
                if (!f)
                {
                    error = std::make_error_code(std::errc::io_error);
                    return;
                }
                f.seekp(0);
                f.write("solid B", 7);
                f.flush();
                f.close();
                if (!f)
                {
                    error = std::make_error_code(std::errc::io_error);
                    return;
                }
                fs::last_write_time(path, original_stamp, error);
                return;
            }
            fs::rename(path, backup, error);
            if (!error)
                fs::rename(incoming, path, error);
        }
    } change{root / "One.step", temp.path() / "old_model.step", temp.path() / "new_model.step"};

    write(change.path, "solid A");
    write(change.incoming, "solid B");
    const auto stamp = fs::last_write_time(change.path);
    change.original_stamp = stamp;
    fs::last_write_time(change.incoming, stamp);
    enum class Window
    {
        BeforeBegin,
        DuringModelInsert,
        DuringSnapshotUpsert,
        AfterFirstRelease,
        InPlaceSameFileId
    };
    Window window = Window::BeforeBegin;
    SUBCASE("same time and size before BEGIN") { window = Window::BeforeBegin; }
    SUBCASE("same time and size during model insert") { window = Window::DuringModelInsert; }
    SUBCASE("same time and size during imported_files upsert before COMMIT")
    {
        window = Window::DuringSnapshotUpsert;
    }
    SUBCASE("same time and size on already-RELEASEd item during second file write before COMMIT")
    {
        window = Window::AfterFirstRelease;
    }
    SUBCASE("in-place same-length same-mtime overwrite preserving FileID caught by pre-commit digest")
    {
        window = Window::InPlaceSameFileId;
        change.in_place = true;
    }
    const auto two_path = root / "Two.step";
    if (window == Window::AfterFirstRelease)
    {
        write(two_path, "solid A");
        fs::last_write_time(two_path, stamp);
    }
    const int total_files = (window == Window::AfterFirstRelease) ? 2 : 1;

    struct HookCtx
    {
        Replacement* change = nullptr;
        Window window = Window::BeforeBegin;
        fs::path one_path;
        fs::path two_path;
        bool first_target_resolved = false;
        int model_inserts = 0;
    } hook{&change, window, root / "One.step", two_path, false, 0};

    const auto revision = db->data_version();
    {
        auto session = db->session();
        if (window == Window::BeforeBegin)
        {
            REQUIRE(sqlite3_set_authorizer(
                        session.handle(),
                        [](void* p, int action, const char* op, const char*, const char*,
                           const char*)
                        {
                            if (action == SQLITE_TRANSACTION && op && std::string_view(op) == "BEGIN")
                                static_cast<HookCtx*>(p)->change->apply();
                            return SQLITE_OK;
                        },
                        &hook) == SQLITE_OK);
        }
        else
        {
            if (window == Window::AfterFirstRelease)
            {
                // 按实际执行顺序捕获首个插入的 3D 模型路径，消除文件系统枚举顺序依赖（P1 ③）
                sqlite3_trace_v2(
                    session.handle(), SQLITE_TRACE_STMT,
                    [](unsigned, void* p, void* stmt_ptr, void*) -> int
                    {
                        auto& h = *static_cast<HookCtx*>(p);
                        if (h.first_target_resolved)
                            return 0;
                        char* expanded = sqlite3_expanded_sql(static_cast<sqlite3_stmt*>(stmt_ptr));
                        if (!expanded)
                            return 0;
                        const std::string_view sql(expanded);
                        if (sql.find("INSERT") != std::string_view::npos &&
                            sql.find("models_3d") != std::string_view::npos)
                        {
                            if (sql.find("Two.step") != std::string_view::npos)
                            {
                                h.change->path = h.two_path;
                                h.first_target_resolved = true;
                            }
                            else if (sql.find("One.step") != std::string_view::npos)
                            {
                                h.change->path = h.one_path;
                                h.first_target_resolved = true;
                            }
                        }
                        sqlite3_free(expanded);
                        return 0;
                    },
                    &hook);
            }
            sqlite3_update_hook(
                session.handle(),
                [](void* p, int action, const char*, const char* table, sqlite3_int64)
                {
                    auto& h = *static_cast<HookCtx*>(p);
                    if (action != SQLITE_INSERT && action != SQLITE_UPDATE)
                        return;
                    const std::string_view tbl(table);
                    if (h.window == Window::DuringModelInsert && tbl == "models_3d")
                        h.change->apply();
                    else if ((h.window == Window::DuringSnapshotUpsert ||
                              h.window == Window::InPlaceSameFileId) &&
                             tbl == "imported_files")
                        h.change->apply();
                    else if (h.window == Window::AfterFirstRelease && tbl == "models_3d")
                    {
                        if (++h.model_inserts == 2)
                            h.change->apply();
                    }
                },
                &hook);
        }
    }
    auto run = [&]
    {
        services::ImportPipeline pipe(*db, nullptr, false, &matching_store);
        return pipe | services::models_from{storage::path_to_utf8(root)} | services::execute;
    };
    const auto result = run();
    {
        auto session = db->session();
        sqlite3_update_hook(session.handle(), nullptr, nullptr);
        sqlite3_trace_v2(session.handle(), 0, nullptr, nullptr);
        REQUIRE(sqlite3_set_authorizer(session.handle(), nullptr, nullptr) == SQLITE_OK);
    }
    if (window == Window::AfterFirstRelease)
        REQUIRE(hook.first_target_resolved);
    REQUIRE(change.attempted);
    REQUIRE_FALSE(change.error);
    REQUIRE(fs::last_write_time(change.path) == stamp);
    REQUIRE(read(change.path) == "solid B");
    CHECK_FALSE(result.ok());
    CHECK(result.failed_files == static_cast<std::uint64_t>(total_files));
    CHECK(result.error_count == 1);
    CHECK(result.models_3d == 0);
    CHECK(db->data_version() == revision);
    CHECK(count_rows(*db, "models_3d") == 0);
    CHECK(u04b1_imported_files(*db) == 0);

    const auto retry = run();
    REQUIRE(retry.ok());
    CHECK(retry.models_3d == total_files);
    CHECK(count_rows(*db, "models_3d") == total_files);
    CHECK(u04b1_imported_files(*db) == total_files);
    CHECK(db->data_version() == revision + 1);
    phase3_check_db_clean(*db);
}

TEST_CASE_FIXTURE(
    LibraryFixture,
    "PHASE3 footprint batch re-verifies released items before COMMIT against progress-callback edits and higher-priority models")
{
    const auto pretty = temp.path() / "P01BatchFp.pretty";
    const auto high_root = temp.path() / "p01_batch_high";
    const auto low_root = temp.path() / "p01_batch_low";
    fs::create_directories(high_root);
    const auto fp1 = pretty / "Fp1.kicad_mod";
    const auto fp2 = pretty / "Fp2.kicad_mod";
    const auto low_model = low_root / "Body.step";
    const auto high_model = high_root / "Body.step";

    const std::string fp1_v1 =
        "(footprint \"OrigOne\" (layer \"F.Cu\") (model \"${KICAD10_3DMODEL_DIR}/Body.step\"))";
    const std::string fp1_v2 =
        "(footprint \"NextOne\" (layer \"F.Cu\") (model \"${KICAD10_3DMODEL_DIR}/Body.step\"))";
    const std::string fp2_v1 =
        "(footprint \"OrigTwo\" (layer \"F.Cu\") (model \"${KICAD10_3DMODEL_DIR}/Body.step\"))";
    const std::string fp2_v2 =
        "(footprint \"NextTwo\" (layer \"F.Cu\") (model \"${KICAD10_3DMODEL_DIR}/Body.step\"))";
    REQUIRE(fp1_v1.size() == fp1_v2.size());
    REQUIRE(fp2_v1.size() == fp2_v2.size());

    write(low_model, "solid low");
    write(fp1, fp1_v1);
    write(fp2, fp2_v1);
    const auto stamp1 = fs::last_write_time(fp1);
    const auto stamp2 = fs::last_write_time(fp2);

    bool inject_higher_priority = false;
    SUBCASE("same-timestamp same-length overwrite of first footprint at footprints progress==1 rolls back full batch")
    {
        inject_higher_priority = false;
    }
    SUBCASE("higher-priority 3D model appearing at footprints progress==1 rolls back full batch")
    {
        inject_higher_priority = true;
    }

    bool injected = false;
    const auto start_rev = db->data_version();
    {
        services::ImportPipeline pipe(*db, nullptr, false, &matching_store);
        const auto res =
            pipe | services::footprints_from{storage::path_to_utf8(pretty)} |
            services::models_from{storage::path_to_utf8(high_root)} |
            services::models_from{storage::path_to_utf8(low_root)} |
            services::progress{[&](const std::string& phase, int completed, int total)
                               {
                                   if (!injected && phase == "footprints" && total == 2 &&
                                       completed == 1)
                                   {
                                       injected = true;
                                       if (inject_higher_priority)
                                       {
                                           write(high_model, "solid high");
                                       }
                                       else
                                       {
                                           // 同时原地同戳同长改写两文件，无论枚举顺序如何首个已 RELEASE 文件必然漂移
                                           write(fp1, fp1_v2);
                                           fs::last_write_time(fp1, stamp1);
                                           write(fp2, fp2_v2);
                                           fs::last_write_time(fp2, stamp2);
                                       }
                                   }
                               }} |
            services::execute;
        REQUIRE(injected);
        CHECK_FALSE(res.ok());
        CHECK(res.footprints == 0);
        CHECK(count_rows(*db, "footprints") == 0);
        CHECK(count_rows(*db, "footprint_model_links") == 0);
        CHECK_FALSE(u04b1_imported_map(*db).contains(storage::path_to_utf8(fp1)));
        CHECK_FALSE(u04b1_imported_map(*db).contains(storage::path_to_utf8(fp2)));
        (void)start_rev;
    }

    services::ImportPipeline retry(*db, nullptr, false, &matching_store);
    const auto recovered = retry | services::footprints_from{storage::path_to_utf8(pretty)} |
                           services::models_from{storage::path_to_utf8(high_root)} |
                           services::models_from{storage::path_to_utf8(low_root)} |
                           services::execute;
    REQUIRE(recovered.ok());
    CHECK(recovered.footprints == 2);
    CHECK(count_rows(*db, "footprints") == 2);
    CHECK(count_rows(*db, "footprint_model_links") == 2);
    if (inject_higher_priority)
    {
        auto session = db->session();
        auto high_rec = storage::Model3DRepository(session).find_by_path(
            storage::path_to_utf8(fs::weakly_canonical(high_model)));
        REQUIRE(high_rec.has_value());
        auto fps = storage::FootprintRepository(session).find_all();
        REQUIRE(fps.has_value());
        for (const auto& f : *fps)
        {
            auto links = storage::RelationshipRepository(session).find_models_for_footprint(f.id());
            REQUIRE(links.has_value());
            REQUIRE(links->size() == 1);
            CHECK(links->front() == high_rec->id());
        }
    }
    else
    {
        CHECK(audit_scalar_int(*db, "SELECT COUNT(*) FROM footprints WHERE name='NextOne'") == 1);
        CHECK(audit_scalar_int(*db, "SELECT COUNT(*) FROM footprints WHERE name='NextTwo'") == 1);
        CHECK(audit_scalar_int(*db, "SELECT COUNT(*) FROM footprints WHERE name='OrigOne'") == 0);
    }
    phase3_check_db_clean(*db);
}

TEST_CASE_FIXTURE(
    LibraryFixture,
    "PHASE3 footprint batch refreshes physical index before COMMIT to prevent wrong model links and duplicate UUIDs")
{
    const auto pretty = temp.path() / "P03FpAlias.pretty";
    const auto root_a = temp.path() / "p03_fp_root_a";
    const auto root_b = temp.path() / "p03_fp_root_b";
    const auto path_a = root_a / "ModelA.step";
    const auto path_b = root_b / "ModelB.step";
    const auto fp_path = pretty / "Part.kicad_mod";

    bool reverse_redirect = false;
    SUBCASE("registered alias A replaced with unrelated file during link INSERT prevents wrong link")
    {
        reverse_redirect = false;
    }
    SUBCASE("unrelated A redirected to hardlink B during link INSERT prevents duplicate UUID")
    {
        reverse_redirect = true;
    }

    write(path_a, "solid shared A");
    fs::create_directories(root_b);
    if (reverse_redirect)
        write(path_b, "solid separate B");
    else
        fs::create_hard_link(path_a, path_b);

    // 预登记 path_a
    std::string uuid_a;
    {
        services::ImportPipeline seed(*db, nullptr, false, &matching_store);
        REQUIRE((seed | services::models_from{storage::path_to_utf8(root_a)} | services::execute)
                    .ok());
        auto session = db->session();
        auto all = storage::Model3DRepository(session).find_all();
        REQUIRE(all.has_value());
        REQUIRE(all->size() == 1);
        uuid_a = all->front().id();
    }

    write(fp_path,
          "(footprint \"Part\" (layer \"F.Cu\") (model \"${KICAD10_3DMODEL_DIR}/ModelB.step\"))");

    struct LinkMutator
    {
        fs::path path_a;
        fs::path path_b;
        bool reverse_redirect = false;
        bool fired = false;
        void run()
        {
            if (fired)
                return;
            fired = true;
            fs::remove(path_a);
            if (reverse_redirect)
            {
                fs::create_hard_link(path_b, path_a);
            }
            else
            {
                std::ofstream out(path_a, std::ios::binary | std::ios::trunc);
                out << "solid unrelated new A";
                out.close();
            }
        }
    } mut{path_a, path_b, reverse_redirect, false};

    {
        auto session = db->session();
        sqlite3_update_hook(
            session.handle(),
            [](void* p, int action, const char*, const char* table, sqlite3_int64)
            {
                if (action == SQLITE_INSERT && std::string_view(table) == "footprint_model_links")
                    static_cast<LinkMutator*>(p)->run();
            },
            &mut);
    }

    auto run_fp = [&]
    {
        services::ImportPipeline pipe(*db, nullptr, false, &matching_store);
        return pipe | services::footprints_from{storage::path_to_utf8(pretty)} |
               services::models_from{storage::path_to_utf8(root_b)} | services::execute;
    };
    const auto first = run_fp();
    {
        auto session = db->session();
        sqlite3_update_hook(session.handle(), nullptr, nullptr);
    }
    REQUIRE(mut.fired);
    CHECK_FALSE(first.ok());
    CHECK(first.footprints == 0);
    CHECK(count_rows(*db, "footprints") == 0);
    CHECK(count_rows(*db, "footprint_model_links") == 0);
    // 绝不能产生错链或重复 UUID（注意：未提交的 B 不得残留）
    if (reverse_redirect)
    {
        // root_b 后续扫描可能运行，但因 A 与 B 已为硬链接，无论如何库内仅允许保留唯一的 uuid_a
        CHECK(count_rows(*db, "models_3d") == 1);
    }

    const auto retry = run_fp();
    REQUIRE(retry.ok());
    CHECK(retry.footprints == 1);
    CHECK(count_rows(*db, "footprint_model_links") == 1);
    CHECK(count_rows(*db, "models_3d") == (reverse_redirect ? 1 : 2));
    {
        auto session = db->session();
        auto fps = storage::FootprintRepository(session).find_all();
        REQUIRE(fps.has_value());
        REQUIRE(fps->size() == 1);
        auto links =
            storage::RelationshipRepository(session).find_models_for_footprint(fps->front().id());
        REQUIRE(links.has_value());
        REQUIRE(links->size() == 1);
        if (reverse_redirect)
            CHECK(links->front() == uuid_a);
        else
            CHECK(links->front() != uuid_a);
    }
    phase3_check_db_clean(*db);
}

TEST_CASE_FIXTURE(
    LibraryFixture,
    "PHASE3 update_hook same-timestamp same-length replacement during symbol, footprint, and ref model DML rolls back cleanly")
{
    struct MidDmlSwap
    {
        fs::path target;
        std::string replacement;
        fs::file_time_type stamp;
        std::string_view trigger_table;
        bool triggered = false;
        void run()
        {
            if (triggered)
                return;
            triggered = true;
            std::ofstream out(target, std::ios::binary | std::ios::trunc);
            out.write(replacement.data(), static_cast<std::streamsize>(replacement.size()));
            out.close();
            fs::last_write_time(target, stamp);
        }
    };

    SUBCASE("symbol replaced during symbols INSERT and imported_files UPSERT")
    {
        const auto sym_dir = temp.path() / "p01_sym_dml";
        const auto sym_path = sym_dir / "Parts.kicad_sym";
        const std::string v1 = "(kicad_symbol_lib (version 20231120) (symbol \"OrigSym\"))";
        const std::string v2 = "(kicad_symbol_lib (version 20231120) (symbol \"NextSym\"))";
        REQUIRE(v1.size() == v2.size());
        write(sym_path, v1);
        const auto stamp = fs::last_write_time(sym_path);

        std::string_view tbl = "symbols";
        SUBCASE("during symbols INSERT") { tbl = "symbols"; }
        SUBCASE("during imported_files UPSERT") { tbl = "imported_files"; }

        MidDmlSwap swap{sym_path, v2, stamp, tbl, false};
        const auto start_rev = db->data_version();
        {
            auto session = db->session();
            sqlite3_update_hook(
                session.handle(),
                [](void* p, int action, const char*, const char* table, sqlite3_int64)
                {
                    auto& s = *static_cast<MidDmlSwap*>(p);
                    if ((action == SQLITE_INSERT || action == SQLITE_UPDATE) &&
                        std::string_view(table) == s.trigger_table)
                        s.run();
                },
                &swap);
        }
        auto run = [&]
        {
            services::ImportPipeline pipe(*db, nullptr, false, &matching_store);
            return pipe | services::symbols_from{storage::path_to_utf8(sym_dir)} |
                   services::execute;
        };
        const auto first = run();
        {
            auto session = db->session();
            sqlite3_update_hook(session.handle(), nullptr, nullptr);
        }
        REQUIRE(swap.triggered);
        CHECK_FALSE(first.ok());
        CHECK(first.symbols == 0);
        CHECK(first.failed_files == 1);
        CHECK(db->data_version() == start_rev);
        CHECK(count_rows(*db, "symbols") == 0);
        CHECK(u04b1_imported_files(*db) == 0);

        const auto retry = run();
        REQUIRE(retry.ok());
        CHECK(retry.symbols == 1);
        CHECK(audit_scalar_int(*db, "SELECT COUNT(*) FROM symbols WHERE name='NextSym'") == 1);
        CHECK(audit_scalar_int(*db, "SELECT COUNT(*) FROM symbols WHERE name='OrigSym'") == 0);
        phase3_check_db_clean(*db);
    }

    SUBCASE("footprint and referenced 3D model replaced during DML")
    {
        const auto pretty = temp.path() / "P01FpDml.pretty";
        const auto model_root = temp.path() / "p01_models";
        const auto fp_path = pretty / "Chip.kicad_mod";
        const auto model_path = model_root / "Body.step";
        const std::string fp_v1 =
            "(footprint \"OrigFp\" (layer \"F.Cu\") (model \"${KICAD10_3DMODEL_DIR}/Body.step\"))";
        const std::string fp_v2 =
            "(footprint \"NextFp\" (layer \"F.Cu\") (model \"${KICAD10_3DMODEL_DIR}/Body.step\"))";
        const std::string m_v1 = "solid model_v1";
        const std::string m_v2 = "solid model_v2";
        REQUIRE(fp_v1.size() == fp_v2.size());
        REQUIRE(m_v1.size() == m_v2.size());
        write(fp_path, fp_v1);
        write(model_path, m_v1);

        MidDmlSwap swap{};
        bool replace_fp = true;
        SUBCASE("footprint replaced during footprints INSERT")
        {
            swap = {fp_path, fp_v2, fs::last_write_time(fp_path), "footprints", false};
        }
        SUBCASE("footprint replaced during imported_files UPSERT")
        {
            swap = {fp_path, fp_v2, fs::last_write_time(fp_path), "imported_files", false};
        }
        SUBCASE("referenced 3D model replaced during models_3d INSERT")
        {
            replace_fp = false;
            swap = {model_path, m_v2, fs::last_write_time(model_path), "models_3d", false};
        }
        SUBCASE("referenced 3D model replaced during footprint_model_links INSERT")
        {
            replace_fp = false;
            swap = {model_path, m_v2, fs::last_write_time(model_path), "footprint_model_links",
                    false};
        }

        const auto start_rev = db->data_version();
        {
            auto session = db->session();
            sqlite3_update_hook(
                session.handle(),
                [](void* p, int action, const char*, const char* table, sqlite3_int64)
                {
                    auto& s = *static_cast<MidDmlSwap*>(p);
                    if ((action == SQLITE_INSERT || action == SQLITE_UPDATE) &&
                        std::string_view(table) == s.trigger_table)
                        s.run();
                },
                &swap);
        }
        auto run = [&]
        {
            services::ImportPipeline pipe(*db, nullptr, false, &matching_store);
            return pipe | services::footprints_from{storage::path_to_utf8(pretty)} |
                   services::models_from{storage::path_to_utf8(model_root)} | services::execute;
        };
        const auto first = run();
        {
            auto session = db->session();
            sqlite3_update_hook(session.handle(), nullptr, nullptr);
        }
        REQUIRE(swap.triggered);
        CHECK_FALSE(first.ok());
        CHECK(first.footprints == 0);
        CHECK(count_rows(*db, "footprints") == 0);
        CHECK(count_rows(*db, "footprint_model_links") == 0);
        if (replace_fp)
        {
            // footprints 失败后 models 扫描可能仍扫描 model_root，故只核对 footprint 无残留且无旧快照
            CHECK_FALSE(u04b1_imported_map(*db).contains(storage::path_to_utf8(fp_path)));
        }
        else
        {
            CHECK_FALSE(u04b1_imported_map(*db).contains(storage::path_to_utf8(fp_path)));
        }

        const auto retry = run();
        REQUIRE(retry.ok());
        CHECK(retry.footprints == 1);
        CHECK(count_rows(*db, "footprint_model_links") == 1);
        if (replace_fp)
        {
            CHECK(audit_scalar_int(*db, "SELECT COUNT(*) FROM footprints WHERE name='NextFp'") == 1);
            CHECK(audit_scalar_int(*db, "SELECT COUNT(*) FROM footprints WHERE name='OrigFp'") == 0);
        }
        else
        {
            CHECK(read(model_path) == m_v2);
            CHECK(db->data_version() > start_rev);
        }
        phase3_check_db_clean(*db);
    }
}

TEST_CASE_FIXTURE(
    LibraryFixture,
    "PHASE3 cross-root hardlink redirect refreshes physical index and prevents duplicate UUID")
{
    const auto root1 = temp.path() / "p03_root1";
    const auto root2 = temp.path() / "p03_root2";
    const auto path_a = root1 / "Alpha.step";
    const auto path_b = root2 / "Beta.step";
    write(path_a, "solid alpha");
    write(path_b, "solid beta");
    // 给 path_b 不同秒级 mtime，避免复用 uuid_a 时因同秒跳过而未走更新路径
    fs::last_write_time(path_b, fs::last_write_time(path_a) + std::chrono::seconds(5));

    // 1. 先冷导入 root1，登记 path_a 的原 UUID
    {
        services::ImportPipeline init(*db, nullptr, false, &matching_store);
        const auto r0 = init | services::models_from{storage::path_to_utf8(root1)} | services::execute;
        REQUIRE(r0.ok());
        CHECK(r0.models_3d == 1);
    }
    std::string uuid_a;
    fs::path stored_a;
    {
        auto session = db->session();
        auto all = storage::Model3DRepository(session).find_all();
        REQUIRE(all.has_value());
        REQUIRE(all->size() == 1);
        uuid_a = all->front().id();
        stored_a = all->front().file_path();
    }

    auto redirect_a_to_b = [&]
    {
        fs::remove(path_a);
        fs::create_hard_link(path_b, path_a);
        REQUIRE(fs::equivalent(path_a, path_b));
    };

    bool redirect_during_dml = false;
    SUBCASE("redirect between root1 and root2 reuses existing UUID without creating duplicate")
    {
        redirect_during_dml = false;
    }
    SUBCASE("redirect during root2 models_3d INSERT aborts commit and retry reuses existing UUID")
    {
        redirect_during_dml = true;
    }

    bool redirected = false;
    struct HookState
    {
        std::function<void()> fn;
        bool* done = nullptr;
    } hook_state{[&]
                 {
                     if (!*hook_state.done)
                     {
                         *hook_state.done = true;
                         redirect_a_to_b();
                     }
                 },
                 &redirected};

    if (redirect_during_dml)
    {
        auto session = db->session();
        sqlite3_update_hook(
            session.handle(),
            [](void* p, int action, const char*, const char* table, sqlite3_int64)
            {
                if (action == SQLITE_INSERT && std::string_view(table) == "models_3d")
                    static_cast<HookState*>(p)->fn();
            },
            &hook_state);
    }

    auto run_both = [&]
    {
        services::ImportPipeline pipe(*db, nullptr, false, &matching_store);
        if (!redirect_during_dml)
        {
            pipe | services::progress{[&](const std::string& phase, int completed, int total)
                                      {
                                          if (!redirected && phase == "models" && total == 1 &&
                                              completed == 1)
                                          {
                                              redirected = true;
                                              redirect_a_to_b();
                                          }
                                      }};
        }
        return pipe | services::models_from{storage::path_to_utf8(root1)} |
               services::models_from{storage::path_to_utf8(root2)} | services::execute;
    };

    const auto res = run_both();
    if (redirect_during_dml)
    {
        auto session = db->session();
        sqlite3_update_hook(session.handle(), nullptr, nullptr);
    }
    REQUIRE(redirected);
    // 无论哪种时机，绝不能为同一物理文件新建第二个 UUID
    CHECK(count_rows(*db, "models_3d") == 1);
    {
        auto session = db->session();
        auto all = storage::Model3DRepository(session).find_all();
        REQUIRE(all.has_value());
        REQUIRE(all->size() == 1);
        CHECK(all->front().id() == uuid_a);
        CHECK(all->front().file_path() == stored_a);
    }
    if (redirect_during_dml)
    {
        CHECK_FALSE(res.ok());
        // 重试后复用 uuid_a 且不新建第二条记录
        services::ImportPipeline retry(*db, nullptr, false, &matching_store);
        const auto r2 = retry | services::models_from{storage::path_to_utf8(root2)} |
                        services::execute;
        REQUIRE(r2.ok());
        CHECK(count_rows(*db, "models_3d") == 1);
        auto session = db->session();
        auto stored = storage::Model3DRepository(session).find_by_id(uuid_a);
        REQUIRE(stored.has_value());
        CHECK(stored->file_path() == stored_a);
    }
    else
    {
        REQUIRE(res.ok());
        CHECK(res.models_3d == 1);
    }
    phase3_check_db_clean(*db);
}

TEST_CASE_FIXTURE(
    LibraryFixture,
    "PHASE3 independent WAL reader sees zero uncommitted 3D batch rows before COMMIT and exact revision after COMMIT")
{
    const auto root = temp.path() / "p12_wal_barrier";
    for (int i = 0; i < 8; ++i)
        write(root / ("Part_" + std::to_string(i) + ".step"), "solid wal");

    const auto start_rev = db->data_version();
    // 先确认启用独立 WAL reader 再安装钩子，避免非 WAL 回退时主线程同步读与写锁互等
    REQUIRE(db->uses_independent_reader());
    std::promise<void> entered_tx;
    std::promise<void> allow_commit;
    auto entered_fut = entered_tx.get_future();
    auto allow_fut = allow_commit.get_future();
    std::atomic<bool> hook_timed_out{false};
    struct BarrierCtx
    {
        std::promise<void>* entered = nullptr;
        std::future<void>* allow = nullptr;
        std::atomic<bool>* timed_out = nullptr;
        int inserts = 0;
    } barrier{&entered_tx, &allow_fut, &hook_timed_out, 0};

    {
        auto session = db->session();
        sqlite3_update_hook(
            session.handle(),
            [](void* p, int action, const char*, const char* table, sqlite3_int64)
            {
                auto& b = *static_cast<BarrierCtx*>(p);
                if (action == SQLITE_INSERT && std::string_view(table) == "models_3d" &&
                    ++b.inserts == 4)
                {
                    b.entered->set_value();
                    if (b.allow->wait_for(std::chrono::seconds(10)) != std::future_status::ready)
                        b.timed_out->store(true, std::memory_order_release);
                }
            },
            &barrier);
    }

    auto writer_fut = std::async(std::launch::async, [&]
    {
        services::ImportPipeline pipe(*db, nullptr, false, &matching_store);
        return pipe | services::models_from{storage::path_to_utf8(root)} | services::execute;
    });

    // RAII 守卫：确保无论任意断言或异常提前退出，必先放行 allow_commit 屏障并回收 writer_fut，避免 future 析构死锁（P1 ②）
    bool released = false;
    auto release_barrier = [&]
    {
        if (!released)
        {
            released = true;
            allow_commit.set_value();
        }
    };
    struct BarrierGuard
    {
        std::function<void()> release;
        std::future<services::ImportPipeline::Result>* fut;
        storage::Database* db_ptr;
        ~BarrierGuard()
        {
            release();
            if (fut->valid())
                (void)fut->wait_for(std::chrono::seconds(10));
            if (auto s = db_ptr->try_session(std::chrono::seconds(5)); s)
                sqlite3_update_hook(s->handle(), nullptr, nullptr);
        }
    } guard{release_barrier, &writer_fut, db.get()};

    // 确定性屏障：等待 writer 已插入第 4 条（事务内未 COMMIT），由独立 WAL reader 读取
    const bool reached =
        entered_fut.wait_for(std::chrono::seconds(10)) == std::future_status::ready;
    util::Result<std::pair<int64_t, int>> before =
        std::unexpected(util::Error::make<util::Error::Kind::DbError>("barrier not reached"));
    if (reached)
    {
        before = db->with_read_snapshot([&](const storage::ReadSnapshot& snap)
                                        -> util::Result<std::pair<int64_t, int>>
        {
            auto models = storage::Model3DRepository(snap).find_all();
            if (!models)
                return std::unexpected(models.error());
            return std::pair<int64_t, int>{snap.revision(), static_cast<int>(models->size())};
        });
    }

    // 先放行并带超时回收后台 writer，再执行全部断言，杜绝失败路径析构阻塞
    release_barrier();
    const bool writer_finished =
        writer_fut.wait_for(std::chrono::seconds(10)) == std::future_status::ready;
    REQUIRE(reached);
    REQUIRE(writer_finished);
    const auto import_res = writer_fut.get();
    CHECK_FALSE(hook_timed_out.load(std::memory_order_acquire));
    {
        auto session = db->session();
        sqlite3_update_hook(session.handle(), nullptr, nullptr);
    }
    REQUIRE(before.has_value());
    CHECK(before->first == start_rev);
    CHECK(before->second == 0);  // 未提交批对独立 reader 不可见
    REQUIRE(import_res.ok());
    CHECK(import_res.models_3d == 8);

    {
        auto after = db->with_read_snapshot([&](const storage::ReadSnapshot& snap)
                                            -> util::Result<std::pair<int64_t, int>>
        {
            auto models = storage::Model3DRepository(snap).find_all();
            if (!models)
                return std::unexpected(models.error());
            return std::pair<int64_t, int>{snap.revision(), static_cast<int>(models->size())};
        });
        REQUIRE(after.has_value());
        CHECK(after->first == db->data_version());
        CHECK(after->first == start_rev + 1);
        CHECK(after->second == 8);
    }
    phase3_check_db_clean(*db);
}

TEST_CASE("PHASE3 streaming file_content_digest matches recovery digest across block boundaries and rejects size mismatch")
{
    test_support::TempDirectory temp;
    const auto path = temp.path() / u8"封装摘要.step";
    CHECK_FALSE(io::file_content_digest(path, 0).has_value());
    CHECK_FALSE(io::file_content_digest(temp.path(), 0).has_value());

    for (std::size_t size : {0u, 1u, 65535u, 65536u, 65537u, 196615u})
    {
        CAPTURE(size);
        std::string bytes(size, '\0');
        for (std::size_t i = 0; i < size; ++i)
            bytes[i] = static_cast<char>((i * 31 + i / 257) % 256);
        std::ofstream out(path, std::ios::binary);
        out.write(bytes.data(), static_cast<std::streamsize>(bytes.size()));
        out.close();
        REQUIRE(out.good());

        auto digest = io::file_content_digest(path, size);
        REQUIRE(digest.has_value());
        CHECK(*digest == io::content_digest(bytes));
        CHECK_FALSE(io::file_content_digest(path, size + 1).has_value());
        if (size > 0)
            CHECK_FALSE(io::file_content_digest(path, size - 1).has_value());
    }
}

TEST_CASE_FIXTURE(LibraryFixture, "PHASE3 same-timestamp and same-length replacement is rejected by streaming source_stamp digest")
{
    const auto dir = temp.path() / "Phase3SameStamp.pretty";
    const auto path = dir / "One.kicad_mod";
    write(path, "(footprint One)");
    const auto stamp = fs::last_write_time(path);

    services::ImportPipeline pipe(*db, nullptr, false, &matching_store);
    pipe | services::progress{[&](const std::string& phase, int completed, int)
                              {
                                  if (phase == "footprints_parse" && completed == 1)
                                  {
                                      std::ofstream rep(path, std::ios::binary);
                                      rep << "(footprint Two)";
                                      rep.close();
                                      fs::last_write_time(path, stamp);
                                  }
                              }};
    const auto stale = pipe | services::footprints_from{storage::path_to_utf8(dir)} | services::execute;
    CHECK_FALSE(stale.ok());
    CHECK(stale.failed_files == 1);
    CHECK(u04b1_imported_files(*db) == 0);
    CHECK(count_rows(*db, "footprints") == 0);

    services::ImportPipeline retry(*db, nullptr, false, &matching_store);
    REQUIRE((retry | services::footprints_from{storage::path_to_utf8(dir)} | services::execute).ok());
    CHECK(audit_scalar_int(*db, "SELECT COUNT(*) FROM footprints WHERE name='Two'") == 1);
    phase3_check_db_clean(*db);
}

TEST_CASE_FIXTURE(LibraryFixture, "PHASE3 pre-write stamp recheck catches parent dir retarget, symbol replacement and higher-priority 3D candidate")
{
    SUBCASE("symbol library replaced with identical timestamp and length between parse and write")
    {
        const auto sym_dir = temp.path() / "phase3_sym_retarget";
        const auto sym_file = sym_dir / "Parts.kicad_sym";
        write(sym_file,
              "(kicad_symbol_lib (version 20231120)\n"
              "  (symbol \"Alpha\" (property \"Reference\" \"U\") (property \"Value\" \"Alpha\"))\n)\n");
        const auto stamp = fs::last_write_time(sym_file);

        services::ImportPipeline pipe(*db, nullptr, false, &matching_store);
        pipe | services::progress{[&](const std::string& phase, int completed, int)
                                  {
                                      if (phase == "symbols_parse" && completed == 1)
                                      {
                                          std::ofstream rep(sym_file, std::ios::binary);
                                          rep << "(kicad_symbol_lib (version 20231120)\n"
                                                 "  (symbol \"Bravo\" (property \"Reference\" \"U\") (property \"Value\" \"Bravo\"))\n)\n";
                                          rep.close();
                                          fs::last_write_time(sym_file, stamp);
                                      }
                                  }};
        const auto stale =
            pipe | services::symbols_from{storage::path_to_utf8(sym_dir), ""} | services::execute;
        CHECK_FALSE(stale.ok());
        CHECK(stale.failed_files == 1);
        CHECK(count_rows(*db, "symbols") == 0);
        CHECK(u04b1_imported_files(*db) == 0);

        services::ImportPipeline retry(*db, nullptr, false, &matching_store);
        REQUIRE((retry | services::symbols_from{storage::path_to_utf8(sym_dir), ""} |
                 services::execute)
                    .ok());
        CHECK(audit_scalar_int(*db, "SELECT COUNT(*) FROM symbols WHERE name='Bravo'") == 1);
        phase3_check_db_clean(*db);
    }

    SUBCASE("parent directory swapped to another directory between footprint parse and write")
    {
        const auto dir = temp.path() / "SwapDir.pretty";
        const auto moved = temp.path() / "SwapDirOld.pretty";
        const auto fp_file = dir / "Part.kicad_mod";
        write(fp_file, "(footprint \"OrigName\" (layer \"F.Cu\"))");
        const auto stamp = fs::last_write_time(fp_file);

        services::ImportPipeline pipe(*db, nullptr, false, &matching_store);
        pipe | services::progress{[&](const std::string& phase, int completed, int)
                                  {
                                      if (phase == "footprints_parse" && completed == 1)
                                      {
                                          fs::rename(dir, moved);
                                          write(fp_file, "(footprint \"NextName\" (layer \"F.Cu\"))");
                                          fs::last_write_time(fp_file, stamp);
                                      }
                                  }};
        const auto stale =
            pipe | services::footprints_from{storage::path_to_utf8(dir)} | services::execute;
        CHECK_FALSE(stale.ok());
        CHECK(stale.failed_files == 1);
        CHECK(count_rows(*db, "footprints") == 0);
        CHECK(u04b1_imported_files(*db) == 0);

        services::ImportPipeline retry(*db, nullptr, false, &matching_store);
        REQUIRE((retry | services::footprints_from{storage::path_to_utf8(dir)} | services::execute)
                    .ok());
        CHECK(audit_scalar_int(*db, "SELECT COUNT(*) FROM footprints WHERE name='NextName'") == 1);
        phase3_check_db_clean(*db);
    }

    SUBCASE("higher-priority ordered model root candidate appearing after parse aborts footprint write and retry switches target")
    {
        const auto pretty = temp.path() / "PrioPkg.pretty";
        const auto high_root = temp.path() / "prio_models_high";
        const auto low_root = temp.path() / "prio_models_low";
        fs::create_directories(high_root);
        const auto low_model = low_root / "Body.step";
        const auto high_model = high_root / "Body.step";
        write(low_model, "solid low");
        write(pretty / "Chip.kicad_mod",
              "(footprint \"Chip\" (layer \"F.Cu\") (model \"${KICAD10_3DMODEL_DIR}/Body.step\"))");

        // 先断言初始有序多根解析命中低优先级根
        const std::vector<std::string> ordered_roots = {
            storage::path_to_utf8(high_root),
            storage::path_to_utf8(low_root),
        };
        const auto initial_resolved =
            sexpr::resolve_model_path("${KICAD10_3DMODEL_DIR}/Body.step", pretty, ordered_roots);
        REQUIRE(fs::equivalent(initial_resolved, low_model));

        bool injected = false;
        services::ImportPipeline pipe(*db, nullptr, false, &matching_store);
        const auto stale =
            pipe | services::footprints_from{storage::path_to_utf8(pretty)} |
            services::models_from{storage::path_to_utf8(high_root)} |
            services::models_from{storage::path_to_utf8(low_root)} |
            services::progress{[&](const std::string& phase, int completed, int total)
                               {
                                   if (!injected && phase == "footprints" && completed == 0 &&
                                       total > 0)
                                   {
                                       injected = true;
                                       write(high_model, "solid high");
                                   }
                               }} |
            services::execute;
        REQUIRE(injected);
        CHECK_FALSE(stale.ok());
        CHECK(stale.footprints == 0);
        CHECK(count_rows(*db, "footprints") == 0);
        CHECK(count_rows(*db, "footprint_model_links") == 0);

        services::ImportPipeline retry(*db, nullptr, false, &matching_store);
        const auto recovered = retry | services::footprints_from{storage::path_to_utf8(pretty)} |
                               services::models_from{storage::path_to_utf8(high_root)} |
                               services::models_from{storage::path_to_utf8(low_root)} |
                               services::execute;
        REQUIRE(recovered.ok());
        CHECK(recovered.footprints == 1);
        CHECK(count_rows(*db, "footprint_model_links") == 1);
        {
            auto session = db->session();
            auto fps = storage::FootprintRepository(session).find_all();
            REQUIRE(fps.has_value());
            REQUIRE(fps->size() == 1);
            auto linked =
                storage::RelationshipRepository(session).find_models_for_footprint(fps->front().id());
            REQUIRE(linked.has_value());
            REQUIRE(linked->size() == 1);
            auto high_rec =
                storage::Model3DRepository(session).find_by_path(
                    storage::path_to_utf8(fs::weakly_canonical(high_model)));
            REQUIRE(high_rec.has_value());
            CHECK(linked->front() == high_rec->id());
            CHECK(fs::equivalent(high_rec->file_path(), high_model));
        }
        phase3_check_db_clean(*db);
    }
}

TEST_CASE_FIXTURE(
    LibraryFixture,
    "PHASE3 cold and reimport result equivalence preserves UUIDs, inheritance, properties, pins, types, locks, KF/Pre, manual links, and mtime")
{
    const auto sym_dir = temp.path() / "eq_syms";
    const auto pretty_dir = temp.path() / "EqPkg.pretty";
    const auto model_dir = temp.path() / "eq_models";

    const auto sym_file = sym_dir / "EqParts.kicad_sym";
    const auto fp_file = pretty_dir / "SOIC-8.kicad_mod";
    const auto model_file_path = model_dir / "SOIC-8.step";

    const std::string sym_v1 = R"((kicad_symbol_lib (version 20231120) (generator kicad_symbol_editor)
  (symbol "BaseOpAmp" (in_bom yes) (on_board yes)
    (property "Reference" "U" (at 0 0 0))
    (property "Value" "BaseOpAmp" (at 0 0 0))
    (property "Footprint" "EqPkg:SOIC-8" (at 0 0 0))
    (property "Description" "运放\"基类\"\\双通道" (at 0 0 0))
    (property "CustomNote" "Line1\nLine2\tΩ" (at 0 0 0))
    (symbol "BaseOpAmp_1_1"
      (pin input line (at -5.08 2.54 0) (length 2.54) (name "IN+" (effects (font (size 1.27 1.27)))) (number "3" (effects (font (size 1.27 1.27)))))
      (pin input line (at -5.08 -2.54 0) (length 2.54) (name "IN-" (effects (font (size 1.27 1.27)))) (number "2" (effects (font (size 1.27 1.27)))))
      (pin output line (at 5.08 0 180) (length 2.54) (name "OUT" (effects (font (size 1.27 1.27)))) (number "1" (effects (font (size 1.27 1.27)))))
    )
  )
  (symbol "DerivedOpAmp" (extends "BaseOpAmp")
    (property "Reference" "U" (at 0 0 0))
    (property "Value" "DerivedOpAmp" (at 0 0 0))
    (property "Footprint" "EqPkg:SOIC-8" (at 0 0 0))
    (property "MPN" "LM358-DR" (at 0 0 0))
  )
))";

    write(sym_file, sym_v1);
    write(fp_file,
          "(footprint \"SOIC-8\" (layer \"F.Cu\") (descr \"贴片\\\"8引脚\\\"\") "
          "(model \"${KICAD10_3DMODEL_DIR}/SOIC-8.step\"))");
    write(model_file_path, "solid SOIC-8");

    // 1. 注册一个已锁定元件库，确保冷导入与强制重导都不改写只读源文件且归属不变
    const std::string comp_lib_id = "phase3-locked-comp-lib";
    {
        auto session = db->session();
        storage::ComponentLibraryRepository::ComponentLibrary cl;
        cl.id = comp_lib_id;
        cl.name = "LockedEqLib";
        cl.symbol_path = storage::path_to_utf8(sym_dir);
        cl.footprint_path = storage::path_to_utf8(pretty_dir);
        cl.model_3d_path = storage::path_to_utf8(model_dir);
        cl.locked = true;
        REQUIRE(storage::ComponentLibraryRepository(session).insert(cl).has_value());
    }

    auto run_import = [&](bool force)
    {
        services::ImportPipeline pipe(*db, nullptr, /*write_kf_id=*/true, &matching_store, force);
        return pipe | services::symbols_from{storage::path_to_utf8(sym_dir), comp_lib_id} |
               services::footprints_from{storage::path_to_utf8(pretty_dir)} |
               services::models_from{storage::path_to_utf8(model_dir)} | services::execute;
    };

    const auto cold = run_import(false);
    REQUIRE(cold.ok());
    CHECK(cold.symbols == 1);  // 1 symbol library file containing 2 symbols
    CHECK(count_rows(*db, "symbols") == 2);
    CHECK(cold.footprints == 1);
    CHECK(cold.models_3d == 1);
    // 锁定库严禁写回 Kicad_Forge_ID 到源文件
    CHECK(read(sym_file) == sym_v1);

    // 核对继承符号（DerivedOpAmp）继承了基类的 3 个引脚与属性，且手工设置分类与手工关系
    std::string base_id;
    std::string derived_id;
    std::string derived_kf_v1;
    std::string fp_id;
    std::string model_id;
    {
        auto session = db->session();
        storage::SymbolRepository syms(session);
        storage::FootprintRepository fps(session);
        storage::Model3DRepository models(session);
        storage::RelationshipRepository rels(session);

        auto all_syms = syms.find_all();
        REQUIRE(all_syms.has_value());
        REQUIRE(all_syms->size() == 2);
        for (const auto& s : *all_syms)
        {
            if (s.name() == "BaseOpAmp")
                base_id = s.id();
            else if (s.name() == "DerivedOpAmp")
            {
                derived_id = s.id();
                derived_kf_v1 = s.Kicad_Forge_ID();
                CHECK(s.pins().size() == 3);
                CHECK(s.mpn() == "LM358-DR");
                CHECK(s.Pre_Kicad_Forge_ID().empty());
            }
        }
        REQUIRE_FALSE(base_id.empty());
        REQUIRE_FALSE(derived_id.empty());
        REQUIRE_FALSE(derived_kf_v1.empty());

        auto all_fps = fps.find_all();
        REQUIRE(all_fps.has_value());
        REQUIRE(all_fps->size() == 1);
        fp_id = all_fps->front().id();

        auto all_models = models.find_all();
        REQUIRE(all_models.has_value());
        REQUIRE(all_models->size() == 1);
        model_id = all_models->front().id();

        // 赋予已知类型与手工关联，验证强制重导后完全保留
        auto base_opt = syms.find_by_id(base_id);
        REQUIRE(base_opt.has_value());
        base_opt->component_type_id = "IC";
        REQUIRE(syms.update(*base_opt).has_value());
        REQUIRE(rels.link_symbol_to_footprint(base_id, fp_id, "manual").has_value());
    }

    auto expected_mtime_s = [](const fs::path& p) -> int64_t
    {
        return std::chrono::duration_cast<std::chrono::seconds>(
                   std::chrono::file_clock::to_sys(fs::last_write_time(p)).time_since_epoch())
            .count();
    };
    const auto mtimes_after_cold = u04b1_imported_map(*db);
    REQUIRE(mtimes_after_cold.size() == 3);
    CHECK(mtimes_after_cold.at(storage::path_to_utf8(sym_file)) == expected_mtime_s(sym_file));
    CHECK(mtimes_after_cold.at(storage::path_to_utf8(fp_file)) == expected_mtime_s(fp_file));
    CHECK(mtimes_after_cold.at(storage::path_to_utf8(fs::weakly_canonical(model_file_path))) ==
          expected_mtime_s(model_file_path));

    // 2. 无变化增量重导：0 写入、版本不变、mtime 与关系不变
    const auto rev_after_setup = db->data_version();
    const auto warm = run_import(false);
    REQUIRE(warm.ok());
    CHECK(warm.symbols == 0);
    CHECK(warm.footprints == 0);
    CHECK(warm.models_3d == 0);
    CHECK(db->data_version() == rev_after_setup);

    // 3. 修改 BaseOpAmp 增加第 4 个引脚（验证继承同步与 KF/Pre 版本链推进）后强制重导：
    //    原 UUID、BaseOpAmp 类型、锁定状态、手工关联保持不变，DerivedOpAmp 继承 4 个引脚且 KF/Pre 链正确推进
    const std::string sym_v2 = R"((kicad_symbol_lib (version 20231120) (generator kicad_symbol_editor)
  (symbol "BaseOpAmp" (in_bom yes) (on_board yes)
    (property "Reference" "U" (at 0 0 0))
    (property "Value" "BaseOpAmp" (at 0 0 0))
    (property "Footprint" "EqPkg:SOIC-8" (at 0 0 0))
    (property "Description" "运放\"基类\"\\双通道" (at 0 0 0))
    (property "CustomNote" "Line1\nLine2\tΩ" (at 0 0 0))
    (symbol "BaseOpAmp_1_1"
      (pin input line (at -5.08 2.54 0) (length 2.54) (name "IN+" (effects (font (size 1.27 1.27)))) (number "3" (effects (font (size 1.27 1.27)))))
      (pin input line (at -5.08 -2.54 0) (length 2.54) (name "IN-" (effects (font (size 1.27 1.27)))) (number "2" (effects (font (size 1.27 1.27)))))
      (pin output line (at 5.08 0 180) (length 2.54) (name "OUT" (effects (font (size 1.27 1.27)))) (number "1" (effects (font (size 1.27 1.27)))))
      (pin power_in line (at 0 5.08 270) (length 2.54) (name "V+" (effects (font (size 1.27 1.27)))) (number "8" (effects (font (size 1.27 1.27)))))
    )
  )
  (symbol "DerivedOpAmp" (extends "BaseOpAmp")
    (property "Reference" "U" (at 0 0 0))
    (property "Value" "DerivedOpAmp-Rev2" (at 0 0 0))
    (property "Footprint" "EqPkg:SOIC-8" (at 0 0 0))
    (property "MPN" "LM358-DR-V2" (at 0 0 0))
  )
))";
    write(sym_file, sym_v2);
    // 显式拉开跨秒时间戳，防止同秒 mtime 掩盖漏更新（P1 ④）
    fs::last_write_time(sym_file, fs::last_write_time(sym_file) + std::chrono::seconds(5));
    fs::last_write_time(fp_file, fs::last_write_time(fp_file) + std::chrono::seconds(6));
    fs::last_write_time(model_file_path,
                        fs::last_write_time(model_file_path) + std::chrono::seconds(7));

    const auto forced = run_import(true);
    REQUIRE(forced.ok());
    CHECK(forced.symbols == 1);
    CHECK(count_rows(*db, "symbols") == 2);
    CHECK(forced.footprints == 1);
    CHECK(forced.models_3d == 1);
    CHECK(read(sym_file) == sym_v2);  // 锁定库依然未被写回

    {
        auto session = db->session();
        storage::SymbolRepository syms(session);
        storage::FootprintRepository fps(session);
        storage::Model3DRepository models(session);
        storage::RelationshipRepository rels(session);

        auto base_after = syms.find_by_id(base_id);
        REQUIRE(base_after.has_value());
        CHECK(base_after->component_type_id == "IC");
        CHECK(base_after->description() == R"(运放\"基类\"\\双通道)");
        CHECK(base_after->properties().at("CustomNote") == R"(Line1\nLine2\tΩ)");
        REQUIRE(base_after->pins().size() == 4);
        CHECK(base_after->pins()[0].number == "3");
        CHECK(base_after->pins()[0].name == "IN+");
        CHECK(base_after->pins()[0].electrical_type == "input");
        CHECK(base_after->pins()[0].x == doctest::Approx(0.0));
        CHECK(base_after->pins()[0].y == doctest::Approx(0.0));
        CHECK(base_after->pins()[1].number == "2");
        CHECK(base_after->pins()[1].name == "IN-");
        CHECK(base_after->pins()[1].electrical_type == "input");
        CHECK(base_after->pins()[1].x == doctest::Approx(0.0));
        CHECK(base_after->pins()[1].y == doctest::Approx(0.0));
        CHECK(base_after->pins()[2].number == "1");
        CHECK(base_after->pins()[2].name == "OUT");
        CHECK(base_after->pins()[2].electrical_type == "output");
        CHECK(base_after->pins()[2].x == doctest::Approx(0.0));
        CHECK(base_after->pins()[2].y == doctest::Approx(0.0));
        CHECK(base_after->pins()[3].number == "8");
        CHECK(base_after->pins()[3].name == "V+");
        CHECK(base_after->pins()[3].electrical_type == "power_in");
        CHECK(base_after->pins()[3].x == doctest::Approx(0.0));
        CHECK(base_after->pins()[3].y == doctest::Approx(0.0));

        auto derived_after = syms.find_by_id(derived_id);
        REQUIRE(derived_after.has_value());
        CHECK(derived_after->default_value() == "DerivedOpAmp-Rev2");
        CHECK(derived_after->mpn() == "LM358-DR-V2");
        REQUIRE(derived_after->pins().size() == 4);
        // 完整核对派生符号继承的全部 4 个引脚（含前三脚与新增第四脚的完整字段与坐标）
        for (std::size_t pi = 0; pi < 4; ++pi)
        {
            CHECK(derived_after->pins()[pi].number == base_after->pins()[pi].number);
            CHECK(derived_after->pins()[pi].name == base_after->pins()[pi].name);
            CHECK(derived_after->pins()[pi].electrical_type ==
                  base_after->pins()[pi].electrical_type);
            CHECK(derived_after->pins()[pi].x == doctest::Approx(base_after->pins()[pi].x));
            CHECK(derived_after->pins()[pi].y == doctest::Approx(base_after->pins()[pi].y));
        }
        CHECK(derived_after->Kicad_Forge_ID() != derived_kf_v1);
        CHECK(derived_after->Pre_Kicad_Forge_ID() == derived_kf_v1);

        // 核对库归属（component_library_id）未发生漂移
        auto libs_after = storage::LibraryRepository(session).find_all();
        REQUIRE(libs_after.has_value());
        auto lib_it = std::find_if(libs_after->begin(), libs_after->end(),
                                   [&](const auto& l) { return l.id == base_after->library_id(); });
        REQUIRE(lib_it != libs_after->end());
        CHECK(lib_it->component_library_id == comp_lib_id);

        auto fp_after = fps.find_by_id(fp_id);
        REQUIRE(fp_after.has_value());
        auto model_after = models.find_by_id(model_id);
        REQUIRE(model_after.has_value());

        auto sfl = rels.find_footprint_for_symbol(base_id);
        REQUIRE(sfl.has_value());
        CHECK(*sfl == std::optional<core::Uuid>{fp_id});
        auto fml = rels.find_models_for_footprint(fp_id);
        REQUIRE(fml.has_value());
        REQUIRE(fml->size() == 1);
        CHECK(fml->front() == model_id);

        // 严格核对 link_type：手工关系保持 manual（不退化为 auto），显式模型关联保持 explicit
        auto query_text = [&](const char* sql) -> std::string
        {
            sqlite3_stmt* st = nullptr;
            REQUIRE(sqlite3_prepare_v2(session.handle(), sql, -1, &st, nullptr) == SQLITE_OK);
            REQUIRE(sqlite3_step(st) == SQLITE_ROW);
            const auto* txt = reinterpret_cast<const char*>(sqlite3_column_text(st, 0));
            std::string out = txt ? txt : "";
            sqlite3_finalize(st);
            return out;
        };
        CHECK(query_text(("SELECT link_type FROM symbol_footprint_links WHERE symbol_id='" +
                          base_id + "' AND footprint_id='" + fp_id + "'")
                             .c_str()) == "manual");
        CHECK(query_text(("SELECT link_type FROM footprint_model_links WHERE footprint_id='" +
                          fp_id + "' AND model_id='" + model_id + "'")
                             .c_str()) == "explicit");

        auto cl_all = storage::ComponentLibraryRepository(session).find_all();
        REQUIRE(cl_all.has_value());
        auto cl_it = std::find_if(cl_all->begin(), cl_all->end(),
                                  [&](const auto& c) { return c.id == comp_lib_id; });
        REQUIRE(cl_it != cl_all->end());
        CHECK(cl_it->locked);
    }

    const auto mtimes_after_forced = u04b1_imported_map(*db);
    REQUIRE(mtimes_after_forced.size() == 3);
    const auto sym_key = storage::path_to_utf8(sym_file);
    const auto fp_key = storage::path_to_utf8(fp_file);
    const auto model_key = storage::path_to_utf8(fs::weakly_canonical(model_file_path));
    CHECK(mtimes_after_forced.at(sym_key) == expected_mtime_s(sym_file));
    CHECK(mtimes_after_forced.at(fp_key) == expected_mtime_s(fp_file));
    CHECK(mtimes_after_forced.at(model_key) == expected_mtime_s(model_file_path));
    CHECK(mtimes_after_forced.at(sym_key) > mtimes_after_cold.at(sym_key));
    CHECK(mtimes_after_forced.at(fp_key) > mtimes_after_cold.at(fp_key));
    CHECK(mtimes_after_forced.at(model_key) > mtimes_after_cold.at(model_key));
    phase3_check_db_clean(*db);
}

TEST_CASE_FIXTURE(LibraryFixture,
                  "FILES-STL P0 legacy import keeps independent copies, dedupes hardlinks and preserves UUIDs on force")
{
    const auto root = temp.path() / fs::path(u8"模型导入");
    const auto a = root / "a.step";
    const auto b = root / "b.step";
    const auto alias = root / "alias.step";
    write(a, "solid same");
    write(b, "solid same");
    std::error_code link_ec;
    fs::create_hard_link(a, alias, link_ec);
    REQUIRE_FALSE(link_ec);
    REQUIRE(fs::equivalent(a, alias));

    auto run = [&](bool force)
    {
        services::ImportPipeline pipe(*db, nullptr, false, &matching_store, force);
        return pipe | services::models_from{storage::path_to_utf8(root)} | services::execute;
    };

    const auto first = run(false);
    if (!first.ok())
        for (const auto& error : first.errors)
            MESSAGE(error);
    REQUIRE(first.ok());
    CHECK_EQ(first.models_3d, 2);
    CHECK_EQ(count_rows(*db, "models_3d"), 2);
    CHECK_EQ(u04b1_imported_files(*db), 2);
    const auto snapshots = u04b1_imported_map(*db);
    CHECK(snapshots.contains(storage::path_to_utf8(b)));
    const bool has_a = snapshots.contains(storage::path_to_utf8(a));
    const bool has_alias = snapshots.contains(storage::path_to_utf8(alias));
    CHECK(has_a != has_alias);

    std::string retained_filename;
    std::string retained_id;
    {
        auto session = db->session();
        auto all = storage::Model3DRepository(session).find_all();
        REQUIRE(all.has_value());
        REQUIRE(all->size() == 2);
        for (const auto& model : *all)
        {
            if (model.file_path().filename() == "b.step")
                continue;
            retained_filename = storage::path_to_utf8(model.file_path().filename());
            retained_id = model.id();
        }
    }
    REQUIRE_FALSE(retained_id.empty());
    REQUIRE((retained_filename == "a.step" || retained_filename == "alias.step"));
    CHECK((retained_filename == "a.step" ? has_a : has_alias));
    CHECK(snapshots.contains(storage::path_to_utf8(root / retained_filename)));

    const auto forced = run(true);
    if (!forced.ok())
        for (const auto& error : forced.errors)
            MESSAGE(error);
    REQUIRE(forced.ok());
    CHECK_EQ(forced.models_3d, 2);
    CHECK_EQ(count_rows(*db, "models_3d"), 2);
    {
        auto session = db->session();
        auto stored = storage::Model3DRepository(session).find_by_id(retained_id);
        REQUIRE(stored.has_value());
        CHECK(stored->file_path().filename() == retained_filename);
    }
    phase3_check_db_clean(*db);
}

TEST_CASE_FIXTURE(LibraryFixture,
                  "FILES-STL P0 legacy import reports progress, failures, cancellation and unchanged skips")
{
    SUBCASE("phase ordering and committed counts")
    {
        const auto sym_dir = temp.path() / "p0_syms";
        const auto sym_file = sym_dir / "Parts.kicad_sym";
        write(sym_file,
              R"((kicad_symbol_lib (version 20231120) (symbol "Q" (property "Reference" "Q"))))");
        const auto fp_dir = temp.path() / "P0Pkg.pretty";
        const auto fp_file = fp_dir / "Part.kicad_mod";
        write(fp_file, "(footprint \"Part\" (layer \"F.Cu\"))");
        const auto model_dir = temp.path() / "p0_models";
        write(model_dir / "Part.step", "solid");

        struct Event
        {
            std::string phase;
            int completed;
            int total;
        };
        std::vector<Event> events;
        auto run = [&]
        {
            services::ImportPipeline pipe(*db, nullptr, false, &matching_store);
            pipe | services::progress{[&](const std::string& phase, int completed, int total)
                                      { events.push_back({phase, completed, total}); }};
            return pipe | services::symbols_from{storage::path_to_utf8(sym_dir), ""} |
                   services::footprints_from{storage::path_to_utf8(fp_dir)} |
                   services::models_from{storage::path_to_utf8(model_dir)} | services::execute;
        };
        auto index_of = [&](std::string_view phase, int completed) -> int
        {
            for (int i = 0; i < static_cast<int>(events.size()); ++i)
                if (events[i].phase == phase && events[i].completed == completed)
                    return i;
            return -1;
        };
        const auto cold = run();
        if (!cold.ok())
            for (const auto& error : cold.errors)
                MESSAGE(error);
        REQUIRE(cold.ok());
        CHECK(cold.symbols == 1);
        CHECK(cold.footprints == 1);
        CHECK(cold.models_3d == 1);
        CHECK_EQ(count_rows(*db, "symbols"), 1);
        CHECK_EQ(count_rows(*db, "footprints"), 1);
        CHECK_EQ(count_rows(*db, "models_3d"), 1);
        CHECK_EQ(u04b1_imported_files(*db), 3);

        const int parse = index_of("symbols_parse", 1);
        const int import = index_of("symbols_import", 1);
        const int fp_parse = index_of("footprints_parse", 1);
        const int fp_write = index_of("footprints", 1);
        const int models = index_of("models", 1);
        const int linking = index_of("linking", 0);
        REQUIRE(parse >= 0);
        REQUIRE(import >= 0);
        REQUIRE(fp_parse >= 0);
        REQUIRE(fp_write >= 0);
        REQUIRE(models >= 0);
        REQUIRE(linking >= 0);
        CHECK(parse < import);
        CHECK(fp_parse < fp_write);
        CHECK(import < linking);
        CHECK(fp_write < linking);
        CHECK(models < linking);
        CHECK_EQ(events.front().phase, "scanning");
        REQUIRE_FALSE(events.empty());
        CHECK_EQ(events.back().phase, "done");

        // Warm re-import skips every unchanged source without rewriting rows.
        events.clear();
        const auto rev_before = db->data_version();
        const auto warm = run();
        REQUIRE(warm.ok());
        CHECK(warm.symbols == 0);
        CHECK(warm.footprints == 0);
        CHECK(warm.models_3d == 0);
        CHECK_EQ(warm.skipped, 2);
        CHECK_EQ(db->data_version(), rev_before);
        REQUIRE_FALSE(events.empty());
        CHECK_EQ(events.back().phase, "done");
        phase3_check_db_clean(*db);
    }

    SUBCASE("good and bad symbol libraries surface bounded failure details")
    {
        const auto good_dir = temp.path() / "p0_good_syms";
        write(good_dir / "Good.kicad_sym",
              R"((kicad_symbol_lib (version 20231120) (symbol "GoodPart" (property "Reference" "U"))))");
        const auto bad_dir = temp.path() / "p0_bad_syms";
        write(bad_dir / "Broken.kicad_sym", "(");

        services::ImportPipeline pipe(*db, nullptr, false, &matching_store);
        const auto result = pipe | services::symbols_from{storage::path_to_utf8(good_dir), ""} |
                            services::symbols_from{storage::path_to_utf8(bad_dir), ""} |
                            services::execute;
        CHECK_FALSE(result.ok());
        CHECK_EQ(result.failed_files, 1u);
        CHECK_EQ(result.symbols, 1);
        CHECK_EQ(count_rows(*db, "symbols"), 1);
        REQUIRE_FALSE(result.errors.empty());
        bool names_bad_file = false;
        for (const auto& error : result.errors)
            if (error.find("Broken") != std::string::npos)
                names_bad_file = true;
        CHECK(names_bad_file);
        phase3_check_db_clean(*db);
    }

    SUBCASE("cancellation stops before committing and reports cancelled terminal state")
    {
        std::atomic<bool> cancel{false};
        std::vector<std::string> phases;
        const auto rev_before = db->data_version();
        services::ImportPipeline pipe(*db, &cancel, false, &matching_store);
        pipe | services::progress{[&](const std::string& phase, int completed, int)
                                  {
                                      phases.push_back(phase);
                                      if (phase == "symbols_parse" && completed == 1)
                                          cancel.store(true);
                                  }};
        const auto result = pipe | services::symbols_from{file.parent_path().string(), ""} |
                            services::execute;
        CHECK(cancel.load());
        CHECK(result.symbols == 0);
        CHECK_EQ(count_rows(*db, "symbols"), 0);
        CHECK_EQ(u04b1_imported_files(*db), 0);
        REQUIRE_FALSE(phases.empty());
        CHECK_EQ(phases.back(), "cancelled");
        CHECK_EQ(db->data_version(), rev_before);
    }

    SUBCASE("same-stamp same-length footprint rewrite rolls back and retry succeeds")
    {
        const auto dir = temp.path() / "P0SameStamp.pretty";
        const auto path = dir / "One.kicad_mod";
        write(path, "(footprint One)");
        const auto stamp = fs::last_write_time(path);

        services::ImportPipeline pipe(*db, nullptr, false, &matching_store);
        pipe | services::progress{[&](const std::string& phase, int completed, int)
                                  {
                                      if (phase == "footprints_parse" && completed == 1)
                                      {
                                          std::ofstream out(path, std::ios::binary);
                                          out << "(footprint Two)";
                                          out.close();
                                          fs::last_write_time(path, stamp);
                                      }
                                  }};
        const auto stale =
            pipe | services::footprints_from{storage::path_to_utf8(dir)} | services::execute;
        CHECK_FALSE(stale.ok());
        CHECK_EQ(stale.failed_files, 1u);
        CHECK_EQ(count_rows(*db, "footprints"), 0);
        CHECK_EQ(u04b1_imported_files(*db), 0);

        services::ImportPipeline retry(*db, nullptr, false, &matching_store);
        const auto recovered =
            retry | services::footprints_from{storage::path_to_utf8(dir)} | services::execute;
        REQUIRE(recovered.ok());
        CHECK_EQ(audit_scalar_int(*db, "SELECT COUNT(*) FROM footprints WHERE name='Two'"), 1);
        phase3_check_db_clean(*db);
    }
}

TEST_CASE_FIXTURE(LibraryFixture,
                  "FILES-STL P0 legacy warm reimport skips unchanged sources without opening them for read")
{
    const auto sym_dir = temp.path() / "p0_unchanged_syms";
    const auto sym_file = sym_dir / "Stable.kicad_sym";
    write(sym_file,
          R"((kicad_symbol_lib (version 20231120) (symbol "Stable" (property "Reference" "U"))))");
    const auto fp_dir = temp.path() / "P0Unchanged.pretty";
    const auto fp_file = fp_dir / "Stable.kicad_mod";
    write(fp_file, "(footprint \"Stable\" (layer \"F.Cu\"))");
    const auto model_dir = temp.path() / "p0_unchanged_models";
    const auto model_file = model_dir / "Stable.step";
    write(model_file, "solid stable");

    auto run = [&]
    {
        services::ImportPipeline pipe(*db, nullptr, false, &matching_store);
        return pipe | services::symbols_from{storage::path_to_utf8(sym_dir), ""} |
               services::footprints_from{storage::path_to_utf8(fp_dir)} |
               services::models_from{storage::path_to_utf8(model_dir)} | services::execute;
    };
    const auto cold = run();
    if (!cold.ok())
        for (const auto& error : cold.errors)
            MESSAGE(error);
    REQUIRE(cold.ok());
    CHECK_EQ(cold.symbols, 1);
    CHECK_EQ(cold.footprints, 1);
    CHECK_EQ(cold.models_3d, 1);
    REQUIRE_EQ(u04b1_imported_files(*db), 3);

#ifdef _WIN32
    // Exclusive handles make every on-disk read fail; an unchanged source must only
    // be stat'ed. This proves warm re-import never re-reads or re-digests the file.
    auto open_exclusive = [](const fs::path& path) -> HANDLE
    {
        return ::CreateFileW(path.c_str(), GENERIC_READ | GENERIC_WRITE, 0, nullptr,
                             OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    };
    HANDLE sym_handle = open_exclusive(sym_file);
    HANDLE fp_handle = open_exclusive(fp_file);
    HANDLE model_handle = open_exclusive(model_file);
    REQUIRE(sym_handle != INVALID_HANDLE_VALUE);
    REQUIRE(fp_handle != INVALID_HANDLE_VALUE);
    REQUIRE(model_handle != INVALID_HANDLE_VALUE);
    auto close_all = [&]
    {
        if (sym_handle != INVALID_HANDLE_VALUE)
            ::CloseHandle(sym_handle);
        if (fp_handle != INVALID_HANDLE_VALUE)
            ::CloseHandle(fp_handle);
        if (model_handle != INVALID_HANDLE_VALUE)
            ::CloseHandle(model_handle);
        sym_handle = fp_handle = model_handle = INVALID_HANDLE_VALUE;
    };
    // Sanity: the selected paths really are unreadable through a normal ifstream.
    {
        std::ifstream probe(sym_file, std::ios::binary);
        CHECK_FALSE(probe.is_open());
    }
    const auto warm = run();
    close_all();
    if (!warm.ok())
        for (const auto& error : warm.errors)
            MESSAGE(error);
    REQUIRE(warm.ok());
    CHECK_EQ(warm.symbols, 0);
    CHECK_EQ(warm.footprints, 0);
    CHECK_EQ(warm.models_3d, 0);
    CHECK_EQ(warm.skipped, 2);
#else
    const auto warm = run();
    REQUIRE(warm.ok());
    CHECK_EQ(warm.symbols, 0);
    CHECK_EQ(warm.footprints, 0);
    CHECK_EQ(warm.models_3d, 0);
    CHECK_EQ(warm.skipped, 2);
#endif
    phase3_check_db_clean(*db);
}

TEST_CASE_FIXTURE(LibraryFixture,
                  "FILES-STL P1 import snapshot keys, identities and digests agree with files helpers")
{
    namespace files = kforge::files;

    const auto sym_dir = temp.path() / fs::path(u8"导入符号库");
    const auto sym_file = sym_dir / fs::path(u8"器件.kicad_sym");
    write(sym_file,
          R"((kicad_symbol_lib (version 20231120)
  (symbol "P1导入器件" (property "Reference" "U") (property "Footprint" "封装:封装"))))");
    const auto fp_dir = temp.path() / fs::path(u8"导入封装库.pretty");
    const auto fp_file = fp_dir / fs::path(u8"封装.kicad_mod");
    write(fp_file, R"((footprint "封装" (layer "F.Cu")))");
    const auto model_dir = temp.path() / fs::path(u8"导入模型库");
    const auto model_file = model_dir / fs::path(u8"模型.step");
    write(model_file, "solid 模型内容");

    services::ImportPipeline pipe(*db, nullptr, false, &matching_store);
    const auto result = pipe | services::symbols_from{storage::path_to_utf8(sym_dir), ""} |
                         services::footprints_from{storage::path_to_utf8(fp_dir)} |
                         services::models_from{storage::path_to_utf8(model_dir)} |
                         services::execute;
    if (!result.ok())
        for (const auto& error : result.errors)
            MESSAGE(error);
    REQUIRE(result.ok());
    CHECK_EQ(result.symbols, 1);
    CHECK_EQ(result.footprints, 1);
    CHECK_EQ(result.models_3d, 1);

    const auto snapshots = u04b1_imported_map(*db);
    REQUIRE_EQ(snapshots.size(), 3u);
    for (const auto& path : {sym_file, fp_file, model_file})
    {
        const auto expected_key = files::source_key(path);
        CHECK_FALSE(expected_key.empty());
        bool found = false;
        for (const auto& [key, stamp] : snapshots)
        {
            (void)stamp;
            CHECK(files::is_valid_utf8(key));
            auto parsed_key = files::try_path_from_utf8(key);
            REQUIRE(parsed_key.has_value());
            if (files::source_key(*parsed_key) == expected_key)
                found = true;
        }
        CHECK(found);

        auto identity = files::query_file_identity(path);
        REQUIRE(identity.has_value());
        auto digest = files::file_content_digest(path, fs::file_size(path));
        REQUIRE(digest.has_value());
        CHECK_EQ(*digest, files::content_digest(read(path)));
    }

    // Imported rows keep physical locations that agree with the files helpers.
    {
        auto session = db->session();
        auto models = storage::Model3DRepository(session).find_all();
        REQUIRE(models.has_value());
        REQUIRE_EQ(models->size(), 1u);
        CHECK(files::query_file_identity(models->front().file_path()).has_value());
        CHECK_EQ(files::source_key(models->front().file_path()), files::source_key(model_file));
        auto fps = storage::FootprintRepository(session).find_all();
        REQUIRE(fps.has_value());
        REQUIRE_EQ(fps->size(), 1u);
        CHECK_EQ(files::source_key(files::path_from_utf8(fps->front().library_path())),
                 files::source_key(fp_file));
    }

    // A hardlink to the imported model shares identity but keeps its own path key.
    const auto model_alias = model_dir / fs::path(u8"模型别名.step");
    std::error_code link_ec;
    fs::create_hard_link(model_file, model_alias, link_ec);
    REQUIRE_FALSE(link_ec);
    auto original_identity = files::query_file_identity(model_file);
    auto alias_identity = files::query_file_identity(model_alias);
    REQUIRE(original_identity.has_value());
    REQUIRE(alias_identity.has_value());
    CHECK(*original_identity == *alias_identity);
    CHECK(files::source_key(model_alias) != files::source_key(model_file));
    phase3_check_db_clean(*db);
}
