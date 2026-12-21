// 数据库操作边界：一次完整数据库操作内的独占访问 + 显式事务 + 单次发布版本协议。
// 仓储只接受 session 提供的连接，服务不得跨请求缓存裸 sqlite3*。
#pragma once

#include <atomic>
#include <chrono>
#include <cstdint>
#include <functional>
#include <limits>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include <sqlite3.h>

#include "util/error.h"

namespace kforge::storage
{

/// 写连接运行状态：控制不可恢复故障后的全局停写门禁（D6 / R13 / R2）。
class WriterState
{
public:
    void set_memory(bool is_memory) noexcept { is_memory_ = is_memory; }
    [[nodiscard]] bool is_memory() const noexcept { return is_memory_; }

    [[nodiscard]] bool halted() const noexcept
    {
        return halted_.load(std::memory_order_acquire);
    }

    [[nodiscard]] std::string halt_reason() const
    {
        std::lock_guard lock(reason_mutex_);
        return halt_reason_;
    }

    void halt_noalloc() noexcept
    {
        halted_.store(true, std::memory_order_release);
    }

    void halt(std::string reason) noexcept
    {
        halted_.store(true, std::memory_order_release);
        try
        {
            std::lock_guard lock(reason_mutex_);
            if (halt_reason_.empty())
                halt_reason_ = std::move(reason);
        }
        catch (...)
        {
        }
    }

private:
    std::atomic<bool> halted_{false};
    mutable std::mutex reason_mutex_;
    std::string halt_reason_;
    bool is_memory_{false};
};

/// 主库持久化版本 + 连接级 TEMP 变更标记 + 提交后镜像与单调观察者通知。
class DataRevision
{
public:
    using Observer = std::function<void(int64_t)>;

    /// 安装连接级 TEMP 表、七张业务表的 TEMP 触发器，并预编译读写主库版本语句。
    util::Result<void> install(sqlite3* db);
    void close() noexcept;

    /// 判断语句是否为 DataRevision 持有的长期预编译语句（用于主连接读清理时区分合法长期语句与遗留语句）。
    [[nodiscard]] bool owns_statement(const sqlite3_stmt* stmt) const noexcept
    {
        return stmt != nullptr &&
               (stmt == read_pending_ || stmt == read_main_rev_ || stmt == advance_main_rev_);
    }

    /// 从 TEMP 表读取当前变更标记。
    util::Result<int64_t> read_temp_marker(sqlite3* db) noexcept;
    /// 从主库 kforge_data_revision(id=1) 读取并校验非负整数版本。
    util::Result<int64_t> read_main_revision(sqlite3* db) noexcept;
    /// 条件更新主库版本 expected -> next，核对恰好修改 1 行。
    util::Result<void> advance_main_revision(sqlite3* db, int64_t expected, int64_t next) noexcept;

    /// 初始化内存镜像与已通知水位（仅在 Database::open 开放服务前调用，不触发 SSE）。
    void init_mirror(int64_t initial_revision) noexcept
    {
        value_.store(initial_revision, std::memory_order_release);
        std::lock_guard lock(notify_mutex_);
        last_notified_ = initial_revision;
    }

    /// 确认 COMMIT 成功后同步内存镜像。
    void sync_mirror(int64_t committed_revision) noexcept
    {
        value_.store(committed_revision, std::memory_order_release);
    }

    [[nodiscard]] int64_t value() const noexcept
    {
        return value_.load(std::memory_order_acquire);
    }

    void set_observer(Observer obs)
    {
        auto slot = obs ? std::make_shared<const Observer>(std::move(obs)) : nullptr;
        std::lock_guard lock(observer_slot_mutex_);
        observer_ = std::move(slot);
    }

    [[nodiscard]] std::shared_ptr<const Observer> load_observer() const
    {
        std::lock_guard lock(observer_slot_mutex_);
        return observer_;
    }

