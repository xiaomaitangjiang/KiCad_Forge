#include "core/filesystem/digest.h"
#include "core/filesystem/lock.h"
#include "workflows_fixture.h"
#include "interface/api/routes.h"
#include "plugin/task_service.h"
#include "util/file_write.h"
#include <stdexcept>
#include <type_traits>

// ============================================================
// FIX01 —— 恢复、导入原子性、源引用关系一致性
// 全部只在 fixture 临时目录与临时数据库内操作
// ============================================================

namespace
{
/// FIX01 用的文件变更计划（与 apply() 落盘的字段一致）
std::string fix01_plan(const std::string& path, bool existed, bool remove,
                       const std::string& old_content, const std::string& new_content)
{
    nlohmann::json file;
    file["path"] = path;
    file["temp"] = path + ".tmp";
    file["backup"] = path + ".bak";
    file["existed"] = existed;
    file["remove"] = remove;
    file["old_digest"] = old_content.empty() ? "" : io::content_digest(old_content);
    file["new_digest"] = new_content.empty() ? "" : io::content_digest(new_content);
    nlohmann::json root;
    root["operation"] = "fix01";
    root["files"] = nlohmann::json::array({file});
    return root.dump();
}
}  // namespace

// ------------------------------------------------------------
// FIX01-L01-a：applied 计划要求目标确实还是记录里的结果
// 目标缺失（或内容对不上）都不是「已完成」，必须报冲突并保留证据。
// ------------------------------------------------------------
TEST_CASE_FIXTURE(LibraryFixture, "FIX01 applied recovery refuses a missing or changed result")
{
    io::SourceMutationService mutations(*db);

    SUBCASE("target is missing although the mutation was recorded as applied")
    {
        auto target = temp.path() / "symbols" / "applied_gone.kicad_sym";
        auto backup = fs::path(target.string() + ".bak");
        write(backup, "before");
        insert_mutation_log(*db, "m-fix01-applied-gone", "applied",
                            fix01_plan(target.string(), true, false, "before", "after"));

        auto report = mutations.recover();
        for (const auto& message : report.messages)
            MESSAGE("recover: ", message);
        CHECK(report.conflicts == 1);
        CHECK(report.finalized == 0);                    // 缺文件不算已完成
        CHECK_FALSE(fs::exists(target));
        CHECK(fs::exists(backup));                       // 证据保留
        CHECK(count_rows(*db, "file_mutations") == 1);   // 未决记录保留

        auto again = mutations.recover();                // 连续恢复保持同一结论
        CHECK(again.conflicts == 1);
        CHECK(again.finalized == 0);
        CHECK(count_rows(*db, "file_mutations") == 1);
    }

    SUBCASE("recorded delete must not be resurrected by a later recovery")
    {
        auto target = temp.path() / "symbols" / "deleted_then_rebuilt.kicad_sym";
        auto backup = fs::path(target.string() + ".bak");
        write(target, "rebuilt by someone else");
        write(backup, "original");
        insert_mutation_log(*db, "m-fix01-applied-remove", "applied",
                            fix01_plan(target.string(), true, true, "original", ""));

        auto report = mutations.recover();
        CHECK(report.conflicts == 1);                    // 删除后又出现 → 冲突
        CHECK(read(target) == "rebuilt by someone else");  // 外部内容不被动
        CHECK(fs::exists(backup));
        CHECK(count_rows(*db, "file_mutations") == 1);
    }
}

// ------------------------------------------------------------
// FIX01-L01-b：prepared 新建只回收摘要等于 new 的半成品
// 外部重建的内容既不能删也不能覆盖；没有半成品时日志可以正常结清。
// ------------------------------------------------------------
TEST_CASE_FIXTURE(LibraryFixture, "FIX01 prepared new-file recovery only reclaims its own bytes")
{
    io::SourceMutationService mutations(*db);
    auto target = temp.path() / "symbols" / "new_file.kicad_sym";
    auto backup = fs::path(target.string() + ".bak");

    SUBCASE("externally rebuilt content is a conflict and keeps the whole group")
    {
        write(target, "someone else's bytes");
        write(target.string() + ".tmp", "our staged bytes");
        write(target.string() + ".bak", "evidence backup");
        insert_mutation_log(*db, "m-fix01-new-keep", "prepared",
                            fix01_plan(target.string(), false, false, "", "our staged bytes"));

        auto report = mutations.recover();
        for (const auto& message : report.messages)
            MESSAGE("recover: ", message);
        // 未知内容不能被当成「无事结清」：恢复没做完就必须留下冲突与全部证据
        CHECK(report.conflicts == 1);
        CHECK(report.restored == 0);
        CHECK(read(target) == "someone else's bytes");    // 外部内容一个字节不动
        CHECK(fs::exists(target.string() + ".tmp"));      // temp 证据保留
        CHECK(read(target.string() + ".tmp") == "our staged bytes");
        CHECK(fs::exists(target.string() + ".bak"));      // backup 证据保留
        CHECK(read(target.string() + ".bak") == "evidence backup");
        CHECK(count_rows(*db, "file_mutations") == 1);    // 未决日志保留，人工可查
    }

    SUBCASE("half-written new file is removed")
    {
        write(target, "our staged bytes");
        insert_mutation_log(*db, "m-fix01-new-remove", "prepared",
                            fix01_plan(target.string(), false, false, "", "our staged bytes"));

        auto report = mutations.recover();
        CHECK(report.conflicts == 0);
        CHECK(report.restored == 1);
        CHECK_FALSE(fs::exists(target));
        CHECK_FALSE(fs::exists(backup));
        CHECK(count_rows(*db, "file_mutations") == 0);
    }

    SUBCASE("file was never created — nothing to do")
    {
        insert_mutation_log(*db, "m-fix01-new-missing", "prepared",
                            fix01_plan(target.string(), false, false, "", "our staged bytes"));
        auto report = mutations.recover();
        CHECK(report.conflicts == 0);
        CHECK(count_rows(*db, "file_mutations") == 0);
    }
}

// ------------------------------------------------------------
// FIX01-L01-c：一组变更要么全部预检通过，要么整组保留
// 第二个文件冲突时，第一个文件也不能被清理 —— 备份、临时文件、日志、
// 目标内容全部保持原样。
// ------------------------------------------------------------
TEST_CASE_FIXTURE(LibraryFixture, "FIX01 a conflicting file keeps its whole mutation group intact")
{
    io::SourceMutationService mutations(*db);
    auto ok_target = temp.path() / "symbols" / "group_ok.kicad_sym";
    auto bad_target = temp.path() / "symbols" / "group_bad.kicad_sym";
    auto ok_backup = fs::path(ok_target.string() + ".bak");
    auto bad_backup = fs::path(bad_target.string() + ".bak");

    // 第一项：新建的半成品（本可回收）；第二项：目标被外部改过（冲突）
    write(ok_target, "staged bytes");
    write(ok_target.string() + ".tmp", "staged bytes");
    write(bad_target, "external edit");
    write(bad_backup, "original");

    nlohmann::json first;
    first["path"] = ok_target.string();
    first["temp"] = ok_target.string() + ".tmp";
    first["backup"] = ok_target.string() + ".bak";
    first["existed"] = false;
    first["remove"] = false;
    first["old_digest"] = "";
    first["new_digest"] = io::content_digest("staged bytes");

    nlohmann::json second;
    second["path"] = bad_target.string();
    second["temp"] = bad_target.string() + ".tmp";
    second["backup"] = bad_target.string() + ".bak";
    second["existed"] = true;
    second["remove"] = true;
    second["old_digest"] = io::content_digest("original");
    second["new_digest"] = "";

    nlohmann::json root;
    root["operation"] = "fix01";
    root["files"] = nlohmann::json::array({first, second});
    insert_mutation_log(*db, "m-fix01-group", "prepared", root.dump());

    auto report = mutations.recover();
    for (const auto& message : report.messages)
        MESSAGE("recover: ", message);
    CHECK(report.conflicts == 1);
    CHECK(report.restored == 0);                      // 冲突前不做任何部分恢复
    CHECK(read(ok_target) == "staged bytes");         // 第一项原样保留
    CHECK(fs::exists(ok_target.string() + ".tmp"));
    CHECK(read(bad_target) == "external edit");
    CHECK(read(bad_backup) == "original");
    CHECK(count_rows(*db, "file_mutations") == 1);
}

// ------------------------------------------------------------
// FIX01-L01-d：目标已经是旧内容时无需改动，且恢复可重复
// ------------------------------------------------------------
TEST_CASE_FIXTURE(LibraryFixture, "FIX01 recovery is idempotent for an already intact target")
{
    io::SourceMutationService mutations(*db);
    auto target = temp.path() / "symbols" / "intact.kicad_sym";
    auto backup = fs::path(target.string() + ".bak");
    write(target, "original");   // 替换从未发生
    write(backup, "original");
    insert_mutation_log(*db, "m-fix01-intact", "prepared",
                        fix01_plan(target.string(), true, false, "original", "after"));

    auto report = mutations.recover();
    for (const auto& message : report.messages)
        MESSAGE("recover: ", message);
    CHECK(report.conflicts == 0);
    CHECK(report.restored == 0);                      // 已经等于旧内容 → 无需改动
    CHECK(read(target) == "original");
    CHECK_FALSE(fs::exists(backup));                  // 结清后才清理备份
    CHECK(count_rows(*db, "file_mutations") == 0);

    auto again = mutations.recover();
    CHECK(again.conflicts == 0);
    CHECK(again.restored == 0);
    CHECK(read(target) == "original");
}

// ------------------------------------------------------------
// FIX01-L01-e：计划里字段类型写坏（path 是数字、remove 是字符串）时，
// recover 只能按行报冲突 —— 不能让 nlohmann 的 type_error 逃出去（启动期
// 恢复抛出异常等于启动失败），目标、temp/backup 证据与日志必须原样保留。
// ------------------------------------------------------------
TEST_CASE_FIXTURE(LibraryFixture, "FIX01 recovery rejects typed-malformed plans without raising")
{
    io::SourceMutationService mutations(*db);
    auto target = temp.path() / "symbols" / "typed_bad.kicad_sym";
    // 计划本身是「本次新建、目标摘要正好等于 new」—— 字段没坏时它会回收掉
    // target 并结清日志；正因为如此，坏字段一旦被强行当成默认值处理，
    // 这个用例就会立刻看到文件被删、日志被清
    write(target, "current bytes");
    write(target.string() + ".tmp", "current bytes");
    write(target.string() + ".bak", "backup bytes");

    auto plan = nlohmann::json::parse(
        fix01_plan(target.string(), false, false, "", "current bytes"));
    SUBCASE("path is a number") { plan["files"][0]["path"] = 123; }
    SUBCASE("remove is a string") { plan["files"][0]["remove"] = "yes"; }
    insert_mutation_log(*db, "m-fix01-typed", "prepared", plan.dump());

    auto report = mutations.recover();   // 坏字段不能把异常抛到恢复流程之外
    for (const auto& message : report.messages)
        MESSAGE("recover: ", message);
    CHECK(report.conflicts == 1);
    CHECK(report.restored == 0);                     // 字段类型不对 → 什么都不做
    CHECK(report.finalized == 0);
    CHECK(fs::exists(target));                       // 目标不动
    CHECK(read(target) == "current bytes");
    CHECK(fs::exists(target.string() + ".tmp"));     // 整组证据保留
    CHECK(read(target.string() + ".tmp") == "current bytes");
    CHECK(fs::exists(target.string() + ".bak"));
    CHECK(read(target.string() + ".bak") == "backup bytes");
    CHECK(count_rows(*db, "file_mutations") == 1);   // 坏计划记录保留
}

// ------------------------------------------------------------
// FIX01-L01-g：existed 是语义关键字段 —— 缺失、null 或与摘要自相矛盾的计划，
// 都只能报冲突，绝不能替日志推断出默认的 false。
// 现场就是一次正常的覆盖写：target 已经是 new、backup 是 old、temp 也在
// （与 apply() 落盘的正常 overwrite 计划完全一致）。一旦把缺字段的 existed
// 读成 false，恢复器会把它当成本次新建的半成品：删掉已经落地的 target，
// 再结清日志、清掉 backup 与 temp —— 这正是恢复最不该做的事。
// ------------------------------------------------------------
TEST_CASE_FIXTURE(LibraryFixture, "FIX01 recovery refuses a missing, null or contradictory existed flag")
{
    io::SourceMutationService mutations(*db);
    auto target = temp.path() / "symbols" / "existed_bad.kicad_sym";
    auto backup = fs::path(target.string() + ".bak");
    auto temp_file = fs::path(target.string() + ".tmp");

    write(target, "new bytes");        // 替换已经发生：目标就是计划里的结果
    write(temp_file, "new bytes");     // 半成品/证据
    write(backup, "old bytes");        // 可验证的旧内容备份

    auto plan = nlohmann::json::parse(
        fix01_plan(target.string(), true, false, "old bytes", "new bytes"));
    REQUIRE(plan["files"].size() == 1);
    SUBCASE("existed field is absent")
    {
        CHECK(plan["files"][0].erase(std::string("existed")) == 1);
    }
    SUBCASE("existed is null")
    {
        plan["files"][0]["existed"] = nullptr;
    }
    SUBCASE("existed=false contradicts the recorded old_digest")
    {
        plan["files"][0]["existed"] = false;   // old_digest 仍是非空摘要
    }
    SUBCASE("remove=true contradicts the recorded new_digest")
    {
        plan["files"][0]["remove"] = true;     // new_digest 仍是非空摘要
    }
    SUBCASE("remove field is absent")
    {
        CHECK(plan["files"][0].erase(std::string("remove")) == 1);
    }
    insert_mutation_log(*db, "m-fix01-existed", "prepared", plan.dump());

    auto report = mutations.recover();
    for (const auto& message : report.messages)
        MESSAGE("recover: ", message);
    CHECK(report.conflicts == 1);                    // 坏计划只能冲突
    CHECK(report.restored == 0);                     // 不能回收/还原任何文件
    CHECK(report.finalized == 0);
    CHECK(read(target) == "new bytes");              // 目标一个字节不动
    CHECK(read(backup) == "old bytes");              // 备份证据原样保留
    CHECK(read(temp_file) == "new bytes");           // 临时文件证据原样保留
    CHECK(count_rows(*db, "file_mutations") == 1);   // 未决记录保留，人工可查

    auto again = mutations.recover();                // 重复恢复保持同一结论
    CHECK(again.conflicts == 1);
    CHECK(again.restored == 0);
    CHECK(read(target) == "new bytes");
    CHECK(read(backup) == "old bytes");
    CHECK(read(temp_file) == "new bytes");
    CHECK(count_rows(*db, "file_mutations") == 1);
}

// ------------------------------------------------------------
// FIX01-L01-f：变更日志读不完整时，恢复不能拿半截清单动手
// 注入 step 故障（progress_handler 中途打断 SELECT）：报冲突返回，
// 目标、备份与未决日志一个都不许动。
// ------------------------------------------------------------
TEST_CASE_FIXTURE(LibraryFixture, "FIX01 recovery refuses to act on a partially read mutation log")
{
    io::SourceMutationService mutations(*db);
    auto target = temp.path() / "symbols" / "log_read.kicad_sym";
    auto backup = fs::path(target.string() + ".bak");
    write(target, "original");
    write(backup, "original");
    insert_mutation_log(*db, "m-fix01-log-read", "prepared",
                        fix01_plan(target.string(), true, true, "original", ""));

    static int progress_calls = 0;
    progress_calls = 0;
    {
        auto session = db->session();
        sqlite3_progress_handler(session.handle(), 1,
                                 [](void* data) {
                                     ++*static_cast<int*>(data);
                                     return 1;  // 非零 → 打断当前语句
                                 },
                                 &progress_calls);
    }
    auto report = mutations.recover();
    {
        auto session = db->session();
        sqlite3_progress_handler(session.handle(), 0, nullptr, nullptr);  // 摘掉故障
    }
    CHECK(progress_calls > 0);
    for (const auto& message : report.messages)
        MESSAGE("recover: ", message);
    CHECK(report.conflicts == 1);          // 读不完整 → 冲突，不能当「没事可做」
    CHECK(report.restored == 0);
    CHECK(report.finalized == 0);
    CHECK(read(target) == "original");     // 半截清单不能触发任何删除或还原
    CHECK(fs::exists(backup));
    CHECK(count_rows(*db, "file_mutations") == 1);
}

TEST_CASE_FIXTURE(LibraryFixture, "CI_PORTABILITY import snapshots retain exact Unix seconds")
{
    constexpr int64_t unix_seconds = 1704067200;
    const auto dir = temp.path() / "fixed_mtime";
    const auto target = dir / "FixedTime.kicad_sym";
    write(target, "(kicad_symbol_lib (version 20231120) "
                  "(symbol \"FixedTime\" (property \"Reference\" \"R\") "
                  "(property \"Footprint\" \"Pkg:Old\")))");
    const auto fixed_time = std::chrono::file_clock::from_sys(
        std::chrono::sys_seconds{std::chrono::seconds{unix_seconds}});
    fs::last_write_time(target, fixed_time);

    auto run = [&]
    {
        services::ImportPipeline pipe(*db, nullptr, false, &matching_store);
        return pipe | services::symbols_from{dir.string(), ""} | services::execute;
    };
    auto snapshot = [&]
    {
        auto session = db->session();
        auto value = storage::ImportedFilesRepository(session).find_mtime(target.string());
        REQUIRE(value.has_value());
        REQUIRE(value->has_value());
        return **value;
    };

    CHECK(run().symbols == 1);
    CHECK(snapshot() == unix_seconds);
    CHECK(run().symbols == 0);
    CHECK(snapshot() == unix_seconds);

    write(target, "(kicad_symbol_lib (version 20231120) "
                  "(symbol \"FixedTime\" (property \"Reference\" \"R\") "
                  "(property \"Footprint\" \"Pkg:New\")))");
    fs::last_write_time(target, fixed_time + std::chrono::seconds(2));
    CHECK(run().symbols == 1);
    CHECK(snapshot() == unix_seconds + 2);
}

// ------------------------------------------------------------
// FIX01-L04-a：整库导入是一个事务 —— 任一条 UPDATE 被拒绝就整体回滚，
// 不留下半更新的行，也不消费 mtime 快照；去掉故障后原文件原 mtime 能补齐。
// ------------------------------------------------------------
TEST_CASE_FIXTURE(LibraryFixture, "FIX01 a rejected symbol update rolls back and keeps the import snapshot")
{
    auto dir = temp.path() / "sym_fix01_update";
    auto target = dir / "Update.kicad_sym";
    write(target, "(kicad_symbol_lib (version 20231120)\n"
                  "  (symbol \"AuditUpdate\" (property \"Reference\" \"R\") "
                  "(property \"Footprint\" \"Pkg:Old\"))\n)\n");

    auto run = [&]
    {
        services::ImportPipeline pipe(*db, nullptr, false, &matching_store);
        return pipe | services::symbols_from{dir.string(), ""} | services::execute;
    };
    auto first = run();
    CHECK(first.symbols == 1);

    std::string symbol_id;
    int64_t imported_mtime = 0;
    {
        auto session = db->session();
        auto sym = storage::SymbolRepository(session).find_by_name("AuditUpdate");
        REQUIRE(sym.has_value());
        symbol_id = sym->id();
        CHECK(sym->footprint() == "Pkg:Old");
        auto snapshot = storage::ImportedFilesRepository(session).find_mtime(target.string());
        REQUIRE(snapshot.has_value());
        REQUIRE(snapshot->has_value());
        imported_mtime = **snapshot;
    }

    // 外部改写源文件（引用换成 Pkg:New）并让 mtime 前进
    auto old_time = fs::last_write_time(target);
    write(target, "(kicad_symbol_lib (version 20231120)\n"
                  "  (symbol \"AuditUpdate\" (property \"Reference\" \"R\") "
                  "(property \"Footprint\" \"Pkg:New\"))\n)\n");
    fs::last_write_time(target, old_time + std::chrono::seconds(2));

    REQUIRE(db->execute("CREATE TRIGGER fix01_reject_update BEFORE UPDATE ON symbols "
                        "WHEN NEW.name = 'AuditUpdate' "
                        "BEGIN SELECT RAISE(ABORT, 'fix01: rejected'); END")
                .has_value());
    auto rejected = run();
    MESSAGE("rejected run: symbols=", rejected.symbols, " skipped=", rejected.skipped);

    {
        auto session = db->session();
        auto sym = storage::SymbolRepository(session).find_by_id(symbol_id);
        REQUIRE(sym.has_value());
        CHECK(sym->footprint() == "Pkg:Old");   // 半截更新不能留下
        auto snapshot = storage::ImportedFilesRepository(session).find_mtime(target.string());
        REQUIRE(snapshot.has_value());
        REQUIRE(snapshot->has_value());
        CHECK(**snapshot == imported_mtime);    // 失败的导入不能消费快照
    }
    CHECK(rejected.symbols == 0);               // 失败不计为导入成功

    // 去掉故障后原样重导（源文件与 mtime 都不再改动）必须补齐
    REQUIRE(db->execute("DROP TRIGGER fix01_reject_update").has_value());
    auto retry = run();
    CHECK(retry.symbols == 1);
    {
        auto session = db->session();
        auto sym = storage::SymbolRepository(session).find_by_id(symbol_id);
        REQUIRE(sym.has_value());
        CHECK(sym->footprint() == "Pkg:New");
        auto snapshot = storage::ImportedFilesRepository(session).find_mtime(target.string());
        REQUIRE(snapshot.has_value());
        REQUIRE(snapshot->has_value());
        CHECK(**snapshot > imported_mtime);
    }
}

// ------------------------------------------------------------
// FIX01-L04-b：快照写入被拒绝时，符号行不能留下半截
// 触发器只拒绝 imported_files 的写入；整库导入必须整体回滚，之后
// 同一份未改动的文件能重新导入成功。
// ------------------------------------------------------------
TEST_CASE_FIXTURE(LibraryFixture, "FIX01 a rejected snapshot write rolls back the whole library")
{
    auto dir = temp.path() / "sym_fix01_snapshot";
    auto target = dir / "Snapshot.kicad_sym";
    write(target, "(kicad_symbol_lib (version 20231120)\n"
                  "  (symbol \"AuditSnapA\" (property \"Reference\" \"R\") "
                  "(property \"Footprint\" \"\"))\n"
                  "  (symbol \"AuditSnapB\" (property \"Reference\" \"R\") "
                  "(property \"Footprint\" \"\"))\n)\n");

    // imported_files 是按需建的表：先触发一次建表，触发器才能挂上去
    {
        auto session = db->session();
        REQUIRE(storage::ImportedFilesRepository(session).all().has_value());
    }
    REQUIRE(db->execute("CREATE TRIGGER fix01_reject_snapshot BEFORE INSERT ON imported_files "
                        "WHEN NEW.file_path = '" + target.string() + "' "
                        "BEGIN SELECT RAISE(ABORT, 'fix01: snapshot rejected'); END")
                .has_value());

    auto run = [&]
    {
        services::ImportPipeline pipe(*db, nullptr, false, &matching_store);
        return pipe | services::symbols_from{dir.string(), ""} | services::execute;
    };
    auto first = run();
    MESSAGE("rejected snapshot run: symbols=", first.symbols, " skipped=", first.skipped);

    // 整个库文件一行都不能落库
    CHECK(audit_scalar_int(*db, "SELECT COUNT(*) FROM symbols WHERE name = 'AuditSnapA'") == 0);
    CHECK(audit_scalar_int(*db, "SELECT COUNT(*) FROM symbols WHERE name = 'AuditSnapB'") == 0);
    {
        auto session = db->session();
        auto snapshot = storage::ImportedFilesRepository(session).find_mtime(target.string());
        REQUIRE(snapshot.has_value());
        CHECK_FALSE(snapshot->has_value());   // 没有「已导入」记录挡住重试
    }
    CHECK(first.symbols == 0);

    // 去掉故障：源文件一字未改也能补齐
    REQUIRE(db->execute("DROP TRIGGER fix01_reject_snapshot").has_value());
    auto retry = run();
    CHECK(retry.symbols == 1);
    CHECK(audit_scalar_int(*db, "SELECT COUNT(*) FROM symbols WHERE name = 'AuditSnapA'") == 1);
    CHECK(audit_scalar_int(*db, "SELECT COUNT(*) FROM symbols WHERE name = 'AuditSnapB'") == 1);
}

// ------------------------------------------------------------
// FIX01-L04-c：COMMIT 失败同样不能留下半截库
// 用 sqlite3_commit_hook 让提交失败（钩子只挂在 fixture 连接上）：
// 符号行与快照都不得生效，摘掉钩子后同一份文件必须能补齐。
// ------------------------------------------------------------
TEST_CASE_FIXTURE(LibraryFixture, "FIX01 a failed commit leaves no partial library rows")
{
    auto dir = temp.path() / "sym_fix01_commit";
    auto target = dir / "Commit.kicad_sym";
    write(target, "(kicad_symbol_lib (version 20231120)\n"
                  "  (symbol \"AuditCommitA\" (property \"Reference\" \"R\") "
                  "(property \"Footprint\" \"\"))\n"
                  "  (symbol \"AuditCommitB\" (property \"Reference\" \"R\") "
                  "(property \"Footprint\" \"\"))\n)\n");

    auto run = [&]
    {
        services::ImportPipeline pipe(*db, nullptr, false, &matching_store);
        return pipe | services::symbols_from{dir.string(), ""} | services::execute;
    };

    {
        auto session = db->session();
        sqlite3_commit_hook(session.handle(), [](void*) { return 1; }, nullptr);
    }
    auto failed = run();
    MESSAGE("commit-failure run: symbols=", failed.symbols, " skipped=", failed.skipped);
    CHECK(failed.symbols == 0);
    CHECK(audit_scalar_int(*db, "SELECT COUNT(*) FROM symbols WHERE name LIKE 'AuditCommit%'") == 0);
    {
        auto session = db->session();
        auto snapshot = storage::ImportedFilesRepository(session).find_mtime(target.string());
        REQUIRE(snapshot.has_value());
        CHECK_FALSE(snapshot->has_value());   // 提交失败的文件不能被记成已导入
    }

    {
        auto session = db->session();
        sqlite3_commit_hook(session.handle(), nullptr, nullptr);  // 摘掉故障
    }
    auto retry = run();
    CHECK(retry.symbols == 1);
    CHECK(audit_scalar_int(*db, "SELECT COUNT(*) FROM symbols WHERE name LIKE 'AuditCommit%'") == 2);
}

namespace
{
/// 把符号文件的 Footprint 引用改写成 reference，并把 mtime 单调前推两秒。
/// 先读旧 mtime 再写：同一秒里的连续改写如果按「写入时刻 + 2 秒」取戳，
/// 两次改写会得到同一个 mtime，导入快照就会把后一次当成没变过。
void fix01_rewrite_reference(const fs::path& file, const std::string& symbol_name,
                             const std::string& reference)
{
    std::error_code ec;
    auto previous = fs::last_write_time(file, ec);
    write(file, "(kicad_symbol_lib (version 20231120)\n"
                "  (symbol \"" + symbol_name + "\" (property \"Reference\" \"R\") "
                "(property \"Footprint\" \"" + reference + "\"))\n)\n");
    auto stamp = fs::last_write_time(file);
    if (!ec)
    {
        auto advanced = previous + std::chrono::seconds(2);
        if (advanced > stamp)
            stamp = advanced;  // 旧戳 +2 秒，保证每次改写都严格前进
    }
    fs::last_write_time(file, stamp);
}
}  // namespace

