#pragma once

#include <chrono>
#include <cstdint>
#include <memory>
#include <mutex>
#include <string>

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
        std::int64_t data_revision;
        int symbols;
        int footprints;
    };

    util::Result<std::shared_ptr<const Counts>> read(
        storage::Database& db, std::chrono::milliseconds timeout = std::chrono::milliseconds(250))
    {
        const auto& instance = storage::Database::instance_id();
        const auto current = [&](std::int64_t revision) {
            std::shared_ptr<const Counts> cached;
            {
                std::lock_guard lock(mutex_);
                cached = counts_;
            }
            if (cached && (cached->instance_id != instance || cached->data_revision != revision))
                cached.reset();
            return cached;
        };
        if (auto cached = current(db.data_version())) return cached;

        auto session = db.try_session(timeout);
        if (!session) return std::shared_ptr<const Counts>{};
        const auto revision = db.data_version();
        if (auto cached = current(revision)) return cached;
        auto symbols = storage::SymbolRepository(*session).count_checked();
        if (!symbols) return std::unexpected(symbols.error());
        auto footprints = storage::FootprintRepository(*session).count_checked();
        if (!footprints) return std::unexpected(footprints.error());
        auto fresh = std::make_shared<const Counts>(Counts{instance, revision, *symbols, *footprints});
        {
            std::lock_guard lock(mutex_);
            counts_ = fresh;
        }
        return fresh;
    }

private:
    mutable std::mutex mutex_;
    std::shared_ptr<const Counts> counts_;
};

}  // namespace kforge::api
