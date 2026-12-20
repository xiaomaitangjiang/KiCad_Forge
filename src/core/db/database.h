#pragma once

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <list>
#include <memory>
#include <mutex>
#include <optional>
#include <stdexcept>
#include <string>
#include <type_traits>
#include <unordered_set>

struct sqlite3;

#include "core/db/db_session.h"
#include "util/error.h"

namespace kforge::storage {

/// SQLite database wrapper — public-domain sqlite3 C API.
/// No Qt or any heavy framework dependency.
/// 连接由 mutex_ 保护：一次完整操作对应一个 DbSession，
/// 仓储只接受 session 提供的连接，服务不得缓存裸 sqlite3*。
class Database {
public:
    static constexpr int kLatestSchemaVersion = 7;

    ~Database();

    /// 打开或新建数据库并执行迁移。kicad_share_override 为 nullopt 时自动探测系统 KiCad 路径；
    /// 传入显式路径或空串用于测试隔离。
    static util::Result<std::unique_ptr<Database>> open(
        const std::filesystem::path& path,
        std::optional<std::string> kicad_share_override = std::nullopt);

    /// 取一次独占数据库操作（不可重入：同一线程不可嵌套两个 session，也不可在活动读快照内嵌套）
    [[nodiscard]] DbSession session()
    {
        if (detail::thread_has_active_reader(this))
            throw std::logic_error(
                "Nesting writer DbSession inside an active read snapshot on the same Database is forbidden");
        return DbSession(db_, mutex_, data_revision_, writer_state_, this);
    }

    /// 借用写会话：活动读快照内嵌套或停写门禁已触发时拒绝借出（加锁前先检查避免串行自锁）。
    [[nodiscard]] util::Result<DbSession> borrow_writer()
    {
        if (detail::thread_has_active_reader(this))
            return std::unexpected(util::Error::make<util::Error::Kind::DbError>(
                "Nesting writer session inside an active read snapshot on the same Database is forbidden"));
        std::unique_lock lock(mutex_, std::defer_lock);
        if (!lock.try_lock())
        {
            writer_lock_contentions_.fetch_add(1, std::memory_order_release);
            lock.lock();
        }
        if (writer_state_.halted())
            return std::unexpected(util::Error::make<util::Error::Kind::DbError>(
                "Database writer is halted: " + writer_state_.halt_reason()));
        return DbSession(db_, std::move(lock), data_revision_, writer_state_, this);
    }

    /// 累计写会话互斥锁竞争次数（仅在 borrow_writer 进入阻塞等待时递增）。
    [[nodiscard]] std::uint64_t writer_lock_contentions() const noexcept
    {
        return writer_lock_contentions_.load(std::memory_order_acquire);
    }

    /// 限时取会话；活动读快照内嵌套或被长操作占住时返回 nullopt。
    /// 心跳/状态这类不能被拖住的调用用它 —— 超时即降级，不排队。
    [[nodiscard]] std::optional<DbSession> try_session(std::chrono::milliseconds timeout)
    {
        if (detail::thread_has_active_reader(this))
            return std::nullopt;
        std::unique_lock lock(mutex_, std::defer_lock);
        if (!lock.try_lock_for(timeout))
            return std::nullopt;
        return DbSession(db_, std::move(lock), data_revision_, writer_state_, this);
    }