// ------------------------------------------------------------
// FIX01-L06-a：新引用为空 / 不存在时不能残留旧关联；重复导入不增长关系
// ------------------------------------------------------------
TEST_CASE_FIXTURE(LibraryFixture, "FIX01 reimport clears links that no longer resolve")
{
    auto sym_dir = temp.path() / "sym_fix01_relink";
    auto sym_file = sym_dir / "Relink.kicad_sym";
    auto pretty = temp.path() / "AuditPkg.pretty";
    write(pretty / "A.kicad_mod", "(footprint \"A\" (layer \"F.Cu\"))");

    auto run = [&]
    {
        services::ImportPipeline pipe(*db, nullptr, false, &matching_store);
        pipe | services::symbols_from{sym_dir.string(), ""} |
            services::footprints_from{pretty.string()};
        return pipe | services::execute;
    };

    write(sym_file, "(kicad_symbol_lib (version 20231120)\n"
                    "  (symbol \"AuditRelink3\" (property \"Reference\" \"R\") "
                    "(property \"Footprint\" \"AuditPkg:A\"))\n)\n");
    run();

    std::string symbol_id;
    std::string fp_a;
    {
        auto session = db->session();
        auto sym = storage::SymbolRepository(session).find_by_name("AuditRelink3");
        REQUIRE(sym.has_value());
        symbol_id = sym->id();
        auto a = storage::FootprintRepository(session).find_by_name("A");
        REQUIRE(a.has_value());
        fp_a = a->id();
    }
    auto links = audit_symbol_links(*db, symbol_id);
    REQUIRE(links.size() == 1);
    CHECK(links[0].footprint_id == fp_a);
    CHECK(links[0].link_type == "imported");

    // 同一引用重复导入（文件未变、mtime 未变）不增长关系
    fix01_rewrite_reference(sym_file, "AuditRelink3", "AuditPkg:A");
    run();
    links = audit_symbol_links(*db, symbol_id);
    for (const auto& link : links)
        MESSAGE("link after reimport: ", link.footprint_id, " (", link.link_type, ")");
    REQUIRE(links.size() == 1);
    CHECK(links[0].footprint_id == fp_a);

    // 引用清空 → 旧关联不能残留
    fix01_rewrite_reference(sym_file, "AuditRelink3", "");
    run();
    CHECK(audit_symbol_links(*db, symbol_id).empty());

    // 引用指向不存在的封装 → 不猜、不残留
    fix01_rewrite_reference(sym_file, "AuditRelink3", "AuditPkg:Missing");
    run();
    CHECK(audit_symbol_links(*db, symbol_id).empty());

    // 引用回到 A → 重新唯一解析
    fix01_rewrite_reference(sym_file, "AuditRelink3", "AuditPkg:A");
    run();
    links = audit_symbol_links(*db, symbol_id);
    REQUIRE(links.size() == 1);
    CHECK(links[0].footprint_id == fp_a);

    // 带库前缀但库里没有这个库名：裸名字 A 在库里存在也不能拿来顶替 ——
    // 不建立链接，并且把已经失效的旧关联清掉
    fix01_rewrite_reference(sym_file, "AuditRelink3", "NoSuchLib:A");
    run();
    links = audit_symbol_links(*db, symbol_id);
    for (const auto& link : links)
        MESSAGE("link after unknown-lib reference: ", link.footprint_id, " (", link.link_type,
                ")");
    CHECK(links.empty());
}

// ------------------------------------------------------------
// FIX01-L06-b：两个来源同库同名 → 歧义，不能取最后一个；
// 人工绑定的精确 UUID 不因重导被错绑或删除。
// ------------------------------------------------------------
TEST_CASE_FIXTURE(LibraryFixture, "FIX01 ambiguous duplicates are never auto-linked and manual links survive")
{
    // 两个不同父目录下的同名 .pretty：库名都是 Dup —— 同名候选必然多于一个
    auto left = temp.path() / "left" / "Dup.pretty";
    auto right = temp.path() / "right" / "Dup.pretty";
    write(left / "Same.kicad_mod", "(footprint \"Same\" (layer \"F.Cu\"))");
    write(right / "Same.kicad_mod", "(footprint \"Same\" (layer \"F.Cu\"))");
    write(left / "Solo.kicad_mod", "(footprint \"Solo\" (layer \"F.Cu\"))");

    auto sym_dir = temp.path() / "sym_fix01_ambig";
    auto sym_file = sym_dir / "Ambig.kicad_sym";
    write(sym_file, "(kicad_symbol_lib (version 20231120)\n"
                    "  (symbol \"AuditAmbig\" (property \"Reference\" \"R\") "
                    "(property \"Footprint\" \"Dup:Same\"))\n)\n");

    auto run = [&]
    {
        services::ImportPipeline pipe(*db, nullptr, false, &matching_store);
        pipe | services::symbols_from{sym_dir.string(), ""} |
            services::footprints_from{left.string()} |
            services::footprints_from{right.string()};
        return pipe | services::execute;
    };
    run();

    std::string symbol_id;
    std::string same_left;
    std::string same_right;
    {
        auto session = db->session();
        auto sym = storage::SymbolRepository(session).find_by_name("AuditAmbig");
        REQUIRE(sym.has_value());
        symbol_id = sym->id();
        storage::FootprintRepository repo(session);
        auto a = repo.find_by_source_key(storage::existing_source_key(left / "Same.kicad_mod"));
        auto b = repo.find_by_source_key(storage::existing_source_key(right / "Same.kicad_mod"));
        REQUIRE(a.has_value());
        REQUIRE(b.has_value());
        same_left = a->id();
        same_right = b->id();
    }
    REQUIRE(same_left != same_right);
    CHECK(audit_scalar_int(*db, "SELECT COUNT(*) FROM footprints WHERE name = 'Same'") == 2);
    for (const auto& link : audit_symbol_links(*db, symbol_id))
        MESSAGE("ambiguous auto link: ", link.footprint_id, " (", link.link_type, ")");
    CHECK(audit_symbol_links(*db, symbol_id).empty());  // 歧义不自动关联

    // 人工绑定到右库那一个（精确 UUID）
    {
        auto session = db->session();
        auto linked = storage::RelationshipRepository(session).link_symbol_to_footprint(
            symbol_id, same_right, "explicit", 1.0);
        REQUIRE(linked.has_value());
    }

    // 重导（引用没变，只是文件又变过一次）：人工关系必须原样保留
    fix01_rewrite_reference(sym_file, "AuditAmbig", "Dup:Same");
    run();
    auto links = audit_symbol_links(*db, symbol_id);
    for (const auto& link : links)
        MESSAGE("link after reimport: ", link.footprint_id, " (", link.link_type, ")");
    REQUIRE(links.size() == 1);
    CHECK(links[0].footprint_id == same_right);   // 没有被同名候选顶掉
    CHECK(links[0].link_type == "explicit");

    // 引用改成唯一可解析的另一个封装：失效的人工关系清掉，按新引用重算
    fix01_rewrite_reference(sym_file, "AuditAmbig", "Dup:Solo");
    run();
    std::string solo_id;
    {
        auto session = db->session();
        auto solo = storage::FootprintRepository(session).find_by_name("Solo");
        REQUIRE(solo.has_value());
        solo_id = solo->id();
        // 符号与封装的 UUID 都不能因为重算而变
        CHECK(storage::SymbolRepository(session).find_by_id(symbol_id).has_value());
        CHECK(storage::FootprintRepository(session).find_by_id(same_right).has_value());
    }
    REQUIRE(solo_id != same_right);
    links = audit_symbol_links(*db, symbol_id);
    REQUIRE(links.size() == 1);
    CHECK(links[0].footprint_id == solo_id);
    CHECK(links[0].link_type == "imported");
}

// ------------------------------------------------------------
// FIX01-L06-c：关系写入失败时回滚，旧关联不被破坏
// ------------------------------------------------------------
TEST_CASE_FIXTURE(LibraryFixture, "FIX01 a failed relationship write keeps the previous link")
{
    auto sym_dir = temp.path() / "sym_fix01_linkfail";
    auto sym_file = sym_dir / "LinkFail.kicad_sym";
    auto pretty = temp.path() / "AuditPkg.pretty";
    write(pretty / "A.kicad_mod", "(footprint \"A\" (layer \"F.Cu\"))");
    write(pretty / "B.kicad_mod", "(footprint \"B\" (layer \"F.Cu\"))");

    auto run = [&]
    {
        services::ImportPipeline pipe(*db, nullptr, false, &matching_store);
        pipe | services::symbols_from{sym_dir.string(), ""} |
            services::footprints_from{pretty.string()};
        return pipe | services::execute;
    };

    write(sym_file, "(kicad_symbol_lib (version 20231120)\n"
                    "  (symbol \"AuditLinkFail\" (property \"Reference\" \"R\") "
                    "(property \"Footprint\" \"AuditPkg:A\"))\n)\n");
    run();

    std::string symbol_id;
    std::string fp_a;
    std::string fp_b;
    {
        auto session = db->session();
        auto sym = storage::SymbolRepository(session).find_by_name("AuditLinkFail");
        REQUIRE(sym.has_value());
        symbol_id = sym->id();
        auto a = storage::FootprintRepository(session).find_by_name("A");
        auto b = storage::FootprintRepository(session).find_by_name("B");
        REQUIRE(a.has_value());
        REQUIRE(b.has_value());
        fp_a = a->id();
        fp_b = b->id();
    }
    auto links = audit_symbol_links(*db, symbol_id);
    REQUIRE(links.size() == 1);
    CHECK(links[0].footprint_id == fp_a);

    // 引用改成 B，但 B 的关系写入被触发器拒绝
    fix01_rewrite_reference(sym_file, "AuditLinkFail", "AuditPkg:B");
    REQUIRE(db->execute("CREATE TRIGGER fix01_reject_link BEFORE INSERT ON symbol_footprint_links "
                        "WHEN NEW.footprint_id = '" + fp_b + "' "
                        "BEGIN SELECT RAISE(ABORT, 'fix01: link rejected'); END")
                .has_value());
    run();

    links = audit_symbol_links(*db, symbol_id);
    for (const auto& link : links)
        MESSAGE("link after failed recompute: ", link.footprint_id, " (", link.link_type, ")");
    REQUIRE(links.size() == 1);                  // 删除也被回滚，旧关联原样保留
    CHECK(links[0].footprint_id == fp_a);

    // 失败发生在关系阶段，文件本身已经导入过：库里引用已是 B，关系和它不一致
    {
        auto session = db->session();
        auto sym = storage::SymbolRepository(session).find_by_id(symbol_id);
        REQUIRE(sym.has_value());
        CHECK(sym->footprint() == "AuditPkg:B");
    }

    // 去掉故障后原样重导（源文件与 mtime 都不再改动）：未取消的 execute
    // 必须重新核对关系把这一条补上，不能因为文件快照已消费就永远跳过
    REQUIRE(db->execute("DROP TRIGGER fix01_reject_link").has_value());
    run();
    links = audit_symbol_links(*db, symbol_id);
    REQUIRE(links.size() == 1);
    CHECK(links[0].footprint_id == fp_b);
    CHECK(links[0].link_type == "imported");
}

// ------------------------------------------------------------
// FIX01-L06-d：整表读取关系时 step 中途失败 → 只能是错误，不能是空集合
// progress_handler 在语句执行中途打断（只挂在 fixture 连接上）：
// 「被打断」和「表就读完了」必须区分开。
// ------------------------------------------------------------
TEST_CASE_FIXTURE(LibraryFixture, "FIX01 relationship query surfaces a step failure as an error")
{
    auto sym = symbol();
    auto fp = footprint("AuditQueryFp");
    {
        auto session = db->session();
        REQUIRE(storage::RelationshipRepository(session)
                    .link_symbol_to_footprint(sym.id(), fp.id(), "explicit", 1.0)
                    .has_value());
    }
    {
        auto session = db->session();
        auto rows = storage::RelationshipRepository(session).find_all_symbol_link_rows();
        REQUIRE(rows.has_value());
        CHECK(rows->size() == 1);   // 前提：正常路径读得全
    }

    static int progress_calls = 0;
    progress_calls = 0;
    {
        auto session = db->session();
        sqlite3_progress_handler(session.handle(), 1,
                                 [](void* data)
                                 {
                                     ++*static_cast<int*>(data);
                                     return 1;  // 非零 → 打断当前语句
                                 },
                                 &progress_calls);
    }
    {
        auto session = db->session();
        auto rows = storage::RelationshipRepository(session).find_all_symbol_link_rows();
        CHECK_FALSE(rows.has_value());   // 中断不能当成读完了
    }
    {
        auto session = db->session();
        sqlite3_progress_handler(session.handle(), 0, nullptr, nullptr);  // 摘掉故障
    }
    CHECK(progress_calls > 0);
    {
        auto session = db->session();
        auto rows = storage::RelationshipRepository(session).find_all_symbol_link_rows();
        REQUIRE(rows.has_value());
        CHECK(rows->size() == 1);
    }
}

// ------------------------------------------------------------
// FIX01-L06-e：关系查询失败必须立刻停止关联重算
// 人工绑定（explicit，精确 UUID）挂在 B，源引用仍是 AuditPkg:A。
// 关系查询被拒绝时若拿空集合继续，就会把人工关系当成不存在而另加一条；
// 正确行为是原地停下：关系一个都不动。摘掉故障后才按源引用重算。
// ------------------------------------------------------------
TEST_CASE_FIXTURE(LibraryFixture, "FIX01 a failed relationship query stops the link phase")
{
    auto sym_dir = temp.path() / "sym_fix01_queryfail";
    auto sym_file = sym_dir / "QueryFail.kicad_sym";
    auto pretty = temp.path() / "AuditPkg.pretty";
    write(pretty / "A.kicad_mod", "(footprint \"A\" (layer \"F.Cu\"))");
    write(pretty / "B.kicad_mod", "(footprint \"B\" (layer \"F.Cu\"))");
    write(sym_file, "(kicad_symbol_lib (version 20231120)\n"
                    "  (symbol \"AuditQueryFail\" (property \"Reference\" \"R\") "
                    "(property \"Footprint\" \"AuditPkg:A\"))\n)\n");

    auto run = [&]
    {
        services::ImportPipeline pipe(*db, nullptr, false, &matching_store);
        pipe | services::symbols_from{sym_dir.string(), ""} |
            services::footprints_from{pretty.string()};
        return pipe | services::execute;
    };
    run();

    std::string symbol_id;
    std::string fp_a;
    std::string fp_b;
    {
        auto session = db->session();
        auto sym = storage::SymbolRepository(session).find_by_name("AuditQueryFail");
        REQUIRE(sym.has_value());
        symbol_id = sym->id();
        auto a = storage::FootprintRepository(session).find_by_name("A");
        auto b = storage::FootprintRepository(session).find_by_name("B");
        REQUIRE(a.has_value());
        REQUIRE(b.has_value());
        fp_a = a->id();
        fp_b = b->id();
    }
    // 人工把关系绑到 B（精确 UUID）
    {
        auto session = db->session();
        storage::RelationshipRepository rr(session);
        REQUIRE(rr.unlink_all_symbol_footprints(symbol_id).has_value());
        REQUIRE(rr.link_symbol_to_footprint(symbol_id, fp_b, "explicit", 1.0).has_value());
    }

    // 注入故障：读取关系表被拒绝（只挂在 fixture 连接上）
    {
        auto session = db->session();
        sqlite3_set_authorizer(
            session.handle(),
            [](void*, int action, const char* arg1, const char*, const char*, const char*) -> int
            {
                if (action == SQLITE_READ && arg1 &&
                    std::string(arg1) == "symbol_footprint_links")
                    return SQLITE_DENY;
                return SQLITE_OK;
            },
            nullptr);
    }
    auto blocked = run();
    MESSAGE("import with denied relationship query: symbols=", blocked.symbols,
            " footprints=", blocked.footprints);
    {
        auto session = db->session();
        sqlite3_set_authorizer(session.handle(), nullptr, nullptr);  // 摘掉故障
    }

    // 查询失败的这一轮：人工关系原样保留，没有新增、没有被替换
    auto links = audit_symbol_links(*db, symbol_id);
    for (const auto& link : links)
        MESSAGE("link after failed query: ", link.footprint_id, " (", link.link_type, ")");
    REQUIRE(links.size() == 1);
    CHECK(links[0].footprint_id == fp_b);
    CHECK(links[0].link_type == "explicit");

    // 摘掉故障后再核对：引用还是 AuditPkg:A → 失效的人工关系清掉，按引用重算
    run();
    links = audit_symbol_links(*db, symbol_id);
    for (const auto& link : links)
        MESSAGE("link after recovery: ", link.footprint_id, " (", link.link_type, ")");
    REQUIRE(links.size() == 1);
    CHECK(links[0].footprint_id == fp_a);
    CHECK(links[0].link_type == "imported");
}

// ============================================================
// FIX02 —— 真实 KiCad 解析、分类保留与部分列写入
//
// 约束同 LOCAL_AUDIT：只用 fixture 的临时目录与临时数据库，
// 不碰用户元件库、插件缓存或其它工作区；断言的是应有的行为。
// ============================================================
// DOM 直接构造：验证派生类型名的生命周期（源文本切片另论）
#include "core/io/sexpr/dom/dom.h"
#include "core/io/sexpr/dom/dom_builder.h"


// ------------------------------------------------------------
// FIX02-01：标准 KiCad 符号的 8 脚 / 嵌套单元 / extends 都要解析正确
// 引脚形如 (pin <电气类型> line (at ...) (length ...) (name "..." (effects ...))
// (number "..." (effects ...)))：编号取 (number ...)、名字取 (name ...)、
// 电气类型取第一个 atom；Reference 由 property 决定，派生符号继承基符号。
// ------------------------------------------------------------
TEST_CASE_FIXTURE(LibraryFixture, "FIX02 parses standard eight-pin units and extends")
{
    auto dir = temp.path() / "fix02_parse";
    auto path = dir / "DualOpAmp.kicad_sym";
    write(path, R"KICAD((kicad_symbol_lib
  (version 20231120)
  (generator "kicad_symbol_editor")
  (generator_version "8.0")
  (symbol "DualOpAmp"
    (pin_names (offset 0.127))
    (exclude_from_sim no)
    (in_bom yes)
    (on_board yes)
    (property "Reference" "U"
      (at -5.08 5.08 0)
      (effects (font (size 1.27 1.27)))
    )
    (property "Value" "DualOpAmp"
      (at 5.08 5.08 0)
      (effects (font (size 1.27 1.27)))
    )
    (property "Footprint" "Package_SO:SOIC-8_3.9x4.9mm_P1.27mm"
      (at 0 0 0)
      (effects (font (size 1.27 1.27)) (hide yes))
    )
    (property "Datasheet" "https://example.invalid/dual.pdf"
      (at 0 0 0)
      (effects (font (size 1.27 1.27)) (hide yes))
    )
    (symbol "DualOpAmp_1_1"
      (pin input line
        (at -7.62 2.54 0)
        (length 2.54)
        (name "IN1+" (effects (font (size 1.27 1.27))))
        (number "1" (effects (font (size 1.27 1.27))))
      )
      (pin input line
        (at -7.62 -2.54 0)
        (length 2.54)
        (name "IN1-" (effects (font (size 1.27 1.27))))
        (number "2" (effects (font (size 1.27 1.27))))
      )
      (pin output line
        (at 7.62 0 180)
        (length 2.54)
        (name "OUT1" (effects (font (size 1.27 1.27))))
        (number "3" (effects (font (size 1.27 1.27))))
      )
      (pin power_in line
        (at 0 -7.62 90)
        (length 2.54)
        (name "V-" (effects (font (size 1.27 1.27))))
        (number "4" (effects (font (size 1.27 1.27))))
      )
    )
    (symbol "DualOpAmp_2_1"
      (pin input line
        (at -7.62 2.54 0)
        (length 2.54)
        (name "IN2+" (effects (font (size 1.27 1.27))))
        (number "5" (effects (font (size 1.27 1.27))))
      )
      (pin input line
        (at -7.62 -2.54 0)
        (length 2.54)
        (name "IN2-" (effects (font (size 1.27 1.27))))
        (number "6" (effects (font (size 1.27 1.27))))
      )
      (pin output line
        (at 7.62 0 180)
        (length 2.54)
        (name "OUT2" (effects (font (size 1.27 1.27))))
        (number "7" (effects (font (size 1.27 1.27))))
      )
    )
    (symbol "DualOpAmp_3_1"
      (pin power_in line
        (at 0 7.62 270)
        (length 2.54)
        (name "V+" (effects (font (size 1.27 1.27))))
        (number "8" (effects (font (size 1.27 1.27))))
      )
    )
  )
  (symbol "LM358_SOIC"
    (extends "DualOpAmp")
    (property "Value" "LM358_SOIC"
      (at 5.08 5.08 0)
      (effects (font (size 1.27 1.27)))
    )
    (property "Footprint" "Package_SO:SOIC-8_3.9x4.9mm_P1.27mm"
      (at 0 0 0)
      (effects (font (size 1.27 1.27)) (hide yes))
    )
    (property "MPN" "LM358DR"
      (at 0 0 0)
      (effects (font (size 1.27 1.27)) (hide yes))
    )
  )
)
)KICAD");

    auto parsed = parser::SymbolLibParser::parse(path);
    if (!parsed)
        MESSAGE("standard symbol parse failed: ", parsed.error().format_message());
    REQUIRE(parsed.has_value());
    REQUIRE(parsed->items.size() == 2);

    const core::Symbol& base = parsed->items[0];
    INFO("base: name=", base.name(), " reference_prefix=", base.reference_prefix(),
         " pins=", base.pin_count());
    CHECK(base.name() == "DualOpAmp");
    CHECK(base.reference_prefix() == "U");  // 由 property Reference 决定，不是名字里的 "DualOpAmp"
    CHECK(base.default_value() == "DualOpAmp");
    CHECK(base.footprint() == "Package_SO:SOIC-8_3.9x4.9mm_P1.27mm");
    CHECK(base.datasheet() == "https://example.invalid/dual.pdf");
    CHECK(base.pin_count() == 8);
    REQUIRE(base.pins().size() == 8);

    // 嵌套单元里的引脚按文档顺序收集，编号/名字/电气类型各自来自正确的槽位
    const char* expected_names[] = {"IN1+", "IN1-", "OUT1", "V-",
                                    "IN2+", "IN2-", "OUT2", "V+"};
    const char* expected_types[] = {"input", "input", "output", "power_in",
                                    "input", "input", "output", "power_in"};
    for (std::size_t i = 0; i < base.pins().size(); ++i)
    {
        INFO("pin ", i, ": number=", base.pins()[i].number, " name=", base.pins()[i].name,
             " electrical_type=", base.pins()[i].electrical_type);
        CHECK(base.pins()[i].number == std::to_string(i + 1));   // (number "...")，不是 "input"
        CHECK(base.pins()[i].name == expected_names[i]);         // (name "...")，含 effects 也不丢
        CHECK(base.pins()[i].electrical_type == expected_types[i]);  // (pin <电气类型> ...)
    }

    const core::Symbol& derived = parsed->items[1];
    INFO("derived: name=", derived.name(), " reference_prefix=", derived.reference_prefix(),
         " pins=", derived.pin_count(), " mpn=", derived.mpn());
    CHECK(derived.name() == "LM358_SOIC");
    CHECK(derived.reference_prefix() == "U");   // 自己没写 Reference → 继承基符号，不是型号首字母 "LM"
    CHECK(derived.mpn() == "LM358DR");
    CHECK(derived.footprint() == "Package_SO:SOIC-8_3.9x4.9mm_P1.27mm");
    CHECK(derived.pin_count() == 8);            // extends：8 个引脚全部继承
    REQUIRE(derived.pins().size() == 8);
    CHECK(derived.pins()[0].number == "1");
    CHECK(derived.pins()[0].name == "IN1+");
    CHECK(derived.pins()[0].electrical_type == "input");
    CHECK(derived.pins()[7].number == "8");
}

// ------------------------------------------------------------
// FIX02-02：DOM 派生类型的文本由节点自己持有
// "line:at"、"长键:child" 这类类型名是拼出来的，源文本里并不存在；
// 只存 string_view 的话，拼接用的临时 std::string 一析构就悬垂。
// 堆扰动（分配/释放一批与派生类型长度相近的字符串）后名字必须原样。
// ------------------------------------------------------------
TEST_CASE_FIXTURE(LibraryFixture, "FIX02 derived DOM type text survives heap churn")
{
    // 派生类型 = 「待配对的键 : 子节点类型」。长的那条必须是同级节点里的
    // 一个 atom 键（wrapper_node 里的 derived_key_with_a_long_name），
    // 后面跟一个子节点 (child node) —— 这样 builder 才会真的拼出
    // "derived_key_with_a_long_name:child" 这个源文本里不存在的类型名。
    std::string source_text =
        "(kicad_symbol_lib (version 20231120)\n"
        "  (symbol \"A\"\n"
        "    (pin input line\n"
        "      (at 0 0 0)\n"
        "      (name \"N\" (effects (font (size 1 1))))\n"
        "      (number \"1\" (effects (font (size 1 1)))))\n"
        "    (wrapper_node derived_key_with_a_long_name (child node))\n"
        "))\n";

    sexpr::DomBuilder builder;
    auto parsed = builder.parse_one(source_text);
    REQUIRE(parsed.has_value());
    sexpr::DomNode* root = parsed->get();
    REQUIRE(root != nullptr);

    sexpr::DomNode* symbol = root->find_child("symbol");
    REQUIRE(symbol != nullptr);
    sexpr::DomNode* pin = symbol->find_child("pin");
    REQUIRE(pin != nullptr);
    REQUIRE(pin->children().size() >= 1);
    sexpr::DomNode* short_derived = pin->children()[0].get();
    CHECK(short_derived->type() == "line:at");
    sexpr::DomNode* wrapper = symbol->find_child("wrapper_node");
    REQUIRE(wrapper != nullptr);
    sexpr::DomNode* long_derived = wrapper->find_child("derived_key_with_a_long_name:child");
    if (long_derived == nullptr)
        MESSAGE("derived type lost: ", short_derived->type());
    REQUIRE(long_derived != nullptr);

    {
        std::vector<std::string> churn;
        churn.reserve(256);
        for (int i = 0; i < 256; ++i)
            churn.emplace_back(static_cast<std::size_t>(8 + i % 48), char('a' + i % 26));
        for (auto& text : churn)
            text.assign(text.size(), 'Z');   // 覆盖刚释放的堆块
    }

    CHECK(short_derived->type() == "line:at");
    CHECK(long_derived->type() == "derived_key_with_a_long_name:child");
    // 源文本切片照旧零拷贝，解析结果不受影响
    CHECK(pin->is_atom());
    CHECK(pin->atom_value() == "input");
    sexpr::DomNode* pin_name = pin->find_child("name");
    REQUIRE(pin_name != nullptr);
    CHECK(pin_name->is_atom());
    CHECK(pin_name->atom_value() == "N");
}