    /// 写锁释放后调用：保证版本严格递增、防止晚到通知倒退、吞掉 SSE 投递异常。
    void dispatch_observer(const std::shared_ptr<const Observer>& obs, int64_t revision) noexcept
    {
        if (!obs)
            return;
        std::lock_guard lock(notify_mutex_);
        if (revision <= last_notified_)
            return;
        last_notified_ = revision;
        try
        {
            (*obs)(revision);
        }
        catch (...)
        {
            /* The committed write does not depend on notification delivery. */
        }
    }

private:
    sqlite3_stmt* read_pending_{nullptr};
    sqlite3_stmt* read_main_rev_{nullptr};
    sqlite3_stmt* advance_main_rev_{nullptr};
    std::atomic<int64_t> value_{0};
    mutable std::mutex observer_slot_mutex_;
    std::shared_ptr<const Observer> observer_;
    std::mutex notify_mutex_;
    int64_t last_notified_{-1};
};

/// 同步隔离读快照作用域句柄：在 BEGIN DEFERRED + 首条读主库 SELECT 固定 revision 后创建。
/// 不可拷贝、不可移动、不可脱离 with_read_snapshot 回调生命周期；禁止缓存裸句柄或借用列数据。
class ReadSnapshot
{
public:
    ReadSnapshot(sqlite3* db, std::int64_t revision, std::uint64_t open_epoch,
                 std::chrono::steady_clock::time_point deadline) noexcept
        : db_(db), revision_(revision), open_epoch_(open_epoch), deadline_(deadline)
    {
    }
    ReadSnapshot(const ReadSnapshot&) = delete;
    ReadSnapshot& operator=(const ReadSnapshot&) = delete;
    ReadSnapshot(ReadSnapshot&&) = delete;
    ReadSnapshot& operator=(ReadSnapshot&&) = delete;

    [[nodiscard]] sqlite3* handle() const noexcept { return db_; }
    [[nodiscard]] std::int64_t revision() const noexcept { return revision_; }
    [[nodiscard]] std::uint64_t open_epoch() const noexcept { return open_epoch_; }
    [[nodiscard]] std::chrono::steady_clock::time_point deadline() const noexcept
    {
        return deadline_;
    }

private:
    sqlite3* db_{nullptr};
    std::int64_t revision_{0};
    std::uint64_t open_epoch_{0};
    std::chrono::steady_clock::time_point deadline_{};
};

namespace detail
{
/// 零堆分配侵入式栈链表节点：登记当前线程活跃 reader/writer，彻底杜绝 bad_alloc 绕过嵌套保护。
struct ActiveTagNode
{
    const void* tag{nullptr};
    ActiveTagNode* prev{nullptr};
};

bool thread_has_active_writer(const void* tag) noexcept;
bool thread_has_active_reader(const void* tag) noexcept;
void link_active_writer(ActiveTagNode& node) noexcept;
void unlink_active_writer(ActiveTagNode& node) noexcept;
void relink_active_writer(ActiveTagNode& old_node, ActiveTagNode& new_node) noexcept;
void link_active_reader(ActiveTagNode& node) noexcept;
void unlink_active_reader(ActiveTagNode& node) noexcept;

struct ScopedActiveReader
{
    ActiveTagNode node;
    explicit ScopedActiveReader(const void* t) noexcept : node{t, nullptr}
    {
        link_active_reader(node);
    }
    ~ScopedActiveReader() noexcept
    {
        unlink_active_reader(node);
    }
    ScopedActiveReader(const ScopedActiveReader&) = delete;
    ScopedActiveReader& operator=(const ScopedActiveReader&) = delete;
};
}  // namespace detail

/// 一次完整的数据库操作。构造时取得进程内独占锁，析构时释放；
/// 期间对连接的访问一律经 handle()。事务由 begin()/commit() 显式管理，
/// 析构时仅作不抛异常的兜底回滚，严禁另开事务或误发成功通知。
class DbSession
{
public:
    DbSession(sqlite3* db, std::timed_mutex& mutex, DataRevision& revision, WriterState& state,
              const void* owner_tag = nullptr)
        : lock_(mutex), db_(db), revision_(&revision), state_(&state), writer_node_{owner_tag, nullptr}
    {
        detail::link_active_writer(writer_node_);
    }

    /// 已持锁的会话：由 Database::try_session / borrow_writer 在取锁成功后移交
    DbSession(sqlite3* db, std::unique_lock<std::timed_mutex> lock, DataRevision& revision,
              WriterState& state, const void* owner_tag = nullptr)
        : lock_(std::move(lock)),
          db_(db),
          revision_(&revision),
          state_(&state),
          writer_node_{owner_tag, nullptr}
    {
        detail::link_active_writer(writer_node_);
    }

