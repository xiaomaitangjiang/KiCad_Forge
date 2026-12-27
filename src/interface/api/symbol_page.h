#pragma once

#include "core/repo/repositories.h"
#include "interface/service/library/footprint_resolver.h"

#include <atomic>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <nlohmann/json_fwd.hpp>

namespace kforge::storage
{
class Database;
}

namespace kforge::api
{

struct SymbolPageRequest
{
    storage::SymbolQueryFilter filter;
    int64_t limit{100};
    int64_t offset{};
    std::string locate_id;
    bool issue_only{};
    std::string issue_type;
    bool include_facets{};
    bool ids_only{};
};

struct VerifySymbolSelectionRequest
{
    storage::SymbolQueryFilter filter;
    std::vector<core::Uuid> ids;
    std::string anchor_id;
    bool issue_only{};
    std::string issue_type;
};

bool is_valid_symbol_sort_by(std::string_view value);

util::Result<VerifySymbolSelectionRequest> parse_verify_symbol_selection(const nlohmann::json& body);

class SymbolPageReader
{
public:
    explicit SymbolPageReader(storage::Database& db) : db_(db) {}

    util::Result<nlohmann::json> read(const SymbolPageRequest& request);
    util::Result<nlohmann::json> verify(const VerifySymbolSelectionRequest& request);

    /// 基础观测计数（D5：允许同版并发冷构建，记录构建次数、重复加载次数与命中次数）
    [[nodiscard]] std::uint64_t snapshot_builds() const noexcept
    {
        return snapshot_builds_.load(std::memory_order_relaxed);
    }
    [[nodiscard]] std::uint64_t redundant_builds() const noexcept
    {
        return redundant_builds_.load(std::memory_order_relaxed);
    }
    [[nodiscard]] std::uint64_t cache_hits() const noexcept
    {
        return cache_hits_.load(std::memory_order_relaxed);
    }
    [[nodiscard]] std::int64_t cached_revision() const noexcept
    {
        std::lock_guard lock(cache_mutex_);
        return cached_revision_;
    }

private:
    friend struct SymbolPageReaderTestAccess;

    std::shared_ptr<const services::Snapshot> lookup_cached(std::uint64_t open_epoch,
                                                            std::int64_t revision) noexcept;
    std::shared_ptr<const services::Snapshot> build_and_publish(std::uint64_t open_epoch,
                                                                std::int64_t revision,
                                                                services::Snapshot raw_data);

    storage::Database& db_;
    mutable std::mutex cache_mutex_;
    std::uint64_t cached_epoch_{0};
    std::int64_t cached_revision_{-1};
    std::shared_ptr<const services::Snapshot> cached_snapshot_;
    std::atomic<std::uint64_t> snapshot_builds_{0};
    std::atomic<std::uint64_t> redundant_builds_{0};
    std::atomic<std::uint64_t> cache_hits_{0};
    // 测试专用钩子（生产为空）：在释放 reader 后、建索引/发布前触发
    std::function<void(std::int64_t)> before_index_build_hook_;
};

}  // namespace kforge::api