// ------------------------------------------------------------
// FIX02-03：已定类型一律保留 —— 内置、custom:、未注册的历史原始 ID
// 分类只给「还没定类型」的符号补类型；把 custom/未注册 ID 先转成枚举
// Unknown 再按名字猜，等于用错判覆盖人工结果。
// ------------------------------------------------------------
TEST_CASE_FIXTURE(LibraryFixture, "FIX02 classification keeps builtin custom and unregistered type ids")
{
    auto root = temp.path() / "fix02_keep";
    auto sym_dir = root / "symbols";
    auto target = sym_dir / "Keep.kicad_sym";
    write(target, "(kicad_symbol_lib (version 20231120) (generator KiCad_Forge)\n)\n");
    auto library_id = audit_register_user_library(*db, target, sym_dir, root / "footprints");

    auto insert_typed = [&](const std::string& name, const std::string& type_id)
    {
        core::Symbol part;
        part.set_name(name);
        part.set_reference_prefix("U");   // 通用 IC：光看 Reference 推不出具体类型
        part.component_type_id = type_id;
        fix02_add_pins(part, 8);
        return fix02_insert_symbol(*db, library_id, part);
    };

    const std::string builtin = insert_typed("Fix02Builtin", "OpAmp");
    const std::string custom = insert_typed("Fix02Custom", "custom:local-only");
    const std::string unregistered = insert_typed("Fix02Raw", "LegacyRawId");

    services::ClassificationService service(db.get(), &matching_store);
    auto summary = service.classify_all();
    if (!summary)
        MESSAGE("classify_all failed: ", summary.error().format_message());
    REQUIRE(summary.has_value());
    MESSAGE("classification: total=", summary->total, " matched=", summary->matched,
            " type_updated=", summary->type_updated);
    CHECK(summary->type_updated == 0);   // 三条都已定类型 → 一条都不写

    CHECK(fix02_stored_type(*db, builtin) == "OpAmp");
    CHECK(fix02_stored_type(*db, custom) == "custom:local-only");
    CHECK(fix02_stored_type(*db, unregistered) == "LegacyRawId");

    // 单符号分类的结果也要反映已有类型身份，custom 原值不能被抹成 Unknown
    auto single = service.classify_symbol(custom);
    if (!single)
        MESSAGE("classify_symbol failed: ", single.error().format_message());
    REQUIRE(single.has_value());
    REQUIRE(single->size() >= 1);
    for (const auto& result : *single)
        MESSAGE("single result: type_id=", result.type_id, " type=", result.type_name);
    CHECK(single->front().type_id == "custom:local-only");
}

// ------------------------------------------------------------
// FIX02-04：按真实 Reference 推断 —— R 能推断，U 只是通用 IC
// LM358 + Reference U 既不能被型号首字母判成电感，
// 也不能被当成 Microcontroller；推不出就保持未分类。
// ------------------------------------------------------------
TEST_CASE_FIXTURE(LibraryFixture, "FIX02 classification infers from the real reference and never from the model name")
{
    auto root = temp.path() / "fix02_infer";
    auto sym_dir = root / "symbols";
    auto target = sym_dir / "Infer.kicad_sym";
    write(target, "(kicad_symbol_lib (version 20231120) (generator KiCad_Forge)\n)\n");
    auto library_id = audit_register_user_library(*db, target, sym_dir, root / "footprints");

    core::Symbol resistor;
    resistor.set_name("Fix02Resistor");
    // 本用例的意图是「真实位号 R」：前缀列只是缓存，分类依据是 Reference 属性
    resistor.set_reference_prefix("R");
    resistor.set_property("reference", "R");
    fix02_add_pins(resistor, 2);
    const std::string resistor_id = fix02_insert_symbol(*db, library_id, resistor);

    core::Symbol chip;
    chip.set_name("LM358");
    chip.set_reference_prefix("U");
    chip.set_property("reference", "U");
    fix02_add_pins(chip, 8);
    const std::string chip_id = fix02_insert_symbol(*db, library_id, chip);

    services::ClassificationService service(db.get(), &matching_store);
    auto summary = service.classify_all();
    if (!summary)
        MESSAGE("classify_all failed: ", summary.error().format_message());
    REQUIRE(summary.has_value());
    MESSAGE("classification: total=", summary->total, " matched=", summary->matched,
            " type_updated=", summary->type_updated);
    CHECK(summary->type_updated == 1);   // 只有 R 那一条真的补了类型

    CHECK(fix02_stored_type(*db, resistor_id) == "Resistor");   // 真实 Reference R
    const std::string chip_type = fix02_stored_type(*db, chip_id);
    INFO("LM358 with Reference U got type '", chip_type, "'");
    CHECK(chip_type != "Inductor");         // 型号首字母 L 不是分类依据
    CHECK(chip_type != "Microcontroller");  // U 只是通用 IC
    CHECK(chip_type.empty());               // 推不出就不写，保持未分类待人工确认

    auto single = service.classify_symbol(resistor_id);
    REQUIRE(single.has_value());
    REQUIRE(single->size() >= 1);
    CHECK(single->front().type_id == "Resistor");
}

// ------------------------------------------------------------
// FIX02-04b：Reference 是唯一依据 —— 不许退回型号名/名字前缀
// U 是通用 IC，名字（R123 / LEDdriver / CD4011）都不是位号；
// Reference 自己写成型号名（LEDdriver）也不算位号。
// 落库的原始值只有空串和显式 "Unknown" 算「待分类」，其余一律保留。
// ------------------------------------------------------------
TEST_CASE_FIXTURE(LibraryFixture, "FIX02 classification never falls back to the model name")
{
    auto root = temp.path() / "fix02_nofallback";
    auto sym_dir = root / "symbols";
    auto target = sym_dir / "NoFallback.kicad_sym";
    write(target, "(kicad_symbol_lib (version 20231120) (generator KiCad_Forge)\n)\n");
    auto library_id = audit_register_user_library(*db, target, sym_dir, root / "footprints");

    auto insert_symbol = [&](const std::string& name, const std::string& reference,
                             const std::string& raw_type, int pins)
    {
        core::Symbol part;
        part.set_name(name);
        part.set_reference_prefix(reference);
        // 本用例的 reference 参数就是「真实写入文件的 Reference 原文」：
        // 前缀列只是它的缓存，分类只能读属性
        part.set_property("reference", reference);
        part.component_type_id = raw_type;
        fix02_add_pins(part, pins);
        return fix02_insert_symbol(*db, library_id, part);
    };

    // Reference U + 型号名：一个都不能被猜成 R / LED / 单片机
    const std::string empty_r123 = insert_symbol("R123", "U", "", 2);
    const std::string empty_leddriver = insert_symbol("LEDdriver", "U", "", 8);
    const std::string unknown_r123 = insert_symbol("R123Unknown", "U", "Unknown", 2);
    const std::string unknown_leddriver = insert_symbol("LEDdriverUnknown", "U", "Unknown", 8);
    const std::string unknown_cd4011 = insert_symbol("CD4011", "U", "Unknown", 14);
    // Reference 整个文本不是位号（多一位都不是）：不猜
    const std::string leddriver_ref = insert_symbol("LEDdriverRef", "LEDdriver", "", 2);
    // 真位号才推断：空串与显式 "Unknown" 一样都是待分类
    const std::string resistor = insert_symbol("Fix02RealR", "R", "Unknown", 2);
    const std::string led = insert_symbol("Fix02RealLED", "LED", "", 2);
    // 已有非空类型（custom / 未注册原始 ID）一律保留 —— 哪怕 Reference 认得出，
    // 也不许拿推断值覆盖人工结果
    const std::string custom_kept = insert_symbol("Fix02CustomR", "R", "custom:local-only", 2);
    const std::string raw_kept = insert_symbol("Fix02RawR", "R", "LegacyRawId", 2);

    services::ClassificationService service(db.get(), &matching_store);
    auto summary = service.classify_all();
    if (!summary)
        MESSAGE("classify_all failed: ", summary.error().format_message());
    REQUIRE(summary.has_value());
    MESSAGE("classification: total=", summary->total, " matched=", summary->matched,
            " type_updated=", summary->type_updated);
    CHECK(summary->type_updated == 2);   // 只有 Reference R / LED 两条真的补了类型

    // 型号名一个都没被当成依据：原始值原样（空串还是空串，"Unknown" 还是 "Unknown"）
    CHECK(fix02_stored_type(*db, empty_r123).empty());
    CHECK(fix02_stored_type(*db, empty_leddriver).empty());
    CHECK(fix02_stored_type(*db, leddriver_ref).empty());
    CHECK(fix02_stored_type(*db, unknown_r123) == "Unknown");
    CHECK(fix02_stored_type(*db, unknown_leddriver) == "Unknown");
    CHECK(fix02_stored_type(*db, unknown_cd4011) == "Unknown");
    for (const auto& id : {empty_r123, empty_leddriver, unknown_r123, unknown_leddriver,
                           unknown_cd4011, leddriver_ref})
    {
        const std::string type = fix02_stored_type(*db, id);
        INFO("symbol ", id, " got type '", type, "'");
        CHECK(type != "Microcontroller");
        CHECK(type != "Inductor");
        CHECK(type != "Resistor");
        CHECK(type != "LED");
    }

    // 真位号：显式 "Unknown" 与空串一样按 Reference 补类型
    CHECK(fix02_stored_type(*db, resistor) == "Resistor");
    CHECK(fix02_stored_type(*db, led) == "LED");
    // 已定类型不动：Reference 是 R 也不许把 custom / 未注册 ID 改成 Resistor
    CHECK(fix02_stored_type(*db, custom_kept) == "custom:local-only");
    CHECK(fix02_stored_type(*db, raw_kept) == "LegacyRawId");

    // 单符号结果与批量分类走同一套判据
    auto single_cd = service.classify_symbol(unknown_cd4011);
    if (!single_cd)
        MESSAGE("classify_symbol failed: ", single_cd.error().format_message());
    REQUIRE(single_cd.has_value());
    REQUIRE(single_cd->size() >= 1);
    for (const auto& result : *single_cd)
    {
        MESSAGE("CD4011 result: type_id=", result.type_id, " type=", result.type_name);
        CHECK(result.type_id != "Microcontroller");
        CHECK(result.type_id != "Inductor");
    }
    auto single_r = service.classify_symbol(resistor);
    REQUIRE(single_r.has_value());
    REQUIRE(single_r->size() >= 1);
    CHECK(single_r->front().type_id == "Resistor");   // 显式 "Unknown" 也能补上
}

// ------------------------------------------------------------
// FIX02-04c：初次导入与分类服务用同一个推断助手
// 新行的类型在导入那一刻就按真实 Reference 落定；LM358/U 这种落 "Unknown"
// （待分类占位），随后 classify_all 也不会把它猜成别的。
// ------------------------------------------------------------
TEST_CASE_FIXTURE(LibraryFixture, "FIX02 initial import and classification share the same inference")
{
    write(file, R"KICAD((kicad_symbol_lib (version 20231120)
  (symbol "ImportedR" (property "Reference" "R") (property "Value" "10k"))
  (symbol "LM358" (property "Reference" "U") (property "Value" "LM358"))
  (symbol "LEDdriver" (property "Reference" "LEDdriver") (property "Value" "driver"))))KICAD");

    auto imported = import();
    MESSAGE("import: symbols=", imported.symbols, " skipped=", imported.skipped);

    auto type_of = [&](const std::string& name) -> std::string
    {
        auto session = db->session();
        auto row = storage::SymbolRepository(session).find_by_name(name);
        if (!row)
        {
            MESSAGE("symbol ", name, " missing: ", row.error().format_message());
            return "<missing>";
        }
        return row->component_type_id;
    };
    CHECK(type_of("ImportedR") == "Resistor");   // 真实 Reference R
    CHECK(type_of("LM358") == "Unknown");        // U 只是通用 IC，型号名不作数
    CHECK(type_of("LEDdriver") == "Unknown");    // "LEDdriver" 不是位号

    // 分类服务对同一批数据不会改判：已定的 Resistor 保留，Unknown 也推不出新类型
    services::ClassificationService service(db.get(), &matching_store);
    auto summary = service.classify_all();
    if (!summary)
        MESSAGE("classify_all failed: ", summary.error().format_message());
    REQUIRE(summary.has_value());
    CHECK(summary->type_updated == 0);
    CHECK(type_of("ImportedR") == "Resistor");
    CHECK(type_of("LM358") == "Unknown");
    CHECK(type_of("LEDdriver") == "Unknown");
}

// ------------------------------------------------------------
// FIX02-05：分类写回只动 component_type 一列，且带原值比较（CAS）
// 快照之后行被人改过：类型不许覆盖，footprint / MPN / ForgeID
// 也不许被旧快照整行写回冲掉。
// ------------------------------------------------------------
TEST_CASE_FIXTURE(LibraryFixture, "FIX02 classification writes one column and never clobbers a concurrent change")
{
    auto root = temp.path() / "fix02_cas";
    auto sym_dir = root / "symbols";
    auto target = sym_dir / "Cas.kicad_sym";
    write(target, "(kicad_symbol_lib (version 20231120) (generator KiCad_Forge)\n)\n");
    auto library_id = audit_register_user_library(*db, target, sym_dir, root / "footprints");

    core::Symbol part;
    part.set_name("Fix02Cas");
    part.set_reference_prefix("R");
    part.set_property("reference", "R");   // 真实位号：分类的唯一依据
    part.set_footprint("Pkg:Old");
    part.set_mpn("MPN-OLD");
    part.set_Kicad_Forge_ID("KF-OLD");
    fix02_add_pins(part, 2);
    const std::string symbol_id = fix02_insert_symbol(*db, library_id, part);

    // 正常路径：补上类型，其余列一个都不动
    services::ClassificationService service(db.get(), &matching_store);
    auto summary = service.classify_all();
    if (!summary)
        MESSAGE("classify_all failed: ", summary.error().format_message());
    REQUIRE(summary.has_value());
    CHECK(summary->type_updated == 1);
    {
        auto session = db->session();
        auto row = storage::SymbolRepository(session).find_by_id(symbol_id);
        REQUIRE(row.has_value());
        INFO("type=", row->component_type_id, " footprint=", row->footprint(),
             " mpn=", row->mpn(), " kf_id=", row->Kicad_Forge_ID());
        CHECK(row->component_type_id == "Resistor");
        CHECK(row->footprint() == "Pkg:Old");
        CHECK(row->mpn() == "MPN-OLD");
        CHECK(row->Kicad_Forge_ID() == "KF-OLD");
    }

    // 并发场景：分类时读到的原值是 Resistor，之后行被改成 Inductor 且元数据全换新
    REQUIRE(db->execute("UPDATE symbols SET component_type = 'Inductor', "
                        "footprint_ref = 'Pkg:New', mpn = 'MPN-NEW', "
                        "Kicad_Forge_ID = 'KF-NEW' WHERE id = '" + symbol_id + "'")
                .has_value());
    {
        auto session = db->session();
        auto changed = storage::SymbolRepository(session).update_component_type_if_current(
            symbol_id, "Resistor", "Capacitor");            // 拿旧快照的原值去写
        if (!changed)
            MESSAGE("CAS failed: ", changed.error().format_message());
        REQUIRE(changed.has_value());
        CHECK_FALSE(*changed);                              // 原值对不上 → 0 行
    }
    {
        auto session = db->session();
        auto row = storage::SymbolRepository(session).find_by_id(symbol_id);
        REQUIRE(row.has_value());
        CHECK(row->component_type_id == "Inductor");        // 并发改的分类结果保留
        CHECK(row->footprint() == "Pkg:New");               // 旧快照的 footprint 没有写回
        CHECK(row->mpn() == "MPN-NEW");
        CHECK(row->Kicad_Forge_ID() == "KF-NEW");
    }

    // 目标值与原值相同不算变更
    {
        auto session = db->session();
        auto changed = storage::SymbolRepository(session).update_component_type_if_current(
            symbol_id, "Inductor", "Inductor");
        REQUIRE(changed.has_value());
        CHECK_FALSE(*changed);
    }

    // 原值确实没变时：只改这一列
    {
        auto session = db->session();
        auto changed = storage::SymbolRepository(session).update_component_type_if_current(
            symbol_id, "Inductor", "Capacitor");
        REQUIRE(changed.has_value());
        CHECK(*changed);
    }
    {
        auto session = db->session();
        auto row = storage::SymbolRepository(session).find_by_id(symbol_id);
        REQUIRE(row.has_value());
        CHECK(row->component_type_id == "Capacitor");
        CHECK(row->footprint() == "Pkg:New");
        CHECK(row->mpn() == "MPN-NEW");
        CHECK(row->Kicad_Forge_ID() == "KF-NEW");
    }

    // 行已删除：0 行，不是错误，也不算 updated
    REQUIRE(storage::SymbolRepository(db->session()).remove(symbol_id).has_value());
    {
        auto session = db->session();
        auto changed = storage::SymbolRepository(session).update_component_type_if_current(
            symbol_id, "Capacitor", "Resistor");
        REQUIRE(changed.has_value());
        CHECK_FALSE(*changed);
    }
}

// ------------------------------------------------------------
// FIX02-06：分类批次里任一步失败 → 报错并回滚当前批，不假成功
// 第二条 UPDATE 被触发器拒绝：同一批里先写成功的那条也必须回滚；
// 去掉故障后同一份数据能补齐。
// ------------------------------------------------------------
TEST_CASE_FIXTURE(LibraryFixture, "FIX02 a rejected classification update rolls the batch back")
{
    auto root = temp.path() / "fix02_reject";
    auto sym_dir = root / "symbols";
    auto target = sym_dir / "Reject.kicad_sym";
    write(target, "(kicad_symbol_lib (version 20231120) (generator KiCad_Forge)\n)\n");
    auto library_id = audit_register_user_library(*db, target, sym_dir, root / "footprints");

    auto insert_reference = [&](const std::string& name)
    {
        core::Symbol part;
        part.set_name(name);
        part.set_reference_prefix("R");
        part.set_property("reference", "R");   // 真实位号：都推断得出 Resistor
        fix02_add_pins(part, 2);
        return fix02_insert_symbol(*db, library_id, part);
    };
    // 按名字排序时 A 在前、Z 在后：先写成功的那条必须一起回滚
    insert_reference("Fix02AOk");
    insert_reference("Fix02ZBlocked");

    REQUIRE(db->execute("CREATE TRIGGER fix02_reject_update BEFORE UPDATE ON symbols "
                        "WHEN NEW.name = 'Fix02ZBlocked' "
                        "BEGIN SELECT RAISE(ABORT, 'fix02: rejected'); END")
                .has_value());

    services::ClassificationService service(db.get(), &matching_store);
    auto summary = service.classify_all();
    if (summary)
        MESSAGE("unexpected success: type_updated=", summary->type_updated);
    else
        MESSAGE("expected failure: ", summary.error().format_message());
    CHECK_FALSE(summary.has_value());   // 有一步失败就必须报错
    if (!summary)
    {
        const std::string message = summary.error().format_message();
        CHECK(message.find("classification stopped after 0 committed type updates") !=
              std::string::npos);   // 已提交数量写在错误里
    }
    CHECK(audit_scalar_int(*db, "SELECT COUNT(*) FROM symbols WHERE component_type = 'Resistor'") ==
          0);   // 批内先成功的那条也被回滚

    // 去掉故障：同样的数据能补齐，没有半截状态挡路
    REQUIRE(db->execute("DROP TRIGGER fix02_reject_update").has_value());
    auto retry = service.classify_all();
    if (!retry)
        MESSAGE("retry failed: ", retry.error().format_message());
    REQUIRE(retry.has_value());
    CHECK(retry->type_updated == 2);
    CHECK(audit_scalar_int(*db, "SELECT COUNT(*) FROM symbols WHERE component_type = 'Resistor'") ==
          2);
}

// ------------------------------------------------------------
// FIX02-07：错误信息要说清此前已提交多少条
// 500 行是每批的事务边界：第 501 行失败时前 500 行已经落库，
// 「整批报错」不能把这些已提交的变更说成没发生，也不能把失败的当成功。
// ------------------------------------------------------------
TEST_CASE_FIXTURE(LibraryFixture, "FIX02 classification reports the already committed updates on failure")
{
    auto root = temp.path() / "fix02_partial";
    auto sym_dir = root / "symbols";
    auto target = sym_dir / "Partial.kicad_sym";
    write(target, "(kicad_symbol_lib (version 20231120) (generator KiCad_Forge)\n)\n");
    auto library_id = audit_register_user_library(*db, target, sym_dir, root / "footprints");

    // 501 行按名字排序：前 500 行进第一批，最后一条单独一批。
    // symbols.library_id 有外键：每行都要挂到真实登记过的库上，
    // 不能指望 repo 兜底建的那个 default 库把空 library_id 补上。
    {
        auto session = db->session();
        REQUIRE(session.begin().has_value());
        storage::SymbolRepository repo(session);
        for (int i = 0; i < 500; ++i)
        {
            core::Symbol part;
            std::string index = std::to_string(i);
            while (index.size() < 3)
                index.insert(index.begin(), '0');
            part.set_name("Fix02Batch" + index);
            part.set_reference_prefix("R");
            part.set_property("reference", "R");   // 真实位号（前缀列只是缓存）
            part.set_library_id(library_id);
            auto inserted = repo.insert(part);
            if (!inserted)
                MESSAGE("batch insert failed at row ", i, ": ",
                        inserted.error().format_message());
            REQUIRE(inserted.has_value());
        }
        REQUIRE(session.commit().has_value());
    }
    {
        core::Symbol blocked;
        blocked.set_name("Fix02ZZFail");
        blocked.set_reference_prefix("R");
        blocked.set_property("reference", "R");
        fix02_insert_symbol(*db, library_id, blocked);
    }

    REQUIRE(db->execute("CREATE TRIGGER fix02_reject_last BEFORE UPDATE ON symbols "
                        "WHEN NEW.name = 'Fix02ZZFail' "
                        "BEGIN SELECT RAISE(ABORT, 'fix02: rejected'); END")
                .has_value());

    services::ClassificationService service(db.get(), &matching_store);
    auto summary = service.classify_all();
    if (summary)
        MESSAGE("unexpected success: type_updated=", summary->type_updated);
    else
        MESSAGE("expected failure: ", summary.error().format_message());
    CHECK_FALSE(summary.has_value());
    if (!summary)
    {
        const std::string message = summary.error().format_message();
        CHECK(message.find("classification stopped after 500 committed type updates") !=
              std::string::npos);
    }
    // 第一批确实提交了：500 行已改，失败的那条没改
    CHECK(audit_scalar_int(*db, "SELECT COUNT(*) FROM symbols WHERE component_type = 'Resistor'") ==
          500);
    CHECK(audit_scalar_int(*db, "SELECT COUNT(*) FROM symbols WHERE name = 'Fix02ZZFail' "
                                "AND COALESCE(component_type, '') = ''") == 1);

    REQUIRE(db->execute("DROP TRIGGER fix02_reject_last").has_value());
    auto retry = service.classify_all();
    REQUIRE(retry.has_value());
    CHECK(retry->type_updated == 1);   // 只剩没写成功的那一条
    CHECK(audit_scalar_int(*db, "SELECT COUNT(*) FROM symbols WHERE component_type = 'Resistor'") ==
          501);
}

// ------------------------------------------------------------
// FIX02-08：读不到符号只能是错误，不能当「没有可分类的符号」
// progress_handler 在 SELECT 执行中途打断（只挂在 fixture 连接上）：
// 被中断和读完了必须区分开。
// ------------------------------------------------------------
TEST_CASE_FIXTURE(LibraryFixture, "FIX02 classification surfaces a failed read instead of an empty summary")
{
    int progress_calls = 0;
    services::ClassificationService service(db.get(), &matching_store);
    auto summary = [&]
    {
        storage::DatabaseTestAccess::ScopedReadProgressHandler guard(
            *db, 1,
            [](void* data)
            {
                ++*static_cast<int*>(data);
                return 1;  // 非零 → 打断当前语句
            },
            &progress_calls);
        REQUIRE(guard.installed());
        return service.classify_all();
    }();
    if (summary)
        MESSAGE("unexpected success: total=", summary->total);
    else
        MESSAGE("expected failure: ", summary.error().format_message());
    CHECK(progress_calls > 0);
    CHECK_FALSE(summary.has_value());   // 读失败 ≠ 空摘要

    // 摘掉故障后同一个服务能正常返回
    auto recovered = service.classify_all();
    REQUIRE(recovered.has_value());
}

// ============================================================
// FIX03 —— 暂存导入的真实元数据 / 复用选择 / 宿主路径与 UUID
// 约束同 LOCAL_AUDIT：只用 fixture 的临时目录与临时数据库，不联网。
// ============================================================
namespace
{

/// FIX03 桩：3 pin 的符号 + 3 pad 的封装，属性值由模板参数给出。
/// 文件名走插件约定（固定编号），封装名带 ".." 字串用来验证宿主
/// 不会用「字符串包含 ..」把合法名字误杀。
const char* FIX03_META_TEMPLATE = R"PY(
import json, os, sys
args = json.loads(sys.argv[2]) if len(sys.argv) > 2 else {}
staging = args.get("staging_dir", "")
os.makedirs(staging, exist_ok=True)
fx = '(effects (font (size 1.27 1.27)))'
symbol = ('(symbol "FIX03_PART"\n'
          '  (property "Reference" "U" (at 0 5.08 0) ' + fx + ')\n'
          '  (property "Value" "@VALUE@" (at 0 2.54 0) ' + fx + ')\n'
          '  (property "Footprint" "old:fp" (at 0 0 0) ' + fx + ')\n'
          '  (property "Datasheet" "https://example.invalid/d.pdf" (at 0 0 0) ' + fx + ')\n'
          '  (property "Description" "Fixture @VALUE@ part" (at 0 0 0) ' + fx + ')\n'
          '  (property "MPN" "@MPN@" (at 0 0 0) ' + fx + ')\n'
          '  (symbol "FIX03_PART_1_1"\n'
          '    (pin passive line (at -5.08 0 0) (length 2.54) (name "A" ' + fx + ') (number "1" ' + fx + '))\n'
          '    (pin passive line (at 0 0 0) (length 2.54) (name "B" ' + fx + ') (number "2" ' + fx + '))\n'
          '    (pin passive line (at 5.08 0 0) (length 2.54) (name "C" ' + fx + ') (number "3" ' + fx + '))))')
with open(os.path.join(staging, "symbol-0.kicad_sym"), "w", encoding="utf-8") as f:
    f.write("(kicad_symbol_lib (version 20231120) (generator \"kicad_symbol_editor\")\n"
            + symbol + "\n)\n")
with open(os.path.join(staging, "fp..v1.kicad_mod"), "w", encoding="utf-8") as f:
    f.write('(footprint "FIX03_FP" (layer "F.Cu")\n'
            '  (pad "1" smd rect (at 0 0) (size 1 1))\n'
            '  (pad "2" smd rect (at 1 0) (size 1 1))\n'
            '  (pad "3" smd rect (at 2 0) (size 1 1)))\n')
manifest = {"protocol": "staged-import-v1", "lcsc_id": args.get("lcsc_id", ""),
            "symbols": [{"name": "FIX03_PART", "file": "symbol-0.kicad_sym"}],
            "footprint": {"name": "FIX03_FP", "file": "fp..v1.kicad_mod"}}
with open(os.path.join(staging, "manifest.json"), "w", encoding="utf-8") as f:
    json.dump(manifest, f)
print(json.dumps({"ok": True}))
)PY";