    DbSession(DbSession&& other) noexcept
        : lock_(std::move(other.lock_)),
          db_(std::exchange(other.db_, nullptr)),
          revision_(std::exchange(other.revision_, nullptr)),
          state_(std::exchange(other.state_, nullptr)),
          writer_node_{nullptr, nullptr},
          in_transaction_(std::exchange(other.in_transaction_, false)),
          tx_start_revision_(other.tx_start_revision_),
          tx_start_temp_marker_(other.tx_start_temp_marker_),
          tx_file_change_intent_(std::exchange(other.tx_file_change_intent_, false)),
          tx_finalized_(std::exchange(other.tx_finalized_, false)),
          tx_finalized_revision_(other.tx_finalized_revision_),
          tx_finalized_temp_marker_(other.tx_finalized_temp_marker_),
          tx_finalized_file_intent_(std::exchange(other.tx_finalized_file_intent_, false)),
          savepoint_depth_(std::exchange(other.savepoint_depth_, 0)),
          tx_id_(std::exchange(other.tx_id_, 0)),
          tx_seq_(std::exchange(other.tx_seq_, 0)),
          notify_revision_(std::exchange(other.notify_revision_, std::nullopt)),
          last_committed_revision_(std::exchange(other.last_committed_revision_, std::nullopt))
    {
        detail::relink_active_writer(other.writer_node_, writer_node_);
    }
    DbSession(const DbSession&) = delete;
    DbSession& operator=(const DbSession&) = delete;
    DbSession& operator=(DbSession&&) = delete;

    ~DbSession() noexcept
    {
        if (db_ && in_transaction_)
        {
            if (sqlite3_get_autocommit(db_) == 0)
            {
                (void) sqlite3_exec(db_, "ROLLBACK", nullptr, nullptr, nullptr);
                if (sqlite3_get_autocommit(db_) == 0)
                {
                    if (state_)
                        state_->halt("ROLLBACK failed in DbSession cleanup; transaction still active");
                    notify_revision_.reset();
                }
            }
            reset_tx_state();
        }
        const auto pending_notify = notify_revision_;
        DataRevision* rev = revision_;
        const bool halted = state_ && state_->halted();
        std::shared_ptr<const DataRevision::Observer> obs;
        if (pending_notify && rev && !halted)
            obs = rev->load_observer();
        detail::unlink_active_writer(writer_node_);
        if (lock_.owns_lock())
            lock_.unlock();
        if (obs && pending_notify && rev)
            rev->dispatch_observer(obs, *pending_notify);
    }

    [[nodiscard]] sqlite3* handle() const noexcept { return db_; }
    [[nodiscard]] bool in_transaction() const noexcept { return in_transaction_; }
    [[nodiscard]] std::uint64_t tx_id() const noexcept { return in_transaction_ ? tx_id_ : 0; }
    [[nodiscard]] bool transaction_active() const noexcept
    {
        return in_transaction_ && db_ && sqlite3_get_autocommit(db_) == 0;
    }
    [[nodiscard]] bool writer_halted() const noexcept { return state_ && state_->halted(); }
    [[nodiscard]] util::Error writer_halted_error() const
    {
        const std::string reason = state_ ? state_->halt_reason() : std::string();
        return util::Error::make<util::Error::Kind::DbError>(
            reason.empty() ? std::string("Database writer is halted")
                           : "Database writer is halted: " + reason);
    }
    void halt_writer(std::string reason) noexcept
    {
        if (state_)
            state_->halt(std::move(reason));
    }

