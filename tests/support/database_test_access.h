#pragma once

#include "core/db/database.h"

#include <chrono>
#include <mutex>
#include <sqlite3.h>
#include <utility>

namespace kforge::storage
{

/// 测试专用友元：仅用于在实际执行连接（reader 或 writer）上临时安装/撤销 SQLite 钩子、
/// 检查独立 reader 状态或确定性占用读锁，绝不暴露给生产代码。
struct DatabaseTestAccess
{
    static bool has_open_reader(Database& db)
    {
        std::lock_guard lock(db.reader_mutex_);
        return db.reader_db_ != nullptr;
    }

    static util::Result<void> switch_to_delete_journal_for_test(Database& db)
    {
        db.close_reader();
        db.closing_.store(false, std::memory_order_release);
        auto session = db.session();
        if (sqlite3_exec(session.handle(), "PRAGMA journal_mode=DELETE", nullptr, nullptr, nullptr) !=
            SQLITE_OK)
        {
            return std::unexpected(util::Error::make<util::Error::Kind::DbError>(
                sqlite3_errmsg(session.handle())));
        }
        db.is_wal_ = false;
        db.journal_mode_ = "delete";
        return {};
    }

    static void set_path_for_test(Database& db, std::filesystem::path p)
    {
        std::lock_guard lock(db.reader_mutex_);
        db.path_ = std::move(p);
    }

    static util::Result<void> ensure_reader_open(Database& db)
    {
        if (!db.uses_independent_reader())
            return {};
        std::lock_guard lock(db.reader_mutex_);
        return db.open_reader_locked(std::chrono::steady_clock::time_point::max());
    }

    static std::unique_lock<std::timed_mutex> lock_reader(Database& db)
    {
        return std::unique_lock<std::timed_mutex>(db.uses_independent_reader() ? db.reader_mutex_
                                                                               : db.mutex_);
    }

    /// 在实际执行读快照的连接上运行函数（WAL 文件库 → 独立 reader_db_；内存/非 WAL → 主 db_）。
    template <typename Fn>
    static util::Result<void> with_read_handle(Database& db, Fn&& fn)
    {
        if (db.uses_independent_reader())
        {
            std::lock_guard lock(db.reader_mutex_);
            if (!db.reader_db_)
            {
                if (auto opened = db.open_reader_locked(std::chrono::steady_clock::time_point::max());
                    !opened)
                    return opened;
            }
            fn(db.reader_db_);
            return {};
        }
        auto session = db.session();
        fn(session.handle());
        return {};
    }

    /// 在实际执行写事务的连接（writer db_）上运行函数。
    template <typename Fn>
    static void with_write_handle(Database& db, Fn&& fn)
    {
        auto session = db.session();
        fn(session.handle());
    }

    /// RAII 在实际读连接上临时安装并自动撤销 SQLite authorizer。
    class ScopedReadAuthorizer
    {
    public:
        using Callback = int (*)(void*, int, const char*, const char*, const char*, const char*);

        ScopedReadAuthorizer(Database& db, Callback cb, void* arg) : db_(&db)
        {
            auto res = with_read_handle(db, [&](sqlite3* handle) {
                installed_ = (sqlite3_set_authorizer(handle, cb, arg) == SQLITE_OK);
            });
            if (!res)
                installed_ = false;
        }
        ~ScopedReadAuthorizer() noexcept
        {
            if (db_ && installed_)
            {
                (void) with_read_handle(*db_, [](sqlite3* handle) {
                    sqlite3_set_authorizer(handle, nullptr, nullptr);
                });
            }
        }
        ScopedReadAuthorizer(const ScopedReadAuthorizer&) = delete;
        ScopedReadAuthorizer& operator=(const ScopedReadAuthorizer&) = delete;

        [[nodiscard]] bool installed() const noexcept { return installed_; }

    private:
        Database* db_{nullptr};
        bool installed_{false};
    };

    /// RAII 在实际读连接上临时安装并自动撤销 SQLite trace_v2。
    class ScopedReadTrace
    {
    public:
        using Callback = int (*)(unsigned, void*, void*, void*);

        ScopedReadTrace(Database& db, unsigned mask, Callback cb, void* arg) : db_(&db)
        {
            auto res = with_read_handle(db, [&](sqlite3* handle) {
                installed_ = (sqlite3_trace_v2(handle, mask, cb, arg) == SQLITE_OK);
            });
            if (!res)
                installed_ = false;
        }
        ~ScopedReadTrace() noexcept
        {
            if (db_ && installed_)
            {
                (void) with_read_handle(*db_, [](sqlite3* handle) {
                    sqlite3_trace_v2(handle, 0, nullptr, nullptr);
                });
            }
        }
        ScopedReadTrace(const ScopedReadTrace&) = delete;
        ScopedReadTrace& operator=(const ScopedReadTrace&) = delete;

        [[nodiscard]] bool installed() const noexcept { return installed_; }

    private:
        Database* db_{nullptr};
        bool installed_{false};
    };

    /// RAII 在实际读连接上临时安装并自动撤销 SQLite progress_handler。
    class ScopedReadProgressHandler
    {
    public:
        using Callback = int (*)(void*);

        ScopedReadProgressHandler(Database& db, int n_ops, Callback cb, void* arg) : db_(&db)
        {
            auto res = with_read_handle(db, [&](sqlite3* handle) {
                sqlite3_progress_handler(handle, n_ops, cb, arg);
                installed_ = true;
            });
            if (!res)
                installed_ = false;
        }
        ~ScopedReadProgressHandler() noexcept
        {
            if (db_ && installed_)
            {
                (void) with_read_handle(*db_, [](sqlite3* handle) {
                    sqlite3_progress_handler(handle, 0, nullptr, nullptr);
                });
            }
        }
        ScopedReadProgressHandler(const ScopedReadProgressHandler&) = delete;
        ScopedReadProgressHandler& operator=(const ScopedReadProgressHandler&) = delete;

        [[nodiscard]] bool installed() const noexcept { return installed_; }

    private:
        Database* db_{nullptr};
        bool installed_{false};
    };
};

}  // namespace kforge::storage