std::string fix03_meta_plugin(const std::string& value, const std::string& mpn)
{
    std::string py = FIX03_META_TEMPLATE;
    const std::pair<std::string, std::string> replacements[2] = {{"@VALUE@", value}, {"@MPN@", mpn}};
    for (const auto& [marker, replacement] : replacements)
    {
        for (auto at = py.find(marker); at != std::string::npos; at = py.find(marker, at))
            py.replace(at, marker.size(), replacement);
    }
    return py;
}

/// FIX03 桩：额外的来源属性块与 1 号引脚定义都由参数决定（按 KF 桩的写法直接
/// 嵌 Python 表达式）。用来验证 V1 → V2 之间「删掉的源属性必须跟着消失」
/// 和「改过的引脚必须逐字段落库」，而不是只剩一个计数。
const char* FIX03_META_EXTRA_TEMPLATE = R"PY(
import json, os, sys
args = json.loads(sys.argv[2]) if len(sys.argv) > 2 else {}
staging = args.get("staging_dir", "")
os.makedirs(staging, exist_ok=True)
fx = '(effects (font (size 1.27 1.27)))'
symbol = ('(symbol "FIX03_PART"\n'
          '  (property "Reference" "U" (at 0 5.08 0) ' + fx + ')\n'
          '  (property "Value" "@VALUE@" (at 0 2.54 0) ' + fx + ')\n'
          '  (property "Footprint" "old:fp" (at 0 0 0) ' + fx + ')\n'
          '  (property "Datasheet" "https://example.invalid/d.pdf" (at 0 0 0) ' + fx + ')\n'
          '  (property "Description" "Fixture @VALUE@ part" (at 0 0 0) ' + fx + ')\n'
          '  (property "MPN" "@MPN@" (at 0 0 0) ' + fx + ')\n'
          + @EXTRA_LINES@
          '  (symbol "FIX03_PART_1_1"\n'
          + @PIN1_LINE@
          '    (pin passive line (at 0 0 0) (length 2.54) (name "B" ' + fx + ') (number "2" ' + fx + '))\n'
          '    (pin passive line (at 5.08 0 0) (length 2.54) (name "C" ' + fx + ') (number "3" ' + fx + '))))')
with open(os.path.join(staging, "symbol-0.kicad_sym"), "w", encoding="utf-8") as f:
    f.write("(kicad_symbol_lib (version 20231120) (generator \"kicad_symbol_editor\")\n"
            + symbol + "\n)\n")
with open(os.path.join(staging, "fp-extra.kicad_mod"), "w", encoding="utf-8") as f:
    f.write('(footprint "FIX03_FP" (layer "F.Cu")\n'
            '  (pad "1" smd rect (at 0 0) (size 1 1))\n'
            '  (pad "2" smd rect (at 1 0) (size 1 1))\n'
            '  (pad "3" smd rect (at 2 0) (size 1 1)))\n')
manifest = {"protocol": "staged-import-v1", "lcsc_id": args.get("lcsc_id", ""),
            "symbols": [{"name": "FIX03_PART", "file": "symbol-0.kicad_sym"}],
            "footprint": {"name": "FIX03_FP", "file": "fp-extra.kicad_mod"}}
with open(os.path.join(staging, "manifest.json"), "w", encoding="utf-8") as f:
    json.dump(manifest, f)
print(json.dumps({"ok": True}))
)PY";

std::string fix03_meta_extra_plugin(const std::string& value, const std::string& mpn,
                                    const std::string& extra_lines, const std::string& pin_one)
{
    std::string py = FIX03_META_EXTRA_TEMPLATE;
    const std::pair<std::string, std::string> replacements[4] = {
        {"@VALUE@", value}, {"@MPN@", mpn}, {"@EXTRA_LINES@", extra_lines}, {"@PIN1_LINE@", pin_one}};
    for (const auto& [marker, replacement] : replacements)
    {
        for (auto at = py.find(marker); at != std::string::npos; at = py.find(marker, at))
            py.replace(at, marker.size(), replacement);
    }
    return py;
}

/// V1 的来源属性：vendor_tag / Manufacturer / ki_keywords。
/// 解析器把 Manufacturer 归一成 manufacturer、ki_keywords 归一成 keywords。
const char* FIX03_EXTRA_V1 = R"PY('  (property "vendor_tag" "V1-TAG" (at 0 0 0) ' + fx + ')\n'
          + '  (property "Manufacturer" "V1-MFR" (at 0 0 0) ' + fx + ')\n'
          + '  (property "ki_keywords" "v1 keywords" (at 0 0 0) ' + fx + ')\n')PY";

/// V2 把这三个来源属性整个删掉
const char* FIX03_EXTRA_V2 = "''";

const char* FIX03_PIN1_V1 =
    R"PY('    (pin passive line (at -5.08 0 0) (length 2.54) (name "A" ' + fx + ') (number "1" ' + fx + '))\n')PY";

/// V2 改的是同一个引脚：number/name/electrical_type 与位置 (at ...) 全都不一样
const char* FIX03_PIN1_V2 =
    R"PY('    (pin input line (at -7.62 2.54 0) (length 2.54) (name "AAA" ' + fx + ') (number "11" ' + fx + '))\n')PY";

/// 已登记符号库行上的真实组件库 owner。
/// audit_register_user_library 返回的是**符号库 UUID**，不是组件库 id ——
/// 授权判定与文件变更要的是后者，拿符号库 UUID 当 owner 必然对不上。
std::string audit_component_owner(storage::Database& db, const std::string& library_id)
{
    auto session = db.session();
    auto libs = storage::LibraryRepository(session).find_all();
    REQUIRE(libs.has_value());
    std::string owner;
    for (const auto& lib : *libs)
        if (lib.id == library_id)
            owner = lib.component_library_id;
    if (owner.empty())
        MESSAGE("no component library owner registered for library ", library_id);
    REQUIRE_FALSE(owner.empty());
    return owner;
}

/// 建一个组件库分组（root 由调用方决定），返回组件库 UUID
std::string audit_make_group(storage::Database& db, const std::string& name,
                             const fs::path& symbol_root, const fs::path& footprint_root,
                             bool locked = false)
{
    auto session = db.session();
    storage::ComponentLibraryRepository::ComponentLibrary group;
    group.name = name;
    group.symbol_path = symbol_root.string();
    group.footprint_path = footprint_root.string();
    group.locked = locked;
    auto inserted = storage::ComponentLibraryRepository(session).insert(group);
    REQUIRE(inserted.has_value());
    return inserted->id;
}

/// 把一个符号库文件登记到 owner 上，并放一个同名符号行；返回符号 UUID
std::string audit_register_symbol_in(storage::Database& db, const fs::path& file,
                                     const std::string& owner, const std::string& symbol_name)
{
    auto session = db.session();
    core::LibraryMeta meta;
    meta.name = file.stem().string();
    meta.file_path = file;
    meta.component_library_id = owner;
    auto library = storage::LibraryRepository(session).insert(meta);
    REQUIRE(library.has_value());
    core::Symbol sym;
    sym.set_name(symbol_name);
    sym.set_library_id(library->id);
    auto inserted = storage::SymbolRepository(session).insert(sym);
    REQUIRE(inserted.has_value());
    return inserted->id();  // core::Symbol::id() 是成员函数，不是字段
}

std::string audit_symbol_file_text(const std::string& name)
{
    return "(kicad_symbol_lib (version 20231120) (generator KiCad_Forge)\n  (symbol \"" + name +
           "\" (property \"Reference\" \"U\"))\n)\n";
}

/// 同一个扫描目录里放多个桩插件：id 必须各不相同（PluginManager 按 id 索引）
std::string audit_stub_manifest(const std::string& id)
{
    return "{\"id\":\"" + id + "\",\"name\":\"Stub " + id +
           "\",\"version\":\"1.0.0\",\"actions\":[{\"id\":\"import\",\"name\":\"I\","
           "\"protocol\":\"staged-import-v1\"}]}";
}

/// FIX03 桩：清单里的封装名、文件根节点名、是否带 Footprint 属性都由参数决定。
/// 用来验证「清单名必须等于文件根节点名」，以及缺属性的符号会被宿主安全补上。
const char* FIX03_STRICT_PLUGIN_PY = R"PY(
import json, os, sys
args = json.loads(sys.argv[2]) if len(sys.argv) > 2 else {}
staging = args.get("staging_dir", "")
os.makedirs(staging, exist_ok=True)
fx = '(effects (font (size 1.27 1.27)))'
symbol = ('(symbol "FIX03_STRICT"\n'
          '  (property "Reference" "U" (at 0 5.08 0) ' + fx + ')\n'
          '  (property "Value" "STRICT" (at 0 2.54 0) ' + fx + ')\n'
          + @FP_PROPERTY@
          '  (symbol "FIX03_STRICT_1_1"\n'
          '    (pin passive line (at 0 0 0) (length 2.54) (name "A" ' + fx + ') (number "1" ' + fx + '))))')
with open(os.path.join(staging, "symbol-0.kicad_sym"), "w", encoding="utf-8") as f:
    f.write("(kicad_symbol_lib (version 20231120) (generator \"kicad_symbol_editor\")\n" + symbol + "\n)\n")
with open(os.path.join(staging, "footprint-0.kicad_mod"), "w", encoding="utf-8") as f:
    f.write('(footprint "@FP_ROOT@" (layer "F.Cu")\n  (pad "1" smd rect (at 0 0) (size 1 1)))\n')
manifest = {"protocol": "staged-import-v1", "lcsc_id": args.get("lcsc_id", ""),
            "symbols": [{"name": "FIX03_STRICT", "file": "symbol-0.kicad_sym"}],
            "footprint": {"name": "@FP_NAME@", "file": "footprint-0.kicad_mod"}}
with open(os.path.join(staging, "manifest.json"), "w", encoding="utf-8") as f:
    json.dump(manifest, f)
print(json.dumps({"ok": True}))
)PY";

std::string fix03_strict_plugin(const std::string& manifest_name, const std::string& root_name,
                                bool with_footprint_property)
{
    std::string py = FIX03_STRICT_PLUGIN_PY;
    const std::pair<std::string, std::string> replacements[3] = {
        {"@FP_NAME@", manifest_name},
        {"@FP_ROOT@", root_name},
        {"@FP_PROPERTY@",
         with_footprint_property
             ? std::string("'  (property \"Footprint\" \"old:fp\" (at 0 0 0) ' + fx + ')\\n'")
             : std::string("''")}};
    for (const auto& [marker, replacement] : replacements)
    {
        for (auto at = py.find(marker); at != std::string::npos; at = py.find(marker, at))
            py.replace(at, marker.size(), replacement);
    }
    return py;
}

/// FIX03 桩：显式 Kicad_Forge_ID / Pre_Kicad_Forge_ID 可选（空 = 文件里不带 KF 属性）
const char* FIX03_KF_PLUGIN_PY = R"PY(
import json, os, sys
args = json.loads(sys.argv[2]) if len(sys.argv) > 2 else {}
staging = args.get("staging_dir", "")
os.makedirs(staging, exist_ok=True)
fx = '(effects (font (size 1.27 1.27)))'
symbol = ('(symbol "FIX03_KF"\n'
          '  (property "Reference" "U" (at 0 5.08 0) ' + fx + ')\n'
          '  (property "Value" "@VALUE@" (at 0 2.54 0) ' + fx + ')\n'
          '  (property "Footprint" "old:fp" (at 0 0 0) ' + fx + ')\n'
          + @KF_LINES@
          '  (symbol "FIX03_KF_1_1"\n'
          '    (pin passive line (at 0 0 0) (length 2.54) (name "A" ' + fx + ') (number "1" ' + fx + '))))')
with open(os.path.join(staging, "symbol-0.kicad_sym"), "w", encoding="utf-8") as f:
    f.write("(kicad_symbol_lib (version 20231120) (generator \"kicad_symbol_editor\")\n" + symbol + "\n)\n")
with open(os.path.join(staging, "footprint-0.kicad_mod"), "w", encoding="utf-8") as f:
    f.write('(footprint "FIX03_KF_FP" (layer "F.Cu")\n  (pad "1" smd rect (at 0 0) (size 1 1)))\n')
manifest = {"protocol": "staged-import-v1", "lcsc_id": args.get("lcsc_id", ""),
            "symbols": [{"name": "FIX03_KF", "file": "symbol-0.kicad_sym"}],
            "footprint": {"name": "FIX03_KF_FP", "file": "footprint-0.kicad_mod"}}
with open(os.path.join(staging, "manifest.json"), "w", encoding="utf-8") as f:
    json.dump(manifest, f)
print(json.dumps({"ok": True}))
)PY";

std::string fix03_kf_plugin(bool explicit_kf)
{
    std::string py = FIX03_KF_PLUGIN_PY;
    std::string kf_lines =
        explicit_kf
            ? "'  (property \"Kicad_Forge_ID\" \"KF-EXPLICIT-1\" (at 0 0 0) ' + fx + ')\\n'\n"
              "          + '  (property \"Pre_Kicad_Forge_ID\" \"KF-EXPLICIT-0\" (at 0 0 0) ' + fx + ')\\n'"
            : "''";
    const std::pair<std::string, std::string> replacements[2] = {
        {"@KF_LINES@", kf_lines}, {"@VALUE@", explicit_kf ? "KF-ON" : "KF-OFF"}};
    for (const auto& [marker, replacement] : replacements)
    {
        for (auto at = py.find(marker); at != std::string::npos; at = py.find(marker, at))
            py.replace(at, marker.size(), replacement);
    }
    return py;
}

const char* FIX03_META_V1_MANIFEST = R"JSON({
  "id": "fix03.meta1",
  "name": "FIX03 Metadata V1",
  "version": "1.0.0",
  "actions": [ { "id": "import", "name": "Import", "protocol": "staged-import-v1" } ]
})JSON";

const char* FIX03_META_V2_MANIFEST = R"JSON({
  "id": "fix03.meta2",
  "name": "FIX03 Metadata V2",
  "version": "1.0.0",
  "actions": [ { "id": "import", "name": "Import", "protocol": "staged-import-v1" } ]
})JSON";

/// 清单里两个符号：宿主必须整体拒绝，且不做任何文件/数据库改动
const char* FIX03_MULTI_SYMBOL_PLUGIN_PY = R"PY(
import json, os, sys
args = json.loads(sys.argv[2]) if len(sys.argv) > 2 else {}
staging = args.get("staging_dir", "")
os.makedirs(staging, exist_ok=True)
fx = '(effects (font (size 1.27 1.27)))'
entries = []
for index in range(2):
    name = "FIX03_MULTI_%d" % index
    symbol = ('(symbol "' + name + '"\n'
              '  (property "Reference" "U" (at 0 5.08 0) ' + fx + ')\n'
              '  (property "Value" "' + name + '" (at 0 2.54 0) ' + fx + '))\n')
    file_name = "symbol-%d.kicad_sym" % index
    with open(os.path.join(staging, file_name), "w", encoding="utf-8") as f:
        f.write("(kicad_symbol_lib (version 20231120) (generator \"kicad_symbol_editor\")\n"
                + symbol + "\n)\n")
    entries.append({"name": name, "file": file_name})
manifest = {"protocol": "staged-import-v1", "lcsc_id": args.get("lcsc_id", ""),
            "symbols": entries}
with open(os.path.join(staging, "manifest.json"), "w", encoding="utf-8") as f:
    json.dump(manifest, f)
print(json.dumps({"ok": True}))
)PY";

/// 封装名越界：名字里带父目录分量，磁盘路径必须仍然只在暂存目录里生成
const char* FIX03_EVIL_NAME_PLUGIN_PY = R"PY(
import json, os, sys
args = json.loads(sys.argv[2]) if len(sys.argv) > 2 else {}
staging = args.get("staging_dir", "")
os.makedirs(staging, exist_ok=True)
fx = '(effects (font (size 1.27 1.27)))'
symbol = ('(symbol "FIX03_EVIL"\n'
          '  (property "Reference" "U" (at 0 5.08 0) ' + fx + ')\n'
          '  (property "Value" "EVIL" (at 0 2.54 0) ' + fx + '))\n')
with open(os.path.join(staging, "symbol-0.kicad_sym"), "w", encoding="utf-8") as f:
    f.write("(kicad_symbol_lib (version 20231120) (generator \"kicad_symbol_editor\")\n"
            + symbol + "\n)\n")
with open(os.path.join(staging, "evil.kicad_mod"), "w", encoding="utf-8") as f:
    f.write('(footprint "EVIL" (layer "F.Cu") (pad "1" smd rect (at 0 0) (size 1 1)))\n')
manifest = {"protocol": "staged-import-v1", "lcsc_id": args.get("lcsc_id", ""),
            "symbols": [{"name": "FIX03_EVIL", "file": "symbol-0.kicad_sym"}],
            "footprint": {"name": "../ESCAPED_FP", "file": "evil.kicad_mod"}}
with open(os.path.join(staging, "manifest.json"), "w", encoding="utf-8") as f:
    json.dump(manifest, f)
print(json.dumps({"ok": True}))
)PY";

}  // namespace

// ------------------------------------------------------------
// FIX03-A：根路径的归属语义（D:/ 与 Unix /）
// 前缀匹配之后又要求「下一个字符是分隔符」会把根自己的子文件全判成不属于。
// ------------------------------------------------------------
TEST_CASE_FIXTURE(LibraryFixture, "FIX03 path ownership keeps the root semantics for drive and unix roots")
{
    auto root = temp.path().root_path();  // Windows 上是 "C:/"，Unix 上是 "/"
    CHECK(storage::path_belongs_to(temp.path() / "sub" / "a.txt", root));  // 根的子文件
    CHECK(storage::path_belongs_to(root, root));                           // 根自身
    CHECK(storage::path_belongs_to(temp.path(), root));

    auto libs = temp.path() / "libs";
    fs::create_directories(libs);
    CHECK(storage::path_belongs_to(libs / "a.kicad_sym", libs));
    CHECK(storage::path_belongs_to(libs / "a.kicad_sym", libs.string() + "/"));  // 尾 slash
    CHECK_FALSE(storage::path_belongs_to(temp.path() / "libs2" / "a.kicad_sym", libs));
    CHECK_FALSE(storage::path_belongs_to(libs, temp.path() / "libs2"));
}

// ------------------------------------------------------------
// FIX03-B：清单里的封装名是「名字」不是「路径」
// 带父目录分量的名字必须被拒绝，且暂存目录之外不能出现任何产物。
// ------------------------------------------------------------
TEST_CASE_FIXTURE(LibraryFixture, "FIX03 staged import rejects a footprint name that escapes the library")
{
    if (!audit_python_available())
    {
        WARN("python not available — staged import test skipped");
        return;
    }

    auto root = temp.path() / "userlib_fix03b";
    auto sym_dir = root / "symbols";
    auto fp_dir = root / "footprints";
    auto target = sym_dir / "Fix03b.kicad_sym";
    write(target, "(kicad_symbol_lib (version 20231120) (generator KiCad_Forge)\n"
                  "  (symbol \"EXISTING\" (property \"Reference\" \"U\"))\n)\n");
    auto library_id = audit_register_user_library(*db, target, sym_dir, fp_dir);
    std::string before = read(target);
    int symbols_before = count_rows(*db, "symbols");
    int operations_before = count_rows(*db, "import_operations");

    auto scan = temp.path() / "plugins_fix03b";
    write(scan / "evil" / "manifest.json", STUB_PLUGIN_MANIFEST);
    write(scan / "evil" / "plugin.py", FIX03_EVIL_NAME_PLUGIN_PY);
    plugin::PluginManager manager({scan});
    manager.discover();

    api::StagedImporter importer(*db, manager, &matching_store);
    api::StagedImporter::Request request;
    request.plugin_id = "stub.lcsc";  // 桩清单里的 id
    request.external_id = "C703";
    request.target_library_id = library_id;
    request.footprint_mode = "new";
    request.operation_id = "fix03-evil-name";

    auto result = importer.run(request);
    if (result)
        MESSAGE("escaping footprint name was accepted: ", result->dump());
    CHECK_FALSE(result.has_value());
    // 零副作用：目标库文件、库行数、操作记录都没变
    CHECK(read(target) == before);
    CHECK(count_rows(*db, "symbols") == symbols_before);
    CHECK(count_rows(*db, "import_operations") == operations_before);
    CHECK_FALSE(fs::exists(root / "ESCAPED_FP.kicad_mod"));
    CHECK_FALSE(fs::exists(sym_dir / "ESCAPED_FP.kicad_mod"));
    CHECK_FALSE(fs::exists(temp.path() / "ESCAPED_FP.kicad_mod"));
}

// ------------------------------------------------------------
// FIX03-C：一个 provider/external_id 只支持一个符号
// 清单里两项时整体 ValidationError，绝不能只取第一个。
// ------------------------------------------------------------
TEST_CASE_FIXTURE(LibraryFixture, "FIX03 a multi-symbol manifest is rejected with zero side effects")
{
    if (!audit_python_available())
    {
        WARN("python not available — staged import test skipped");
        return;
    }

    auto root = temp.path() / "userlib_fix03c";
    auto sym_dir = root / "symbols";
    auto fp_dir = root / "footprints";
    auto target = sym_dir / "Fix03c.kicad_sym";
    write(target, "(kicad_symbol_lib (version 20231120) (generator KiCad_Forge)\n"
                  "  (symbol \"EXISTING\" (property \"Reference\" \"U\"))\n)\n");
    auto library_id = audit_register_user_library(*db, target, sym_dir, fp_dir);
    std::string before = read(target);
    int symbols_before = count_rows(*db, "symbols");

    auto scan = temp.path() / "plugins_fix03c";
    write(scan / "multi" / "manifest.json", STUB_PLUGIN_MANIFEST);
    write(scan / "multi" / "plugin.py", FIX03_MULTI_SYMBOL_PLUGIN_PY);
    plugin::PluginManager manager({scan});
    manager.discover();

    api::StagedImporter importer(*db, manager, &matching_store);
    api::StagedImporter::Request request;
    request.plugin_id = "stub.lcsc";
    request.external_id = "C704";
    request.target_library_id = library_id;
    request.footprint_mode = "reuse";
    request.footprint_id = footprint("FIX03_REUSE").id();  // 复用：不产出封装
    request.operation_id = "fix03-multi";

    auto result = importer.run(request);
    if (result)
        MESSAGE("multi-symbol manifest was accepted: ", result->dump());
    CHECK_FALSE(result.has_value());
    CHECK(read(target) == before);                    // 没有把第一个符号写进去
    CHECK(count_rows(*db, "symbols") == symbols_before);
    CHECK(read(target).find("FIX03_MULTI_0") == std::string::npos);
}

// ------------------------------------------------------------
// FIX03-D：同源更新复用 UUID，源文件刷新属性，库里的非源信息保留
// 新导入 3 pin / 3 pad；第二次同源导入属性变了 —— 符号与封装 UUID 都不能换，
// DB 与宿主落盘文件必须一致（都用仓库既有解析器复核）。
// ------------------------------------------------------------
TEST_CASE_FIXTURE(LibraryFixture, "FIX03 same-source import keeps UUIDs and refreshes source metadata")
{
    if (!audit_python_available())
    {
        WARN("python not available — staged import test skipped");
        return;
    }

    auto root = temp.path() / "userlib_fix03d";
    auto sym_dir = root / "symbols";
    auto fp_dir = root / "footprints";
    auto target = sym_dir / "Fix03d.kicad_sym";
    write(target, "(kicad_symbol_lib (version 20231120) (generator KiCad_Forge)\n"
                  "  (symbol \"EXISTING\" (property \"Reference\" \"U\"))\n)\n");
    auto library_id = audit_register_user_library(*db, target, sym_dir, fp_dir);

    auto scan = temp.path() / "plugins_fix03d";
    write(scan / "v1" / "manifest.json", FIX03_META_V1_MANIFEST);
    write(scan / "v2" / "manifest.json", FIX03_META_V2_MANIFEST);
    write(scan / "v1" / "plugin.py", fix03_meta_plugin("FIX03-V1", "MPN-V1"));
    write(scan / "v2" / "plugin.py", fix03_meta_plugin("FIX03-V2", "MPN-V2"));
    plugin::PluginManager manager({scan});
    manager.discover();

    api::StagedImporter importer(*db, manager, &matching_store);
    api::StagedImporter::Request request;
    request.plugin_id = "fix03.meta1";
    request.provider = "LCSC";
    request.external_id = "C705";
    request.target_library_id = library_id;
    request.footprint_mode = "new";
    request.operation_id = "fix03-meta-1";

    auto first = importer.run(request);
    if (!first)
        MESSAGE("first import failed: ", first.error().format_message());
    REQUIRE(first.has_value());
    std::string symbol_id = first->value("symbol_id", std::string(""));
    std::string footprint_id = first->value("footprint_id", std::string(""));
    REQUIRE_FALSE(symbol_id.empty());
    REQUIRE_FALSE(footprint_id.empty());
    // 封装名带 ".." 字串是合法名字，不能被「字符串包含 ..」误杀
    CHECK(first->value("footprint_reference", std::string("")) == "Fix03d:FIX03_FP");
    CHECK(fs::exists(fp_dir / "Fix03d.pretty" / "FIX03_FP.kicad_mod"));

    {
        // 直接看 SQLite：3 个 pin、3 个 pad，属性来自产物
        auto session = db->session();
        auto sym = storage::SymbolRepository(session).find_by_id(symbol_id);
        REQUIRE(sym.has_value());
        CHECK(sym->pin_count() == 3);
        CHECK(sym->default_value() == "FIX03-V1");
        CHECK(sym->mpn() == "MPN-V1");
        CHECK(sym->description() == "Fixture FIX03-V1 part");
        CHECK(sym->datasheet() == "https://example.invalid/d.pdf");
        // 仓储回读的封装不能把 pad_count 变回 0
        auto fp = storage::FootprintRepository(session).find_by_id(footprint_id);
        REQUIRE(fp.has_value());
        CHECK(fp->pad_count() == 3);
        CHECK(fp->source_key() == storage::existing_source_key(fp->library_path()));
        CHECK_FALSE(fp->source_key().empty());
    }
    CHECK(audit_scalar_int(*db, "SELECT pad_count FROM footprints WHERE id = '" + footprint_id +
                                    "'") == 3);

    // 库里的非源信息（已确定类型、自定义范围内属性）在下次同源更新时必须保留
    {
        auto session = db->session();
        auto sym = storage::SymbolRepository(session).find_by_id(symbol_id);
        REQUIRE(sym.has_value());
        sym->component_type_id = "Resistor";
        sym->set_property("value_range", "1k-10k");
        REQUIRE(storage::SymbolRepository(session).update(*sym).has_value());
    }

    // 第二次：同一个 external_id、同一份产物 → 最终宿主输出一致 = no-op，
    // 并且 no-op 也要给出与成功相同的字段
    api::StagedImporter::Request repeat = request;
    repeat.operation_id = "fix03-meta-2";
    auto again = importer.run(repeat);
    if (!again)
        MESSAGE("repeat import failed: ", again.error().format_message());
    REQUIRE(again.has_value());
    CHECK(again->value("noop", false));
    CHECK(again->value("mode", std::string("")) == "new");
    CHECK(again->value("symbol_id", std::string("")) == symbol_id);
    CHECK(again->value("footprint_id", std::string("")) == footprint_id);
    CHECK(again->value("footprint_reference", std::string("")) == "Fix03d:FIX03_FP");
    CHECK(again->value("operation_id", std::string("")) == "fix03-meta-2");

    // 第三次：换 V2 产物（新插件 = 新来源内容），UUID 必须复用、属性必须刷新
    api::StagedImporter::Request third = request;
    third.plugin_id = "fix03.meta2";
    third.operation_id = "fix03-meta-3";
    auto updated = importer.run(third);
    if (!updated)
        MESSAGE("attribute update failed: ", updated.error().format_message());
    REQUIRE(updated.has_value());
    CHECK_FALSE(updated->value("noop", false));  // 内容变了：不是重复导入
    CHECK(updated->value("symbol_id", std::string("")) == symbol_id);        // UUID 复用
    CHECK(updated->value("footprint_id", std::string("")) == footprint_id);  // 封装 UUID 复用

    {
        auto session = db->session();
        auto sym = storage::SymbolRepository(session).find_by_id(symbol_id);
        REQUIRE(sym.has_value());
        INFO("value=", sym->default_value(), " mpn=", sym->mpn(),
             " type=", sym->component_type_id, " pins=", sym->pin_count());
        CHECK(sym->default_value() == "FIX03-V2");           // 源文件属性已更新
        CHECK(sym->mpn() == "MPN-V2");
        CHECK(sym->description() == "Fixture FIX03-V2 part");
        CHECK(sym->component_type_id == "Resistor");         // 库里的类型 ID 保留
        CHECK(sym->property("value_range") == std::optional<std::string>("1k-10k"));
        CHECK(sym->pin_count() == 3);
        auto fp = storage::FootprintRepository(session).find_by_id(footprint_id);
        REQUIRE(fp.has_value());
        CHECK(fp->pad_count() == 3);                         // 回读不能又变成 0
    }
    CHECK(read(target).find("FIX03-V2") != std::string::npos);

    // 宿主落盘的文件与数据库说的是同一件事（用仓库既有的解析器复核）
    {
        auto written = parser::SymbolLibParser::parse(target);
        REQUIRE(written.has_value());
        const core::Symbol* node = nullptr;
        for (const auto& item : written->items)
            if (item.name() == "FIX03_PART")
                node = &item;
        REQUIRE(node != nullptr);
        CHECK(node->pin_count() == 3);
        CHECK(node->default_value() == "FIX03-V2");
        CHECK(node->mpn() == "MPN-V2");
        CHECK(node->footprint() == "Fix03d:FIX03_FP");
    }
    {
        auto written_fp =
            parser::FootprintParser::parse(fp_dir / "Fix03d.pretty" / "FIX03_FP.kicad_mod");
        REQUIRE(written_fp.has_value());
        CHECK(written_fp->pad_count() == 3);
    }

    // 同源同输出的 B→B 才是 no-op；记录可回放：同一 operation_id 再来一次同结果
    api::StagedImporter::Request replay = third;
    replay.operation_id = "fix03-meta-4";
    auto same = importer.run(replay);
    REQUIRE(same.has_value());
    CHECK(same->value("noop", false));
    CHECK(same->value("mode", std::string("")) == "new");
    CHECK(same->value("footprint_id", std::string("")) == footprint_id);
    CHECK(same->value("symbol_id", std::string("")) == symbol_id);
    auto replay_again = importer.run(replay);
    REQUIRE(replay_again.has_value());
    CHECK(replay_again->value("replayed", false));
    CHECK(replay_again->value("footprint_id", std::string("")) == footprint_id);
}

