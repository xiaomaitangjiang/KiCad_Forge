// Background import controller — owns import + link threads and atomic counters
#pragma once

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <functional>
#include <mutex>
#include <optional>
#include <string>
#include <thread>

#include "interface/service/import/pipeline.h"
#include "util/error.h"

namespace kforge::storage { class Database; }
namespace kforge::util { class ConfigStore; }

namespace kforge::api {

class ImportOrchestrator {
public:
    struct ProgressSnapshot {
        std::string phase = "idle";
        int completed = 0;
        int total = 0;
    };
    ImportOrchestrator(storage::Database& db, util::ConfigStore* config = nullptr,
                       classifier::TypeMatchingStore* matching_store = nullptr)
        : db_(&db), config_(config), matching_store_(matching_store ? matching_store
                                       : &classifier::TypeMatchingStore::instance())
    {
    }
    ~ImportOrchestrator();

    // Start background import. Safe to call multiple times — skips if already running.
    void start();
    // 准入复验提交回调：在 join 旧线程之后，在同一个 gate 锁临界区内复验代次与准入，
    // 确认仍有效后才执行 on_admitted()（清除 cancel_），彻底消除清取消窗口。
    using AdmitCommitFn = std::function<bool(const std::function<void()>& on_admitted)>;
    // Checked start used by reset restart and ImportManager.
    util::Result<void> start_checked(AdmitCommitFn commit_admitted = {});

    // Signal cancellation without waiting.
    void request_cancel() noexcept { cancel_.store(true, std::memory_order_release); }

    // Signal stop and wait for threads to finish
    void stop();
    // Signal stop and wait up to timeout (nullopt = wait indefinitely). Returns false if still active.
    [[nodiscard]] bool stop_with_timeout(std::optional<std::chrono::milliseconds> timeout);
    // Signal stop and wait until absolute steady_clock deadline (nullopt = wait indefinitely).
    [[nodiscard]] bool stop_until(
        std::optional<std::chrono::steady_clock::time_point> deadline);

    [[nodiscard]] bool is_running() const { return running_.load(std::memory_order_acquire); }
    [[nodiscard]] int sym_count() const { return sym_count_.load(std::memory_order_relaxed); }
    [[nodiscard]] int fp_count() const { return fp_count_.load(std::memory_order_relaxed); }
    [[nodiscard]] bool cancel_requested() const { return cancel_.load(std::memory_order_relaxed); }
    // 独立于数据库会话：导入事务持有 SQLite 连接时仍可读取当前文件进度。
    [[nodiscard]] ProgressSnapshot progress_snapshot() const;
    using ProgressObserver = std::function<void(const ProgressSnapshot&, bool importing)>;
    void set_progress_observer(ProgressObserver observer);

    // Import completion is independent of committed workspace revisions.
    [[nodiscard]] int64_t import_seq() const { return import_seq_.load(std::memory_order_relaxed); }

    // Synchronous import, including relationship reconciliation (manual "Reimport" button)。
    // force = 本次忽略已缓存 mtime（在同一个健康 lease 内处理，不清全局快照表）。
    services::ImportPipeline::Result run_now(bool force = false,
                                             AdmitCommitFn commit_admitted = {});

    // 仅供测试：在 join 旧线程之后、进入 gate 复验并清除 cancel_ 之前注入确定性屏障。
    void set_before_commit_admitted_hook(std::function<void()> hook);

private:
    struct ActiveGuard;
    void mark_inactive() noexcept;
    void run_before_commit_admitted_hook();

    storage::Database* db_;
    util::ConfigStore* config_{nullptr};
    classifier::TypeMatchingStore* matching_store_;
    // Serializes lifecycle changes and manual imports. Progress has its own
    // mutex, so reading the snapshot never waits for an import to finish.
    std::timed_mutex execution_mutex_;
    std::thread import_thread_;
    std::mutex run_state_mutex_;
    std::condition_variable run_cv_;
    bool active_{false};
    std::function<void()> before_commit_admitted_hook_;
    std::atomic<bool> running_{false};
    std::atomic<bool> cancel_{false};
    std::atomic<int> sym_count_{0};
    std::atomic<int> fp_count_{0};
    std::atomic<int64_t> import_seq_{0};
    mutable std::mutex progress_mutex_;
    ProgressSnapshot progress_;
    ProgressObserver progress_observer_;
    void update_progress(const std::string& phase, int completed, int total);
    void finish_progress(const services::ImportPipeline::Result& result);
    void stop_locked();
};

}  // namespace kforge::api
