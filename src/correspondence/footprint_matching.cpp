#include "correspondence/footprint_matching.h"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <unordered_set>

#include <nlohmann/json.hpp>

#include "correspondence/checker.h"
#include "util/file_write.h"

namespace kforge::correspondence
{
namespace
{
using json = nlohmann::json;
using Kind = util::Error::Kind;

util::Error validation_error(std::string message)
{
    return util::Error::make<Kind::ValidationError>(std::move(message));
}

util::Error io_error(std::string message)
{
    return util::Error::make<Kind::IoError>(std::move(message));
}

std::filesystem::path utf8_path(std::string_view utf8)
{
    return std::filesystem::path(reinterpret_cast<const char8_t*>(utf8.data()),
                                 reinterpret_cast<const char8_t*>(utf8.data() + utf8.size()));
}

bool valid_field(std::string_view field, bool allow_fp_filters)
{
    return field == "name" || field == "value" || field == "mpn" || field == "description" ||
           (allow_fp_filters && field == "ki_fp_filters");
}

std::string symbol_field_value(const core::Symbol& sym, std::string_view field)
{
    if (field == "name") return sym.name();
    if (field == "value") return sym.default_value();
    if (field == "mpn") return sym.mpn();
    if (field == "description") return sym.description();
    if (field == "ki_fp_filters")
    {
        if (const auto prop = sym.property("ki_fp_filters"))
            return *prop;
    }
    return {};
}

bool starts_with_icase(std::string_view text, std::string_view prefix)
{
    if (prefix.empty()) return true;
    if (text.size() < prefix.size()) return false;
    for (std::size_t i = 0; i < prefix.size(); ++i)
    {
        if (std::tolower(static_cast<unsigned char>(text[i])) !=
            std::tolower(static_cast<unsigned char>(prefix[i])))
            return false;
    }
    return true;
}

bool contains_icase(std::string_view haystack, std::string_view needle)
{
    if (needle.empty()) return true;
    if (haystack.size() < needle.size()) return false;
    for (std::size_t i = 0; i + needle.size() <= haystack.size(); ++i)
    {
        bool ok = true;
        for (std::size_t j = 0; j < needle.size(); ++j)
        {
            if (std::tolower(static_cast<unsigned char>(haystack[i + j])) !=
                std::tolower(static_cast<unsigned char>(needle[j])))
            {
                ok = false;
                break;
            }
        }
        if (ok) return true;
    }
    return false;
}

std::vector<std::string> split_ws(std::string_view text)
{
    std::vector<std::string> tokens;
    std::size_t i = 0;
    while (i < text.size())
    {
        while (i < text.size() && std::isspace(static_cast<unsigned char>(text[i]))) ++i;
        const std::size_t start = i;
        while (i < text.size() && !std::isspace(static_cast<unsigned char>(text[i]))) ++i;
        if (i > start)
            tokens.emplace_back(text.substr(start, i - start));
    }
    return tokens;
}

util::Result<double> read_double(const json& obj, const char* key, double fallback, double lo,
                                 double hi)
{
    auto it = obj.find(key);
    if (it == obj.end()) return fallback;
    if (!it->is_number()) return std::unexpected(validation_error(std::string(key) + " must be a number"));
    const double v = it->get<double>();
    if (!std::isfinite(v) || v < lo || v > hi)
        return std::unexpected(validation_error(std::string(key) + " out of range"));
    return v;
}

util::Result<int> read_int(const json& obj, const char* key, int fallback, int lo, int hi)
{
    auto it = obj.find(key);
    if (it == obj.end()) return fallback;
    if (!it->is_number_integer())
        return std::unexpected(validation_error(std::string(key) + " must be an integer"));
    const auto v = it->get<std::int64_t>();
    if (v < lo || v > hi)
        return std::unexpected(validation_error(std::string(key) + " out of range"));
    return static_cast<int>(v);
}

util::Result<std::vector<std::string>> read_string_array(const json& obj, const char* key,
                                                         std::size_t max_items,
                                                         std::size_t max_bytes)
{
    std::vector<std::string> out;
    auto it = obj.find(key);
    if (it == obj.end()) return out;
    if (!it->is_array())
        return std::unexpected(validation_error(std::string(key) + " must be an array"));
    if (it->size() > max_items)
        return std::unexpected(validation_error(std::string(key) + " exceeds maximum size"));
    out.reserve(it->size());
    for (const auto& item : *it)
    {
        if (!item.is_string())
            return std::unexpected(validation_error(std::string(key) + " items must be strings"));
        const auto& s = item.get_ref<const std::string&>();
        if (s.empty() || s.size() > max_bytes)
            return std::unexpected(validation_error(std::string(key) + " item length invalid"));
        out.push_back(s);
    }
    return out;
}

bool regex_matches(classifier::RegexSession& session, const classifier::RegexProgram& prog,
                   std::string_view text)
{
    if (text.empty() || text.size() > kMaxFootprintKeyBytes) return false;
    auto res = session.search(prog, text);
    return res.outcome == classifier::RegexOutcome::Matched;
}

util::Result<std::string> read_text_file(const std::filesystem::path& path)
{
    std::ifstream in(path, std::ios::binary);
    if (!in.is_open())
        return std::unexpected(io_error("Cannot open footprint matching config: " + path.string()));
    std::ostringstream ss;
    ss << in.rdbuf();
    if (!in.good() && !in.eof())
        return std::unexpected(io_error("Failed reading footprint matching config: " + path.string()));
    return ss.str();
}

}  // namespace

bool wildcard_match_icase(std::string_view pattern, std::string_view text)
{
    std::size_t p = 0;
    std::size_t t = 0;
    std::size_t star_p = std::string_view::npos;
    std::size_t star_t = 0;

    while (t < text.size())
    {
        if (p < pattern.size() &&
            (pattern[p] == '?' ||
             std::tolower(static_cast<unsigned char>(pattern[p])) ==
                 std::tolower(static_cast<unsigned char>(text[t]))))
        {
            ++p;
            ++t;
        }
        else if (p < pattern.size() && pattern[p] == '*')
        {
            star_p = p++;
            star_t = t;
        }
        else if (star_p != std::string_view::npos)
        {
            p = star_p + 1;
            t = ++star_t;
        }
        else
        {
            return false;
        }
    }
    while (p < pattern.size() && pattern[p] == '*') ++p;
    return p == pattern.size();
}

util::Result<FootprintMatchingConfig> parse_footprint_matching_json(const json& j)
{
    if (!j.is_object())
        return std::unexpected(validation_error("Footprint matching config must be a JSON object"));

    FootprintMatchingConfig cfg;
    if (j.contains("schema_version"))
    {
        if (!j["schema_version"].is_number_integer())
            return std::unexpected(validation_error("schema_version must be an integer"));
        cfg.schema_version = j["schema_version"].get<std::int64_t>();
        if (cfg.schema_version != kFootprintMatchingSchemaVersion)
            return std::unexpected(validation_error("Unsupported footprint matching schema_version"));
    }
    if (j.contains("revision"))
    {
        const auto& rev = j["revision"];
        if (!rev.is_number_integer() || (!rev.is_number_unsigned() && rev.get<std::int64_t>() < 0))
            return std::unexpected(validation_error("revision must be a non-negative integer"));
        cfg.revision = rev.get<std::uint64_t>();
        if (cfg.revision > kMaxFootprintSafeRevision)
            return std::unexpected(validation_error("revision exceeds safe integer limit"));
    }

    if (j.contains("settings"))
    {
        const auto& s = j["settings"];
        if (!s.is_object())
            return std::unexpected(validation_error("settings must be an object"));
        auto min_score = read_double(s, "min_score", cfg.settings.min_score, 0.0, 1.0);
        if (!min_score) return std::unexpected(min_score.error());
        cfg.settings.min_score = *min_score;

        auto top_k = read_int(s, "top_k_per_symbol", cfg.settings.top_k_per_symbol, 1, 50);
        if (!top_k) return std::unexpected(top_k.error());
        cfg.settings.top_k_per_symbol = *top_k;

        if (s.contains("use_ki_fp_filters"))
        {
            if (!s["use_ki_fp_filters"].is_boolean())
                return std::unexpected(validation_error("use_ki_fp_filters must be a boolean"));
            cfg.settings.use_ki_fp_filters = s["use_ki_fp_filters"].get<bool>();
        }

        auto ep_delta = read_int(s, "allow_ep_pad_delta", cfg.settings.allow_ep_pad_delta, 0, 8);
        if (!ep_delta) return std::unexpected(ep_delta.error());
        cfg.settings.allow_ep_pad_delta = *ep_delta;

        if (s.contains("weights"))
        {
            const auto& w = s["weights"];
            if (!w.is_object())
                return std::unexpected(validation_error("settings.weights must be an object"));
            auto load_w = [&](const char* key, double& dst) -> util::Result<void> {
                auto val = read_double(w, key, dst, 0.0, 2.0);
                if (!val) return std::unexpected(val.error());
                dst = *val;
                return {};
            };
            if (auto r = load_w("ki_fp_filter", cfg.settings.weights.ki_fp_filter); !r) return std::unexpected(r.error());
            if (auto r = load_w("rule_match", cfg.settings.weights.rule_match); !r) return std::unexpected(r.error());
            if (auto r = load_w("package_token", cfg.settings.weights.package_token); !r) return std::unexpected(r.error());
            if (auto r = load_w("pin_count_exact", cfg.settings.weights.pin_count_exact); !r) return std::unexpected(r.error());
            if (auto r = load_w("name_similarity", cfg.settings.weights.name_similarity); !r) return std::unexpected(r.error());
            if (auto r = load_w("same_component_library", cfg.settings.weights.same_component_library); !r) return std::unexpected(r.error());
        }
    }

    std::unordered_set<std::string> seen_ids;
    auto check_unique_id = [&](const json& entry, const char* kind) -> util::Result<std::string> {
        if (!entry.contains("id") || !entry["id"].is_string())
            return std::unexpected(validation_error(std::string(kind) + " entry missing string id"));
        const auto id = entry["id"].get<std::string>();
        if (id.empty() || id.size() > 128)
            return std::unexpected(validation_error(std::string(kind) + " id length invalid"));
        if (!seen_ids.insert(id).second)
            return std::unexpected(validation_error("Duplicate entry id: " + id));
        return id;
    };

    if (j.contains("exceptions"))
    {
        const auto& arr = j["exceptions"];
        if (!arr.is_array())
            return std::unexpected(validation_error("exceptions must be an array"));
        if (arr.size() > kMaxFootprintEntries)
            return std::unexpected(validation_error("exceptions exceeds max limit of 500"));
        for (const auto& item : arr)
        {
            if (!item.is_object())
                return std::unexpected(validation_error("exception entry must be an object"));
            auto id = check_unique_id(item, "exception");
            if (!id) return std::unexpected(id.error());
            FootprintMatchingException exc;
            exc.id = std::move(*id);
            if (item.contains("enabled"))
            {
                if (!item["enabled"].is_boolean())
                    return std::unexpected(validation_error("exception.enabled must be a boolean"));
                exc.enabled = item["enabled"].get<bool>();
            }
            if (item.contains("field"))
            {
                if (!item["field"].is_string() || !valid_field(item["field"].get<std::string>(), false))
                    return std::unexpected(validation_error("Invalid exception.field"));
                exc.field = item["field"].get<std::string>();
            }
            if (!item.contains("key") || !item["key"].is_string())
                return std::unexpected(validation_error("exception.key must be a string"));
            exc.key = item["key"].get<std::string>();
            if (exc.key.empty() || exc.key.size() > kMaxFootprintKeyBytes)
                return std::unexpected(validation_error("exception.key length invalid"));

            auto pin_count = read_int(item, "pin_count", 0, 0, 4096);
            if (!pin_count) return std::unexpected(pin_count.error());
            exc.pin_count = *pin_count;

            if (!item.contains("target_footprint") || !item["target_footprint"].is_string())
                return std::unexpected(validation_error("exception.target_footprint must be a string"));
            exc.target_footprint = item["target_footprint"].get<std::string>();
            if (exc.target_footprint.empty() || exc.target_footprint.size() > 512)
                return std::unexpected(validation_error("exception.target_footprint length invalid"));
            cfg.exceptions.push_back(std::move(exc));
        }
    }

    if (j.contains("package_aliases"))
    {
        const auto& arr = j["package_aliases"];
        if (!arr.is_array())
            return std::unexpected(validation_error("package_aliases must be an array"));
        if (arr.size() > kMaxFootprintEntries)
            return std::unexpected(validation_error("package_aliases exceeds max limit of 500"));
        for (const auto& item : arr)
        {
            if (!item.is_object())
                return std::unexpected(validation_error("package_alias entry must be an object"));
            auto id = check_unique_id(item, "package_alias");
            if (!id) return std::unexpected(id.error());
            FootprintPackageAlias alias;
            alias.id = std::move(*id);
            if (item.contains("enabled"))
            {
                if (!item["enabled"].is_boolean())
                    return std::unexpected(validation_error("package_alias.enabled must be a boolean"));
                alias.enabled = item["enabled"].get<bool>();
            }
            if (!item.contains("canonical") || !item["canonical"].is_string() ||
                item["canonical"].get_ref<const std::string&>().empty())
                return std::unexpected(validation_error("package_alias.canonical must be a non-empty string"));
            alias.canonical = item["canonical"].get<std::string>();

            auto patterns = read_string_array(item, "patterns", 32, kMaxFootprintPatternBytes);
            if (!patterns) return std::unexpected(patterns.error());
            if (patterns->empty())
                return std::unexpected(validation_error("package_alias.patterns must not be empty"));
            alias.patterns = std::move(*patterns);

            auto libs = read_string_array(item, "prefer_footprint_libs", 32, 256);
            if (!libs) return std::unexpected(libs.error());
            alias.prefer_footprint_libs = std::move(*libs);

            if (item.contains("footprint_prefix"))
            {
                if (!item["footprint_prefix"].is_string())
                    return std::unexpected(validation_error("package_alias.footprint_prefix must be a string"));
                alias.footprint_prefix = item["footprint_prefix"].get<std::string>();
            }
            cfg.package_aliases.push_back(std::move(alias));
        }
    }

    if (j.contains("rules"))
    {
        const auto& arr = j["rules"];
        if (!arr.is_array())
            return std::unexpected(validation_error("rules must be an array"));
        if (arr.size() > kMaxFootprintEntries)
            return std::unexpected(validation_error("rules exceeds max limit of 500"));
        for (const auto& item : arr)
        {
            if (!item.is_object())
                return std::unexpected(validation_error("rule entry must be an object"));
            auto id = check_unique_id(item, "rule");
            if (!id) return std::unexpected(id.error());
            FootprintMatchingRule rule;
            rule.id = std::move(*id);
            if (item.contains("enabled"))
            {
                if (!item["enabled"].is_boolean())
                    return std::unexpected(validation_error("rule.enabled must be a boolean"));
                rule.enabled = item["enabled"].get<bool>();
            }
            if (item.contains("priority"))
            {
                if (!item["priority"].is_number_integer())
                    return std::unexpected(validation_error("rule.priority must be an integer"));
                const auto p = item["priority"].get<std::int64_t>();
                if (p < std::numeric_limits<std::int32_t>::min() ||
                    p > std::numeric_limits<std::int32_t>::max())
                    return std::unexpected(validation_error("rule.priority out of int32 range"));
                rule.priority = static_cast<std::int32_t>(p);
            }
            if (!item.contains("when") || !item["when"].is_object())
                return std::unexpected(validation_error("rule.when must be an object"));
            const auto& when = item["when"];
            auto types = read_string_array(when, "component_types", 64, 128);
            if (!types) return std::unexpected(types.error());
            rule.when.component_types = std::move(*types);

            auto pmin = read_int(when, "pin_count_min", 0, 0, 4096);
            if (!pmin) return std::unexpected(pmin.error());
            rule.when.pin_count_min = *pmin;
            auto pmax = read_int(when, "pin_count_max", 0, 0, 4096);
            if (!pmax) return std::unexpected(pmax.error());
            rule.when.pin_count_max = *pmax;
            if (rule.when.pin_count_max > 0 && rule.when.pin_count_min > rule.when.pin_count_max)
                return std::unexpected(validation_error("rule.when.pin_count_min exceeds pin_count_max"));

            if (when.contains("field"))
            {
                if (!when["field"].is_string() || !valid_field(when["field"].get<std::string>(), true))
                    return std::unexpected(validation_error("Invalid rule.when.field"));
                rule.when.field = when["field"].get<std::string>();
            }
            if (when.contains("pattern"))
            {
                if (!when["pattern"].is_string())
                    return std::unexpected(validation_error("rule.when.pattern must be a string"));
                rule.when.pattern = when["pattern"].get<std::string>();
                if (rule.when.pattern.size() > kMaxFootprintPatternBytes)
                    return std::unexpected(validation_error("rule.when.pattern exceeds 512 bytes"));
            }
            if (when.contains("case_sensitive"))
            {
                if (!when["case_sensitive"].is_boolean())
                    return std::unexpected(validation_error("rule.when.case_sensitive must be a boolean"));
                rule.when.case_sensitive = when["case_sensitive"].get<bool>();
            }

            auto libs = read_string_array(item, "prefer_footprint_libs", 32, 256);
            if (!libs) return std::unexpected(libs.error());
            rule.prefer_footprint_libs = std::move(*libs);

            if (item.contains("footprint_pattern"))
            {
                if (!item["footprint_pattern"].is_string())
                    return std::unexpected(validation_error("rule.footprint_pattern must be a string"));
                rule.footprint_pattern = item["footprint_pattern"].get<std::string>();
                if (rule.footprint_pattern.size() > kMaxFootprintPatternBytes)
                    return std::unexpected(validation_error("rule.footprint_pattern exceeds 512 bytes"));
            }
            if (item.contains("exclude_pattern"))
            {
                if (!item["exclude_pattern"].is_string())
                    return std::unexpected(validation_error("rule.exclude_pattern must be a string"));
                rule.exclude_pattern = item["exclude_pattern"].get<std::string>();
                if (rule.exclude_pattern.size() > kMaxFootprintPatternBytes)
                    return std::unexpected(validation_error("rule.exclude_pattern exceeds 512 bytes"));
            }
            auto boost = read_double(item, "score_boost", rule.score_boost, 0.0, 1.0);
            if (!boost) return std::unexpected(boost.error());
            rule.score_boost = *boost;

            cfg.rules.push_back(std::move(rule));
        }
    }

    return cfg;
}

json serialize_footprint_matching_json(const FootprintMatchingConfig& config)
{
    json exceptions = json::array();
    for (const auto& exc : config.exceptions)
    {
        exceptions.push_back({
            {"id", exc.id},
            {"enabled", exc.enabled},
            {"field", exc.field},
            {"key", exc.key},
            {"pin_count", exc.pin_count},
            {"target_footprint", exc.target_footprint},
        });
    }

    json aliases = json::array();
    for (const auto& alias : config.package_aliases)
    {
        aliases.push_back({
            {"id", alias.id},
            {"enabled", alias.enabled},
            {"canonical", alias.canonical},
            {"patterns", alias.patterns},
            {"prefer_footprint_libs", alias.prefer_footprint_libs},
            {"footprint_prefix", alias.footprint_prefix},
        });
    }

    json rules = json::array();
    for (const auto& rule : config.rules)
    {
        rules.push_back({
            {"id", rule.id},
            {"enabled", rule.enabled},
            {"priority", rule.priority},
            {"when", {
                {"component_types", rule.when.component_types},
                {"pin_count_min", rule.when.pin_count_min},
                {"pin_count_max", rule.when.pin_count_max},
                {"field", rule.when.field},
                {"pattern", rule.when.pattern},
                {"case_sensitive", rule.when.case_sensitive},
            }},
            {"prefer_footprint_libs", rule.prefer_footprint_libs},
            {"footprint_pattern", rule.footprint_pattern},
            {"exclude_pattern", rule.exclude_pattern},
            {"score_boost", rule.score_boost},
        });
    }

    return {
        {"schema_version", config.schema_version},
        {"revision", config.revision},
        {"settings", {
            {"min_score", config.settings.min_score},
            {"top_k_per_symbol", config.settings.top_k_per_symbol},
            {"use_ki_fp_filters", config.settings.use_ki_fp_filters},
            {"allow_ep_pad_delta", config.settings.allow_ep_pad_delta},
            {"weights", {
                {"ki_fp_filter", config.settings.weights.ki_fp_filter},
                {"rule_match", config.settings.weights.rule_match},
                {"package_token", config.settings.weights.package_token},
                {"pin_count_exact", config.settings.weights.pin_count_exact},
                {"name_similarity", config.settings.weights.name_similarity},
                {"same_component_library", config.settings.weights.same_component_library},
            }},
        }},
        {"exceptions", std::move(exceptions)},
        {"package_aliases", std::move(aliases)},
        {"rules", std::move(rules)},
    };
}

util::Result<std::shared_ptr<const FootprintMatchingSnapshot>> FootprintMatchingSnapshot::compile(
    FootprintMatchingConfig config)
{
    auto snapshot = std::make_shared<FootprintMatchingSnapshot>();
    snapshot->config_ = std::move(config);

    snapshot->aliases_.reserve(snapshot->config_.package_aliases.size());
    for (const auto& alias : snapshot->config_.package_aliases)
    {
        CompiledAlias compiled;
        compiled.data = alias;
        for (std::size_t i = 0; i < alias.patterns.size(); ++i)
        {
            auto prog = classifier::RegexProgram::compile(
                alias.patterns[i], false, "package_alias:" + alias.id + "[" + std::to_string(i) + "]");
            if (!prog) return std::unexpected(prog.error());
            compiled.regexes.push_back(std::move(*prog));
        }
        snapshot->aliases_.push_back(std::move(compiled));
    }

    // 按 priority 降序编译规则，保持同优先级原序。
    std::vector<std::size_t> order(snapshot->config_.rules.size());
    for (std::size_t i = 0; i < order.size(); ++i) order[i] = i;
    std::stable_sort(order.begin(), order.end(), [&](std::size_t a, std::size_t b) {
        return snapshot->config_.rules[a].priority > snapshot->config_.rules[b].priority;
    });

    snapshot->rules_.reserve(order.size());
    for (std::size_t idx : order)
    {
        const auto& rule = snapshot->config_.rules[idx];
        CompiledRule compiled;
        compiled.data = rule;
        if (!rule.when.pattern.empty())
        {
            auto prog = classifier::RegexProgram::compile(
                rule.when.pattern, rule.when.case_sensitive, "rule:" + rule.id + ".when.pattern");
            if (!prog) return std::unexpected(prog.error());
            compiled.when_regex = std::move(*prog);
        }
        if (!rule.footprint_pattern.empty())
        {
            auto prog = classifier::RegexProgram::compile(
                rule.footprint_pattern, false, "rule:" + rule.id + ".footprint_pattern");
            if (!prog) return std::unexpected(prog.error());
            compiled.fp_regex = std::move(*prog);
        }
        if (!rule.exclude_pattern.empty())
        {
            auto prog = classifier::RegexProgram::compile(
                rule.exclude_pattern, false, "rule:" + rule.id + ".exclude_pattern");
            if (!prog) return std::unexpected(prog.error());
            compiled.exclude_regex = std::move(*prog);
        }
        snapshot->rules_.push_back(std::move(compiled));
    }

    return snapshot;
}

void FootprintIndex::build(std::vector<Entry> entries)
{
    entries_ = std::move(entries);
    by_pad_.clear();
    by_lib_.clear();
    by_canonical_.clear();
    by_bare_name_.clear();
    for (std::size_t i = 0; i < entries_.size(); ++i)
    {
        const auto& entry = entries_[i];
        by_pad_[entry.pad_count].push_back(i);
        if (!entry.lib_name.empty())
            by_lib_[entry.lib_name].push_back(i);
        if (!entry.canonical_ref.empty())
            by_canonical_[entry.canonical_ref].push_back(i);
        if (!entry.footprint.name().empty())
            by_bare_name_[entry.footprint.name()].push_back(i);
    }
}

namespace
{
const std::vector<std::size_t> kEmptyIndexList;
}

const std::vector<std::size_t>& FootprintIndex::by_pad_count(int pads) const
{
    auto it = by_pad_.find(pads);
    return it == by_pad_.end() ? kEmptyIndexList : it->second;
}

const std::vector<std::size_t>& FootprintIndex::by_library(const std::string& lib_name) const
{
    auto it = by_lib_.find(lib_name);
    return it == by_lib_.end() ? kEmptyIndexList : it->second;
}

const std::vector<std::size_t>& FootprintIndex::by_canonical(const std::string& ref) const
{
    auto it = by_canonical_.find(ref);
    return it == by_canonical_.end() ? kEmptyIndexList : it->second;
}

const std::vector<std::size_t>& FootprintIndex::by_bare_name(const std::string& name) const
{
    auto it = by_bare_name_.find(name);
    return it == by_bare_name_.end() ? kEmptyIndexList : it->second;
}

std::vector<FootprintCandidateMatch> evaluate_symbol_footprint_matches(
    const core::Symbol& symbol,
    std::string_view symbol_component_library_id,
    const FootprintIndex& index,
    const FootprintMatchingSnapshot& snapshot,
    classifier::RegexSession& regex_session,
    std::optional<double> min_score_override,
    std::optional<std::size_t> top_k_override)
{
    if (core::is_exempt_from_footprint_check(symbol) || index.entries().empty())
        return {};

    const auto& cfg = snapshot.config();
    const auto& settings = cfg.settings;
    const auto& weights = settings.weights;
    const double min_score = min_score_override.value_or(settings.min_score);
    const std::size_t top_k = top_k_override.value_or(
        static_cast<std::size_t>(std::max(1, settings.top_k_per_symbol)));
    const int pins = symbol.pin_count();

    regex_session.reset_budget();

    // 1. 精确特例匹配
    std::unordered_map<std::size_t, std::string> exception_hits;
    for (const auto& exc : cfg.exceptions)
    {
        if (!exc.enabled) continue;
        if (exc.pin_count > 0 && pins > 0 && pins != exc.pin_count) continue;
        if (symbol_field_value(symbol, exc.field) != exc.key) continue;

        const auto& by_ref = index.by_canonical(exc.target_footprint);
        const auto& targets = !by_ref.empty() ? by_ref : index.by_bare_name(exc.target_footprint);
        for (std::size_t idx : targets)
            exception_hits.emplace(idx, exc.id);
    }

    // 2. 提取 ki_fp_filters 通配符
    std::vector<std::string> fp_filters;
    if (settings.use_ki_fp_filters)
    {
        if (const auto raw = symbol.property("ki_fp_filters"))
            fp_filters = split_ws(*raw);
    }

    // 3. 收集命中的 package_aliases
    const std::string sym_text = symbol.name() + " " + symbol.default_value() + " " +
                                 symbol.mpn() + " " + symbol.description();
    std::vector<const FootprintMatchingSnapshot::CompiledAlias*> matched_aliases;
    for (const auto& alias : snapshot.compiled_aliases())
    {
        if (!alias.data.enabled) continue;
        for (const auto& prog : alias.regexes)
        {
            if (regex_matches(regex_session, prog, sym_text))
            {
                matched_aliases.push_back(&alias);
                break;
            }
        }
    }

    // 4. 收集前置条件命中的 rules
    std::vector<const FootprintMatchingSnapshot::CompiledRule*> matched_rules;
    for (const auto& rule : snapshot.compiled_rules())
    {
        if (!rule.data.enabled) continue;
        const auto& when = rule.data.when;
        if (!when.component_types.empty())
        {
            const bool type_ok = std::find(when.component_types.begin(), when.component_types.end(),
                                           symbol.component_type_id) != when.component_types.end();
            if (!type_ok) continue;
        }
        if (when.pin_count_min > 0 && (pins <= 0 || pins < when.pin_count_min)) continue;
        if (when.pin_count_max > 0 && (pins <= 0 || pins > when.pin_count_max)) continue;
        if (rule.when_regex)
        {
            const auto field_val = symbol_field_value(symbol, when.field);
            if (!regex_matches(regex_session, *rule.when_regex, field_val))
                continue;
        }
        matched_rules.push_back(&rule);
    }

    // 5. 构建候选索引集合（分桶 + 偏好库 + 特例，避免大库 O(N×M) 扫描）
    std::vector<std::size_t> candidates;
    std::unordered_set<std::size_t> seen;
    auto add_candidate = [&](std::size_t idx) {
        if (seen.insert(idx).second) candidates.push_back(idx);
    };

    for (const auto& [idx, _] : exception_hits) add_candidate(idx);

    if (pins > 0)
    {
        for (int delta = 0; delta <= settings.allow_ep_pad_delta; ++delta)
        {
            for (std::size_t idx : index.by_pad_count(pins + delta))
                add_candidate(idx);
        }
    }
    for (const auto* alias : matched_aliases)
    {
        for (const auto& lib : alias->data.prefer_footprint_libs)
            for (std::size_t idx : index.by_library(lib))
                add_candidate(idx);
    }
    for (const auto* rule : matched_rules)
    {
        for (const auto& lib : rule->data.prefer_footprint_libs)
            for (std::size_t idx : index.by_library(lib))
                add_candidate(idx);
    }
    // 有 ki_fp_filters 或候选池为空时，扫描全索引（ki_fp_filters 通配符匹配很快）
    if (!fp_filters.empty() || candidates.empty())
    {
        for (std::size_t i = 0; i < index.entries().size(); ++i)
            add_candidate(i);
    }

    // 6. 逐候选打分
    std::vector<FootprintCandidateMatch> results;
    const auto& entries = index.entries();
    for (std::size_t idx : candidates)
    {
        const auto& entry = entries[idx];
        double score = 0.0;
        std::string matched_rule_id;
        std::vector<std::string> reasons;

        // 精确特例
        if (auto it = exception_hits.find(idx); it != exception_hits.end())
        {
            score = 0.98;
            matched_rule_id = it->second;
            reasons.push_back("exception:" + it->second);
        }

        // ki_fp_filters 通配符
        if (!fp_filters.empty())
        {
            bool filter_hit = false;
            for (const auto& pat : fp_filters)
            {
                if (wildcard_match_icase(pat, entry.footprint.name()) ||
                    wildcard_match_icase(pat, entry.canonical_ref))
                {
                    filter_hit = true;
                    break;
                }
            }
            if (filter_hit)
            {
                score += weights.ki_fp_filter;
                reasons.push_back("ki_fp_filter");
            }
        }

        // 规则命中（取最高优先级的一条）
        for (const auto* rule : matched_rules)
        {
            if (rule->exclude_regex &&
                regex_matches(regex_session, *rule->exclude_regex, entry.footprint.name()))
                continue;

            bool lib_ok = rule->data.prefer_footprint_libs.empty() ||
                          std::find(rule->data.prefer_footprint_libs.begin(),
                                    rule->data.prefer_footprint_libs.end(),
                                    entry.lib_name) != rule->data.prefer_footprint_libs.end();
            bool pat_ok = !rule->fp_regex ||
                          regex_matches(regex_session, *rule->fp_regex, entry.footprint.name());
            if (lib_ok && pat_ok)
            {
                score += rule->data.score_boost;
                if (matched_rule_id.empty()) matched_rule_id = rule->data.id;
                reasons.push_back("rule:" + rule->data.id);
                break;
            }
        }

        // 封装别名命中
        for (const auto* alias : matched_aliases)
        {
            const bool lib_hit = alias->data.prefer_footprint_libs.empty() ||
                                 std::find(alias->data.prefer_footprint_libs.begin(),
                                           alias->data.prefer_footprint_libs.end(),
                                           entry.lib_name) != alias->data.prefer_footprint_libs.end();
            const bool prefix_hit = alias->data.footprint_prefix.empty() ||
                                    starts_with_icase(entry.footprint.name(), alias->data.footprint_prefix);
            const bool token_hit = contains_icase(entry.footprint.name(), alias->data.canonical);
            if ((lib_hit && prefix_hit) || token_hit)
            {
                score += weights.package_token;
                if (matched_rule_id.empty()) matched_rule_id = alias->data.id;
                reasons.push_back("alias:" + alias->data.canonical);
                break;
            }
        }

        // 焊盘数精确 / EP 容差匹配
        if (pins > 0 && entry.pad_count > 0)
        {
            if (entry.pad_count == pins)
            {
                score += weights.pin_count_exact;
                reasons.push_back("pin_count_exact");
            }
            else if (entry.pad_count > pins && entry.pad_count - pins <= settings.allow_ep_pad_delta)
            {
                score += weights.pin_count_exact * 0.7;
                reasons.push_back("pin_count_ep");
            }
        }

        // 名称相似度（仅在已有信号或低成本对比时补充）
        const double name_sim = CorrespondenceChecker::name_similarity(symbol.name(), entry.footprint.name());
        if (name_sim > 0.2)
        {
            score += name_sim * weights.name_similarity;
            if (name_sim >= 0.5) reasons.push_back("name_similarity");
        }

        // 同工作库加权
        if (!symbol_component_library_id.empty() &&
            entry.component_library_id == symbol_component_library_id)
        {
            score += weights.same_component_library;
            reasons.push_back("same_component_library");
        }

        score = std::min(1.0, score);
        if (score >= min_score)
        {
            results.push_back({idx, score, std::move(matched_rule_id), std::move(reasons)});
        }
    }

    std::sort(results.begin(), results.end(), [&](const FootprintCandidateMatch& a, const FootprintCandidateMatch& b) {
        if (std::abs(a.score - b.score) > 1e-9) return a.score > b.score;
        return entries[a.footprint_index].canonical_ref < entries[b.footprint_index].canonical_ref;
    });
    if (results.size() > top_k) results.resize(top_k);
    return results;
}

FootprintMatchingStore& FootprintMatchingStore::instance()
{
    static FootprintMatchingStore store;
    return store;
}

util::Result<void> FootprintMatchingStore::load(const std::string& configured_path,
                                                const std::string& seed_path)
{
    const auto target = utf8_path(configured_path);
    std::error_code ec;
    if (!std::filesystem::exists(target, ec))
    {
        if (!seed_path.empty())
        {
            const auto seed = utf8_path(seed_path);
            if (std::filesystem::exists(seed, ec))
            {
                auto seed_text = read_text_file(seed);
                if (!seed_text)
                {
                    std::lock_guard lock(mutex_);
                    status_.path = configured_path;
                    status_.healthy = false;
                    status_.load_error = seed_text.error().format_message();
                    return std::unexpected(seed_text.error());
                }
                if (target.has_parent_path())
                    std::filesystem::create_directories(target.parent_path(), ec);
                try
                {
                    util::replace_file(target, *seed_text);
                }
                catch (const std::exception& e)
                {
                    auto err = io_error(std::string("Failed seeding footprint matching config: ") + e.what());
                    std::lock_guard lock(mutex_);
                    status_.path = configured_path;
                    status_.healthy = false;
                    status_.load_error = err.format_message();
                    return std::unexpected(err);
                }
            }
        }
    }

    auto text = read_text_file(target);
    if (!text)
    {
        std::lock_guard lock(mutex_);
        status_.path = configured_path;
        status_.healthy = false;
        status_.load_error = text.error().format_message();
        return std::unexpected(text.error());
    }

    auto parsed_json = json::parse(*text, nullptr, false);
    if (parsed_json.is_discarded())
    {
        auto err = util::Error::make<Kind::ParseError>("Invalid JSON in footprint matching config");
        std::lock_guard lock(mutex_);
        status_.path = configured_path;
        status_.healthy = false;
        status_.load_error = err.format_message();
        return std::unexpected(err);
    }

    auto cfg = parse_footprint_matching_json(parsed_json);
    if (!cfg)
    {
        std::lock_guard lock(mutex_);
        status_.path = configured_path;
        status_.healthy = false;
        status_.load_error = cfg.error().format_message();
        return std::unexpected(cfg.error());
    }

    auto compiled = FootprintMatchingSnapshot::compile(std::move(*cfg));
    if (!compiled)
    {
        std::lock_guard lock(mutex_);
        status_.path = configured_path;
        status_.healthy = false;
        status_.load_error = compiled.error().format_message();
        return std::unexpected(compiled.error());
    }

    std::lock_guard lock(mutex_);
    snapshot_ = std::move(*compiled);
    status_.loaded = true;
    status_.healthy = true;
    status_.revision = snapshot_->config().revision;
    status_.path = configured_path;
    status_.load_error.clear();
    return {};
}

util::Result<void> FootprintMatchingStore::reload(const std::string& configured_path,
                                                  const std::string& seed_path)
{
    return load(configured_path, seed_path);
}

util::Result<std::uint64_t> FootprintMatchingStore::save(const std::string& configured_path,
                                                         FootprintMatchingConfig config,
                                                         std::uint64_t expected_revision)
{
    std::lock_guard lock(mutex_);
    if (!snapshot_ || !status_.healthy)
        return std::unexpected(util::Error::make<Kind::ServiceError>(
            "Footprint matching config is not healthy; reload before saving"));
    if (snapshot_->config().revision != expected_revision)
        return std::unexpected(util::Error::make<Kind::ValidationError>(
            "Revision conflict: expected " + std::to_string(expected_revision) +
            ", current is " + std::to_string(snapshot_->config().revision)));
    if (expected_revision >= kMaxFootprintSafeRevision)
        return std::unexpected(validation_error("Revision overflow"));

    config.schema_version = kFootprintMatchingSchemaVersion;
    config.revision = expected_revision + 1;

    auto compiled = FootprintMatchingSnapshot::compile(config);
    if (!compiled) return std::unexpected(compiled.error());

    const auto target = utf8_path(configured_path);
    std::error_code ec;
    if (target.has_parent_path())
        std::filesystem::create_directories(target.parent_path(), ec);

    const std::string serialized = serialize_footprint_matching_json(config).dump(2) + "\n";
    try
    {
        util::replace_file(target, serialized);
    }
    catch (const std::exception& e)
    {
        return std::unexpected(io_error(std::string("Failed writing footprint matching config: ") + e.what()));
    }

    snapshot_ = std::move(*compiled);
    status_.loaded = true;
    status_.healthy = true;
    status_.revision = config.revision;
    status_.path = configured_path;
    status_.load_error.clear();
    return config.revision;
}

FootprintMatchingStoreStatus FootprintMatchingStore::status() const
{
    std::lock_guard lock(mutex_);
    return status_;
}

util::Result<std::shared_ptr<const FootprintMatchingSnapshot>>
FootprintMatchingStore::acquire_snapshot() const
{
    std::lock_guard lock(mutex_);
    if (!snapshot_)
        return std::unexpected(util::Error::make<Kind::ServiceError>(
            status_.load_error.empty() ? "Footprint matching config not loaded" : status_.load_error));
    return snapshot_;
}

std::shared_ptr<const FootprintMatchingSnapshot> FootprintMatchingStore::current_snapshot() const
{
    std::lock_guard lock(mutex_);
    return snapshot_;
}

}  // namespace kforge::correspondence