// ------------------------------------------------------------
// FIX03-N：同源更新要连「删掉的源属性」和「改过的引脚」一起落库
// 从旧行起手逐项叠加会留下 V1 的 vendor_tag/manufacturer/ki_keywords；
// 更新路径只写 properties 又会把引脚定义丢在 _pins_json 之外 ——
// 回读只剩一个 pin_count 计数，引脚本身全没了。
// ------------------------------------------------------------
TEST_CASE_FIXTURE(LibraryFixture, "FIX03 same-source update drops removed properties and rewrites pins")
{
    if (!audit_python_available())
    {
        WARN("python not available — staged import test skipped");
        return;
    }

    auto root = temp.path() / "userlib_fix03n";
    auto sym_dir = root / "symbols";
    auto fp_dir = root / "footprints";
    auto target = sym_dir / "Fix03n.kicad_sym";
    write(target, "(kicad_symbol_lib (version 20231120) (generator KiCad_Forge)\n"
                  "  (symbol \"EXISTING\" (property \"Reference\" \"U\"))\n)\n");
    auto library_id = audit_register_user_library(*db, target, sym_dir, fp_dir);

    auto scan = temp.path() / "plugins_fix03n";
    write(scan / "v1" / "manifest.json", FIX03_META_V1_MANIFEST);
    write(scan / "v2" / "manifest.json", FIX03_META_V2_MANIFEST);
    write(scan / "v1" / "plugin.py",
          fix03_meta_extra_plugin("FIX03-N1", "MPN-N1", FIX03_EXTRA_V1, FIX03_PIN1_V1));
    write(scan / "v2" / "plugin.py",
          fix03_meta_extra_plugin("FIX03-N2", "MPN-N2", FIX03_EXTRA_V2, FIX03_PIN1_V2));
    plugin::PluginManager manager({scan});
    manager.discover();

    api::StagedImporter importer(*db, manager, &matching_store);
    api::StagedImporter::Request request;
    request.plugin_id = "fix03.meta1";
    request.provider = "LCSC";
    request.external_id = "C706";
    request.target_library_id = library_id;
    request.footprint_mode = "new";
    request.operation_id = "fix03-n-1";

    auto first = importer.run(request);
    if (!first)
        MESSAGE("first import failed: ", first.error().format_message());
    REQUIRE(first.has_value());
    std::string symbol_id = first->value("symbol_id", std::string(""));
    REQUIRE_FALSE(symbol_id.empty());

    // V1：三个来源属性真的进了库（否则下面「V2 之后消失」就是空断言）
    {
        auto session = db->session();
        auto sym = storage::SymbolRepository(session).find_by_id(symbol_id);
        REQUIRE(sym.has_value());
        CHECK(sym->property("vendor_tag") == std::optional<std::string>("V1-TAG"));
        CHECK(sym->property("manufacturer") == std::optional<std::string>("V1-MFR"));
        CHECK(sym->property("keywords") == std::optional<std::string>("v1 keywords"));
        REQUIRE(sym->pins().size() == 3);
    }

    // 库里的非源信息（手动类型、宿主 value_range property）在更新时必须保留
    {
        auto session = db->session();
        auto sym = storage::SymbolRepository(session).find_by_id(symbol_id);
        REQUIRE(sym.has_value());
        sym->component_type_id = "Resistor";
        sym->set_property("value_range", "10k-100k");
        REQUIRE(storage::SymbolRepository(session).update(*sym).has_value());
    }

    api::StagedImporter::Request second = request;
    second.plugin_id = "fix03.meta2";
    second.operation_id = "fix03-n-2";
    auto updated = importer.run(second);
    if (!updated)
        MESSAGE("update failed: ", updated.error().format_message());
    REQUIRE(updated.has_value());
    CHECK(updated->value("symbol_id", std::string("")) == symbol_id);  // UUID 复用

    // 最终来源的引脚模型：库回读必须与它逐字段一致，而不是只剩一个计数
    core::Symbol final_source;
    {
        auto written = parser::SymbolLibParser::parse(target);
        REQUIRE(written.has_value());
        for (const auto& item : written->items)
            if (item.name() == "FIX03_PART")
                final_source = item;
        REQUIRE(final_source.name() == "FIX03_PART");
        REQUIRE(final_source.pins().size() == 3);
        // V2 改过的那个引脚在落盘文件里就是新值
        CHECK(final_source.pins()[0].number == "11");
        CHECK(final_source.pins()[0].name == "AAA");
        CHECK(final_source.pins()[0].electrical_type == "input");
        CHECK(read(target).find("(at -7.62 2.54 0)") != std::string::npos);
    }

    std::string raw_properties;
    {
        auto session = db->session();
        auto sym = storage::SymbolRepository(session).find_by_id(symbol_id);
        REQUIRE(sym.has_value());
        // 源里删掉的键一个都不能留在行上
        CHECK_FALSE(sym->property("vendor_tag").has_value());
        CHECK_FALSE(sym->property("manufacturer").has_value());
        CHECK_FALSE(sym->property("keywords").has_value());
        // 宿主字段、手动类型与行身份照旧
        CHECK(sym->id() == symbol_id);
        CHECK(sym->component_type_id == "Resistor");
        CHECK(sym->property("value_range") == std::optional<std::string>("10k-100k"));
        CHECK(sym->default_value() == "FIX03-N2");
        CHECK(sym->mpn() == "MPN-N2");
        // 引脚：数量与每个字段都精确等于最终源解析结果。
        // （解析器本身不读引脚位置，(at ...) 不体现在模型里；这里比对的是
        //  「库回读 == 最终文件解析」这一最严格的一致关系，位置字段同样逐项比对）
        REQUIRE(sym->pins().size() == final_source.pins().size());
        for (std::size_t i = 0; i < sym->pins().size(); ++i)
        {
            INFO("pin ", i, " stored=", sym->pins()[i].number, "/", sym->pins()[i].name, "/",
                 sym->pins()[i].electrical_type, " source=", final_source.pins()[i].number, "/",
                 final_source.pins()[i].name, "/", final_source.pins()[i].electrical_type);
            CHECK(sym->pins()[i].number == final_source.pins()[i].number);
            CHECK(sym->pins()[i].name == final_source.pins()[i].name);
            CHECK(sym->pins()[i].electrical_type == final_source.pins()[i].electrical_type);
            CHECK(sym->pins()[i].x == final_source.pins()[i].x);
            CHECK(sym->pins()[i].y == final_source.pins()[i].y);
        }
    }
    // SQLite 的 _pins_json 说的是同一件事（仓储回读会把它从 properties 里摘掉，
    // 所以只能直接读列）。audit_scalar_text 自己会开一个 session，必须放在上面
    // 这个 session 作用域完全结束之后（timed_mutex 不可重入，否则自死锁）
    raw_properties = audit_scalar_text(
        *db, "SELECT properties_json FROM symbols WHERE id = '" + symbol_id + "'");
    // properties_json 里的 _pins_json 是「字符串里再套一层 JSON」（与 row_to_symbol
    // 的反序列化方式一致），要解两层才是引脚数组
    auto stored_properties = nlohmann::json::parse(raw_properties);
    auto stored_pins_it = stored_properties.find("_pins_json");
    REQUIRE(stored_pins_it != stored_properties.end());
    auto stored_pins = (*stored_pins_it).is_string()
                           ? nlohmann::json::parse((*stored_pins_it).get<std::string>())
                           : *stored_pins_it;
    REQUIRE(stored_pins.is_array());
    REQUIRE(stored_pins.size() == final_source.pins().size());
    for (std::size_t i = 0; i < stored_pins.size(); ++i)
    {
        CHECK(stored_pins[i].value("number", std::string("")) == final_source.pins()[i].number);
        CHECK(stored_pins[i].value("name", std::string("")) == final_source.pins()[i].name);
        CHECK(stored_pins[i].value("electrical_type", std::string("")) ==
              final_source.pins()[i].electrical_type);
        CHECK(stored_pins[i].value("x", -1.0) == final_source.pins()[i].x);
        CHECK(stored_pins[i].value("y", -1.0) == final_source.pins()[i].y);
    }
}

// ------------------------------------------------------------
// FIX03-E：授权判定只看登记与 root，allow_missing 不能豁免
// 前缀混淆（libs2 不是 libs）、未配置 root、保护根、以及插件转换之后
// 才发生的锁状态变更，都必须拦住写入。
// ------------------------------------------------------------
TEST_CASE_FIXTURE(LibraryFixture, "FIX03 source mutation re-checks owner roots and lock state")
{
    auto base = temp.path() / "fix03_roots";
    auto sym_dir = base / "symbols";
    auto root_dir = base / "libs";  // 组件库的封装 root
    auto target = sym_dir / "Fix03e.kicad_sym";
    write(target, "(kicad_symbol_lib (version 20231120) (generator KiCad_Forge)\n)\n");

    io::SourceMutationService mutations(*db);
    auto ok = [](storage::DbSession&) -> util::Result<void> { return {}; };

    // 还没有任何组件库：不能向任意路径写
    auto no_root_target = temp.path() / "fix03_noroot" / "X.kicad_mod";
    auto no_root = mutations.apply({io::FileChange{.path = no_root_target,
                                                   .content = "(footprint \"X\")",
                                                   .allow_missing = true}},
                                   ok);
    CHECK_FALSE(no_root.has_value());
    CHECK_FALSE(fs::exists(no_root_target));

    // 真实 owner 是组件库 id：登记返回的是符号库 UUID，必须再读一次归属
    std::string owner =
        audit_component_owner(*db, audit_register_user_library(*db, target, sym_dir, root_dir));
    REQUIRE_FALSE(owner.empty());

    // 正常路径：登记过的 root 内新文件可以写
    auto good_target = root_dir / "New.pretty" / "NEW.kicad_mod";
    REQUIRE(mutations.apply({io::FileChange{.path = good_target,
                                            .content = "(footprint \"NEW\")",
                                            .allow_missing = true,
                                            .owner = owner}},
                            ok)
                .has_value());
    CHECK(read(good_target) == "(footprint \"NEW\")");

    // 根前缀混淆：libs2 不属于 libs
    auto confused = base / "libs2" / "Trap.pretty" / "X.kicad_mod";
    auto confused_result = mutations.apply({io::FileChange{.path = confused,
                                                           .content = "(footprint \"X\")",
                                                           .allow_missing = true,
                                                           .owner = owner}},
                                           ok);
    CHECK_FALSE(confused_result.has_value());
    CHECK_FALSE(fs::exists(confused));

    // 完全在 root 之外的新文件
    auto outside = temp.path() / "fix03_outside" / "X.kicad_mod";
    auto outside_result = mutations.apply({io::FileChange{.path = outside,
                                                          .content = "(footprint \"X\")",
                                                          .allow_missing = true,
                                                          .owner = owner}},
                                          ok);
    CHECK_FALSE(outside_result.has_value());
    CHECK_FALSE(fs::exists(outside));

    // 归属对不上：拿别人的 owner 也写不进这个 root
    auto other = audit_component_owner(
        *db, audit_register_user_library(*db, sym_dir / "Other.kicad_sym",
                                         temp.path() / "fix03_other" / "symbols",
                                         temp.path() / "fix03_other" / "footprints"));
    CHECK_FALSE(other.empty());
    CHECK(other != owner);
    auto wrong_owner = mutations.apply({io::FileChange{.path = root_dir / "New.pretty" / "OTHER.kicad_mod",
                                                       .content = "(footprint \"OTHER\")",
                                                       .allow_missing = true,
                                                       .owner = other}},
                                       ok);
    CHECK_FALSE(wrong_owner.has_value());

    // 保护根：即使 owner 正确也不能写
    {
        auto session = db->session();
        auto groups = storage::ComponentLibraryRepository(session).find_all();
        REQUIRE(groups.has_value());
        for (auto& group : *groups)
        {
            if (group.id != owner) continue;
            group.is_protected = true;
            REQUIRE(storage::ComponentLibraryRepository(session).update(group).has_value());
        }
    }
    auto protected_result = mutations.apply(
        {io::FileChange{.path = root_dir / "New.pretty" / "AGAIN.kicad_mod",
                        .content = "(footprint \"AGAIN\")",
                        .allow_missing = true,
                        .owner = owner}},
        ok);
    CHECK_FALSE(protected_result.has_value());
    CHECK_FALSE(fs::exists(root_dir / "New.pretty" / "AGAIN.kicad_mod"));
}

// ------------------------------------------------------------
// FIX03-F：旧参数 (库名, 封装名) 只有在唯一匹配时才是身份
// 同名多来源必须报错，明确给第二个 UUID 才成功。
// ------------------------------------------------------------
TEST_CASE_FIXTURE(LibraryFixture, "FIX03 legacy footprint references resolve only when unique")
{
    auto only = footprint("ONLY");
    auto dup_a = footprint("DUP");
    auto dup_b = footprint("DUP");  // 同一个 .pretty、同一个名字，两个 UUID
    REQUIRE(dup_a.id() != dup_b.id());

    {
        auto session = db->session();
        storage::FootprintRepository footprints(session);
        auto unique = footprints.resolve_legacy_reference("Pkg", "ONLY");
        REQUIRE(unique.has_value());
        CHECK(unique->id() == only.id());

        // 唯一旧参数（只给名字、不给库名）仍然成功
        auto by_name_only = footprints.resolve_legacy_reference("", "ONLY");
        REQUIRE(by_name_only.has_value());
        CHECK(by_name_only->id() == only.id());

        // 同名多来源：ambiguous，绝不静默取第一个
        auto ambiguous = footprints.resolve_legacy_reference("Pkg", "DUP");
        CHECK_FALSE(ambiguous.has_value());
        CHECK(ambiguous.error().kind() == util::Error::Kind::ValidationError);

        // 0 项：NotFound
        auto missing = footprints.resolve_legacy_reference("Pkg", "NOPE");
        CHECK_FALSE(missing.has_value());
        CHECK(missing.error().kind() == util::Error::Kind::NotFound);

        // 明确给第二个 UUID：能取到，且与第一个可区分
        auto second = footprints.find_by_id(dup_b.id());
        REQUIRE(second.has_value());
        CHECK(second->id() == dup_b.id());
        CHECK(second->id() != dup_a.id());
    }
}

// ------------------------------------------------------------
// FIX03-G：精确已登记来源也要过真实 owner 的锁与 root
// 「source_key 命中就放行」会让锁定的组件库、空 root、归属失效或已经把文件
// 移出 root 的来源继续可写。这里走真实的删除符号路径（调用方不给 owner）。
// ------------------------------------------------------------
TEST_CASE_FIXTURE(LibraryFixture, "FIX03 delete_symbol re-checks the registered owner lock and root")
{
    auto base = temp.path() / "fix03g";
    services::LibraryService libraries(db.get(), &matching_store);

    // 正常：owner 存在、未锁定、root 真的包含这个文件 → 允许删除
    {
        auto dir = base / "ok" / "symbols";
        auto file = dir / "Ok.kicad_sym";
        write(file, audit_symbol_file_text("OWNED"));
        auto owner = audit_make_group(*db, "OkGroup", dir, base / "ok" / "footprints");
        auto symbol_id = audit_register_symbol_in(*db, file, owner, "OWNED");

        auto removed = libraries.delete_symbol(symbol_id);
        if (!removed)
            MESSAGE("normal delete failed: ", removed.error().format_message());
        REQUIRE(removed.has_value());
        CHECK(read(file).find("OWNED") == std::string::npos);
    }

    // 锁定的 owner + 空 root：精确登记也不能绕过硬锁
    {
        auto dir = base / "locked" / "symbols";
        auto file = dir / "Locked.kicad_sym";
        write(file, audit_symbol_file_text("OWNED"));
        auto owner = audit_make_group(*db, "LockedGroup", "", "", true);
        auto symbol_id = audit_register_symbol_in(*db, file, owner, "OWNED");
        std::string before = read(file);

        auto removed = libraries.delete_symbol(symbol_id);
        CHECK_FALSE(removed.has_value());
        CHECK(read(file) == before);  // 文件不能动
        auto session = db->session();
        CHECK(storage::SymbolRepository(session).find_by_id(symbol_id).has_value());
    }

    // 非空 root，但文件被移出了 root（归属还在，位置不再成立）
    {
        auto dir = base / "moved" / "symbols";
        auto file = dir / "Moved.kicad_sym";
        write(file, audit_symbol_file_text("OWNED"));
        auto owner = audit_make_group(*db, "MovedGroup", base / "moved" / "elsewhere", "");
        auto symbol_id = audit_register_symbol_in(*db, file, owner, "OWNED");
        std::string before = read(file);

        auto removed = libraries.delete_symbol(symbol_id);
        CHECK_FALSE(removed.has_value());
        CHECK(read(file) == before);
        auto session = db->session();
        CHECK(storage::SymbolRepository(session).find_by_id(symbol_id).has_value());
    }

    // 归属失效：行上记的组件库已经不存在（旧库/外部工具留下的孤儿归属）
    {
        auto dir = base / "stale" / "symbols";
        auto file = dir / "Stale.kicad_sym";
        write(file, audit_symbol_file_text("OWNED"));
        // 外键会把不存在的归属挡在建表这一步：按旧库的样子直接写行
        REQUIRE(db->execute("PRAGMA foreign_keys=OFF").has_value());
        REQUIRE(db->execute("INSERT INTO libraries(id,name,file_path,component_library_id,source_key) "
                            "VALUES('fix03g-stale','Stale','" +
                            file.string() + "','fix03g-ghost','" + storage::source_key(file) + "')")
                    .has_value());
        REQUIRE(db->execute("PRAGMA foreign_keys=ON").has_value());
        std::string symbol_id;
        {
            auto session = db->session();
            core::Symbol sym;
            sym.set_name("OWNED");
            sym.set_library_id("fix03g-stale");
            auto inserted = storage::SymbolRepository(session).insert(sym);
            REQUIRE(inserted.has_value());
            symbol_id = inserted->id();
        }
        std::string before = read(file);

        auto removed = libraries.delete_symbol(symbol_id);
        CHECK_FALSE(removed.has_value());
        CHECK(read(file) == before);
    }
}

// ------------------------------------------------------------
// FIX03-O：已登记库行上的 owner 必须自证，不能因为「登记归属为空」放行
// 旧行（component_library_id 为空）配上任意 ghost owner 曾被无条件放行；
// 真实未锁 owner 但没配 root 时，已登记的精确文件又曾被误拒。
// 精确登记是「已存在来源」的兼容依据，不是「同目录新文件」的通行证。
// ------------------------------------------------------------
TEST_CASE_FIXTURE(LibraryFixture, "FIX03 registered library ownership must be proven by the caller owner")
{
    auto base = temp.path() / "fix03o";
    io::SourceMutationService mutations(*db);
    auto ok = [](storage::DbSession&) -> util::Result<void> { return {}; };

    // --- 旧登记行没有归属：显式 ghost owner 不能冒充归属 ---
    auto legacy_dir = base / "legacy" / "symbols";
    auto legacy_file = legacy_dir / "Legacy.kicad_sym";
    write(legacy_file, audit_symbol_file_text("LEGACY"));
    {
        auto session = db->session();
        core::LibraryMeta meta;
        meta.name = "LegacyNoOwner";
        meta.file_path = legacy_file;  // component_library_id 故意留空
        auto inserted = storage::LibraryRepository(session).insert(meta);
        REQUIRE(inserted.has_value());
        CHECK(inserted->component_library_id.empty());
    }
    std::string legacy_before = read(legacy_file);
    auto ghost = mutations.apply({io::FileChange{.path = legacy_file,
                                                 .content = audit_symbol_file_text("GHOST"),
                                                 .owner = "fix03o-ghost-owner"}},
                                 ok);
    CHECK_FALSE(ghost.has_value());
    CHECK(read(legacy_file) == legacy_before);

    // 省略 owner 时：已登记的这个精确文件仍然兼容（旧来源不倒退）
    REQUIRE(mutations.apply({io::FileChange{.path = legacy_file,
                                            .content = audit_symbol_file_text("COMPAT")}},
                            ok)
                .has_value());
    CHECK(read(legacy_file).find("COMPAT") != std::string::npos);

    // 同目录里未登记的新文件不能搭这趟车
    auto legacy_new = legacy_dir / "New.kicad_sym";
    auto unregistered = mutations.apply({io::FileChange{.path = legacy_new,
                                                        .content = audit_symbol_file_text("NEW"),
                                                        .allow_missing = true}},
                                        ok);
    CHECK_FALSE(unregistered.has_value());
    CHECK_FALSE(fs::exists(legacy_new));

    // --- 真实 owner、未锁定，但没配 root：已登记的精确文件要兼容 ---
    auto owned_dir = base / "owned" / "symbols";
    auto owned_file = owned_dir / "Owned.kicad_sym";
    write(owned_file, audit_symbol_file_text("OWNED"));
    auto owner = audit_make_group(*db, "NoRootGroup", "", "");  // 存在、未锁定、无 root
    {
        auto session = db->session();
        core::LibraryMeta meta;
        meta.name = "OwnedNoRoot";
        meta.file_path = owned_file;
        meta.component_library_id = owner;
        REQUIRE(storage::LibraryRepository(session).insert(meta).has_value());
    }
    auto refreshed = mutations.apply({io::FileChange{.path = owned_file,
                                                     .content = audit_symbol_file_text("REFRESHED"),
                                                     .owner = owner}},
                                     ok);
    if (!refreshed)
        MESSAGE("registered exact file with a rootless owner was rejected: ",
                refreshed.error().format_message());
    CHECK(refreshed.has_value());
    CHECK(read(owned_file).find("REFRESHED") != std::string::npos);

    // 同一目录的新文件仍然必须落在某个可写 root 里：没有 root 就不能写
    auto owned_new = owned_dir / "New.kicad_sym";
    auto new_result = mutations.apply({io::FileChange{.path = owned_new,
                                                      .content = audit_symbol_file_text("NEW"),
                                                      .allow_missing = true,
                                                      .owner = owner}},
                                      ok);
    CHECK_FALSE(new_result.has_value());
    CHECK_FALSE(fs::exists(owned_new));

    // --- 锁定的 owner 即使登记精确、root 为空也不能绕过硬锁 ---
    auto locked_dir = base / "locked" / "symbols";
    auto locked_file = locked_dir / "Locked.kicad_sym";
    write(locked_file, audit_symbol_file_text("LOCKED"));
    auto locked_owner = audit_make_group(*db, "LockedNoRoot", "", "", true);
    {
        auto session = db->session();
        core::LibraryMeta meta;
        meta.name = "LockedNoRoot";
        meta.file_path = locked_file;
        meta.component_library_id = locked_owner;
        REQUIRE(storage::LibraryRepository(session).insert(meta).has_value());
    }
    std::string locked_before = read(locked_file);
    auto locked_result = mutations.apply({io::FileChange{.path = locked_file,
                                                         .content = audit_symbol_file_text("HACKED"),
                                                         .owner = locked_owner}},
                                         ok);
    CHECK_FALSE(locked_result.has_value());
    CHECK(read(locked_file) == locked_before);
}

