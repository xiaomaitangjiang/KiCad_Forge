// Launcher 服务：Database 的启动包装。
// build 在 Logger 之后执行 —— DB open 失败时 logger 已就绪，可用 log_error。
#pragma once

#include "core/db/database.h"
#include "core/db/db_session.h"
#include "core/io/source_mutation.h"
#include "util/error.h"
#include "util/logger.h"

#include <memory>
#include <string>

namespace kforge::storage
{

struct DbService
{
    std::unique_ptr<Database> db;
    std::string path;

    explicit DbService(std::string p) : path(std::move(p))
    {
    }
    DbService(DbService&&) = default;
    DbService& operator=(DbService&&) = delete;

    // Launcher build：打开 DB；失败时 logger 已 init，可 log_error
    kforge::util::Result<void> build()
    {
        auto r = Database::open(path);
        if (!r)
        {
            kforge::util::log_error{}("Database open failed: {}", r.error().format_message());
            return std::unexpected(r.error());
        }
        db = std::move(*r);
        kforge::util::log_info{}("Database opened: {}", path);

        // 开放 HTTP 与导入之前先把上次未走完的源文件变更收尾（A05）
        kforge::io::SourceMutationService mutations(*db);
        (void) mutations.recover();
        return {};
    }

    /// 取一次独占数据库操作。所有仓储都要在 session 生命周期内构造。
    [[nodiscard]] DbSession session()
    {
        return db->session();
    }

    /// 连接持有者本身 —— 需要自己去开 session 的服务（导入、库服务）拿这个
    [[nodiscard]] Database& database() { return *db; }

    kforge::util::Result<void> destroy()
    {
        db.reset();
        return {};
    }
};

}  // namespace kforge::storage