    /// 同步隔离读快照作用域：
    /// - WAL 文件库按需打开独立 SQLITE_OPEN_READONLY|SQLITE_OPEN_PRIVATECACHE 连接，
    ///   由独立 reader_mutex_ 保护，一次一个调用；
    /// - 内存库与非 WAL 库限时/阻塞独占主连接，临时设置并复原 query_only 与 busy 策略；
    /// - BEGIN DEFERRED 后第一条读主库 SELECT 取得 revision 并固定快照；
    /// - 回调不可重入，也不允许在同一线程已持 writer 时嵌套调用。
    template <typename Fn>
    auto with_read_snapshot(Fn&& fn)
        -> decltype(fn(std::declval<const ReadSnapshot&>()))
    {
        using ResultType = decltype(fn(std::declval<const ReadSnapshot&>()));
        if constexpr (std::is_same_v<ResultType, util::Result<void>>)
        {
            auto outcome = run_read_snapshot_impl(
                std::nullopt,
                [&](const ReadSnapshot& snap) -> util::Result<void> { return fn(snap); });
            if (outcome.status == ReadSnapStatus::Ok)
                return {};
            return std::unexpected(std::move(*outcome.error));
        }
        else
        {
            using ValueType = typename ResultType::value_type;
            std::optional<ValueType> value;
            auto outcome = run_read_snapshot_impl(
                std::nullopt,
                [&](const ReadSnapshot& snap) -> util::Result<void>
                {
                    auto r = fn(snap);
                    if (!r)
                        return std::unexpected(std::move(r.error()));
                    value.emplace(std::move(*r));
                    return {};
                });
            if (outcome.status == ReadSnapStatus::Ok)
                return std::move(*value);
            return std::unexpected(std::move(*outcome.error));
        }
    }

    /// 带绝对截止预算的同步隔离读快照：锁等待与 SQL BUSY 重试共用同一 deadline。
    /// 返回 std::nullopt 表示预算耗尽（busy）；真实数据库错误返回 std::unexpected(Error)。
    template <typename Fn>
    auto try_with_read_snapshot(std::chrono::milliseconds budget, Fn&& fn)
        -> util::Result<std::optional<typename decltype(fn(std::declval<const ReadSnapshot&>()))::value_type>>
    {
        using ResultType = decltype(fn(std::declval<const ReadSnapshot&>()));
        using ValueType = typename ResultType::value_type;
        std::optional<ValueType> value;
        auto outcome = run_read_snapshot_impl(
            budget,
            [&](const ReadSnapshot& snap) -> util::Result<void>
            {
                auto r = fn(snap);
                if (!r)
                    return std::unexpected(std::move(r.error()));
                value.emplace(std::move(*r));
                return {};
            });
        if (outcome.status == ReadSnapStatus::Busy)
            return std::optional<ValueType>{std::nullopt};
        if (outcome.status == ReadSnapStatus::Error)
            return std::unexpected(std::move(*outcome.error));
        return value;
    }

    /// 宿主停机入口：标记关闭阻止后续读借用与排队重开，等待在途读结束后关闭独立 reader 连接。
    void close_reader() noexcept;
    [[nodiscard]] bool is_closing() const noexcept
    {
        return closing_.load(std::memory_order_acquire);
    }

    [[nodiscard]] bool uses_independent_reader() const noexcept
    {
        return !is_memory() && is_wal_;
    }
    [[nodiscard]] std::uint64_t reader_open_count() const noexcept
    {
        return reader_open_count_.load(std::memory_order_acquire);
    }
    [[nodiscard]] std::uint64_t reader_leak_count() const noexcept
    {
        return reader_leak_count_.load(std::memory_order_acquire);
    }
    [[nodiscard]] bool reader_disabled() const noexcept
    {
        return reader_disabled_flag_.load(std::memory_order_acquire);
    }

    util::Result<void> execute(const std::string& sql);

    /// 一致性快照（SQLite backup API）——迁移前留存原始证据，
    /// 不能直接复制文件：WAL 里可能还有未检查点的页。
    /// 使用 steady_clock 截止时间、BUSY 有限退避，并独立重开验证结构及完整性。
    util::Result<void> backup_to(const std::filesystem::path& path,
                                 std::chrono::milliseconds timeout = std::chrono::seconds(15),
                                 const std::atomic<bool>* cancel = nullptr);

    /// 统一数据版本：任何有效业务或文件变更事务确认提交后递增一次。
    [[nodiscard]] int64_t data_version() const { return data_revision_.value(); }
    void set_data_observer(DataRevision::Observer observer);
    [[nodiscard]] static const std::string& instance_id();
    /// 本次数据库打开周期的唯一标识（每次 Database::open 单调递增，用于缓存与在途隔离）。
    [[nodiscard]] std::uint64_t open_epoch() const noexcept { return open_epoch_; }