    /// BEGIN IMMEDIATE —— 立即取得写锁，并固定事务起点主库版本 N 与 TEMP 标记。
    util::Result<void> begin()
    {
        if (!db_ || !revision_ || !state_)
            return std::unexpected(
                util::Error::make<util::Error::Kind::DbError>("BEGIN IMMEDIATE: no connection"));
        if (state_->halted())
            return std::unexpected(writer_halted_error());
        if (in_transaction_)
        {
            if (sqlite3_get_autocommit(db_) != 0)
            {
                reset_tx_state();
                return std::unexpected(util::Error::make<util::Error::Kind::DbError>(
                    "Transaction was rolled back automatically by SQLite"));
            }
            return {};
        }
        if (sqlite3_get_autocommit(db_) == 0)
        {
            state_->halt("Connection has an unexpected active transaction before BEGIN");
            return std::unexpected(writer_halted_error());
        }
        if (sqlite3_exec(db_, "BEGIN IMMEDIATE", nullptr, nullptr, nullptr) != SQLITE_OK)
            return fail("BEGIN IMMEDIATE");

        auto main_rev = revision_->read_main_revision(db_);
        if (!main_rev)
        {
            rollback_after_begin_failure();
            return std::unexpected(main_rev.error());
        }
        auto temp_val = revision_->read_temp_marker(db_);
        if (!temp_val)
        {
            rollback_after_begin_failure();
            return std::unexpected(temp_val.error());
        }

        in_transaction_ = true;
        tx_id_ = ++tx_seq_;
        tx_start_revision_ = *main_rev;
        tx_start_temp_marker_ = *temp_val;
        tx_file_change_intent_ = false;
        tx_finalized_ = false;
        tx_finalized_revision_ = *main_rev;
        tx_finalized_temp_marker_ = *temp_val;
        tx_finalized_file_intent_ = false;
        savepoint_depth_ = 0;
        return {};
    }

    /// 标记外层事务存在未撤销的文件变化意图（仅限外层事务、保存点之外调用）。
    util::Result<void> mark_file_change_intent()
    {
        if (!in_transaction_)
            return std::unexpected(util::Error::make<util::Error::Kind::DbError>(
                "mark_file_change_intent requires an active transaction"));
        if (savepoint_depth_ > 0)
            return std::unexpected(util::Error::make<util::Error::Kind::ValidationError>(
                "file change intent must be set outside savepoints"));
        tx_file_change_intent_ = true;
        return {};
    }

    [[nodiscard]] std::optional<std::int64_t> last_committed_revision() const noexcept
    {
        return last_committed_revision_;
    }

    /// 读取事务内主库版本（供 noop 回放等读取真实主库版本）。
    util::Result<int64_t> current_revision() const
    {
        if (!db_ || !revision_)
            return std::unexpected(
                util::Error::make<util::Error::Kind::DbError>("current_revision: no connection"));
        return revision_->read_main_revision(db_);
    }

    /// 在所有保存点结束后、COMMIT 之前定版：
    /// 若 TEMP 标记变化或存在文件变化意图，条件更新主库 N -> N+1 并核对 1 行；否则保留 N。
    /// 重复调用幂等，不重复递增；定版后再改业务、文件意图或版本表将在校验时报错。
    util::Result<int64_t> finalize_revision()
    {
        if (!db_ || !revision_ || !state_)
            return std::unexpected(
                util::Error::make<util::Error::Kind::DbError>("finalize_revision: no connection"));
        if (state_->halted())
            return std::unexpected(writer_halted_error());
        if (!in_transaction_)
            return std::unexpected(util::Error::make<util::Error::Kind::DbError>(
                "finalize_revision without active transaction"));
        if (sqlite3_get_autocommit(db_) != 0)
        {
            reset_tx_state();
            return std::unexpected(util::Error::make<util::Error::Kind::DbError>(
                "Transaction was rolled back automatically before finalization"));
        }
        if (savepoint_depth_ != 0)
            return std::unexpected(util::Error::make<util::Error::Kind::DbError>(
                "Cannot finalize revision while savepoints remain open"));

        auto cur_temp = revision_->read_temp_marker(db_);
        if (!cur_temp)
            return std::unexpected(cur_temp.error());

        if (tx_finalized_)
        {
            auto cur_rev = revision_->read_main_revision(db_);
            if (!cur_rev)
                return std::unexpected(cur_rev.error());
            if (*cur_temp != tx_finalized_temp_marker_ ||
                tx_file_change_intent_ != tx_finalized_file_intent_ ||
                *cur_rev != tx_finalized_revision_)
            {
                return std::unexpected(util::Error::make<util::Error::Kind::DbError>(
                    "Transaction modified business data, file intent, or revision after finalization"));
            }
            return tx_finalized_revision_;
        }

        const bool changed = (*cur_temp != tx_start_temp_marker_) || tx_file_change_intent_;
        if (changed)
        {
            if (tx_start_revision_ == std::numeric_limits<int64_t>::max())
                return std::unexpected(
                    util::Error::make<util::Error::Kind::DbError>("Database revision exhausted"));
            const int64_t next_rev = tx_start_revision_ + 1;
            if (auto adv = revision_->advance_main_revision(db_, tx_start_revision_, next_rev); !adv)
                return std::unexpected(adv.error());
            tx_finalized_revision_ = next_rev;
        }
        else
        {
            auto cur_rev = revision_->read_main_revision(db_);
            if (!cur_rev)
                return std::unexpected(cur_rev.error());
            if (*cur_rev != tx_start_revision_)
                return std::unexpected(util::Error::make<util::Error::Kind::DbError>(
                    "Main revision changed unexpectedly during transaction"));
            tx_finalized_revision_ = tx_start_revision_;
        }
        tx_finalized_ = true;
        tx_finalized_temp_marker_ = *cur_temp;
        tx_finalized_file_intent_ = tx_file_change_intent_;
        return tx_finalized_revision_;
    }

