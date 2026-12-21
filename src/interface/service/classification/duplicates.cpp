#include "interface/service/classification/duplicates.h"

#include <algorithm>
#include <cstddef>
#include <iterator>
#include <optional>
#include <ranges>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include <nlohmann/json.hpp>

#include "core/model/material_id.h"
#include "interface/service/editing/node_util.h"

namespace kforge::services
{
namespace
{
using Kind = util::Error::Kind;
using Row = storage::DuplicateSymbolRow;
using Members = std::vector<std::size_t>;
using MaterialKey = std::pair<std::string, std::string>;
using sexpr::TokenType;

util::Error stale_scan()
{
    return util::Error::make<Kind::ServiceError>(
        "The database or a source library changed; run the duplicate scan again");
}

util::Error cancelled_scan()
{
    return util::Error::make<Kind::ServiceError>("Duplicate scan cancelled");
}

std::optional<MaterialKey> material_key(const Row& row)
{
    auto manufacturer = core::normalize_material_field(row.manufacturer);
    auto mpn = core::normalize_material_field(row.mpn);
    if (manufacturer.empty() || mpn.empty()) return std::nullopt;
    return MaterialKey{std::move(manufacturer), std::move(mpn)};
}

std::set<std::string> material_differences(const std::vector<Row>& rows, const Members& members)
{
    std::set<std::string> footprint, lcsc;
    std::set<MaterialKey> materials;
    std::set<std::pair<int, std::string>> pins;
    bool incomplete_pins = false;
    for (const auto index : members)
    {
        const auto& row = rows[index];
        footprint.insert(row.footprint);
        if (auto id = core::normalize_lcsc_id(row.lcsc_id)) lcsc.insert(*id);
        if (auto key = material_key(row)) materials.insert(std::move(*key));
        auto parsed = nlohmann::json::parse(row.pins, nullptr, false);
        if (parsed.is_array()) pins.emplace(row.pin_count, parsed.dump());
        else if (row.pin_count == 0) pins.emplace(0, "[]");
        else incomplete_pins = true;
    }
    std::set<std::string> differences;
    if (footprint.size() > 1) differences.insert("footprint");
    if (pins.size() > 1) differences.insert("pins");
    if (incomplete_pins) differences.insert("pins_unverified");
    if (lcsc.size() > 1) differences.insert("lcsc_id");
    if (materials.size() > 1) differences.insert("manufacturer_mpn");
    return differences;
}

struct Source
{
    FileState file;
    std::unordered_map<std::string_view, std::string_view> nodes;
};

bool append_symbol_tokens(std::string_view node, std::string& out)
{
    const auto stripped = strip_kf_properties(node);
    sexpr::Tokenizer tokenizer(stripped);
    auto tokens = tokenizer.tokenize_all();
    if (!tokens) return false;
    for (const auto& token : *tokens)
    {
        out.push_back(static_cast<char>('0' + static_cast<int>(token.type)));
        out += std::to_string(token.text.size());
        out.push_back(':');
        out += token.text;
    }
    return true;
}

// Build the name index from token offsets so formatting around the node type
// and name does not affect lookup. The validated source owns all string views.
void index_symbols(Source& source)
{
    sexpr::Tokenizer tokenizer(source.file.text);
    auto tokens = tokenizer.tokenize_all();
    if (!tokens) return;
    std::size_t depth = 0, begin = 0;
    std::string_view name;
    for (std::size_t i = 0; i < tokens->size(); ++i)
    {
        const auto& token = (*tokens)[i];
        if (token.type == TokenType::LParen)
        {
            if (depth++ == 1 && i + 2 < tokens->size() && (*tokens)[i + 1].text == "symbol")
            {
                name = (*tokens)[i + 2].text;
                begin = token.text.data() - source.file.text.data();
            }
        }
        else if (token.type == TokenType::RParen && depth-- == 2 && !name.empty())
        {
            const auto end = token.text.data() - source.file.text.data();
            source.nodes.emplace(name, std::string_view(source.file.text).substr(begin, end - begin + 1));
            name = {};
        }
    }
}

std::optional<std::string> definition(const Source& source, std::string name)
{
    std::string key;
    std::unordered_set<std::string> seen;
    while (!name.empty())
    {
        const auto node = source.nodes.find(name);
        if (node == source.nodes.end() || !seen.insert(name).second)
            return std::nullopt;
        if (!append_symbol_tokens(node->second, key))
            return std::nullopt;
        const auto parent = source.file.parent_of.find(name);
        if (parent == source.file.parent_of.end()) return std::nullopt;
        name = parent->second;
    }
    return key;
}

std::optional<std::string> digest_at(const std::filesystem::path& path)
{
    const auto bytes = read_file_bytes(path);
    return bytes ? std::optional(io::content_digest(*bytes)) : std::nullopt;
}

}  // namespace

util::Result<void> check_duplicate_scan(storage::Database& db, const DuplicateScan& scan,
    const ScanCancelled& cancelled)
{
    auto rev_before = db.with_read_snapshot(
        [](const storage::ReadSnapshot& snap) -> util::Result<std::int64_t> {
            return snap.revision();
        });
    if (!rev_before) return std::unexpected(rev_before.error());
    if (*rev_before != scan.data_revision) return std::unexpected(stale_scan());
    for (const auto& [path, digest] : scan.file_digests)
    {
        if (cancelled && cancelled()) return std::unexpected(cancelled_scan());
        if (digest_at(path) != digest) return std::unexpected(stale_scan());
    }
    auto rev_after = db.with_read_snapshot(
        [](const storage::ReadSnapshot& snap) -> util::Result<std::int64_t> {
            return snap.revision();
        });
    if (!rev_after) return std::unexpected(rev_after.error());
    if (*rev_after != scan.data_revision) return std::unexpected(stale_scan());
    return {};
}

util::Result<DuplicateScan> scan_duplicate_symbols(storage::Database& db,
    const storage::SymbolScope& scope, const ScanCancelled& cancelled)
{
    DuplicateScan scan;
    scan.scope = scope;
    {
        auto init = db.with_read_snapshot(
            [&](const storage::ReadSnapshot& snap) -> util::Result<void>
            {
                if (auto valid = scope.validate(snap); !valid)
                    return std::unexpected(valid.error());
                scan.data_revision = snap.revision();
                return {};
            });
        if (!init) return std::unexpected(init.error());
    }
    constexpr std::size_t batch_size = 500;
    std::string after;
    for (;;)
    {
        if (cancelled && cancelled()) return std::unexpected(cancelled_scan());
        std::vector<Row> page;
        auto batch_res = db.with_read_snapshot(
            [&](const storage::ReadSnapshot& snap) -> util::Result<void>
            {
                if (snap.revision() != scan.data_revision)
                    return std::unexpected(stale_scan());
                auto read = storage::SymbolRepository(snap).duplicate_scan_rows(scope, after, batch_size);
                if (!read) return std::unexpected(read.error());
                page = std::move(*read);
                return {};
            });
        if (!batch_res) return std::unexpected(batch_res.error());
        if (page.size() == batch_size) after = page.back().id;
        scan.rows.insert(scan.rows.end(), std::make_move_iterator(page.begin()),
                         std::make_move_iterator(page.end()));
        if (page.size() < batch_size) break;
    }

    std::map<std::string, Members> lcsc, names;
    std::map<MaterialKey, Members> material;
    for (std::size_t i = 0; i < scan.rows.size(); ++i)
    {
        const auto& row = scan.rows[i];
        if (auto id = core::normalize_lcsc_id(row.lcsc_id)) lcsc[*id].push_back(i);
        if (auto key = material_key(row)) material[*key].push_back(i);
        names[row.name].push_back(i);
    }
    auto group = [&](const char* evidence, std::string key, const Members& members) {
        if (members.size() < 2) return;
        scan.groups.push_back({evidence, std::move(key), members, material_differences(scan.rows, members)});
    };
    for (const auto& [key, members] : lcsc) group("lcsc_id", key, members);
    for (const auto& [key, members] : material)
        group("manufacturer_mpn", key.first + " / " + key.second, members);

    std::map<std::filesystem::path, Source> sources;
    for (const auto& [name, candidates] : names)
    {
        if (candidates.size() < 2) continue;
        if (cancelled && cancelled()) return std::unexpected(cancelled_scan());
        std::map<std::string, Members> matches;
        Members unchecked;
        for (const auto i : candidates)
        {
            const auto& path = scan.rows[i].file_path;
            const auto [it, inserted] = sources.try_emplace(path);
            if (inserted && !path.empty())
            {
                auto bytes = read_file_bytes(path);
                scan.file_digests.emplace(path, bytes ? std::optional(io::content_digest(*bytes))
                                                       : std::nullopt);
                if (bytes)
                {
                    auto file = parse_library_file(std::move(*bytes), path, "Duplicate scan source");
                    if (file)
                    {
                        it->second.file = std::move(*file);
                        index_symbols(it->second);
                    }
                }
            }
            if (auto normalized = definition(it->second, name))
                matches[*normalized].push_back(i);
            else
                unchecked.push_back(i);
        }
        for (const auto& members : matches | std::views::values)
            group("symbol_content", name, members);
        if (!unchecked.empty())
        {
            scan.unchecked_count += unchecked.size();
            scan.groups.push_back({"unverified", name, std::move(unchecked), {}});
        }
    }
    if (auto valid = check_duplicate_scan(db, scan, cancelled); !valid)
        return std::unexpected(valid.error());
    return scan;
}

}  // namespace kforge::services