    /// 本次数据库打开周期内共享的在途暂存导入 operation_id 登记守卫（短锁、RAII 释放）。
    class InflightOperationGuard
    {
    public:
        InflightOperationGuard() = default;
        InflightOperationGuard(Database* owner, std::string id) noexcept
            : owner_(owner), operation_id_(std::move(id))
        {
        }
        InflightOperationGuard(InflightOperationGuard&& other) noexcept
            : owner_(std::exchange(other.owner_, nullptr)),
              operation_id_(std::move(other.operation_id_))
        {
        }
        InflightOperationGuard& operator=(InflightOperationGuard&& other) noexcept
        {
            if (this != &other)
            {
                release();
                owner_ = std::exchange(other.owner_, nullptr);
                operation_id_ = std::move(other.operation_id_);
            }
            return *this;
        }
        InflightOperationGuard(const InflightOperationGuard&) = delete;
        InflightOperationGuard& operator=(const InflightOperationGuard&) = delete;
        ~InflightOperationGuard() noexcept { release(); }

        void release() noexcept;

    private:
        Database* owner_{nullptr};
        std::string operation_id_;
    };

    /// 在短锁保护的 unordered_set 中抢占在途 operation_id；已存在时立即返回 nullopt 不排队。
    [[nodiscard]] std::optional<InflightOperationGuard> try_claim_operation(
        const std::string& operation_id);

    /// 暂存导入与 reset 排空的轻量活动登记（覆盖直接调用 StagedImporter::run 的场景）。
    struct ActiveStagedRun
    {
        std::atomic<bool> cancel_requested{false};
        bool in_commit{false};
    };

    class StagedRunGuard
    {
    public:
        StagedRunGuard() = default;
        StagedRunGuard(Database* owner, std::list<std::shared_ptr<ActiveStagedRun>>::iterator it,
                       std::shared_ptr<ActiveStagedRun> state) noexcept
            : owner_(owner), it_(it), state_(std::move(state))
        {
        }
        StagedRunGuard(StagedRunGuard&& other) noexcept
            : owner_(std::exchange(other.owner_, nullptr)),
              it_(other.it_),
              state_(std::move(other.state_))
        {
        }
        StagedRunGuard& operator=(StagedRunGuard&& other) noexcept
        {
            if (this != &other)
            {
                release();
                owner_ = std::exchange(other.owner_, nullptr);
                it_ = other.it_;
                state_ = std::move(other.state_);
            }
            return *this;
        }
        StagedRunGuard(const StagedRunGuard&) = delete;
        StagedRunGuard& operator=(const StagedRunGuard&) = delete;
        ~StagedRunGuard() noexcept { release(); }

        [[nodiscard]] bool cancel_requested() const noexcept
        {
            return state_ && state_->cancel_requested.load(std::memory_order_acquire);
        }
        /// 原子越过提交闸门：若 reset 取消先到则返回 false，否则标记 in_commit 等待真实终态。
        [[nodiscard]] bool try_enter_commit() noexcept;
        /// 当上层 TaskService::Context::try_enter_commit 已裁决进入不可取消提交期时，
        /// 无条件标记 in_commit 以避免二次闸门窗口误取消。
        void enter_commit_forced() noexcept;
        void release() noexcept;

    private:
        Database* owner_{nullptr};
        std::list<std::shared_ptr<ActiveStagedRun>>::iterator it_;
        std::shared_ptr<ActiveStagedRun> state_;
    };

    /// 准入一次暂存导入执行；若当前处于 reset 排空/清空窗口则返回 nullopt。
    [[nodiscard]] std::optional<StagedRunGuard> try_enter_staged_run();
    /// reset 期间关闭新暂存导入准入，取消未越过提交闸门的在途项，并等待全部在途项退出。
    /// 排空期间不持 writer、文件锁或任务退出所需的锁。超时未排空时自动恢复准入并返回 false。
    [[nodiscard]] bool begin_staged_reset_drain(
        std::optional<std::chrono::milliseconds> timeout = std::nullopt);
    [[nodiscard]] bool begin_staged_reset_drain_until(
        std::optional<std::chrono::steady_clock::time_point> deadline);
    void end_staged_reset_drain() noexcept;

