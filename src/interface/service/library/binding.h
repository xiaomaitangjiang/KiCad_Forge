// Symbol-Footprint-Model binding manager
// OOP interface for callers, immutable snapshot catalog published via short lock (D5)
#pragma once

#include <atomic>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <unordered_map>
#include <vector>

#include "interface/service/library/footprint_resolver.h"
#include "util/error.h"

namespace kforge::storage
{
class Database;
}

namespace kforge::core
{
struct Footprint;
struct Model3D;
struct Symbol;
}  // namespace kforge::core

namespace kforge::services
{

class SymbolBindingManager
{
public:
    explicit SymbolBindingManager(storage::Database& db);

    // ---- OOP interface ----

    // 绑定状态 = 统一 resolver 的解析结果（身份 + 存在性一起给）：
    // 名称非空、UUID 非空都不代表封装真的存在，前端只按 status 显示。
    using Binding = Resolution;

    // Query current binding state for a symbol.
    // DB 读失败 / 符号不存在都返回 Error —— 绝不能被当成「没有绑定」的正常响应。
    // 详情不构建搜索索引。
    util::Result<Binding> get(const std::string& symbol_id) const;

    // Update the source reference and DB links; roll back DB changes if the
    // source cannot be replaced. Models are read from the selected footprint.
    // 指派不构建搜索索引。
    util::Result<void> assign_footprint(const std::string& symbol_id,
                                        const std::string& footprint_id);

    // Assign 3D model to footprint (replaces existing link). Validates both
    // objects first and swaps the links inside a transaction — a failure
    // leaves the previous links untouched.
    util::Result<void> assign_model(const std::string& footprint_id,
                                    const std::string& model_id);

    // Search from immutable snapshot catalog (built lazily on first search).
    // 索引构建失败必须报错：返回空数组会被前端当成「没有候选」。
    struct FootprintRef
    {
        std::string id;
        std::string name;
        std::string library;  // .pretty library name (for "Lib:Name" footprint refs)
        double score;         // similarity score (0-1) when anchor is used, else 1.0
        int pad_count;
        // 指向不可变投影中的同一条封装行（aliasing shared_ptr），缓存换代后仍有效
        std::shared_ptr<const core::Footprint> source;
    };
    struct FootprintCandidate
    {
        FootprintRef ref;
        Resolution status;
    };
    struct FootprintSearchFilter
    {
        std::string query;
        std::string anchor;
        int limit{20};
        std::string library;
        std::string component_library_id;
        std::optional<int> pad_count;
        int pad_tolerance{1};
    };
    util::Result<std::vector<FootprintRef>> search_footprints(const std::string& query,
                                                              int limit = 20,
                                                              const std::string& anchor = "") const;
    util::Result<std::vector<FootprintRef>> search_footprints(
        const FootprintSearchFilter& filter) const;
    /// 复用同版搜索快照按 UUID 核对封装物理文件状态，消除二次全库加载；
    /// 保留同名歧义、根路径边界、排序、limit 与 available_only。
    util::Result<std::vector<FootprintCandidate>> search_footprints_with_status(
        const FootprintSearchFilter& filter, bool available_only, int final_limit) const;
    util::Result<std::vector<std::string>> list_footprint_libraries(
        const std::string& component_library_id = "") const;

    struct ModelRef
    {
        std::string id;
        std::string name;
        std::string format;
        std::string file_path;
        double score;  // similarity score (0-1) when anchor is used, else 1.0
    };
    struct ModelSearchFilter
    {
        std::string query;
        std::string anchor;
        int limit{20};
        std::string format;
        std::string component_library_id;
    };
    util::Result<std::vector<ModelRef>> search_models(const std::string& query, int limit = 20,
                                                      const std::string& anchor = "") const;
    util::Result<std::vector<ModelRef>> search_models(const ModelSearchFilter& filter) const;

    struct SymbolRef
    {
        std::string id;
        std::string name;
        double score;  // similarity score (0-1) when anchor is used, else 1.0
    };
    util::Result<std::vector<SymbolRef>> search_symbols(const std::string& query, int limit = 20,
                                                        const std::string& anchor = "") const;

    /// 基础观测计数（D5：记录索引构建次数、同版重复加载次数与缓存命中次数）
    [[nodiscard]] std::uint64_t catalog_builds() const noexcept
    {
        return catalog_builds_.load(std::memory_order_relaxed);
    }
    [[nodiscard]] std::uint64_t redundant_builds() const noexcept
    {
        return redundant_builds_.load(std::memory_order_relaxed);
    }
    [[nodiscard]] std::uint64_t cache_hits() const noexcept
    {
        return cache_hits_.load(std::memory_order_relaxed);
    }
    [[nodiscard]] std::int64_t cached_revision() const noexcept;

private:
    friend struct BindingManagerTestAccess;
    struct FootprintProjection;
    struct ModelProjection;
    struct SymbolProjection;

    storage::Database* db_;

    mutable std::mutex catalog_mutex_;
    mutable std::shared_ptr<const FootprintProjection> footprint_catalog_;
    mutable std::shared_ptr<const ModelProjection> model_catalog_;
    mutable std::shared_ptr<const SymbolProjection> symbol_catalog_;
    mutable std::atomic<std::uint64_t> catalog_builds_{0};
    mutable std::atomic<std::uint64_t> redundant_builds_{0};
    mutable std::atomic<std::uint64_t> cache_hits_{0};
    // 测试专用钩子（生产为空）：在释放 reader 后、建索引/发布前触发
    mutable std::function<void(std::int64_t)> before_index_build_hook_;

    util::Result<std::shared_ptr<const FootprintProjection>> acquire_footprints() const;
    util::Result<std::shared_ptr<const ModelProjection>> acquire_models() const;
    util::Result<std::shared_ptr<const SymbolProjection>> acquire_symbols() const;
    static void build_footprint_indices(FootprintProjection& proj);
    static void build_model_indices(ModelProjection& proj);
    static std::vector<FootprintRef> rank_footprints_from_projection(
        const std::shared_ptr<const FootprintProjection>& proj,
        const FootprintSearchFilter& filter);
};

}  // namespace kforge::services