    /// 受 D6 保护的保存点控制：先核对 autocommit，自动回滚时立即清空事务状态不再操作保存点。
    util::Result<void> savepoint(const char* name)
    {
        if (!check_active_before_savepoint())
            return std::unexpected(util::Error::make<util::Error::Kind::DbError>(
                "SAVEPOINT: transaction is no longer active"));
        const std::string sql = std::string("SAVEPOINT ") + name;
        if (sqlite3_exec(db_, sql.c_str(), nullptr, nullptr, nullptr) != SQLITE_OK)
        {
            auto err = fail(sql.c_str());
            if (sqlite3_get_autocommit(db_) != 0)
                reset_tx_state();
            return err;
        }
        ++savepoint_depth_;
        return {};
    }

    util::Result<void> release_savepoint(const char* name)
    {
        if (!check_active_before_savepoint())
            return std::unexpected(util::Error::make<util::Error::Kind::DbError>(
                "RELEASE SAVEPOINT: transaction is no longer active"));
        const std::string sql = std::string("RELEASE SAVEPOINT ") + name;
        if (sqlite3_exec(db_, sql.c_str(), nullptr, nullptr, nullptr) != SQLITE_OK)
        {
            auto err = fail(sql.c_str());
            if (sqlite3_get_autocommit(db_) != 0)
                reset_tx_state();
            return err;
        }
        if (savepoint_depth_ > 0)
            --savepoint_depth_;
        return {};
    }

    util::Result<void> rollback_to_savepoint(const char* name)
    {
        if (!check_active_before_savepoint())
            return std::unexpected(util::Error::make<util::Error::Kind::DbError>(
                "ROLLBACK TO SAVEPOINT: transaction is no longer active"));
        const std::string sql = std::string("ROLLBACK TO SAVEPOINT ") + name;
        if (sqlite3_exec(db_, sql.c_str(), nullptr, nullptr, nullptr) != SQLITE_OK)
        {
            auto err = fail(sql.c_str());
            if (sqlite3_get_autocommit(db_) != 0)
                reset_tx_state();
            return err;
        }
        return {};
    }

