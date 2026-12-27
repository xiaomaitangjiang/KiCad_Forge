// Facade for all import entry points (route handlers + startup).
// Owns the ImportOrchestrator (background auto-import) and exposes
// synchronous one-shot imports — routes no longer construct ImportPipeline
// inline (previously duplicated in three POST handlers).
#pragma once

#include <chrono>
#include <functional>
#include <memory>
#include <optional>
#include <string>

#include "core/db/db_service.hpp"
#include "interface/api/import_orchestrator.h"
#include "interface/service/import/pipeline.h"
#include "util/config_store.h"
#include "util/error.h"

namespace kforge::plugin { class TaskService; }

namespace kforge::api {

class ImportOrchestrator;

struct ResetOptions {
    static constexpr std::chrono::milliseconds kDefaultDrainTimeout{15000};
    // nullopt = 使用 ImportManager 默认有限排空超时（生产默认 15s，杜绝无限等待）
    std::optional<std::chrono::milliseconds> drain_timeout;
    bool restart_after_reset = true;
};

struct ResetReport {
    bool ok = false;
    bool rejected = false;
    bool drained = false;
    bool cleared = false;
    bool vacuum_ok = false;
    bool restarted = false;
    bool restart_skipped = false;
    std::string error;
    std::string maintenance_error;
    std::string restart_error;
    std::int64_t data_revision = 0;
};

class ImportManager {
public:
    struct Options {
        // true = 本次忽略已缓存 mtime、强制重导启用目标。
        // 不再先 DELETE 全表：那样会在健康领取之前消费别人的来源快照，
        // 坏配置下会连带丢掉停用来源的 mtime。清表只属于 db/reset。
        bool force = false;
    };

    explicit ImportManager(classifier::TypeMatchingStore* matching_store = nullptr);
    ImportManager(ImportManager&&) noexcept = default;
    ImportManager(storage::Database& db, util::ConfigStore* config,
                  classifier::TypeMatchingStore* matching_store = nullptr);
    ~ImportManager();

    // Launcher 服务接口
    util::Result<void> build(storage::DbService& db, util::ConfigStore& cfg);
    util::Result<void> destroy();

    /// 绑定宿主 TaskService，供 reset 期间关闭暂存导入准入并排空在途任务。
    void attach_task_service(plugin::TaskService* tasks) noexcept;

    // Background auto-import (app startup / after db reset) — forwards to orchestrator
    void start_async();
    util::Result<void> start_async_checked();
    void stop_async();
    /// 宿主停机入口：关闭所有导入与重置准入，取消并等待全部后台/手动/目录导入退出。
    void stop_all_and_close();
    /// 停机前先置位关闭并向在途导入发取消信号（不阻塞等待，供 HTTP 停止前唤醒在途处理器）。
    void request_shutdown_cancel() noexcept;
    [[nodiscard]] bool is_running() const;
    [[nodiscard]] bool is_reset_in_progress() const;
    [[nodiscard]] bool is_shutting_down() const noexcept;
    [[nodiscard]] int sym_count() const;
    [[nodiscard]] int fp_count() const;
    [[nodiscard]] ImportOrchestrator* orchestrator() const { return orch_.get(); }

    // Synchronous imports for route handlers
    /// All enabled component libraries (+ legacy settings fallback).
    /// (No default argument here: Options' default member initializer needs
    /// the complete type, which is unavailable inside the class definition.)
    services::ImportPipeline::Result import_all(const Options& opts);
    /// One directory of symbols (POST /api/import?dir=).
    services::ImportPipeline::Result import_directory(
        const std::string& dir, services::progress progress_cb = {});

    /// 完整协调重置：关准入 → 排空后台/手动/目录导入与暂存任务（不持 writer/文件锁）→
    /// 显式事务清空指定数据与 mtime → 同写会话事务外执行 VACUUM → 释放会话后恢复准入并按需重启。
    ResetReport reset_database(const ResetOptions& opts = {});
    [[nodiscard]] std::chrono::milliseconds default_reset_drain_timeout() const noexcept;

    /// Drop the mtime snapshot table — used by db/reset (整表重建)。
    /// 重导入按钮走 import_all({.force = true})，不再经过这里。
    void clear_imported_files_cache();

private:
    friend struct ImportManagerTestAccess;
    struct GateState;
    void set_restart_hook(std::function<util::Result<void>()> hook);
    void set_before_async_start_hook(std::function<void()> hook);
    void set_after_reset_readmit_hook(std::function<void()> hook);
    void set_default_reset_drain_timeout(std::chrono::milliseconds timeout);

    storage::Database* db_{nullptr};
    util::ConfigStore* config_{nullptr};
    classifier::TypeMatchingStore* matching_store_;
    std::unique_ptr<ImportOrchestrator> orch_;
    std::unique_ptr<GateState> gate_;
};

}  // namespace kforge::api