// ------------------------------------------------------------
// FIX03-H：新文件的种类决定它该落在哪个 root
// 未登记的 .kicad_mod 不能借符号 root 混进去，.kicad_sym 也不能借封装 root；
// 精确登记的封装不接受调用方伪 owner 假冒归属。
// ------------------------------------------------------------
TEST_CASE_FIXTURE(LibraryFixture, "FIX03 new source files match their own root kind and owner")
{
    auto base = temp.path() / "fix03h";
    auto sym_dir = base / "symbols";
    auto fp_dir = base / "footprints";
    auto target = sym_dir / "Kind.kicad_sym";
    write(target, audit_symbol_file_text("KEEP"));
    auto owner = audit_make_group(*db, "KindGroup", sym_dir, fp_dir);
    auto other = audit_make_group(*db, "OtherGroup", base / "other" / "symbols",
                                  base / "other" / "footprints");

    io::SourceMutationService mutations(*db);
    auto ok = [](storage::DbSession&) -> util::Result<void> { return {}; };

    // 对应种类：新封装进封装 root 可以
    auto good = fp_dir / "Good.pretty" / "GOOD.kicad_mod";
    REQUIRE(mutations.apply({io::FileChange{.path = good,
                                            .content = "(footprint \"GOOD\")",
                                            .allow_missing = true,
                                            .owner = owner}},
                            ok)
                .has_value());
    CHECK(read(good) == "(footprint \"GOOD\")");

    // .kicad_mod 落进符号 root：拒绝
    auto mod_in_sym = sym_dir / "Trap.kicad_mod";
    auto mod_result = mutations.apply({io::FileChange{.path = mod_in_sym,
                                                      .content = "(footprint \"T\")",
                                                      .allow_missing = true,
                                                      .owner = owner}},
                                      ok);
    CHECK_FALSE(mod_result.has_value());
    CHECK_FALSE(fs::exists(mod_in_sym));

    // .kicad_sym 落进封装 root：拒绝
    auto sym_in_fp = fp_dir / "Trap.kicad_sym";
    auto sym_result = mutations.apply({io::FileChange{.path = sym_in_fp,
                                                      .content = audit_symbol_file_text("T"),
                                                      .allow_missing = true,
                                                      .owner = owner}},
                                      ok);
    CHECK_FALSE(sym_result.has_value());
    CHECK_FALSE(fs::exists(sym_in_fp));

    // 精确登记的封装：伪 owner（另一个组件库）不能假冒归属
    {
        auto session = db->session();
        core::Footprint fp;
        fp.set_name("GOOD");
        fp.set_library_path(good.string());
        fp.set_source_key(storage::existing_source_key(good));
        REQUIRE_FALSE(fp.source_key().empty());
        REQUIRE(storage::FootprintRepository(session).insert(fp).has_value());
    }
    std::string before = read(good);
    auto fake_owner = mutations.apply({io::FileChange{.path = good,
                                                      .content = "(footprint \"GOOD\" (layer \"F.Cu\"))",
                                                      .owner = other}},
                                      ok);
    CHECK_FALSE(fake_owner.has_value());
    CHECK(read(good) == before);

    // 省略 owner：唯一 root 归属时兼容
    auto no_owner = mutations.apply(
        {io::FileChange{.path = good, .content = "(footprint \"GOOD\" (layer \"F.Cu\"))"}}, ok);
    REQUIRE(no_owner.has_value());
    CHECK(read(good).find("F.Cu") != std::string::npos);
}

// ------------------------------------------------------------
// FIX03-L：expected_missing 是「必须不存在」的强断言
// 只写 allow_missing 时，空摘要（= 不校验）会把取锁前别人新建的同名文件
// 当成可覆盖的新文件；断言 expected_missing 的调用方必须拿到冲突。
// ------------------------------------------------------------
TEST_CASE_FIXTURE(LibraryFixture, "FIX03 expected_missing refuses a target created after the read")
{
    auto base = temp.path() / "fix03l";
    auto sym_dir = base / "symbols";
    auto fp_dir = base / "footprints";
    auto owner = audit_make_group(*db, "MissingGroup", sym_dir, fp_dir);

    io::SourceMutationService mutations(*db);
    auto ok = [](storage::DbSession&) -> util::Result<void> { return {}; };

    // 目标确实不在：断言 expected_missing 的新建照常成功
    auto fresh = sym_dir / "Fresh.kicad_sym";
    REQUIRE(mutations.apply({io::FileChange{.path = fresh,
                                            .content = audit_symbol_file_text("FRESH"),
                                            .allow_missing = true,
                                            .expected_missing = true,
                                            .owner = owner}},
                            ok)
                .has_value());
    CHECK(read(fresh).find("FRESH") != std::string::npos);

    // 目标已被（本操作之外的）内容占住：必须报冲突，且一个字节都不能改
    auto taken = sym_dir / "Taken.kicad_sym";
    write(taken, audit_symbol_file_text("THEIRS"));
    std::string before = read(taken);
    auto refused = mutations.apply({io::FileChange{.path = taken,
                                                   .content = audit_symbol_file_text("MINE"),
                                                   .allow_missing = true,
                                                   .expected_missing = true,
                                                   .owner = owner}},
                                   ok);
    CHECK_FALSE(refused.has_value());
    CHECK(read(taken) == before);

    // 旧语义不受影响：只给 allow_missing + 摘要，存在即按摘要覆盖
    auto legacy = mutations.apply({io::FileChange{.path = taken,
                                                  .content = audit_symbol_file_text("MINE"),
                                                  .expected_digest = io::content_digest(before),
                                                  .allow_missing = true,
                                                  .owner = owner}},
                                  ok);
    REQUIRE(legacy.has_value());
    CHECK(read(taken).find("MINE") != std::string::npos);
}

// ------------------------------------------------------------
// FIX03-I：no-op 的边界是「最终宿主输出还在」
// 同库无关符号被外部改写不影响本源；目标符号 / 新封装被外部改写或删除则必须重跑。
// ------------------------------------------------------------
TEST_CASE_FIXTURE(LibraryFixture, "FIX03 staged no-op requires the final host output to be intact")
{
    if (!audit_python_available())
    {
        WARN("python not available — staged import test skipped");
        return;
    }

    auto root = temp.path() / "userlib_fix03i";
    auto sym_dir = root / "symbols";
    auto fp_dir = root / "footprints";
    auto target = sym_dir / "Fix03i.kicad_sym";
    write(target, "(kicad_symbol_lib (version 20231120) (generator KiCad_Forge)\n"
                  "  (symbol \"EXISTING\" (property \"Reference\" \"U\"))\n)\n");
    auto library_id = audit_register_user_library(*db, target, sym_dir, fp_dir);

    auto scan = temp.path() / "plugins_fix03i";
    write(scan / "v1" / "manifest.json", FIX03_META_V1_MANIFEST);
    write(scan / "v1" / "plugin.py", fix03_meta_plugin("FIX03-V1", "MPN-V1"));
    plugin::PluginManager manager({scan});
    manager.discover();

    api::StagedImporter importer(*db, manager, &matching_store);
    api::StagedImporter::Request request;
    request.plugin_id = "fix03.meta1";
    request.external_id = "C706";
    request.target_library_id = library_id;
    request.footprint_mode = "new";

    auto first = importer.run(request);
    if (!first)
        MESSAGE("first import failed: ", first.error().format_message());
    REQUIRE(first.has_value());
    std::string symbol_id = first->value("symbol_id", std::string(""));
    std::string footprint_id = first->value("footprint_id", std::string(""));
    REQUIRE_FALSE(symbol_id.empty());
    REQUIRE_FALSE(footprint_id.empty());
    auto fp_path = fp_dir / "Fix03i.pretty" / "FIX03_FP.kicad_mod";
    REQUIRE(fs::exists(fp_path));

    // 1) 同库无关符号被外部改写：本源内容没动 → 仍应 no-op，且不能覆盖别人的改动
    {
        std::string text = read(target);
        auto close = text.find_last_of(')');
        REQUIRE(close != std::string::npos);
        text.insert(close, "  (symbol \"UNRELATED\" (property \"Reference\" \"R\"))\n");
        write(target, text);
    }
    auto still = importer.run(request);
    if (!still)
        MESSAGE("unrelated-edit import failed: ", still.error().format_message());
    REQUIRE(still.has_value());
    CHECK(still->value("noop", false));
    CHECK(read(target).find("UNRELATED") != std::string::npos);
    CHECK(still->value("symbol_id", std::string("")) == symbol_id);
    CHECK(still->value("footprint_id", std::string("")) == footprint_id);

    // 2) 目标符号被外部改写：不能误判 no-op，重跑后恢复成宿主输出
    {
        std::string text = read(target);
        auto at = text.find("FIX03-V1");
        REQUIRE(at != std::string::npos);
        text.replace(at, std::string("FIX03-V1").size(), "TAMPERED-1");
        write(target, text);
    }
    auto restored = importer.run(request);
    if (!restored)
        MESSAGE("restore import failed: ", restored.error().format_message());
    REQUIRE(restored.has_value());
    CHECK_FALSE(restored->value("noop", false));
    CHECK(read(target).find("TAMPERED-1") == std::string::npos);
    CHECK(read(target).find("FIX03-V1") != std::string::npos);
    CHECK(restored->value("symbol_id", std::string("")) == symbol_id);

    // 3) 新封装文件被外部删除：不能 no-op，重跑后重新落盘并复用 UUID
    fs::remove(fp_path);
    auto remade = importer.run(request);
    if (!remade)
        MESSAGE("re-create footprint failed: ", remade.error().format_message());
    REQUIRE(remade.has_value());
    CHECK_FALSE(remade->value("noop", false));
    CHECK(fs::exists(fp_path));
    CHECK(remade->value("footprint_id", std::string("")) == footprint_id);

    // 4) 新封装被外部改写：不能 no-op，重跑后内容回到宿主输出
    write(fp_path, "(footprint \"FIX03_FP\" (layer \"F.Cu\"))\n");
    auto refixed = importer.run(request);
    if (!refixed)
        MESSAGE("re-fix footprint failed: ", refixed.error().format_message());
    REQUIRE(refixed.has_value());
    CHECK_FALSE(refixed->value("noop", false));
    CHECK(read(fp_path).find("(pad ") != std::string::npos);
    CHECK(refixed->value("footprint_id", std::string("")) == footprint_id);
}

// ------------------------------------------------------------
// FIX03-J：清单里的封装名必须等于文件根节点名；符号缺 Footprint 属性时宿主
// 必须安全补上（文件里没有引用、数据库里却有绑定 = 数据不一致）
// ------------------------------------------------------------
TEST_CASE_FIXTURE(LibraryFixture, "FIX03 staged footprint name must match its file root name")
{
    if (!audit_python_available())
    {
        WARN("python not available — staged import test skipped");
        return;
    }

    auto root = temp.path() / "userlib_fix03j";
    auto sym_dir = root / "symbols";
    auto fp_dir = root / "footprints";
    auto target = sym_dir / "Fix03j.kicad_sym";
    write(target, audit_symbol_file_text("EXISTING"));
    auto library_id = audit_register_user_library(*db, target, sym_dir, fp_dir);
    std::string before = read(target);
    int symbols_before = count_rows(*db, "symbols");

    auto scan = temp.path() / "plugins_fix03j";
    write(scan / "mismatch" / "manifest.json", audit_stub_manifest("fix03j.mismatch"));
    write(scan / "mismatch" / "plugin.py", fix03_strict_plugin("MANIFEST_NAME", "ROOT_NAME", true));
    write(scan / "consistent" / "manifest.json", audit_stub_manifest("fix03j.consistent"));
    write(scan / "consistent" / "plugin.py", fix03_strict_plugin("ROOT_NAME", "ROOT_NAME", false));
    plugin::PluginManager manager({scan});
    manager.discover();

    api::StagedImporter importer(*db, manager, &matching_store);
    api::StagedImporter::Request request;
    request.plugin_id = "fix03j.mismatch";
    request.external_id = "C707";
    request.target_library_id = library_id;
    request.footprint_mode = "new";
    request.operation_id = "fix03j-mismatch";

    auto mismatched = importer.run(request);
    if (mismatched)
        MESSAGE("mismatched footprint name was accepted: ", mismatched->dump());
    CHECK_FALSE(mismatched.has_value());
    if (!mismatched)
        CHECK(mismatched.error().kind() == util::Error::Kind::ValidationError);
    // 零持久副作用
    CHECK(read(target) == before);
    CHECK(count_rows(*db, "symbols") == symbols_before);
    CHECK_FALSE(fs::exists(fp_dir / "Fix03j.pretty" / "MANIFEST_NAME.kicad_mod"));
    CHECK_FALSE(fs::exists(fp_dir / "Fix03j.pretty" / "ROOT_NAME.kicad_mod"));

    // 名字对得上、但符号里没有 Footprint 属性：宿主按同一份产物安全补上
    request.plugin_id = "fix03j.consistent";
    request.operation_id = "fix03j-consistent";
    auto added = importer.run(request);
    if (!added)
        MESSAGE("footprint property insertion failed: ", added.error().format_message());
    REQUIRE(added.has_value());
    CHECK(added->value("footprint_reference", std::string("")) == "Fix03j:ROOT_NAME");

    // 文件与数据库说的是同一件事
    CHECK(read(target).find("\"Fix03j:ROOT_NAME\"") != std::string::npos);
    auto written = parser::SymbolLibParser::parse(target);
    REQUIRE(written.has_value());
    {
        auto session = db->session();
        auto sym = storage::SymbolRepository(session).find_by_id(
            added->value("symbol_id", std::string("")));
        REQUIRE(sym.has_value());
        CHECK(sym->footprint() == "Fix03j:ROOT_NAME");
    }
    bool found = false;
    for (const auto& item : written->items)
        if (item.name() == "FIX03_STRICT")
        {
            found = true;
            CHECK(item.footprint() == "Fix03j:ROOT_NAME");
        }
    CHECK(found);
}

// ------------------------------------------------------------
// FIX03-K：产物里显式给出的 KF/Pre 必须复制到行专用字段；
// 没有 incoming KF 时保留数据库的自动 hash 语义，但绝不往文件里强塞新 KF。
// ------------------------------------------------------------
TEST_CASE_FIXTURE(LibraryFixture, "FIX03 staged import copies explicit KF ids without inventing new ones")
{
    if (!audit_python_available())
    {
        WARN("python not available — staged import test skipped");
        return;
    }

    auto root = temp.path() / "userlib_fix03k";
    auto sym_dir = root / "symbols";
    auto fp_dir = root / "footprints";
    auto target = sym_dir / "Fix03k.kicad_sym";
    write(target, audit_symbol_file_text("EXISTING"));
    auto library_id = audit_register_user_library(*db, target, sym_dir, fp_dir);

    auto scan = temp.path() / "plugins_fix03k";
    write(scan / "explicit" / "manifest.json", FIX03_META_V1_MANIFEST);
    write(scan / "explicit" / "plugin.py", fix03_kf_plugin(true));
    write(scan / "plain" / "manifest.json", FIX03_META_V2_MANIFEST);
    write(scan / "plain" / "plugin.py", fix03_kf_plugin(false));
    plugin::PluginManager manager({scan});
    manager.discover();

    api::StagedImporter importer(*db, manager, &matching_store);
    api::StagedImporter::Request request;
    request.plugin_id = "fix03.meta1";
    request.external_id = "C708";
    request.target_library_id = library_id;
    request.footprint_mode = "new";
    request.operation_id = "fix03k-explicit";

    auto explicit_kf = importer.run(request);
    if (!explicit_kf)
        MESSAGE("explicit KF import failed: ", explicit_kf.error().format_message());
    REQUIRE(explicit_kf.has_value());
    std::string symbol_id = explicit_kf->value("symbol_id", std::string(""));
    {
        auto session = db->session();
        auto sym = storage::SymbolRepository(session).find_by_id(symbol_id);
        REQUIRE(sym.has_value());
        CHECK(sym->Kicad_Forge_ID() == "KF-EXPLICIT-1");
        CHECK(sym->Pre_Kicad_Forge_ID() == "KF-EXPLICIT-0");
    }
    {
        auto written = parser::SymbolLibParser::parse(target);
        REQUIRE(written.has_value());
        const core::Symbol* node = nullptr;
        for (const auto& item : written->items)
            if (item.name() == "FIX03_KF")
                node = &item;
        REQUIRE(node != nullptr);
        CHECK(node->Kicad_Forge_ID() == "KF-EXPLICIT-1");       // 源文件与 DB 一致
        CHECK(node->Pre_Kicad_Forge_ID() == "KF-EXPLICIT-0");
    }

    // 同一个来源重跑（新的操作 ID）：最终输出一致 = no-op，KF 不漂移
    api::StagedImporter::Request repeat = request;
    repeat.operation_id = "fix03k-explicit-2";
    auto again = importer.run(repeat);
    if (!again)
        MESSAGE("repeat KF import failed: ", again.error().format_message());
    REQUIRE(again.has_value());
    CHECK(again->value("noop", false));
    CHECK(again->value("operation_id", std::string("")) == "fix03k-explicit-2");
    CHECK(again->value("symbol_id", std::string("")) == symbol_id);

    // 另一个来源的产物里没有 KF：数据库仍按自动 hash 语义给出非空 ID，
    // 但宿主不往文件里写它 —— 文件里没有 Kicad_Forge_ID 属性
    auto plain_target = sym_dir / "Fix03kPlain.kicad_sym";
    write(plain_target, audit_symbol_file_text("EXISTING"));
    auto plain_library = audit_register_user_library(*db, plain_target, sym_dir, fp_dir);
    api::StagedImporter::Request plain = request;
    plain.plugin_id = "fix03.meta2";
    plain.external_id = "C709";
    plain.target_library_id = plain_library;
    plain.operation_id = "fix03k-plain";
    auto no_kf = importer.run(plain);
    if (!no_kf)
        MESSAGE("plain import failed: ", no_kf.error().format_message());
    REQUIRE(no_kf.has_value());
    {
        auto session = db->session();
        auto sym = storage::SymbolRepository(session).find_by_id(
            no_kf->value("symbol_id", std::string("")));
        REQUIRE(sym.has_value());
        CHECK_FALSE(sym->Kicad_Forge_ID().empty());  // 自动 hash 语义保留
    }
    CHECK(read(plain_target).find("Kicad_Forge_ID") == std::string::npos);
}

// ------------------------------------------------------------
// FIX03-L：来源映射查询失败必须报错，不能当成「查不到」继续写
// 用 SQLite authorizer 拒掉 import_sources 的读：run 必须失败，文件/数据库不动。
// ------------------------------------------------------------

TEST_CASE_FIXTURE(LibraryFixture, "FIX03 a failed source lookup aborts the staged import")
{
    if (!audit_python_available())
    {
        WARN("python not available — staged import test skipped");
        return;
    }

    auto root = temp.path() / "userlib_fix03l";
    auto sym_dir = root / "symbols";
    auto fp_dir = root / "footprints";
    auto target = sym_dir / "Fix03l.kicad_sym";
    write(target, audit_symbol_file_text("EXISTING"));
    auto library_id = audit_register_user_library(*db, target, sym_dir, fp_dir);
    std::string before = read(target);
    int symbols_before = count_rows(*db, "symbols");

    auto scan = temp.path() / "plugins_fix03l";
    write(scan / "v1" / "manifest.json", FIX03_META_V1_MANIFEST);
    write(scan / "v1" / "plugin.py", fix03_meta_plugin("FIX03-V1", "MPN-V1"));
    plugin::PluginManager manager({scan});
    manager.discover();

    api::StagedImporter importer(*db, manager, &matching_store);
    api::StagedImporter::Request request;
    request.plugin_id = "fix03.meta1";
    request.external_id = "C710";
    request.target_library_id = library_id;
    request.footprint_mode = "new";
    request.operation_id = "fix03l-denied";

    {
        auto session = db->session();
        REQUIRE(sqlite3_set_authorizer(session.handle(), deny_import_sources_read, nullptr) ==
                SQLITE_OK);
    }
    auto result = importer.run(request);
    {
        auto session = db->session();
        sqlite3_set_authorizer(session.handle(), nullptr, nullptr);
    }
    if (result)
        MESSAGE("denied source lookup still imported: ", result->dump());
    CHECK_FALSE(result.has_value());

    // 零持久副作用：文件、符号行、来源映射、操作记录、封装产物都没动
    CHECK(read(target) == before);
    CHECK(count_rows(*db, "symbols") == symbols_before);
    CHECK(count_rows(*db, "import_sources") == 0);
    CHECK(count_rows(*db, "import_operations") == 0);
    CHECK(count_rows(*db, "file_mutations") == 0);
    CHECK_FALSE(fs::exists(fp_dir / "Fix03l.pretty"));
}

// ------------------------------------------------------------
// FIX03-M：Windows 保留设备名按第一个点之前的主干判定
// 名字只出现在清单里，夹具不会在磁盘上创建真实设备名。
// ------------------------------------------------------------
TEST_CASE_FIXTURE(LibraryFixture, "FIX03 reserved device names in the manifest are rejected")
{
    if (!audit_python_available())
    {
        WARN("python not available — staged import test skipped");
        return;
    }

    auto root = temp.path() / "userlib_fix03m";
    auto sym_dir = root / "symbols";
    auto fp_dir = root / "footprints";
    auto target = sym_dir / "Fix03m.kicad_sym";
    write(target, audit_symbol_file_text("EXISTING"));
    auto library_id = audit_register_user_library(*db, target, sym_dir, fp_dir);
    std::string before = read(target);
    int symbols_before = count_rows(*db, "symbols");

    auto scan = temp.path() / "plugins_fix03m";
    const std::vector<std::string> names = {"CON.foo", "NUL.txt", "com1.kicad_mod"};
    for (std::size_t index = 0; index < names.size(); ++index)
    {
        auto id = "fix03m." + std::to_string(index);
        auto dir = scan / ("v" + std::to_string(index));
        write(dir / "manifest.json", audit_stub_manifest(id));
        write(dir / "plugin.py", fix03_strict_plugin(names[index], "ROOT_NAME", true));
    }
    plugin::PluginManager manager({scan});
    manager.discover();

    api::StagedImporter importer(*db, manager, &matching_store);
    for (std::size_t index = 0; index < names.size(); ++index)
    {
        api::StagedImporter::Request request;
        request.plugin_id = "fix03m." + std::to_string(index);
        request.external_id = "C711";
        request.target_library_id = library_id;
        request.footprint_mode = "new";
        request.operation_id = "fix03m-" + std::to_string(index);
        auto result = importer.run(request);
        if (result)
            MESSAGE("reserved name accepted: ", names[index], " -> ", result->dump());
        CHECK_FALSE(result.has_value());
        if (!result)
            CHECK(result.error().kind() == util::Error::Kind::ValidationError);
    }
    // 零持久副作用：清单里的名字从不参与磁盘路径
    CHECK(read(target) == before);
    CHECK(count_rows(*db, "symbols") == symbols_before);
    CHECK_FALSE(fs::exists(fp_dir / "Fix03m.pretty"));
}

// ============================================================
// FIX04 —— 类型修改的持久化：失败不能假成功
// 约束同 LOCAL_AUDIT：只用 fixture 的临时目录与临时数据库；
// 单例注册表在本段内显式绑到临时配置文件，并在用例结束时（RegistrySnapshot）
// 连定义带持久化路径一起还原，不触碰真实用户数据目录。
// ============================================================
#include "interface/api/type_mutation.h"

#include <atomic>


TEST_CASE_FIXTURE(LibraryFixture, "Legacy package types survive ordinary symbol and footprint edits")
{
    const auto sym = symbol();
    auto session = db->session();
    storage::SymbolRepository symbols(session);
    auto row = symbols.find_by_id(sym.id());
    REQUIRE(row.has_value());
    row->package_type_id = "legacy:through-hole";
    REQUIRE(symbols.update(*row).has_value());
    row = symbols.find_by_id(sym.id());
    REQUIRE(row.has_value());
    CHECK(row->package_type_id == "legacy:through-hole");
    row->set_description("Edited symbol");
    REQUIRE(symbols.update(*row).has_value());
    CHECK(symbols.find_by_id(sym.id())->package_type_id == "legacy:through-hole");

    storage::FootprintRepository footprints(session);
    core::Footprint footprint;
    footprint.set_name("ExistingPackage");
    footprint.package_type_id = "legacy:smd";
    auto inserted = footprints.insert(footprint);
    REQUIRE(inserted.has_value());
    auto saved = footprints.find_by_id(inserted->id());
    REQUIRE(saved.has_value());
    CHECK(saved->package_type_id == "legacy:smd");
    saved->set_description("Edited footprint");
    REQUIRE(footprints.update(*saved).has_value());
    CHECK(footprints.find_by_id(saved->id())->package_type_id == "legacy:smd");
}