    /// 提交事务：先定版或复核定版后不变式，再执行 COMMIT。
    /// - COMMIT 成功：同步镜像并记录待发布版本（释放写锁后通知观察者）。
    /// - COMMIT 失败且事务仍活动（autocommit==0）：显式回滚并检查结果；回滚失败仍活动则停写。
    /// - COMMIT 失败且事务已结束（autocommit!=0）：
    ///   - SQLITE_CONSTRAINT_COMMITHOOK：确定已回滚，清空状态；
    ///   - 其余情况（如 WAL hook 提交后报错）：标识结果未知（uncertain）并停写。
    util::Result<void> commit()
    {
        if (!db_ || !revision_ || !state_)
            return std::unexpected(
                util::Error::make<util::Error::Kind::DbError>("COMMIT: no connection"));
        if (state_->halted())
            return std::unexpected(writer_halted_error());
        if (!in_transaction_)
            return std::unexpected(
                util::Error::make<util::Error::Kind::DbError>("commit without active transaction"));
        if (sqlite3_get_autocommit(db_) != 0)
        {
            reset_tx_state();
            return std::unexpected(util::Error::make<util::Error::Kind::DbError>(
                "COMMIT: transaction was already rolled back automatically"));
        }

        auto finalized = finalize_revision();
        if (!finalized)
        {
            // 定版或定版后校验失败：事务仍活动时显式回滚，避免脏状态残留
            if (sqlite3_get_autocommit(db_) == 0)
            {
                if (auto rolled = rollback(); !rolled && sqlite3_get_autocommit(db_) == 0)
                    state_->halt("ROLLBACK failed after finalization error: " +
                                 rolled.error().format_message());
            }
            else
            {
                reset_tx_state();
            }
            return std::unexpected(finalized.error());
        }

        const int64_t committed_rev = *finalized;
        const bool advanced = (committed_rev != tx_start_revision_);

        const int rc = sqlite3_exec(db_, "COMMIT", nullptr, nullptr, nullptr);
        if (rc == SQLITE_OK)
        {
            reset_tx_state();
            last_committed_revision_ = committed_rev;
            revision_->sync_mirror(committed_rev);
            if (advanced)
                notify_revision_ = committed_rev;
            return {};
        }

        // 先保存首个 SQLite 错误及扩展码，再检查 autocommit
        const int ext_rc = sqlite3_extended_errcode(db_);
        const char* raw_msg = sqlite3_errmsg(db_);
        std::string message = std::string("COMMIT: ") + (raw_msg ? raw_msg : "unknown");
        if (retryable_rc(ext_rc))
            message = "SQLITE_BUSY " + message;

        const int autocommit = sqlite3_get_autocommit(db_);
        if (autocommit == 0)
        {
            // 事务仍活动：确定未落库，显式回滚整笔并检查结果
            if (auto rolled = rollback(); !rolled && sqlite3_get_autocommit(db_) == 0)
            {
                state_->halt("ROLLBACK failed after COMMIT error while transaction remained active: " +
                             rolled.error().format_message());
                message += " (rollback failed: " + rolled.error().format_message() + ")";
            }
            return std::unexpected(
                util::Error::make_with_sqlite_code<util::Error::Kind::DbError>(
                    std::move(message), ext_rc, false));
        }

        // COMMIT 报错且事务已结束（autocommit != 0）：清空本笔状态，禁止重复回滚
        reset_tx_state();
        if (ext_rc == SQLITE_CONSTRAINT_COMMITHOOK)
        {
            // SQLite 文档保证 commit hook 返回非零时在提交前转为回滚
            return std::unexpected(
                util::Error::make_with_sqlite_code<util::Error::Kind::DbError>(
                    std::move(message), ext_rc, false));
        }

        // 无确切证据证明是否已落库（例如 WAL hook 提交后报错）：标记结果未知并停写
        std::string uncertain_msg = state_->is_memory()
                                        ? ("Unrecoverable uncertain commit on in-memory database (" +
                                           message + ")")
                                        : ("Uncertain commit outcome (" + message + ")");
        state_->halt(uncertain_msg);
        return std::unexpected(util::Error::make_uncertain<util::Error::Kind::DbError>(
            std::move(uncertain_msg), ext_rc));
    }

    util::Result<void> rollback()
    {
        if (!in_transaction_)
            return {};
        if (!db_)
        {
            reset_tx_state();
            return {};
        }
        // D6：回滚前检查 autocommit；已确定自动回滚时清空状态，不再重复回滚
        if (sqlite3_get_autocommit(db_) != 0)
        {
            reset_tx_state();
            return {};
        }
        if (sqlite3_exec(db_, "ROLLBACK", nullptr, nullptr, nullptr) != SQLITE_OK)
        {
            auto err = fail("ROLLBACK");
            if (sqlite3_get_autocommit(db_) != 0)
                reset_tx_state();
            return err;
        }
        if (sqlite3_get_autocommit(db_) == 0)
        {
            if (state_)
                state_->halt("ROLLBACK returned SQLITE_OK but transaction remained active");
            return std::unexpected(util::Error::make<util::Error::Kind::DbError>(
                "ROLLBACK did not end active transaction"));
        }
        reset_tx_state();
        return {};
    }

