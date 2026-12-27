#pragma once

#include <cstddef>
#include <cstdint>
#include <limits>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

#include <nlohmann/json_fwd.hpp>

#include "classifier/matching_regex.h"
#include "core/model/footprint.h"
#include "core/model/symbol.h"
#include "util/error.h"

namespace kforge::correspondence
{

inline constexpr std::size_t kMaxFootprintEntries = 500;
inline constexpr std::size_t kMaxFootprintPatternBytes = 512;
inline constexpr std::size_t kMaxFootprintKeyBytes = 4096;
inline constexpr std::uint64_t kMaxFootprintSafeRevision = 9007199254740991ULL;
inline constexpr std::int64_t kFootprintMatchingSchemaVersion = 1;

struct FootprintMatchingWeights
{
    double ki_fp_filter{0.55};
    double rule_match{0.45};
    double package_token{0.35};
    double pin_count_exact{0.25};
    double name_similarity{0.20};
    double same_component_library{0.10};
};

struct FootprintMatchingSettings
{
    double min_score{0.45};
    int top_k_per_symbol{5};
    bool use_ki_fp_filters{true};
    int allow_ep_pad_delta{1};
    FootprintMatchingWeights weights;
};

struct FootprintMatchingException
{
    std::string id;
    bool enabled{true};
    std::string field{"name"};  // name | value | mpn | description
    std::string key;
    int pin_count{0};  // 0 = any
    std::string target_footprint;
};

struct FootprintPackageAlias
{
    std::string id;
    bool enabled{true};
    std::string canonical;
    std::vector<std::string> patterns;
    std::vector<std::string> prefer_footprint_libs;
    std::string footprint_prefix;
};

struct FootprintRuleCondition
{
    std::vector<std::string> component_types;
    int pin_count_min{0};
    int pin_count_max{0};  // 0 = unbounded
    std::string field{"name"};  // name | value | mpn | description | ki_fp_filters
    std::string pattern;
    bool case_sensitive{false};
};

struct FootprintMatchingRule
{
    std::string id;
    bool enabled{true};
    std::int32_t priority{0};
    FootprintRuleCondition when;
    std::vector<std::string> prefer_footprint_libs;
    std::string footprint_pattern;
    std::string exclude_pattern;
    double score_boost{0.45};
};

struct FootprintMatchingConfig
{
    std::int64_t schema_version{kFootprintMatchingSchemaVersion};
    std::uint64_t revision{0};
    FootprintMatchingSettings settings;
    std::vector<FootprintMatchingException> exceptions;
    std::vector<FootprintPackageAlias> package_aliases;
    std::vector<FootprintMatchingRule> rules;
};

struct FootprintMatchingStoreStatus
{
    bool loaded{false};
    bool healthy{false};
    std::uint64_t revision{0};
    std::string path;
    std::string load_error;
};

/// 不可变已编译快照：线程安全共享，匹配时无需持有任何 Store 锁。
class FootprintMatchingSnapshot
{
public:
    struct CompiledAlias
    {
        FootprintPackageAlias data;
        std::vector<classifier::RegexProgram> regexes;
    };
    struct CompiledRule
    {
        FootprintMatchingRule data;
        std::optional<classifier::RegexProgram> when_regex;
        std::optional<classifier::RegexProgram> fp_regex;
        std::optional<classifier::RegexProgram> exclude_regex;
    };

    static util::Result<std::shared_ptr<const FootprintMatchingSnapshot>> compile(
        FootprintMatchingConfig config);

    const FootprintMatchingConfig& config() const { return config_; }
    const std::vector<CompiledAlias>& compiled_aliases() const { return aliases_; }
    const std::vector<CompiledRule>& compiled_rules() const { return rules_; }

private:
    FootprintMatchingConfig config_;
    std::vector<CompiledAlias> aliases_;
    std::vector<CompiledRule> rules_;
};

/// 焊盘分桶 + 封装库索引：避免全库 O(N×M) 暴力对比与截断。
class FootprintIndex
{
public:
    struct Entry
    {
        core::Footprint footprint;
        std::string lib_name;
        std::string canonical_ref;
        std::string component_library_id;
        int pad_count{0};
    };

    void build(std::vector<Entry> entries);

    const std::vector<Entry>& entries() const { return entries_; }
    const std::vector<std::size_t>& by_pad_count(int pads) const;
    const std::vector<std::size_t>& by_library(const std::string& lib_name) const;
    const std::vector<std::size_t>& by_canonical(const std::string& ref) const;
    const std::vector<std::size_t>& by_bare_name(const std::string& name) const;

private:
    std::vector<Entry> entries_;
    std::unordered_map<int, std::vector<std::size_t>> by_pad_;
    std::unordered_map<std::string, std::vector<std::size_t>> by_lib_;
    std::unordered_map<std::string, std::vector<std::size_t>> by_canonical_;
    std::unordered_map<std::string, std::vector<std::size_t>> by_bare_name_;
};

struct FootprintCandidateMatch
{
    std::size_t footprint_index{0};
    double score{0.0};
    std::string matched_rule_id;
    std::vector<std::string> reasons;
};

/// KiCad ki_fp_filters 通配符匹配（支持 * 和 ?，ASCII 大小写不敏感）。
bool wildcard_match_icase(std::string_view pattern, std::string_view text);

/// 为单个符号评估 Top-K 封装候选。
std::vector<FootprintCandidateMatch> evaluate_symbol_footprint_matches(
    const core::Symbol& symbol,
    std::string_view symbol_component_library_id,
    const FootprintIndex& index,
    const FootprintMatchingSnapshot& snapshot,
    classifier::RegexSession& regex_session,
    std::optional<double> min_score_override = std::nullopt,
    std::optional<std::size_t> top_k_override = std::nullopt);

util::Result<FootprintMatchingConfig> parse_footprint_matching_json(const nlohmann::json& j);
nlohmann::json serialize_footprint_matching_json(const FootprintMatchingConfig& config);

/// 外部 JSON 配置仓储（种子初始化、坏配置保留旧快照、CAS 原子保存、重载）。
class FootprintMatchingStore
{
public:
    static FootprintMatchingStore& instance();

    util::Result<void> load(const std::string& configured_path, const std::string& seed_path = {});
    util::Result<void> reload(const std::string& configured_path, const std::string& seed_path = {});
    util::Result<std::uint64_t> save(const std::string& configured_path,
                                     FootprintMatchingConfig config,
                                     std::uint64_t expected_revision);

    FootprintMatchingStoreStatus status() const;
    util::Result<std::shared_ptr<const FootprintMatchingSnapshot>> acquire_snapshot() const;
    std::shared_ptr<const FootprintMatchingSnapshot> current_snapshot() const;

private:
    mutable std::mutex mutex_;
    std::shared_ptr<const FootprintMatchingSnapshot> snapshot_;
    FootprintMatchingStoreStatus status_;
};

}  // namespace kforge::correspondence