TEST_CASE_FIXTURE(LibraryFixture, "FIX04 a blocked type file write fails without touching memory or the file")
{
    RegistrySnapshot restore;
    auto& reg = core::TypeRegistry::instance();
    auto comp = temp.path() / "fix04_fault_comp.json";
    write(comp, R"({"types":[{"id":"CompKeep","name":"CompKeep","icon":"c","color":"#111"}]})");
    REQUIRE(reg.load_component_types(comp.string()));

    std::string comp_bytes = read(comp);
    std::string comp_json = fix04_types_json(reg.component_types());

    SUBCASE("the temp file path is occupied")
    {
        fs::create_directories(comp.string() + ".tmp");
    }
    SUBCASE("the target path is a directory")
    {
        auto blocked = temp.path() / "fix04_blocked_dir";
        fs::create_directories(blocked);
        reg.bind_component_types_path(blocked.string());
    }

    // 故障态：三种持久化变更都要报错，且内存与磁盘一个字节都不动
    core::TypeEntry new_comp;
    new_comp.name = "FaultComp";
    core::TypePatch rename_comp;
    rename_comp.name = "CompRenamed";

    CHECK_FALSE(reg.add_component_type_persistent(new_comp).has_value());
    CHECK_FALSE(reg.update_component_type_persistent("CompKeep", rename_comp).has_value());
    CHECK_FALSE(reg.remove_component_type_persistent("CompKeep").has_value());

    CHECK(fix04_types_json(reg.component_types()) == comp_json);
    CHECK(read(comp) == comp_bytes);
    // 索引与定义一致：失败后没有半新半旧的 map
    CHECK(reg.find_component("CompKeep").has_value());
    CHECK_FALSE(reg.find_component("FaultComp").has_value());
    CHECK_FALSE(reg.find_component("CompRenamed").has_value());
    CHECK_FALSE(reg.component_by_name("CompRenamed").has_value());
    CHECK(reg.component_by_name("CompKeep").has_value());

    // 解除故障：同样的操作必须成功并真的落盘
    if (fs::exists(comp.string() + ".tmp"))
    {
        fs::remove_all(comp.string() + ".tmp");
    }
    reg.bind_component_types_path(comp.string());

    auto added_comp = reg.add_component_type_persistent(new_comp);
    REQUIRE(added_comp.has_value());
    REQUIRE(reg.update_component_type_persistent("CompKeep", rename_comp).has_value());
    REQUIRE(reg.remove_component_type_persistent(*added_comp).has_value());

    CHECK(read(comp) != comp_bytes);
    std::string expected_comp = fix04_types_json(reg.component_types());

    // 重启等价：换掉内存再从文件读回来，必须一致
    reg.load_component_types_json(R"({"types":[{"name":"Reset"}]})");
    REQUIRE(reg.load_component_types(comp.string()));
    CHECK(fix04_types_json(reg.component_types()) == expected_comp);
    auto renamed_comp = reg.find_component("CompKeep");
    REQUIRE(renamed_comp.has_value());
    CHECK(renamed_comp->name == "CompRenamed");
    CHECK(reg.component_by_name("CompRenamed").has_value());
    CHECK_FALSE(reg.component_by_name("CompKeep").has_value());
    CHECK_FALSE(reg.find_component("FaultComp").has_value());
}

TEST_CASE_FIXTURE(LibraryFixture, "FIX04 a type update distinguishes omitted fields from explicit empty")
{
    RegistrySnapshot restore;
    auto& reg = core::TypeRegistry::instance();
    auto path = temp.path() / "fix04_patch.json";
    write(path, R"({"types":[{"name":"Keep","icon":"*","color":"#fff"}]})");
    REQUIRE(reg.load_component_types(path.string()));

    // 只改名：图标/颜色必须原样保留（旧实现会一起清空）
    core::TypePatch rename;
    rename.name = "Renamed";
    REQUIRE(reg.update_component_type_persistent("Keep", rename).has_value());
    auto renamed = reg.find_component("Keep");  // ID 不变
    REQUIRE(renamed.has_value());
    CHECK(renamed->name == "Renamed");
    CHECK(renamed->icon == "*");
    CHECK(renamed->color == "#fff");
    CHECK(reg.component_by_name("Renamed").has_value());
    CHECK_FALSE(reg.component_by_name("Keep").has_value());

    // 显式空串 = 清空，且只清显式给出的那一个
    core::TypePatch clear_icon;
    clear_icon.icon = "";
    REQUIRE(reg.update_component_type_persistent("Keep", clear_icon).has_value());
    auto cleared = reg.find_component("Keep");
    REQUIRE(cleared.has_value());
    CHECK(cleared->icon.empty());
    CHECK(cleared->color == "#fff");
    // 磁盘与内存一致：icon 已清（字段省略），color 没被碰过（字段与原值都在）
    auto on_disk = nlohmann::json::parse(read(path));
    REQUIRE(on_disk.contains("types"));
    REQUIRE(on_disk["types"].size() == 1);
    CHECK_FALSE(on_disk["types"][0].contains("icon"));
    REQUIRE(on_disk["types"][0].contains("color"));
    CHECK(on_disk["types"][0]["color"] == "#fff");

    // 显式清空 color：字段与值都真的没了，重载后依然为空
    core::TypePatch clear_color;
    clear_color.color = "";
    REQUIRE(reg.update_component_type_persistent("Keep", clear_color).has_value());
    auto emptied = reg.find_component("Keep");
    REQUIRE(emptied.has_value());
    CHECK(emptied->icon.empty());
    CHECK(emptied->color.empty());
    auto emptied_disk = nlohmann::json::parse(read(path));
    REQUIRE(emptied_disk["types"].size() == 1);
    CHECK_FALSE(emptied_disk["types"][0].contains("color"));
    CHECK_FALSE(emptied_disk["types"][0].contains("icon"));
    REQUIRE(reg.load_component_types(path.string()));
    auto reloaded = reg.find_component("Keep");
    REQUIRE(reloaded.has_value());
    CHECK(reloaded->name == "Renamed");
    CHECK(reloaded->icon.empty());
    CHECK(reloaded->color.empty());
}

TEST_CASE_FIXTURE(LibraryFixture, "FIX04 concurrent persistent type mutations keep every change on disk")
{
    RegistrySnapshot restore;
    auto& reg = core::TypeRegistry::instance();
    const auto comp = temp.path() / "fix04_thread_comp.json";
    write(comp, R"({"types":[{"name":"CompBase"}]})");
    REQUIRE(reg.load_component_types(comp.string()));

    // RaceOne/RaceTwo 是 name；真实的 ID 由持久化入口生成（make_custom_id），
    // 断言必须用返回的 ID，不能拿名字当 ID 查
    bool first_ok = false;
    bool second_ok = false;
    std::string race_one_id;
    std::string race_two_id;
    fix04_run_together(
        [&]
        {
            core::TypeEntry entry;
            entry.name = "RaceOne";
            auto added = reg.add_component_type_persistent(entry);
            first_ok = added.has_value();
            if (added) race_one_id = *added;
        },
        [&]
        {
            core::TypeEntry entry;
            entry.name = "RaceTwo";
            auto added = reg.add_component_type_persistent(entry);
            second_ok = added.has_value();
            if (added) race_two_id = *added;
        });
    CHECK(first_ok);
    CHECK(second_ok);
    CHECK_FALSE(race_one_id.empty());
    CHECK_FALSE(race_two_id.empty());
    CHECK(race_one_id != race_two_id);

    reg.load_component_types_json(R"({"types":[{"name":"Reset"}]})");
    REQUIRE(reg.load_component_types(comp.string()));
    auto race_one = reg.find_component(race_one_id);
    REQUIRE(race_one.has_value());
    CHECK(race_one->name == "RaceOne");
    auto race_two = reg.find_component(race_two_id);
    REQUIRE(race_two.has_value());
    CHECK(race_two->name == "RaceTwo");
    CHECK(reg.component_by_name("RaceOne").has_value());
    CHECK(reg.component_by_name("RaceTwo").has_value());
}

TEST_CASE_FIXTURE(LibraryFixture, "FIX04 malformed type files are rejected whole and never become the save target")
{
    RegistrySnapshot restore;
    auto& reg = core::TypeRegistry::instance();
    auto good = temp.path() / "fix04_good.json";
    write(good, R"({"types":[{"name":"Good"}]})");
    REQUIRE(reg.load_component_types(good.string()));
    std::string good_bytes = read(good);
    std::string comp_json = fix04_types_json(reg.component_types());

    // 字段类型不对：整份文件拒绝，不能只丢这一条（旧实现直接抛出/悄悄丢条目）
    auto broken = temp.path() / "fix04_broken.json";
    write(broken, R"({"types":[{"name":"WouldDrop"},{"name":"Bad","icon":7}]})");
    std::string broken_bytes = read(broken);
    CHECK_FALSE(reg.load_component_types(broken.string()));
    CHECK_FALSE(reg.find_component("WouldDrop").has_value());
    CHECK(fix04_types_json(reg.component_types()) == comp_json);
    // 坏文件绝不能成为新的保存目标：否则下次保存会把它盖掉
    CHECK(reg.component_types_path() == good.string());
    CHECK(read(broken) == broken_bytes);


    // 文件缺失：记住路径（首次保存要能落在那里），内存保持不动
    auto fresh = temp.path() / "fix04_missing.json";
    CHECK_FALSE(reg.load_component_types(fresh.string()));
    CHECK(reg.component_types_path() == fresh.string());
    CHECK(fix04_types_json(reg.component_types()) == comp_json);

    core::TypeEntry entry;
    entry.name = "Written";
    auto written_id = reg.add_component_type_persistent(entry);
    REQUIRE(written_id.has_value());
    CHECK(fs::exists(fresh));
    CHECK(read(broken) == broken_bytes);
    CHECK(read(good) == good_bytes);
    // Written 是 name；ID 是生成的，落盘后按 ID 与名字都要能查到
    CHECK(reg.find_component(*written_id).has_value());
    CHECK(reg.component_by_name("Written").has_value());
    REQUIRE(reg.load_component_types(fresh.string()));
    CHECK(reg.find_component(*written_id).has_value());
    CHECK(reg.component_by_name("Written").has_value());
}

TEST_CASE_FIXTURE(LibraryFixture, "FIX04 a directory instead of a type file keeps the old save target")
{
    RegistrySnapshot restore;
    auto& reg = core::TypeRegistry::instance();
    auto good_comp = temp.path() / "fix04_dir_good_comp.json";
    write(good_comp, R"({"types":[{"id":"CompKeep","name":"CompKeep","icon":"c","color":"#111"}]})");
    REQUIRE(reg.load_component_types(good_comp.string()));
    std::string comp_bytes = read(good_comp);
    std::string comp_json = fix04_types_json(reg.component_types());

    // 目录冒充类型文件：读取失败不是「文件缺失」，保存目标必须留在原来的好文件上
    auto bad_comp = temp.path() / "fix04_dir_bad_comp.json";
    fs::create_directories(bad_comp);
    CHECK_FALSE(reg.load_component_types(bad_comp.string()));
    CHECK(reg.component_types_path() == good_comp.string());
    CHECK(fix04_types_json(reg.component_types()) == comp_json);

    // 保存仍落旧 good 文件，两个坏目录一个字节都不动
    core::TypeEntry comp_entry;
    comp_entry.name = "AfterDirComp";
    auto comp_id = reg.add_component_type_persistent(comp_entry);
    REQUIRE(comp_id.has_value());

    CHECK(read(good_comp) != comp_bytes);
    CHECK(fs::is_directory(bad_comp));
    CHECK(fs::is_empty(bad_comp));

    // 重载 old good 文件：新条目按生成 ID 与名字都能查到，旧条目仍在
    reg.load_component_types_json(R"({"types":[{"name":"Reset"}]})");
    REQUIRE(reg.load_component_types(good_comp.string()));
    CHECK(reg.find_component(*comp_id).has_value());
    CHECK(reg.component_by_name("AfterDirComp").has_value());
    CHECK(reg.find_component("CompKeep").has_value());
}

TEST_CASE_FIXTURE(LibraryFixture, "FIX04 persistent delete refuses referenced types and a failed reference query")
{
    RegistrySnapshot restore;
    auto& reg = core::TypeRegistry::instance();
    auto comp = temp.path() / "fix04_del_comp.json";
    write(comp, R"({"types":[{"name":"CompBase"}]})");
    REQUIRE(reg.load_component_types(comp.string()));
    // 小注册表重载后，局部匹配配置也换成合法的空表并重载：
    // 种子规则引用的内置类型已不在案，删除入口传入的 store 必须与当前注册表一致。
    // u04a_config 定义在文件后段，这里直接写符合 schema 的 JSON。
    write(matching_config, R"({"schema_version":1,"revision":0,"rules":[],"exceptions":[]})");
    REQUIRE(matching_store.load(matching_config.string()).has_value());

    core::TypeEntry comp_entry;
    comp_entry.name = "Deletable";
    auto comp_id = reg.add_component_type_persistent(comp_entry);
    REQUIRE(comp_id.has_value());

    auto sym = symbol();
    std::string comp_bytes = read(comp);
    std::string comp_json = fix04_types_json(reg.component_types());

    // 引用查询被打断：这是错误，不是"0 引用"，必须拒绝删除
    static int progress_calls = 0;
    progress_calls = 0;
    {
        auto session = db->session();
        sqlite3_progress_handler(session.handle(), 1,
                                 [](void* data)
                                 {
                                     ++*static_cast<int*>(data);
                                     return 1;
                                 },
                                 &progress_calls);
    }
    auto interrupted = api::remove_component_type(*db, *comp_id, &matching_store);
    {
        auto session = db->session();
        sqlite3_progress_handler(session.handle(), 0, nullptr, nullptr);
    }
    CHECK(progress_calls > 0);
    CHECK_FALSE(interrupted.has_value());

    CHECK(reg.find_component(*comp_id).has_value());
    CHECK(fix04_types_json(reg.component_types()) == comp_json);
    CHECK(read(comp) == comp_bytes);

    // 元件类型看 symbols.component_type
    {
        auto session = db->session();
        storage::SymbolRepository repo(session);
        auto row = repo.find_by_id(sym.id());
        REQUIRE(row.has_value());
        row->component_type_id = *comp_id;
        REQUIRE(repo.update(*row).has_value());
    }
    auto comp_referenced = api::remove_component_type(*db, *comp_id, &matching_store);
    REQUIRE(comp_referenced.has_value());
    CHECK_FALSE(comp_referenced->removed);
    CHECK(comp_referenced->references == 1);
    CHECK(reg.find_component(*comp_id).has_value());
    CHECK(fix04_types_json(reg.component_types()) == comp_json);
    CHECK(read(comp) == comp_bytes);

    // 内置类型仍然拒删（引用计数对它们没有意义）
    auto builtin = api::remove_component_type(*db, "Capacitor", &matching_store);
    REQUIRE(builtin.has_value());
    CHECK_FALSE(builtin->removed);

    // 解除引用后可删，磁盘上也要真的没有了
    {
        auto session = db->session();
        storage::SymbolRepository repo(session);
        auto row = repo.find_by_id(sym.id());
        REQUIRE(row.has_value());
        row->component_type_id.clear();
        REQUIRE(repo.update(*row).has_value());
    }
    auto comp_removed = api::remove_component_type(*db, *comp_id, &matching_store);
    REQUIRE(comp_removed.has_value());
    CHECK(comp_removed->removed);
    CHECK(comp_removed->references == 0);
    CHECK_FALSE(reg.find_component(*comp_id).has_value());

    std::string comp_after = fix04_types_json(reg.component_types());
    REQUIRE(reg.load_component_types(comp.string()));
    CHECK(fix04_types_json(reg.component_types()) == comp_after);
}


// ============================================================
// Phase 1 Acceptance: R1, R13 — Commit Hook 否决 vs WAL Hook 提交后报错（结果未知）
// 仅测试夹具使用 commit/WAL hook
// ============================================================
TEST_CASE_FIXTURE(LibraryFixture, "PHASE1 R1/R13 commit hook veto rolls back while WAL hook post-commit error marks uncertain and halts")
{
    const auto owner = group(false, false);

    SUBCASE("commit hook veto on prepared, business, and noop performs definite rollback without halting")
    {
        // 1. prepared 提交被 commit hook 否决
        {
            auto session = db->session();
            sqlite3_commit_hook(session.handle(), [](void*) { return 1; }, nullptr);
        }
        io::SourceMutationService mutations(*db);
        auto veto_prepared = mutations.apply(
            {io::FileChange{.path = file,
                            .content = "(kicad_symbol_lib (version 20231120) (symbol \"VETO1\"))",
                            .expected_digest = io::content_digest(std::string(source)),
                            .owner = owner}},
            [](storage::DbSession&) -> util::Result<void> { return {}; });
        {
            auto session = db->session();
            sqlite3_commit_hook(session.handle(), nullptr, nullptr);
        }
        REQUIRE_FALSE(veto_prepared.has_value());
        CHECK_FALSE(veto_prepared.error().uncertain());
        CHECK_FALSE(db->writer_halted());
        CHECK(read(file) == source);
        CHECK(count_rows(*db, "file_mutations") == 0);

        // 2. business+applied 提交被 commit hook 否决（第 1 次 prepared 放行，第 2 次 business 否决）
        int commit_calls = 0;
        {
            auto session = db->session();
            sqlite3_commit_hook(
                session.handle(),
                [](void* ctx) -> int
                {
                    auto& n = *static_cast<int*>(ctx);
                    return (++n == 2) ? 1 : 0;
                },
                &commit_calls);
        }
        const auto rev_before = db->data_version();
        auto veto_biz = mutations.apply(
            {io::FileChange{.path = file,
                            .content = "(kicad_symbol_lib (version 20231120) (symbol \"VETO2\"))",
                            .expected_digest = io::content_digest(std::string(source)),
                            .owner = owner}},
            [&](storage::DbSession& s) -> util::Result<void>
            {
                core::LibraryMeta meta;
                meta.id = "veto-biz-lib";
                meta.name = "VetoBiz";
                meta.file_path = file;
                meta.component_library_id = owner;
                auto ins = storage::LibraryRepository(s).insert(meta);
                if (!ins) return std::unexpected(ins.error());
                return {};
            });
        {
            auto session = db->session();
            sqlite3_commit_hook(session.handle(), nullptr, nullptr);
        }
        REQUIRE_FALSE(veto_biz.has_value());
        CHECK_FALSE(veto_biz.error().uncertain());
        CHECK_FALSE(db->writer_halted());
        CHECK(db->data_version() == rev_before);
        CHECK(read(file) == source);
        CHECK(count_rows(*db, "libraries") == 0);
        CHECK(count_rows(*db, "file_mutations") == 0);

        // 3. noop 事务被 commit hook 否决
        {
            auto session = db->session();
            sqlite3_commit_hook(session.handle(), [](void*) { return 1; }, nullptr);
            REQUIRE(session.begin().has_value());
            REQUIRE(sqlite3_exec(session.handle(),
                                 "INSERT INTO import_operations(id,request_digest,result_json) "
                                 "VALUES('op-veto','d','{}')",
                                 nullptr, nullptr, nullptr) == SQLITE_OK);
            auto c = session.commit();
            sqlite3_commit_hook(session.handle(), nullptr, nullptr);
            REQUIRE_FALSE(c.has_value());
            CHECK_FALSE(c.error().uncertain());
        }
        CHECK(count_rows(*db, "import_operations") == 0);
        CHECK_FALSE(db->writer_halted());
    }

    SUBCASE("WAL hook post-commit error on business+applied returns uncertain, preserves disk+logs, does not blindly restore, and recovers on reopen")
    {
        const fs::path db_path = db->path();
        int observer_hits = 0;
        db->set_data_observer([&](int64_t) { ++observer_hits; });
        const int64_t rev_before = db->data_version();

        int wal_calls = 0;
        {
            auto session = db->session();
            // 第 1 次 WAL 提交（prepared）成功，第 2 次（business+applied）在落库后返回 SQLITE_IOERR
            sqlite3_wal_hook(
                session.handle(),
                [](void* ctx, sqlite3*, const char*, int) -> int
                {
                    auto& n = *static_cast<int*>(ctx);
                    return (++n == 2) ? SQLITE_IOERR : SQLITE_OK;
                },
                &wal_calls);
        }

        const std::string new_content =
            "(kicad_symbol_lib (version 20231120) (symbol \"COMMITTED_UNCERTAIN\"))";
        io::SourceMutationService mutations(*db);
        auto res = mutations.apply(
            {io::FileChange{.path = file,
                            .content = new_content,
                            .expected_digest = io::content_digest(std::string(source)),
                            .owner = owner}},
            [&](storage::DbSession& s) -> util::Result<void>
            {
                core::LibraryMeta meta;
                meta.id = "uncertain-lib";
                meta.name = "UncertainLib";
                meta.file_path = file;
                meta.component_library_id = owner;
                auto ins = storage::LibraryRepository(s).insert(meta);
                if (!ins) return std::unexpected(ins.error());
                return {};
            });

        {
            auto session = db->session();
            sqlite3_wal_hook(session.handle(), nullptr, nullptr);
        }

        REQUIRE_FALSE(res.has_value());
        CHECK(res.error().uncertain());
        CHECK(db->writer_halted());
        CHECK(db->data_version() == rev_before);  // 不推测版本
        CHECK(observer_hits == 0);                // 不发成功通知
        // 未盲目还原文件：新内容、备份与 applied 日志均保留
        CHECK(read(file) == new_content);
        CHECK(count_rows(*db, "file_mutations") == 1);

        // 正常重开后：读出主库真实版本 (rev_before + 1) 与已落库行，recover 核验并清理 applied
        db.reset();
        auto reopened = storage::Database::open(db_path, std::string(""));
        REQUIRE(reopened.has_value());
        CHECK((*reopened)->data_version() == rev_before + 1);
        CHECK(audit_scalar_int(**reopened, "SELECT COUNT(*) FROM libraries WHERE id='uncertain-lib'") == 1);
        io::SourceMutationService rec(**reopened);
        auto report = rec.recover();
        CHECK(report.conflicts == 0);
        CHECK(report.finalized == 1);
        CHECK(count_rows(**reopened, "file_mutations") == 0);
        CHECK(read(file) == new_content);
        db = std::move(*reopened);
    }

    SUBCASE("WAL hook post-commit error on prepared preserves temp/backup and recovers on reopen")
    {
        const fs::path db_path = db->path();
        {
            auto session = db->session();
            sqlite3_wal_hook(
                session.handle(),
                [](void*, sqlite3*, const char*, int) -> int { return SQLITE_IOERR; }, nullptr);
        }
        io::SourceMutationService mutations(*db);
        auto res = mutations.apply(
            {io::FileChange{.path = file,
                            .content = "(kicad_symbol_lib (version 20231120) (symbol \"PREP_UNC\"))",
                            .expected_digest = io::content_digest(std::string(source)),
                            .owner = owner}},
            [](storage::DbSession&) -> util::Result<void> { return {}; });
        {
            auto session = db->session();
            sqlite3_wal_hook(session.handle(), nullptr, nullptr);
        }
        REQUIRE_FALSE(res.has_value());
        CHECK(res.error().uncertain());
        CHECK(db->writer_halted());
        CHECK(read(file) == source);
        CHECK(count_rows(*db, "file_mutations") == 1);

        db.reset();
        auto reopened = storage::Database::open(db_path, std::string(""));
        REQUIRE(reopened.has_value());
        io::SourceMutationService rec(**reopened);
        auto report = rec.recover();
        CHECK(report.conflicts == 0);
        CHECK(count_rows(**reopened, "file_mutations") == 0);
        CHECK(read(file) == source);
        db = std::move(*reopened);
    }

    SUBCASE("WAL hook post-commit error on noop halts writer and preserves committed operation replay")
    {
        const fs::path db_path = db->path();
        {
            auto session = db->session();
            sqlite3_wal_hook(
                session.handle(),
                [](void*, sqlite3*, const char*, int) -> int { return SQLITE_IOERR; }, nullptr);
            REQUIRE(session.begin().has_value());
            REQUIRE(sqlite3_exec(session.handle(),
                                 "INSERT INTO import_operations(id,request_digest,result_json) "
                                 "VALUES('op-unc-noop','dig-1','{\"noop\":true}')",
                                 nullptr, nullptr, nullptr) == SQLITE_OK);
            auto committed = session.commit();
            sqlite3_wal_hook(session.handle(), nullptr, nullptr);
            REQUIRE_FALSE(committed.has_value());
            CHECK(committed.error().uncertain());
        }
        CHECK(db->writer_halted());

        db.reset();
        auto reopened = storage::Database::open(db_path, std::string(""));
        REQUIRE(reopened.has_value());
        CHECK(audit_scalar_int(**reopened, "SELECT COUNT(*) FROM import_operations WHERE id='op-unc-noop'") == 1);
        db = std::move(*reopened);
    }

    SUBCASE("end-to-end real WAL hook uncertain commit propagates through production make_staged_import_task_runner to Failed + uncertain=true")
    {
        REQUIRE(audit_python_available());
        const fs::path db_path = db->path();
        const fs::path pkg_root = temp.path() / "task_unc_e2e_pkg";
        const fs::path pkg_sym_dir = pkg_root / "symbols";
        const fs::path pkg_fp_dir = pkg_root / "footprints";
        fs::create_directories(pkg_sym_dir);
        fs::create_directories(pkg_fp_dir);
        const std::string pkg_id = lcsc01_register_package(
            *db, "TaskUncE2EPkg", storage::path_to_utf8(pkg_sym_dir),
            storage::path_to_utf8(pkg_fp_dir));

        const fs::path scan = temp.path() / "plugins_task_unc_e2e";
        write(scan / "stub" / "manifest.json", STUB_PLUGIN_MANIFEST);
        write(scan / "stub" / "plugin.py", LCSC01_STUB_PLUGIN_PY);
        plugin::PluginManager manager({scan});
        manager.discover();

        const int64_t rev_before = db->data_version();
        int wal_calls = 0;
        {
            auto session = db->session();
            // 第 1 次 WAL 提交（prepared）成功，第 2 次（business+applied+import_operations）落库后真实返回 SQLITE_IOERR
            sqlite3_wal_hook(
                session.handle(),
                [](void* ctx, sqlite3*, const char*, int) -> int
                {
                    auto& n = *static_cast<int*>(ctx);
                    return (++n == 2) ? SQLITE_IOERR : SQLITE_OK;
                },
                &wal_calls);
        }

        // 直接通过与 HTTP 路由共用的生产任务适配器 make_staged_import_task_runner 驱动（测试代码不手工 set_uncertain）
        auto req = lcsc01_request(pkg_id, "C999", "op-wal-task-e2e");
        plugin::TaskService tasks;
        auto reply = tasks.submit(
            req.plugin_id, req.action, /*cancelable=*/false,
            api::make_staged_import_task_runner(req, manager, *db, &matching_store));
        REQUIRE(reply.ok);
        REQUIRE_FALSE(reply.task_id.empty());

        plugin::TaskRecord snap;
        for (int i = 0; i < 1000; ++i)
        {
            auto cur = tasks.get(reply.task_id);
            REQUIRE(cur.has_value());
            snap = *cur;
            if (snap.state == plugin::TaskState::Failed || snap.state == plugin::TaskState::Succeeded)
                break;
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }
        tasks.shutdown_all();
        {
            auto session = db->session();
            sqlite3_wal_hook(session.handle(), nullptr, nullptr);
        }

        CHECK(wal_calls == 2);
        CHECK(snap.state == plugin::TaskState::Failed);
        CHECK(snap.uncertain);
        CHECK(db->writer_halted());
        CHECK(db->data_version() == rev_before);
        CHECK(fs::exists(pkg_sym_dir / "LCSC.kicad_sym"));

        // 重开验证主库真实已提交版本、符号行与操作回放记录，并通过 recover 清理 applied
        db.reset();
        auto reopened = storage::Database::open(db_path, std::string(""));
        REQUIRE(reopened.has_value());
        CHECK((*reopened)->data_version() == rev_before + 1);
        CHECK(audit_scalar_int(**reopened, "SELECT COUNT(*) FROM symbols WHERE name='STUB_C999'") == 1);
        CHECK(audit_scalar_int(**reopened, "SELECT COUNT(*) FROM import_operations WHERE id='op-wal-task-e2e'") == 1);
        io::SourceMutationService rec(**reopened);
        auto report = rec.recover();
        CHECK(report.conflicts == 0);
        CHECK(report.finalized == 2);  // symbol + footprint 两个目标文件均完成核验清理
        CHECK(count_rows(**reopened, "file_mutations") == 0);
        db = std::move(*reopened);
    }
}

// ============================================================
// Phase 1 Acceptance: R2, R3, R11 — 跨文件恢复、回调异常与安全临时文件还原
// ============================================================
TEST_CASE_FIXTURE(LibraryFixture, "PHASE1 R2/R3/R11 callback exception releases locks and safely restores replaced files")
{
    const auto owner = group(false, false);
    const fs::path file2 = file.parent_path() / "second.kicad_sym";
    const std::string src2 = "(kicad_symbol_lib (version 20231120) (symbol \"S2\"))";
    write(file2, src2);

    io::SourceMutationService mutations(*db);
    auto failed = mutations.apply(
        {io::FileChange{.path = file,
                        .content = "(kicad_symbol_lib (version 20231120) (symbol \"CHANGED1\"))",
                        .expected_digest = io::content_digest(std::string(source)),
                        .owner = owner},
         io::FileChange{.path = file2,
                        .content = "(kicad_symbol_lib (version 20231120) (symbol \"CHANGED2\"))",
                        .expected_digest = io::content_digest(src2),
                        .owner = owner}},
        [](storage::DbSession&) -> util::Result<void>
        {
            throw std::runtime_error("simulated business callback crash");
        });

    REQUIRE_FALSE(failed.has_value());
    CHECK(failed.error().format_message().find("simulated business callback crash") !=
          std::string::npos);
    CHECK_FALSE(db->writer_halted());
    CHECK(read(file) == source);
    CHECK(read(file2) == src2);
    CHECK(count_rows(*db, "file_mutations") == 0);

    // 确认所有路径锁已在异常退出路径完全释放（跨线程立即可取得锁）
    std::atomic<bool> acquired{false};
    std::thread probe([&]
    {
        auto g = io::acquire_source_path_locks({storage::source_key(file), storage::source_key(file2)});
        acquired.store(true);
    });
    probe.join();
    CHECK(acquired.load());

    // 连续重启恢复两次均无截断或重复补偿
    for (int i = 0; i < 2; ++i)
    {
        auto rep = mutations.recover();
        CHECK(rep.conflicts == 0);
        CHECK(rep.restored == 0);
        CHECK(read(file) == source);
        CHECK(read(file2) == src2);
    }
}

TEST_CASE_FIXTURE(LibraryFixture, "PHASE1 R2/R3/R11 recovery rejects non-UTF8 legacy mutation log and preserves evidence")
{
    io::SourceMutationService mutations(*db);
    // 构造含非法 UTF-8 字节的旧日志（绕过 nlohmann 直接写库）
    std::string bad_json = "{\"operation\":\"legacy\",\"files\":[{\"path\":\"";
    bad_json.push_back(static_cast<char>(0xC0));
    bad_json.push_back(static_cast<char>(0xAF));
    bad_json += "\",\"temp\":\"t\",\"backup\":\"b\",\"existed\":false,\"remove\":false,"
                "\"old_digest\":\"\",\"new_digest\":\"0123456789ABCDEF\"}]}";
    insert_mutation_log(*db, "m-non-utf8", "prepared", bad_json);

    auto report = mutations.recover();
    CHECK(report.conflicts == 1);
    CHECK(count_rows(*db, "file_mutations") == 1);
}

TEST_CASE_FIXTURE(LibraryFixture, "PHASE1 R2/R3/R11 external modification during rollback preserves evidence and halts subsequent writes")
{
    const auto owner = group(false, false);
    const std::string external_bytes =
        "(kicad_symbol_lib (version 20231120) (symbol \"EXTERNAL_EDITED\"))";

    io::SourceMutationService mutations(*db);
    auto res = mutations.apply(
        {io::FileChange{.path = file,
                        .content = "(kicad_symbol_lib (version 20231120) (symbol \"PENDING\"))",
                        .expected_digest = io::content_digest(std::string(source)),
                        .owner = owner}},
        [&](storage::DbSession&) -> util::Result<void>
        {
            // 模拟外部程序在文件替换后、回滚前直接改写目标文件
            write(file, external_bytes);
            return std::unexpected(
                util::Error::make<util::Error::Kind::ServiceError>("trigger rollback with external conflict"));
        });

    REQUIRE_FALSE(res.has_value());
    // 回滚检测到外部改写：不得覆盖外部字节，必须保留日志并触发停写门禁
    CHECK(read(file) == external_bytes);
    CHECK(count_rows(*db, "file_mutations") == 1);
    CHECK(db->writer_halted());
    CHECK_FALSE(db->borrow_writer().has_value());

    // 停写生效后，后续写入全部被阻断
    auto blocked_next = mutations.apply(
        {io::FileChange{.path = file,
                        .content = "(kicad_symbol_lib (version 20231120) (symbol \"SHOULD_NOT_WRITE\"))",
                        .expected_digest = io::content_digest(external_bytes),
                        .owner = owner}},
        [](storage::DbSession&) -> util::Result<void> { return {}; });
    CHECK_FALSE(blocked_next.has_value());
    CHECK(read(file) == external_bytes);

    // 完整性与外键检查仍通过
    {
        auto session = db->session();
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
}

TEST_CASE_FIXTURE(LibraryFixture, "PHASE1 R2/R3/R11 pre-publish re-check catches external edit after prepared and RAISE(IGNORE) prepared insert")
{
    const auto owner = group(false, false);

    SUBCASE("P0 #3 external modification after prepared commit is detected before overwriting target")
    {
        const std::string ext_bytes =
            "(kicad_symbol_lib (version 20231120) (symbol \"EXTERNAL_BEFORE_PUBLISH\"))";
        struct HookCtx
        {
            fs::path target;
            std::string payload;
            bool fired = false;
        } hook_ctx{file, ext_bytes, false};

        {
            auto session = db->session();
            // 在 prepared 事务落库瞬间模拟外部程序修改目标文件（位于备份之后、publish 之前）
            sqlite3_wal_hook(
                session.handle(),
                [](void* raw, sqlite3*, const char*, int) -> int
                {
                    auto* ctx = static_cast<HookCtx*>(raw);
                    if (!ctx->fired)
                    {
                        ctx->fired = true;
                        std::ofstream out(ctx->target, std::ios::binary | std::ios::trunc);
                        out << ctx->payload;
                    }
                    return SQLITE_OK;
                },
                &hook_ctx);
        }

        io::SourceMutationService mutations(*db);
        auto res = mutations.apply(
            {io::FileChange{.path = file,
                            .content = "(kicad_symbol_lib (version 20231120) (symbol \"MUST_NOT_OVERWRITE\"))",
                            .expected_digest = io::content_digest(std::string(source)),
                            .owner = owner}},
            [](storage::DbSession&) -> util::Result<void> { return {}; });
        {
            auto session = db->session();
            sqlite3_wal_hook(session.handle(), nullptr, nullptr);
        }

        CHECK(hook_ctx.fired);
        REQUIRE_FALSE(res.has_value());
        // 外部写入完好保留，未被静默覆盖；且因未替换任何目标文件，收尾干净不误停写
        CHECK(read(file) == ext_bytes);
        CHECK(count_rows(*db, "file_mutations") == 0);
        CHECK_FALSE(db->writer_halted());
    }

    SUBCASE("P1 #3 prepared INSERT swallowed by RAISE(IGNORE) fails changes check without touching file")
    {
        REQUIRE(db->execute(
            "CREATE TRIGGER ignore_prepared BEFORE INSERT ON file_mutations "
            "BEGIN SELECT RAISE(IGNORE); END;").has_value());
        io::SourceMutationService mutations(*db);
        auto res = mutations.apply(
            {io::FileChange{.path = file,
                            .content = "(kicad_symbol_lib (version 20231120) (symbol \"SHOULD_FAIL\"))",
                            .expected_digest = io::content_digest(std::string(source)),
                            .owner = owner}},
            [](storage::DbSession&) -> util::Result<void> { return {}; });
        REQUIRE(db->execute("DROP TRIGGER ignore_prepared").has_value());

        REQUIRE_FALSE(res.has_value());
        CHECK(read(file) == source);
        CHECK(count_rows(*db, "file_mutations") == 0);
    }
}

TEST_CASE("FILES-STL P0 legacy io source locks and digests stay stable")
{
    using namespace kforge::io;

    const std::string empty_digest = content_digest("");
    CHECK_EQ(empty_digest.size(), 16u);
    for (char c : empty_digest)
        CHECK(((c >= '0' && c <= '9') || (c >= 'A' && c <= 'F')));
    CHECK(content_digest("abc") == content_digest(std::string("a") + "bc"));
    CHECK(content_digest("abc") != content_digest("abd"));
    CHECK(content_digest(std::string("\0\x01\xFF", 3)) != content_digest(""));

    test_support::TempDirectory temp;
    for (const std::size_t size : {std::size_t{0}, std::size_t{65535}, std::size_t{65536},
                                   std::size_t{65537}, std::size_t{131073}})
    {
        std::string bytes;
        bytes.reserve(size);
        for (std::size_t i = 0; i < size; ++i)
            bytes.push_back(static_cast<char>((i * 131u + 17u) % 256u));
        const auto path = temp.path() / ("blob_" + std::to_string(size) + ".bin");
        write(path, bytes);
        auto digest = file_content_digest(path, size);
        REQUIRE(digest.has_value());
        CHECK(*digest == content_digest(bytes));
        CHECK_FALSE(file_content_digest(path, size + 1).has_value());
        if (size > 0)
            CHECK_FALSE(file_content_digest(path, size - 1).has_value());
    }
    CHECK_FALSE(file_content_digest(temp.path() / "missing.bin", 0).has_value());
    CHECK_FALSE(file_content_digest(temp.path(), 0).has_value());

    {
        SourcePathLockGuard empty_guard;
        CHECK(empty_guard.empty());
        auto guard = acquire_source_path_locks({"", "", "alpha", "alpha", "beta"});
        CHECK_FALSE(guard.empty());
        auto moved = std::move(guard);
        CHECK(guard.empty());
        CHECK_FALSE(moved.empty());
        moved.unlock();
        CHECK(moved.empty());
    }
    static_assert(noexcept(SourcePathLockGuard{}.unlock()));
    static_assert(!std::is_copy_constructible_v<SourcePathLockGuard>);
    static_assert(std::is_move_constructible_v<SourcePathLockGuard>);

    // Reverse-order acquisition by two threads must not deadlock or self-block.
    {
        std::atomic<int> done{0};
        auto worker = [&](std::vector<std::string> keys)
        {
            for (int i = 0; i < 50; ++i)
            {
                auto guard = acquire_source_path_locks(keys);
                CHECK_FALSE(guard.empty());
            }
            done.fetch_add(1);
        };
        std::thread first(worker, std::vector<std::string>{"files-stl-p0-a", "files-stl-p0-b"});
        std::thread second(worker, std::vector<std::string>{"files-stl-p0-b", "files-stl-p0-a"});
        first.join();
        second.join();
        CHECK_EQ(done.load(), 2);
    }

    // Blocking acquisition increments the contention counter only while another holds the key.
    {
        const auto before = source_path_lock_contention_count();
        auto held = acquire_source_path_lock("files-stl-p0-contended");
        std::atomic<bool> acquired{false};
        std::thread waiter([&]
        {
            auto guard = acquire_source_path_lock("files-stl-p0-contended");
            acquired.store(true);
        });
        for (int i = 0; i < 300 && source_path_lock_contention_count() == before; ++i)
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        CHECK_FALSE(acquired.load());
        CHECK(source_path_lock_contention_count() > before);
        held.unlock();
        waiter.join();
        CHECK(acquired.load());
    }

    // Exception unwinding releases the acquired key.
    {
        bool threw = false;
        try
        {
            auto guard = acquire_source_path_lock("files-stl-p0-unwind");
            throw std::runtime_error("unwind");
        }
        catch (const std::runtime_error&)
        {
            threw = true;
        }
        CHECK(threw);
        auto again = acquire_source_path_lock("files-stl-p0-unwind");
        CHECK_FALSE(again.empty());
    }
}

TEST_CASE("FILES-STL P0 legacy replace_file keeps Chinese paths and refuses a stale temp file")
{
    test_support::TempDirectory temp;
    const auto target = temp.path() / fs::path(u8"中文目录") / fs::path(u8"目标.kicad_sym");
    write(target, "旧内容");
    util::replace_file(target, "新内容");
    CHECK(read(target) == "新内容");
    auto tmp = target;
    tmp += ".tmp";
    CHECK_FALSE(fs::exists(tmp));

    write(tmp, "stale temp bytes");
    bool threw = false;
    try
    {
        util::replace_file(target, "should not publish");
    }
    catch (const fs::filesystem_error& error)
    {
        threw = true;
        CHECK(error.code() == std::errc::file_exists);
    }
    CHECK(threw);
    CHECK(read(target) == "新内容");
    CHECK(read(tmp) == "stale temp bytes");

    const auto missing_parent = temp.path() / fs::path(u8"不存在目录") / fs::path(u8"x.kicad_sym");
    bool failed = false;
    try
    {
        util::replace_file(missing_parent, "x");
    }
    catch (const std::exception&)
    {
        failed = true;
    }
    CHECK(failed);
    CHECK_FALSE(fs::exists(missing_parent));
}

TEST_CASE_FIXTURE(LibraryFixture,
                  "FILES-STL P0 legacy SourceMutationService keeps Chinese paths, rollback and recovery logs")
{
    const auto root = temp.path() / fs::path(u8"中文库");
    const auto sym_dir = root / fs::path(u8"符号");
    const auto fp_dir = root / fs::path(u8"封装");
    const auto target = sym_dir / fs::path(u8"器件.kicad_sym");
    const std::string old_text = audit_symbol_file_text("旧器件");
    const std::string new_text = audit_symbol_file_text("新器件");
    write(target, old_text);
    const auto owner = audit_make_group(*db, "中文组", sym_dir, fp_dir);
    const auto sym_id = audit_register_symbol_in(*db, target, owner, "旧器件");

    io::SourceMutationService mutations(*db);
    auto ok = [](storage::DbSession&) -> util::Result<void> { return {}; };

    auto digest = io::file_content_digest(target, fs::file_size(target));
    REQUIRE(digest.has_value());
    CHECK(*digest == io::content_digest(old_text));

    REQUIRE(mutations.apply({io::FileChange{.path = target,
                                            .content = new_text,
                                            .expected_digest = io::content_digest(old_text),
                                            .owner = owner}},
                            [&](storage::DbSession& session) -> util::Result<void>
                            {
                                auto found = storage::SymbolRepository(session).find_by_id(sym_id);
                                if (!found)
                                    return std::unexpected(found.error());
                                auto row = *found;
                                row.set_name("新器件");
                                auto updated = storage::SymbolRepository(session).update(row);
                                if (!updated)
                                    return std::unexpected(updated.error());
                                return {};
                            })
                .has_value());
    CHECK(read(target) == new_text);
    CHECK(count_rows(*db, "file_mutations") == 0);
    {
        auto session = db->session();
        auto row = storage::SymbolRepository(session).find_by_id(sym_id);
        REQUIRE(row.has_value());
        CHECK(row->name() == "新器件");
    }

    const std::string external = audit_symbol_file_text("外部修改");
    write(target, external);
    auto stale = mutations.apply({io::FileChange{.path = target,
                                                 .content = audit_symbol_file_text("覆盖"),
                                                 .expected_digest = io::content_digest(new_text),
                                                 .owner = owner}},
                                 ok);
    CHECK_FALSE(stale.has_value());
    CHECK(read(target) == external);

    write(target, new_text);
    auto business_failed = mutations.apply(
        {io::FileChange{.path = target,
                        .content = audit_symbol_file_text("回滚目标"),
                        .expected_digest = io::content_digest(new_text),
                        .owner = owner}},
        [](storage::DbSession&) -> util::Result<void>
        {
            return std::unexpected(util::Error::make<util::Error::Kind::ServiceError>(
                "forced business failure"));
        });
    CHECK_FALSE(business_failed.has_value());
    CHECK(read(target) == new_text);
    CHECK(count_rows(*db, "file_mutations") == 0);

    const auto fresh = sym_dir / fs::path(u8"新器件.kicad_sym");
    write(fresh, "theirs");
    auto refused = mutations.apply({io::FileChange{.path = fresh,
                                                   .content = "mine",
                                                   .allow_missing = true,
                                                   .expected_missing = true,
                                                   .owner = owner}},
                                   ok);
    CHECK_FALSE(refused.has_value());
    CHECK(read(fresh) == "theirs");

    // Prepared recovery restores UTF-8 (Chinese) paths recorded with UTF-8 JSON.
    const auto rtarget = sym_dir / fs::path(u8"恢复.kicad_sym");
    auto rbackup = rtarget;
    rbackup += ".bak";
    auto rtemp = rtarget;
    rtemp += ".tmp";
    const std::string old_bytes = audit_symbol_file_text("原");
    const std::string new_bytes = audit_symbol_file_text("改");
    write(rtarget, new_bytes);
    write(rbackup, old_bytes);
    nlohmann::json entry;
    entry["path"] = storage::path_to_utf8(rtarget);
    entry["temp"] = storage::path_to_utf8(rtemp);
    entry["backup"] = storage::path_to_utf8(rbackup);
    entry["existed"] = true;
    entry["remove"] = false;
    entry["old_digest"] = io::content_digest(old_bytes);
    entry["new_digest"] = io::content_digest(new_bytes);
    nlohmann::json plan;
    plan["operation"] = "files-stl-p0";
    plan["files"] = nlohmann::json::array({entry});
    insert_mutation_log(*db, "m-files-stl-p0-prepared", "prepared", plan.dump());
    auto prepared_report = mutations.recover();
    CHECK_EQ(prepared_report.restored, 1);
    CHECK_EQ(prepared_report.conflicts, 0);
    CHECK(read(rtarget) == old_bytes);
    CHECK_FALSE(fs::exists(rbackup));
    CHECK(count_rows(*db, "file_mutations") == 0);

    // Applied recovery validates the new digest and finalizes Chinese paths.
    write(rtarget, new_bytes);
    insert_mutation_log(*db, "m-files-stl-p0-applied", "applied", plan.dump());
    auto applied_report = mutations.recover();
    CHECK_EQ(applied_report.finalized, 1);
    CHECK_EQ(applied_report.conflicts, 0);
    CHECK(read(rtarget) == new_bytes);
    CHECK_FALSE(fs::exists(rbackup));
    CHECK(count_rows(*db, "file_mutations") == 0);
}

TEST_CASE("FILES-STL P1 files digest helpers agree with legacy io digests and boundaries")
{
    namespace files = kforge::files;

    // Known XXH64 baseline vectors pin the legacy digest format independently of either API.
    CHECK_EQ(files::content_digest(""), "EF46DB3751D8E999");
    CHECK_EQ(files::content_digest("abc"), "44BC2CF5AD770999");
    CHECK_EQ(io::content_digest(""), "EF46DB3751D8E999");
    CHECK_EQ(io::content_digest("abc"), "44BC2CF5AD770999");

    const std::vector<std::string> samples{
        "",
        "abc",
        "中文 内容",
        std::string("\0\x01\xFF", 3),
        "line1\nline2\r\n",
    };
    for (const auto& sample : samples)
    {
        CAPTURE(sample.size());
        CHECK_EQ(files::content_digest(sample), io::content_digest(sample));
    }

    test_support::TempDirectory temp;
    for (const std::size_t size : {std::size_t{0}, std::size_t{65535}, std::size_t{65536},
                                   std::size_t{65537}, std::size_t{131073}})
    {
        std::string bytes;
        bytes.reserve(size);
        for (std::size_t i = 0; i < size; ++i)
            bytes.push_back(static_cast<char>((i * 131u + 17u) % 256u));
        const auto path = temp.path() / ("blob_" + std::to_string(size) + ".bin");
        write(path, bytes);
        auto files_digest = files::file_content_digest(path, size);
        auto io_digest = io::file_content_digest(path, size);
        REQUIRE(files_digest.has_value());
        REQUIRE(io_digest.has_value());
        CHECK_EQ(*files_digest, *io_digest);
        CHECK_EQ(*files_digest, files::content_digest(bytes));
        CHECK_FALSE(files::file_content_digest(path, size + 1).has_value());
        CHECK_FALSE(io::file_content_digest(path, size + 1).has_value());
        if (size > 0)
        {
            CHECK_FALSE(files::file_content_digest(path, size - 1).has_value());
            CHECK_FALSE(io::file_content_digest(path, size - 1).has_value());
        }
    }
    const auto missing = temp.path() / "missing.bin";
    CHECK_FALSE(files::file_content_digest(missing, 0).has_value());
    CHECK_FALSE(io::file_content_digest(missing, 0).has_value());
    CHECK_FALSE(files::file_content_digest(temp.path(), 0).has_value());
    CHECK_FALSE(io::file_content_digest(temp.path(), 0).has_value());
}

TEST_CASE("FILES-STL P1 files and legacy io source path locks share registry and contention count")
{
    namespace files = kforge::files;

    CHECK_EQ(files::source_path_lock_contention_count(), io::source_path_lock_contention_count());

    // Legacy io held -> new files waiter blocks and increments the shared counter.
    {
        const auto base = io::source_path_lock_contention_count();
        auto held = io::acquire_source_path_lock("files-stl-p1-cross-io-held");
        std::atomic<bool> acquired{false};
        std::thread waiter([&]
        {
            auto guard = files::acquire_source_path_lock("files-stl-p1-cross-io-held");
            acquired.store(true);
        });
        for (int i = 0; i < 300 && io::source_path_lock_contention_count() == base; ++i)
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        CHECK_FALSE(acquired.load());
        CHECK(files::source_path_lock_contention_count() > base);
        CHECK_EQ(files::source_path_lock_contention_count(), io::source_path_lock_contention_count());
        held.unlock();
        waiter.join();
        CHECK(acquired.load());
    }

    // New files held -> legacy io waiter blocks and sees the same shared count.
    {
        const auto base = files::source_path_lock_contention_count();
        auto held = files::acquire_source_path_lock("files-stl-p1-cross-files-held");
        std::atomic<bool> acquired{false};
        std::thread waiter([&]
        {
            auto guard = io::acquire_source_path_lock("files-stl-p1-cross-files-held");
            acquired.store(true);
        });
        for (int i = 0; i < 300 && files::source_path_lock_contention_count() == base; ++i)
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        CHECK_FALSE(acquired.load());
        CHECK(io::source_path_lock_contention_count() > base);
        CHECK_EQ(io::source_path_lock_contention_count(), files::source_path_lock_contention_count());
        held.unlock();
        waiter.join();
        CHECK(acquired.load());
    }

    // Mixed APIs acquiring overlapping key sets in opposite orders do not deadlock.
    {
        std::atomic<int> done{0};
        std::thread legacy([&]
        {
            for (int i = 0; i < 50; ++i)
            {
                auto guard = io::acquire_source_path_locks({"files-stl-p1-mix-b", "files-stl-p1-mix-a"});
                CHECK_FALSE(guard.empty());
            }
            done.fetch_add(1);
        });
        std::thread modern([&]
        {
            for (int i = 0; i < 50; ++i)
            {
                auto guard =
                    files::acquire_source_path_locks({"files-stl-p1-mix-a", "files-stl-p1-mix-b"});
                CHECK_FALSE(guard.empty());
            }
            done.fetch_add(1);
        });
        legacy.join();
        modern.join();
        CHECK_EQ(done.load(), 2);
    }
}

TEST_CASE_FIXTURE(LibraryFixture,
                  "FILES-STL P1 recovery logs written with files digests finalize and apply expected digests")
{
    namespace files = kforge::files;

    const auto root = temp.path() / fs::path(u8"互操作库");
    const auto sym_dir = root / fs::path(u8"符号");
    const auto fp_dir = root / fs::path(u8"封装");
    const auto target = sym_dir / fs::path(u8"互操作.kicad_sym");
    const std::string old_bytes = audit_symbol_file_text("旧器件");
    const std::string new_bytes = audit_symbol_file_text("新器件");
    write(target, old_bytes);
    const auto owner = audit_make_group(*db, "互操作组", sym_dir, fp_dir);
    audit_register_symbol_in(*db, target, owner, "旧器件");

    io::SourceMutationService mutations(*db);
    auto ok = [](storage::DbSession&) -> util::Result<void> { return {}; };

    // apply() accepts a digest produced by the new files API.
    REQUIRE(mutations.apply({io::FileChange{.path = target,
                                            .content = new_bytes,
                                            .expected_digest = files::content_digest(old_bytes),
                                            .owner = owner}},
                            ok)
                .has_value());
    CHECK(read(target) == new_bytes);
    CHECK(count_rows(*db, "file_mutations") == 0);

    const std::string external = audit_symbol_file_text("外部");
    write(target, external);
    auto stale = mutations.apply({io::FileChange{.path = target,
                                                 .content = audit_symbol_file_text("覆盖"),
                                                 .expected_digest = files::content_digest(new_bytes),
                                                 .owner = owner}},
                                 ok);
    CHECK_FALSE(stale.has_value());
    CHECK(read(target) == external);

    // Recovery log whose digests were written with files::content_digest.
    const auto rtarget = sym_dir / fs::path(u8"文件恢复.kicad_sym");
    auto rbackup = rtarget;
    rbackup += ".bak";
    auto rtemp = rtarget;
    rtemp += ".tmp";
    const std::string old_content = audit_symbol_file_text("原");
    const std::string new_content = audit_symbol_file_text("改");
    write(rtarget, new_content);
    write(rbackup, old_content);
    nlohmann::json entry;
    entry["path"] = storage::path_to_utf8(rtarget);
    entry["temp"] = storage::path_to_utf8(rtemp);
    entry["backup"] = storage::path_to_utf8(rbackup);
    entry["existed"] = true;
    entry["remove"] = false;
    entry["old_digest"] = files::content_digest(old_content);
    entry["new_digest"] = files::content_digest(new_content);
    nlohmann::json plan;
    plan["operation"] = "files-stl-p1";
    plan["files"] = nlohmann::json::array({entry});

    insert_mutation_log(*db, "m-files-stl-p1-prepared", "prepared", plan.dump());
    auto prepared_report = mutations.recover();
    CHECK_EQ(prepared_report.restored, 1);
    CHECK_EQ(prepared_report.conflicts, 0);
    CHECK(read(rtarget) == old_content);
    CHECK_FALSE(fs::exists(rbackup));
    CHECK(count_rows(*db, "file_mutations") == 0);

    write(rtarget, new_content);
    insert_mutation_log(*db, "m-files-stl-p1-applied", "applied", plan.dump());
    auto applied_report = mutations.recover();
    CHECK_EQ(applied_report.finalized, 1);
    CHECK_EQ(applied_report.conflicts, 0);
    CHECK(read(rtarget) == new_content);
    CHECK(count_rows(*db, "file_mutations") == 0);

    // Old-format recovery log with hard-coded baseline XXH64 literals (not generated at
    // runtime): old "abc" -> 44BC2CF5AD770999, new "" -> EF46DB3751D8E999.
    const auto baseline_target = sym_dir / fs::path(u8"基线摘要恢复.kicad_sym");
    auto baseline_backup = baseline_target;
    baseline_backup += ".bak";
    auto baseline_temp = baseline_target;
    baseline_temp += ".tmp";
    write(baseline_target, "");
    write(baseline_backup, "abc");
    nlohmann::json baseline_entry;
    baseline_entry["path"] = storage::path_to_utf8(baseline_target);
    baseline_entry["temp"] = storage::path_to_utf8(baseline_temp);
    baseline_entry["backup"] = storage::path_to_utf8(baseline_backup);
    baseline_entry["existed"] = true;
    baseline_entry["remove"] = false;
    baseline_entry["old_digest"] = "44BC2CF5AD770999";
    baseline_entry["new_digest"] = "EF46DB3751D8E999";
    nlohmann::json baseline_plan;
    baseline_plan["operation"] = "files-stl-baseline-digest";
    baseline_plan["files"] = nlohmann::json::array({baseline_entry});

    insert_mutation_log(*db, "m-files-stl-baseline-prepared", "prepared",
                        baseline_plan.dump());
    auto baseline_prepared = mutations.recover();
    CHECK_EQ(baseline_prepared.restored, 1);
    CHECK_EQ(baseline_prepared.conflicts, 0);
    CHECK(read(baseline_target) == "abc");
    CHECK_FALSE(fs::exists(baseline_backup));
    CHECK(count_rows(*db, "file_mutations") == 0);

    write(baseline_target, "");
    insert_mutation_log(*db, "m-files-stl-baseline-applied", "applied", baseline_plan.dump());
    auto baseline_applied = mutations.recover();
    CHECK_EQ(baseline_applied.finalized, 1);
    CHECK_EQ(baseline_applied.conflicts, 0);
    CHECK(read(baseline_target) == "");
    CHECK(count_rows(*db, "file_mutations") == 0);
}