    /// 单条仓储写操作的显式事务护栏：若调用方已开启外层事务则复用，否则自动 BEGIN/COMMIT。
    class ScopedWriteTransaction
    {
    public:
        explicit ScopedWriteTransaction(DbSession* session) : session_(session) {}
        ~ScopedWriteTransaction() noexcept
        {
            if (owned_ && !finished_ && session_)
                (void) session_->rollback();
        }
        ScopedWriteTransaction(const ScopedWriteTransaction&) = delete;
        ScopedWriteTransaction& operator=(const ScopedWriteTransaction&) = delete;

        util::Result<void> start()
        {
            if (!session_)
                return {};
            if (session_->writer_halted())
                return std::unexpected(session_->writer_halted_error());
            if (session_->in_transaction())
            {
                // RAISE(ROLLBACK) 等错误可能让 SQLite 自动结束外层事务；在发起者显式收尾前，
                // 任何后续仓储写都不能悄然落入无版本跟踪的隐式自动提交。
                if (!session_->transaction_active())
                    return std::unexpected(util::Error::make<util::Error::Kind::DbError>(
                        "Cannot write after SQLite rolled back the outer transaction"));
                return {};
            }
            if (auto begun = session_->begin(); !begun)
                return begun;
            owned_ = true;
            return {};
        }

        util::Result<void> finish()
        {
            if (!owned_ || !session_)
                return {};
            finished_ = true;
            return session_->commit();
        }

    private:
        DbSession* session_{nullptr};
        bool owned_{false};
        bool finished_{false};
    };

private:
    bool check_active_before_savepoint()
    {
        if (!db_ || !in_transaction_)
            return false;
        if (sqlite3_get_autocommit(db_) != 0)
        {
            reset_tx_state();
            return false;
        }
        return true;
    }

    void rollback_after_begin_failure() noexcept
    {
        if (db_ && sqlite3_get_autocommit(db_) == 0)
        {
            (void) sqlite3_exec(db_, "ROLLBACK", nullptr, nullptr, nullptr);
            if (sqlite3_get_autocommit(db_) == 0 && state_)
                state_->halt("ROLLBACK failed after BEGIN initialization failure");
        }
        reset_tx_state();
    }

    void reset_tx_state() noexcept
    {
        in_transaction_ = false;
        tx_id_ = 0;
        tx_file_change_intent_ = false;
        tx_finalized_ = false;
        tx_finalized_file_intent_ = false;
        savepoint_depth_ = 0;
    }

    util::Result<void> fail(const char* statement) const
    {
        const int ext_rc = db_ ? sqlite3_extended_errcode(db_) : SQLITE_ERROR;
        std::string message = std::string(statement) + ": " +
                              (db_ ? sqlite3_errmsg(db_) : "no connection");
        if (db_ && retryable_rc(ext_rc))
            message = "SQLITE_BUSY " + message;
        return util::Result<void>(std::unexpected(
            util::Error::make_with_sqlite_code<util::Error::Kind::DbError>(
                std::move(message), ext_rc, false)));
    }

    /// 外部进程占用（SQLITE_BUSY / SQLITE_LOCKED 及其扩展码）
    static bool retryable_rc(int rc) noexcept
    {
        return rc == SQLITE_BUSY || rc == SQLITE_LOCKED || (rc & 0xff) == SQLITE_BUSY ||
               (rc & 0xff) == SQLITE_LOCKED;
    }

    std::unique_lock<std::timed_mutex> lock_;
    sqlite3* db_{nullptr};
    DataRevision* revision_{nullptr};
    WriterState* state_{nullptr};
    detail::ActiveTagNode writer_node_{};
    bool in_transaction_{false};
    int64_t tx_start_revision_{0};
    int64_t tx_start_temp_marker_{0};
    bool tx_file_change_intent_{false};
    bool tx_finalized_{false};
    int64_t tx_finalized_revision_{0};
    int64_t tx_finalized_temp_marker_{0};
    bool tx_finalized_file_intent_{false};
    int savepoint_depth_{0};
    std::uint64_t tx_id_{0};
    std::uint64_t tx_seq_{0};
    std::optional<int64_t> notify_revision_;
    std::optional<int64_t> last_committed_revision_;
};

/// 外部进程占用导致的可重试错误 —— HTTP 层据此报 503 而不是 500
inline bool retryable_db_error(const util::Error& error)
{
    return error.message().find("SQLITE_BUSY") != std::string::npos;
}

}  // namespace kforge::storage
