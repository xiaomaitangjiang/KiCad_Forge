#pragma once

#include <atomic>
#include <chrono>
#include <cstdint>
#include <memory>
#include <mutex>
#include <string>
#include <utility>

#include "core/db/database.h"
#include "core/repo/repositories.h"

namespace kforge::api
{

class StatusCountsCache
{
public:
    struct Counts
    {
        std::string instance_id;
        std::uint64_t open_epoch{0};
        std::int64_t data_revision{0};
        int symbols{0};
        int footprints{0};
    };

    /// 在 250ms 绝对预算内通过隔离读快照一起读取符号数与封装数：
    /// - 命中同 (open_epoch, revision) 时直接返回缓存；
    /// - 未命中时在同一读快照内读取两个计数并在释放 reader 后短锁发布（只向更旧或空缓存覆盖）；
    /// - 锁/BUSY 超时返回空 shared_ptr（由路由报 busy，保留前端上次有效计数）；
    /// - 真实数据库错误原样返回 unexpected，绝不伪装为 busy 或 0。
    util::Result<std::shared_ptr<const Counts>> read(
        storage::Database& db, std::chrono::milliseconds timeout = std::chrono::milliseconds(250))
    {
        const std::uint64_t current_epoch = db.open_epoch();
        const auto& instance = storage::Database::instance_id();

        auto lookup = [&](std::uint64_t epoch, std::int64_t revision) -> std::shared_ptr<const Counts>
        {
            std::lock_guard lock(mutex_);
            if (counts_ && counts_->open_epoch == epoch && counts_->data_revision == revision &&
                counts_->instance_id == instance)
            {
                return counts_;
            }
            return {};
        };

        std::shared_ptr<const Counts> result;
        bool computed = false;
        auto attempt = db.try_with_read_snapshot(
            timeout,
            [&](const storage::ReadSnapshot& snap) -> util::Result<bool>
            {
                if (auto hit = lookup(snap.open_epoch(), snap.revision()))
                {
                    result = std::move(hit);
                    return true;
                }
                auto symbols = storage::SymbolRepository(snap).count_checked();
                if (!symbols)
                    return std::unexpected(symbols.error());
                auto footprints = storage::FootprintRepository(snap).count_checked();
                if (!footprints)
                    return std::unexpected(footprints.error());
                result = std::make_shared<const Counts>(Counts{
                    instance,
                    snap.open_epoch(),
                    snap.revision(),
                    *symbols,
                    *footprints,
                });
                computed = true;
                return true;
            });

        if (!attempt)
            return std::unexpected(attempt.error());
        if (!*attempt)
            return std::shared_ptr<const Counts>{};  // budget exhausted -> busy

        if (computed && result)
        {
            std::shared_ptr<const Counts> dropped;
            {
                std::lock_guard lock(mutex_);
                const bool same_epoch = counts_ && counts_->open_epoch == result->open_epoch;
                if (result->open_epoch == current_epoch &&
                    (!counts_ || !same_epoch || counts_->data_revision < result->data_revision))
                {
                    dropped = std::exchange(counts_, result);
                }
                else if (same_epoch && counts_->data_revision == result->data_revision)
                {
                    redundant_loads_.fetch_add(1, std::memory_order_relaxed);
                }
            }
            // 旧引用在锁外释放
            dropped.reset();
        }
        return result;
    }

    void reset() noexcept
    {
        std::shared_ptr<const Counts> dropped;
        {
            std::lock_guard lock(mutex_);
            dropped = std::move(counts_);
        }
        dropped.reset();
    }

    [[nodiscard]] std::uint64_t redundant_loads() const noexcept
    {
        return redundant_loads_.load(std::memory_order_relaxed);
    }

private:
    mutable std::mutex mutex_;
    std::shared_ptr<const Counts> counts_;
    std::atomic<std::uint64_t> redundant_loads_{0};
};

}  // namespace kforge::api
