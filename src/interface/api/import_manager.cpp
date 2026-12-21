#include "interface/api/import_manager.h"

#include <atomic>
#include <condition_variable>
#include <list>
#include <mutex>
#include <sqlite3.h>
#include <utility>
#include <vector>

#include "interface/api/import_orchestrator.h"
#include "interface/service/editing/history.h"
#include "plugin/task_service.h"
#include "util/config_store.h"
#include "util/logger.h"

namespace kforge::api
{

struct ImportManager::GateState
{
    std::mutex mutex;
    std::condition_variable cv;
    bool reset_in_progress{false};
    bool shutting_down{false};
    std::uint64_t lifecycle_generation{0};
    std::size_t pending_async_starts{0};
    std::size_t active_manual_imports{0};
    std::size_t active_reset_calls{0};
    std::list<std::shared_ptr<std::atomic<bool>>> active_dir_imports;
    plugin::TaskService* tasks{nullptr};
    std::chrono::milliseconds default_reset_drain_timeout{ResetOptions::kDefaultDrainTimeout};
    // 测试注入钩子：生产环境为空
    std::function<util::Result<void>()> restart_hook;
    std::function<void()> before_async_start_hook;
    std::function<void()> after_reset_readmit_hook;
};

namespace
{

services::ImportPipeline::Result rejected_import(std::string message)
{
    services::ImportPipeline::Result res;
    res.error_count = 1;
    res.errors.push_back(std::move(message));
    return res;
}

util::Result<void> exec_single_statement(sqlite3* db, const char* sql, const char* context)
{
    sqlite3_stmt* stmt = nullptr;
    if (sqlite3_prepare_v2(db, sql, -1, &stmt, nullptr) != SQLITE_OK)
    {
        const int ext = sqlite3_extended_errcode(db);
        const char* msg = sqlite3_errmsg(db);
        return std::unexpected(util::Error::make_with_sqlite_code<util::Error::Kind::DbError>(
            std::string(context) + ": " + (msg ? msg : "prepare failed"), ext));
    }
    int rc = SQLITE_OK;
    while ((rc = sqlite3_step(stmt)) == SQLITE_ROW)
    {
    }
    const int ext = (rc == SQLITE_DONE) ? SQLITE_OK : sqlite3_extended_errcode(db);
    const std::string msg =
        (rc == SQLITE_DONE) ? std::string{} : std::string(sqlite3_errmsg(db) ? sqlite3_errmsg(db) : "step failed");
    sqlite3_finalize(stmt);
    if (rc != SQLITE_DONE)
    {
        std::string full = std::string(context) + ": " + msg;
        if (ext == SQLITE_BUSY || ext == SQLITE_LOCKED || (ext & 0xff) == SQLITE_BUSY ||
            (ext & 0xff) == SQLITE_LOCKED)
            full = "SQLITE_BUSY " + full;
        return std::unexpected(
            util::Error::make_with_sqlite_code<util::Error::Kind::DbError>(std::move(full), ext));
    }
    return {};
}

}  // namespace

ImportManager::ImportManager(classifier::TypeMatchingStore* matching_store)
    : matching_store_(matching_store ? matching_store
                                     : &classifier::TypeMatchingStore::instance()),
      gate_(std::make_unique<GateState>())
{
}

ImportManager::ImportManager(storage::Database& db, util::ConfigStore* config,
                             classifier::TypeMatchingStore* matching_store)
    : db_(&db),
      config_(config),
      matching_store_(matching_store ? matching_store
                                     : &classifier::TypeMatchingStore::instance()),
      orch_(std::make_unique<ImportOrchestrator>(db, config, matching_store_)),
      gate_(std::make_unique<GateState>())
{
}

ImportManager::~ImportManager()
{
    if (gate_)
        stop_all_and_close();
}

// ---- Launcher 服务接口 ----
util::Result<void> ImportManager::build(storage::DbService& db, util::ConfigStore& cfg)
{
    if (!gate_)
        gate_ = std::make_unique<GateState>();
    {
        std::lock_guard lock(gate_->mutex);
        gate_->shutting_down = false;
        gate_->reset_in_progress = false;
    }
    db_ = &db.database();
    config_ = &cfg;
    orch_ = std::make_unique<ImportOrchestrator>(*db_, config_, matching_store_);
    return {};
}

util::Result<void> ImportManager::destroy()
{
    stop_all_and_close();
    orch_.reset();
    db_ = nullptr;
    config_ = nullptr;
    return {};
}

void ImportManager::attach_task_service(plugin::TaskService* tasks) noexcept
{
    if (!gate_)
        return;
    std::lock_guard lock(gate_->mutex);
    gate_->tasks = tasks;
}

// ---- Background auto-import (forwards to orchestrator) ----

void ImportManager::start_async()
{
    (void) start_async_checked();
}

util::Result<void> ImportManager::start_async_checked()
{
    if (!orch_ || !gate_)
        return std::unexpected(util::Error::make<util::Error::Kind::ServiceError>(
            "Import orchestrator is unavailable"));
    std::function<util::Result<void>()> hook;
    std::function<void()> before_start;
    std::uint64_t admitted_generation = 0;
    {
        std::lock_guard lock(gate_->mutex);
        if (gate_->shutting_down)
            return std::unexpected(util::Error::make<util::Error::Kind::ServiceError>(
                "Import manager is shutting down"));
        if (gate_->reset_in_progress)
            return std::unexpected(util::Error::make<util::Error::Kind::ServiceError>(
                "Database reset in progress"));
        hook = gate_->restart_hook;
        before_start = gate_->before_async_start_hook;
        admitted_generation = gate_->lifecycle_generation;
        ++gate_->pending_async_starts;
    }
    struct PendingStartGuard
    {
        GateState* gate;
        ~PendingStartGuard() noexcept
        {
            std::lock_guard lock(gate->mutex);
            if (gate->pending_async_starts > 0)
                --gate->pending_async_starts;
            // 在持锁状态下唤醒等待者，解锁后绝不再触碰 gate/cv（防并发析构 UAF）
            gate->cv.notify_all();
        }
    } pending_guard{gate_.get()};

    if (before_start)
        before_start();

    auto commit_admitted = [this, admitted_generation](
                               const std::function<void()>& on_admitted) -> bool
    {
        std::lock_guard lock(gate_->mutex);
        if (gate_->shutting_down || gate_->reset_in_progress ||
            gate_->lifecycle_generation != admitted_generation)
            return false;
        if (on_admitted)
            on_admitted();
        return true;
    };
    if (!commit_admitted({}))
        return std::unexpected(util::Error::make<util::Error::Kind::ServiceError>(
            "Import start cancelled by reset or shutdown"));
    if (db_ && db_->writer_halted())
        return std::unexpected(util::Error::make<util::Error::Kind::DbError>(
            "Database writer is halted: " + db_->writer_halt_reason()));
    if (hook)
        return hook();
    return orch_->start_checked(commit_admitted);
}

void ImportManager::stop_async()
{
    if (orch_)
        orch_->stop();
}

void ImportManager::set_restart_hook(std::function<util::Result<void>()> hook)
{
    if (!gate_)
        return;
    std::lock_guard lock(gate_->mutex);
    gate_->restart_hook = std::move(hook);
}

void ImportManager::set_before_async_start_hook(std::function<void()> hook)
{
    if (!gate_)
        return;
    std::lock_guard lock(gate_->mutex);
    gate_->before_async_start_hook = std::move(hook);
}

void ImportManager::set_after_reset_readmit_hook(std::function<void()> hook)
{
    if (!gate_)
        return;
    std::lock_guard lock(gate_->mutex);
    gate_->after_reset_readmit_hook = std::move(hook);
}

void ImportManager::set_default_reset_drain_timeout(std::chrono::milliseconds timeout)
{
    if (!gate_)
        return;
    std::lock_guard lock(gate_->mutex);
    gate_->default_reset_drain_timeout = timeout;
}

std::chrono::milliseconds ImportManager::default_reset_drain_timeout() const noexcept
{
    if (!gate_)
        return ResetOptions::kDefaultDrainTimeout;
    std::lock_guard lock(gate_->mutex);
    return gate_->default_reset_drain_timeout;
}

void ImportManager::request_shutdown_cancel() noexcept
{
    if (!gate_)
        return;
    // 零堆分配：锁内置位关闭状态、递增代次、写原子取消标志并持锁唤醒，解锁后不再触碰成员
    std::lock_guard lock(gate_->mutex);
    gate_->shutting_down = true;
    ++gate_->lifecycle_generation;
    if (orch_)
        orch_->request_cancel();
    for (const auto& flag : gate_->active_dir_imports)
        if (flag)
            flag->store(true, std::memory_order_release);
    gate_->cv.notify_all();
}

void ImportManager::stop_all_and_close()
{
    if (!gate_)
        return;
    // 零堆分配：锁内置位 shutting_down、递增代次、写原子取消标志并持锁唤醒（~ImportManager 析构安全）
    {
        std::lock_guard lock(gate_->mutex);
        gate_->shutting_down = true;
        ++gate_->lifecycle_generation;
        if (orch_)
            orch_->request_cancel();
        for (const auto& flag : gate_->active_dir_imports)
            if (flag)
                flag->store(true, std::memory_order_release);
        gate_->cv.notify_all();
    }
    // 先等待在途 start_async_checked 交接退出（其令牌已被 lifecycle_generation 失效），
    // 再停止后台导入线程并等待全部目录/手动/reset 调用（含恢复准入后的重启收尾）彻底退出。
    {
        std::unique_lock lock(gate_->mutex);
        gate_->cv.wait(lock, [this] { return gate_->pending_async_starts == 0; });
    }
    if (orch_)
        orch_->stop();
    std::unique_lock lock(gate_->mutex);
    gate_->cv.wait(lock, [this] {
        return gate_->active_dir_imports.empty() && gate_->active_manual_imports == 0 &&
               gate_->pending_async_starts == 0 && !gate_->reset_in_progress &&
               gate_->active_reset_calls == 0;
    });
}

bool ImportManager::is_running() const
{
    return orch_ && orch_->is_running();
}

bool ImportManager::is_reset_in_progress() const
{
    if (!gate_)
        return false;
    std::lock_guard lock(gate_->mutex);
    return gate_->reset_in_progress;
}

bool ImportManager::is_shutting_down() const noexcept
{
    if (!gate_)
        return false;
    std::lock_guard lock(gate_->mutex);
    return gate_->shutting_down;
}

int ImportManager::sym_count() const
{
    return orch_ ? orch_->sym_count() : 0;
}

int ImportManager::fp_count() const
{
    return orch_ ? orch_->fp_count() : 0;
}

// ---- Synchronous imports ----

services::ImportPipeline::Result ImportManager::import_all(const Options& opts)
{
    if (!orch_ || !gate_)
        return rejected_import("Import manager is unavailable");
    std::uint64_t admitted_generation = 0;
    {
        std::lock_guard lock(gate_->mutex);
        if (gate_->shutting_down)
            return rejected_import("Import manager is shutting down");
        if (gate_->reset_in_progress)
            return rejected_import("Database reset in progress; cannot start import");
        admitted_generation = gate_->lifecycle_generation;
        ++gate_->active_manual_imports;
    }
    struct ManualGuard
    {
        GateState* gate;
        ~ManualGuard() noexcept
        {
            std::lock_guard lock(gate->mutex);
            if (gate->active_manual_imports > 0)
                --gate->active_manual_imports;
            // 在持锁状态下唤醒，解锁后绝不再触碰 gate/cv（防并发析构 UAF）
            gate->cv.notify_all();
        }
    } guard{gate_.get()};

    if (opts.force)
    {
        // 只停止后台线程；清空快照表会让「还没健康领取」的坏配置消费掉别人的
        // mtime，force 语义改为在同一个健康 lease 内忽略本次已缓存 mtime。
        orch_->stop();
    }
    auto commit_admitted = [this, admitted_generation](
                               const std::function<void()>& on_admitted) -> bool
    {
        std::lock_guard lock(gate_->mutex);
        if (gate_->shutting_down || gate_->reset_in_progress ||
            gate_->lifecycle_generation != admitted_generation)
            return false;
        if (on_admitted)
            on_admitted();
        return true;
    };
    return orch_->run_now(opts.force, commit_admitted);
}

services::ImportPipeline::Result ImportManager::import_directory(
    const std::string& dir, services::progress progress_cb)
{
    if (!db_ || !gate_)
        return rejected_import("Import manager is unavailable");

    auto cancel_flag = std::make_shared<std::atomic<bool>>(false);
    std::list<std::shared_ptr<std::atomic<bool>>>::iterator slot;
    {
        std::lock_guard lock(gate_->mutex);
        if (gate_->shutting_down)
            return rejected_import("Import manager is shutting down");
        if (gate_->reset_in_progress)
            return rejected_import("Database reset in progress; cannot start directory import");
        slot = gate_->active_dir_imports.insert(gate_->active_dir_imports.end(), cancel_flag);
    }
    struct DirGuard
    {
        GateState* gate;
        std::list<std::shared_ptr<std::atomic<bool>>>::iterator it;
        ~DirGuard() noexcept
        {
            std::lock_guard lock(gate->mutex);
            gate->active_dir_imports.erase(it);
            // 在持锁状态下唤醒，解锁后绝不再触碰 gate/cv（防并发析构 UAF）
            gate->cv.notify_all();
        }
    } guard{gate_.get(), slot};

    // 平时保留 IC-025 并发行为：目录导入拥有独立 Pipeline 与独立取消信号，不经过 orchestrator 闸门。
    services::ImportPipeline pipe(*db_, cancel_flag.get(), false, matching_store_);
    if (progress_cb.fn)
        pipe | std::move(progress_cb);
    pipe | services::symbols_from{.dir = dir, .comp_lib_id = ""};
    return pipe | services::execute;
}

ResetReport ImportManager::reset_database(const ResetOptions& opts)
{
    ResetReport report;
    if (!db_ || !gate_)
    {
        report.error = "Database or import manager is unavailable";
        return report;
    }

    // 1. 关准入、登记 reset 存活计数、递增代次并零堆分配直接置原子取消标志（同锁全序）
    plugin::TaskService* tasks = nullptr;
    std::function<void()> after_readmit_hook;
    std::chrono::milliseconds effective_drain_timeout = ResetOptions::kDefaultDrainTimeout;
    {
        std::lock_guard lock(gate_->mutex);
        if (gate_->shutting_down)
        {
            report.rejected = true;
            report.error = "Import manager is shutting down";
            return report;
        }
        if (gate_->reset_in_progress)
        {
            report.rejected = true;
            report.error = "Database reset already in progress";
            return report;
        }
        effective_drain_timeout = opts.drain_timeout.value_or(gate_->default_reset_drain_timeout);
        tasks = gate_->tasks;
        after_readmit_hook = gate_->after_reset_readmit_hook;
        gate_->reset_in_progress = true;
        ++gate_->active_reset_calls;
        ++gate_->lifecycle_generation;
        if (orch_)
            orch_->request_cancel();
        for (const auto& flag : gate_->active_dir_imports)
            if (flag)
                flag->store(true, std::memory_order_release);
    }

    // 最外层存活守卫：与 reset_in_progress 解耦，覆盖到恢复准入后的重启判断与最后一次成员访问彻底结束，
    // 递减与 notify_all 均在 gate 锁内完成，确保并发 destroy/析构不会提前清空 db_ 或释放 gate_。
    struct ResetCallGuard
    {
        GateState* gate;
        ~ResetCallGuard() noexcept
        {
            std::lock_guard lock(gate->mutex);
            if (gate->active_reset_calls > 0)
                --gate->active_reset_calls;
            gate->cv.notify_all();
        }
    } reset_call_guard{gate_.get()};

    bool task_drain_active = false;
    bool staged_drain_active = false;
    bool gate_released = false;
    auto restore_admission = [&]() noexcept
    {
        if (gate_released)
            return;
        gate_released = true;
        if (staged_drain_active)
        {
            db_->end_staged_reset_drain();
            staged_drain_active = false;
        }
        if (task_drain_active && tasks)
        {
            tasks->end_reset_drain();
            task_drain_active = false;
        }
        std::lock_guard lock(gate_->mutex);
        gate_->reset_in_progress = false;
        gate_->cv.notify_all();
    };
    struct RestoreGuard
    {
        decltype(restore_admission)& fn;
        ~RestoreGuard() noexcept { fn(); }
    } restore_guard{restore_admission};

    // 2. 排空：不持 writer、文件锁或任务退出所需的锁；全部阶段共享同一个绝对 steady_clock 截止时间。
    const auto deadline = std::optional<std::chrono::steady_clock::time_point>(
        std::chrono::steady_clock::now() + effective_drain_timeout);

    // 2a. 等待已通过准入检查、正在交接中的 start_async_checked 全部退出（其旧令牌已失效）
    {
        std::unique_lock lock(gate_->mutex);
        if (!gate_->cv.wait_until(lock, *deadline,
                                  [this] { return gate_->pending_async_starts == 0; }))
        {
            report.error = "Failed to drain pending background import starts before reset";
            return report;
        }
    }

    // 2b. TaskService 暂存任务：取消未进入 commit 的任务，等待已越过 try_enter_commit 的任务到达真实终态
    if (tasks)
    {
        if (!tasks->begin_reset_drain_until(deadline))
        {
            report.error = "Failed to drain active staged import tasks before reset";
            return report;
        }
        task_drain_active = true;
    }

    // 2c. 直接 StagedImporter::run 排空
    if (!db_->begin_staged_reset_drain_until(deadline))
    {
        report.error = "Failed to drain active direct staged imports before reset";
        return report;
    }
    staged_drain_active = true;

    // 2d. 后台与手动导入排空（ImportOrchestrator，共享同一绝对截止时间）
    if (orch_ && !orch_->stop_until(deadline))
    {
        report.error = "Failed to drain active background or manual import before reset";
        return report;
    }

    // 2e. 直接目录导入与手动导入包装器排空（覆盖从准入到最后一次发布）
    {
        std::unique_lock lock(gate_->mutex);
        auto pred = [this] {
            return gate_->active_dir_imports.empty() && gate_->active_manual_imports == 0 &&
                   gate_->pending_async_starts == 0;
        };
        if (!gate_->cv.wait_until(lock, *deadline, pred))
        {
            report.error = "Failed to drain active directory or manual imports before reset";
            return report;
        }
    }
    report.drained = true;

    // 3. 在显式事务中清空指定数据与 mtime（保留配置、kforge_data_revision 与 import_operations），
    //    确认提交后在同一写会话事务外结束活动语句并执行 VACUUM（不重复加锁、不排空 WAL 读者）。
    {
        auto borrowed = db_->borrow_writer();
        if (!borrowed)
        {
            report.error = borrowed.error().format_message();
            return report;
        }
        auto& session = *borrowed;
        if (auto begun = session.begin(); !begun)
        {
            report.error = begun.error().format_message();
            return report;
        }

        const char* clears[] = {
            "DELETE FROM symbol_footprint_links",
            "DELETE FROM footprint_model_links",
            "DELETE FROM symbols",
            "DELETE FROM footprints",
            "DELETE FROM models_3d",
            "DELETE FROM libraries",
            "DELETE FROM imported_files",
        };
        for (const char* sql : clears)
        {
            if (auto r = exec_single_statement(session.handle(), sql, "Reset clear"); !r)
            {
                report.error = r.error().format_message();
                if (auto rolled = session.rollback(); !rolled)
                    report.error += " (rollback failed: " + rolled.error().format_message() + ")";
                return report;
            }
        }

        if (auto committed = session.commit(); !committed)
        {
            report.error = committed.error().format_message();
            return report;
        }

        report.cleared = true;
        report.data_revision = db_->data_version();

        // 确认提交后在同一写会话事务外执行 VACUUM（所有本会话清空语句已 finalize，
        // DataRevision 长期语句均已 reset；不重复加锁，也不强制排空 WAL 读者）。
        if (auto vac = exec_single_statement(session.handle(), "VACUUM", "Reset VACUUM"); !vac)
        {
            report.vacuum_ok = false;
            report.maintenance_error =
                "Data cleared, but VACUUM maintenance failed: " + vac.error().format_message();
        }
        else
        {
            report.vacuum_ok = true;
        }
    }  // 释放写会话（释放写锁并派发 data.changed 通知）

    // 4. 释放写会话后恢复健康入口并刷新编辑历史边界（此时 active_reset_calls > 0 持续保活 db_/orch_/gate_）
    restore_admission();
    services::note_successful_edit();

    if (after_readmit_hook)
        after_readmit_hook();

    // 5. 按原流程尝试重启；在恢复准入后再次核对 shutting_down，停机或停写时不重启；清空/维护/重启失败各自报告
    bool shutting_down_now = false;
    {
        std::lock_guard lock(gate_->mutex);
        shutting_down_now = gate_->shutting_down;
    }
    if (!opts.restart_after_reset || shutting_down_now || db_->writer_halted())
    {
        report.restart_skipped = true;
    }
    else
    {
        if (auto started = start_async_checked(); !started)
        {
            bool shutdown_raced = false;
            {
                std::lock_guard lock(gate_->mutex);
                shutdown_raced = gate_->shutting_down;
            }
            if (shutdown_raced)
            {
                report.restart_skipped = true;
            }
            else
            {
                report.restarted = false;
                report.restart_error =
                    "Data cleared, but auto-import restart failed: " +
                    started.error().format_message();
            }
        }
        else
        {
            report.restarted = true;
        }
    }

    if (!report.vacuum_ok)
    {
        report.error = report.maintenance_error;
        if (!report.restart_error.empty())
            report.error += "; " + report.restart_error;
        report.ok = false;
    }
    else if (!report.restarted && !report.restart_skipped)
    {
        report.error = report.restart_error;
        report.ok = false;
    }
    else
    {
        report.ok = true;
    }
    return report;
}

void ImportManager::clear_imported_files_cache()
{
    auto session = db_->session();
    char* errmsg = nullptr;
    if (sqlite3_exec(session.handle(), "DELETE FROM imported_files", nullptr, nullptr, &errmsg) !=
        SQLITE_OK)
    {
        kforge::util::log_error{}("Failed to clear imported_files cache: {}",
                                  errmsg != nullptr ? errmsg : "SQL error");
        sqlite3_free(errmsg);
    }
}

}  // namespace kforge::api
