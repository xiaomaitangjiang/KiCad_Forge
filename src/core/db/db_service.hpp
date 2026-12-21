// Launcher 服务：Database 的启动包装。
// build 在 Logger 之后执行 —— DB open 失败时 logger 已就绪，可用 log_error。
#pragma once

#include "core/db/database.h"
#include "core/db/db_session.h"
#include "core/db/source_key.h"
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

    // Launcher build：打开 DB 并执行启动期源文件恢复；任一步失败均中止启动，
    // 保留原因与恢复材料，不开放 HTTP 或自动导入。
    kforge::util::Result<void> build()
    {
        const std::filesystem::path target =
            (path == ":memory:") ? std::filesystem::path(":memory:") : path_from_utf8(path);
        auto r = Database::open(target);
        if (!r)
        {
            kforge::util::log_error{}("Database open failed: {}", r.error().format_message());
            return std::unexpected(r.error());
        }
        db = std::move(*r);
        kforge::util::log_info{}("Database opened: {}", path);

        // 开放 HTTP 与导入之前先把上次未走完的源文件变更收尾（A05）
        kforge::io::RecoveryReport report;
        try
        {
            kforge::io::SourceMutationService mutations(*db);
            report = mutations.recover();
        }
        catch (const std::exception& e)
        {
            kforge::util::log_error{}("Database startup recovery threw exception: {}", e.what());
            db.reset();
            return std::unexpected(kforge::util::Error::make<kforge::util::Error::Kind::ServiceError>(
                std::string("Source mutation recovery exception: ") + e.what()));
        }
        catch (...)
        {
            kforge::util::log_error{}("Database startup recovery threw unknown exception");
            db.reset();
            return std::unexpected(kforge::util::Error::make<kforge::util::Error::Kind::ServiceError>(
                "Source mutation recovery threw unknown exception"));
        }

        if (report.conflicts > 0)
        {
            std::string detail;
            for (const auto& message : report.messages)
            {
                if (!detail.empty()) detail += "; ";
                detail += message;
            }
            if (detail.empty())
                detail = "unresolved source mutation conflicts (" +
                         std::to_string(report.conflicts) + ")";
            kforge::util::log_error{}("Database startup recovery failed ({} conflicts): {}",
                                      report.conflicts, detail);
            db.reset();
            return std::unexpected(kforge::util::Error::make<kforge::util::Error::Kind::ServiceError>(
                "Source mutation recovery failed: " + detail));
        }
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