    [[nodiscard]] bool writer_halted() const noexcept { return writer_state_.halted(); }
    [[nodiscard]] std::string writer_halt_reason() const { return writer_state_.halt_reason(); }
    void halt_writer(std::string reason) noexcept { writer_state_.halt(std::move(reason)); }

    [[nodiscard]] bool is_memory() const noexcept { return writer_state_.is_memory(); }
    [[nodiscard]] bool is_wal() const noexcept { return is_wal_; }
    [[nodiscard]] const std::string& journal_mode() const noexcept { return journal_mode_; }
    [[nodiscard]] int synchronous_mode() const noexcept { return synchronous_mode_; }
    [[nodiscard]] int schema_version() const noexcept { return schema_version_; }
    [[nodiscard]] const std::filesystem::path& path() const noexcept { return path_; }

private:
    friend struct DatabaseTestAccess;
    Database() = default;

    enum class ReadSnapStatus : std::uint8_t
    {
        Ok,
        Busy,
        Error,
    };

    struct ReadSnapOutcome
    {
        ReadSnapStatus status{ReadSnapStatus::Ok};
        std::optional<util::Error> error;
    };

    enum class DbOrigin : std::uint8_t
    {
        Memory,
        New,
        Empty,
        KnownApp,
    };

    util::Result<void> open_reader_locked(std::chrono::steady_clock::time_point deadline);
    ReadSnapOutcome run_read_snapshot_impl(
        std::optional<std::chrono::milliseconds> budget,
        const std::function<util::Result<void>(const ReadSnapshot&)>& fn);
    void retire_reader_locked(const char* reason, bool leaked_stmts) noexcept;
    util::Result<void> backup_to_locked(const std::filesystem::path& dest_path,
                                        std::chrono::steady_clock::time_point deadline,
                                        const std::atomic<bool>* cancel,
                                        bool verify_integrity);
    util::Result<void> configure_connection();
    util::Result<void> run_migrations(DbOrigin origin,
                                      const std::optional<std::string>& kicad_share_override);
    util::Result<void> run_startup_maintenance(const std::optional<std::string>& kicad_share_override);

    static constexpr std::uint64_t kMaxReaderLeaks = 2;

    sqlite3* db_{nullptr};
    std::timed_mutex mutex_;
    sqlite3* reader_db_{nullptr};
    std::timed_mutex reader_mutex_;
    std::weak_ptr<void> retiring_reader_;
    std::atomic<bool> closing_{false};
    std::atomic<std::uint64_t> reader_open_count_{0};
    std::atomic<std::uint64_t> reader_leak_count_{0};
    std::atomic<bool> reader_disabled_flag_{false};
    bool reader_disabled_{false};
    std::string reader_disable_reason_;
    std::atomic<std::uint64_t> writer_lock_contentions_{0};
    std::uint64_t open_epoch_{0};
    DataRevision data_revision_;
    WriterState writer_state_;
    std::filesystem::path path_;
    std::string journal_mode_;
    int synchronous_mode_{-1};
    bool is_wal_{false};
    int schema_version_{0};

    // 本次打开周期共享的在途 operation_id 集合（短锁保护，锁内不做 SQL/插件/文件操作）
    std::mutex inflight_ops_mutex_;
    std::unordered_set<std::string> inflight_operation_ids_;

    // 直接 StagedImporter::run 与 reset 的排空协调
    std::mutex staged_gate_mutex_;
    std::condition_variable staged_gate_cv_;
    bool staged_reset_blocked_{false};
    std::list<std::shared_ptr<ActiveStagedRun>> active_staged_runs_;
};

}  // namespace kforge::storage
