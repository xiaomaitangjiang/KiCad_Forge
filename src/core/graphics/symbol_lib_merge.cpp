#include "core/graphics/symbol_lib_merge.h"

#include <set>
#include <unordered_map>

namespace kforge::graphics {
namespace {

struct ParsedSymbolEntry {
    std::string name;
    std::string parent;
    std::string_view slice;
    std::string canon;
};

struct ParsedMergeLibrary {
    std::string_view source;
    AstNode root;
    std::vector<std::string_view> header_slices;
    std::vector<std::string> order;
    std::unordered_map<std::string, ParsedSymbolEntry> symbols;
};

ParsedMergeLibrary parse_merge_library(std::string_view source, const Checkpoint& check) {
    ParsedMergeLibrary lib{source, parse_document(source, library_bytes, check), {}, {}, {}};
    if (lib.root.head() != "kicad_symbol_lib") {
        invalid_geometry("Expected kicad_symbol_lib");
    }
    for (const auto& child : lib.root.children) {
        if (check) check();
        if (child.kind != AstNode::Kind::List) continue;
        if (child.head() != "symbol") {
            lib.header_slices.push_back(child.slice(source));
            continue;
        }
        auto name = child.value(1);
        if (name.empty()) invalid_geometry("Empty top-level symbol name");
        std::string parent;
        if (const auto* ext = child.find("extends")) {
            parent = ext->value(1);
        }
        ParsedSymbolEntry entry{
            name,
            std::move(parent),
            child.slice(source),
            canonical(child),
        };
        if (!lib.symbols.emplace(name, std::move(entry)).second) {
            invalid_geometry("Duplicate top-level symbol name: " + name);
        }
        lib.order.push_back(std::move(name));
    }
    return lib;
}

std::string build_preview_library(const ParsedMergeLibrary& lib, const std::string& name) {
    auto it = lib.symbols.find(name);
    if (it == lib.symbols.end()) return {};

    // Include ancestor chain (root-first) so derived symbols render properly in diffSymbol.
    std::vector<std::string_view> chain;
    std::set<std::string> visited;
    std::string current = name;
    while (!current.empty()) {
        if (!visited.insert(current).second) break;
        auto found = lib.symbols.find(current);
        if (found == lib.symbols.end()) break;
        chain.push_back(found->second.slice);
        current = found->second.parent;
    }

    std::string out = "(kicad_symbol_lib";
    for (const auto& header : lib.header_slices) {
        if (out.size() + header.size() + 3 > object_bytes) break;
        out += '\n';
        out.append(header);
    }
    for (auto rit = chain.rbegin(); rit != chain.rend(); ++rit) {
        if (out.size() + rit->size() + 3 > object_bytes) {
            over_budget("Symbol and its inheritance chain exceed the preview source limit");
        }
        out += '\n';
        out.append(*rit);
    }
    out += "\n)";
    return out;
}

}  // namespace

SymbolLibMergeResult merge_symbol_libraries(
    std::optional<std::string_view> base_content,
    std::optional<std::string_view> ours_content,
    std::optional<std::string_view> theirs_content,
    const std::map<std::string, std::string, std::less<>>& resolutions,
    const Checkpoint& check) {
    if (!ours_content && !theirs_content) {
        throw Error(400, "invalid_request", "At least one of ours_content or theirs_content is required");
    }
    for (const auto& [sym_name, choice] : resolutions) {
        if (sym_name.empty() || (choice != "ours" && choice != "theirs")) {
            throw Error(400, "invalid_request", "Invalid resolution choice for symbol: " + sym_name);
        }
    }

    std::optional<ParsedMergeLibrary> base, ours, theirs;
    if (base_content) base.emplace(parse_merge_library(*base_content, check));
    if (ours_content) ours.emplace(parse_merge_library(*ours_content, check));
    if (theirs_content) theirs.emplace(parse_merge_library(*theirs_content, check));

    // Build deterministic symbol processing order: ours -> theirs -> base.
    std::vector<std::string> ordered_names;
    std::set<std::string> seen;
    auto collect_order = [&](const std::optional<ParsedMergeLibrary>& lib) {
        if (!lib) return;
        for (const auto& name : lib->order) {
            if (seen.insert(name).second) ordered_names.push_back(name);
        }
    };
    collect_order(ours);
    collect_order(theirs);
    collect_order(base);

    auto find_entry = [](const std::optional<ParsedMergeLibrary>& lib, const std::string& name)
        -> const ParsedSymbolEntry* {
        if (!lib) return nullptr;
        const auto it = lib->symbols.find(name);
        return it == lib->symbols.end() ? nullptr : &it->second;
    };

    SymbolLibMergeResult result;
    enum class Pick { None, Ours, Theirs };
    struct DecidedSymbol {
        std::string name;
        Pick pick{Pick::None};
    };
    std::vector<DecidedSymbol> decided;
    decided.reserve(ordered_names.size());

    bool has_unresolved = false;

    for (const auto& name : ordered_names) {
        if (check) check();
        const auto* b = find_entry(base, name);
        const auto* o = find_entry(ours, name);
        const auto* t = find_entry(theirs, name);

        const bool in_b = b != nullptr;
        const bool in_o = o != nullptr;
        const bool in_t = t != nullptr;
        const bool eq_ot = in_o && in_t && o->canon == t->canon;
        const bool eq_bo = in_b && in_o && b->canon == o->canon;
        const bool eq_bt = in_b && in_t && b->canon == t->canon;

        Pick pick = Pick::None;
        std::optional<std::string> conflict_kind;

        if (!in_o && !in_t) {
            // Both sides deleted (or absent everywhere).
            if (in_b) ++result.auto_merged_count;
            pick = Pick::None;
        } else if (eq_ot) {
            // Identical on both sides.
            if (!in_b || !eq_bo) ++result.auto_merged_count;
            pick = Pick::Ours;
        } else if (in_b) {
            if (eq_bo) {
                // Only theirs modified or deleted.
                ++result.auto_merged_count;
                pick = in_t ? Pick::Theirs : Pick::None;
            } else if (eq_bt) {
                // Only ours modified or deleted.
                ++result.auto_merged_count;
                pick = in_o ? Pick::Ours : Pick::None;
            } else {
                conflict_kind = (in_o && in_t) ? "both_modified" : "modify_delete";
            }
        } else {
            // Not in base; ours != theirs.
            if (in_o && !in_t) {
                ++result.auto_merged_count;
                pick = Pick::Ours;
            } else if (!in_o && in_t) {
                ++result.auto_merged_count;
                pick = Pick::Theirs;
            } else {
                conflict_kind = "both_added";
            }
        }

        if (conflict_kind) {
            SymbolConflict conflict;
            conflict.name = name;
            conflict.kind = *conflict_kind;
            if (in_o) conflict.ours_source = build_preview_library(*ours, name);
            if (in_t) conflict.theirs_source = build_preview_library(*theirs, name);
            result.conflicts.push_back(std::move(conflict));

            const auto res_it = resolutions.find(name);
            if (res_it == resolutions.end()) {
                has_unresolved = true;
            } else if (res_it->second == "ours") {
                pick = in_o ? Pick::Ours : Pick::None;
            } else {
                pick = in_t ? Pick::Theirs : Pick::None;
            }
        }

        if (pick != Pick::None) {
            decided.push_back({name, pick});
        }
    }

    if (!has_unresolved) {
        const ParsedMergeLibrary& header_owner = ours ? *ours : (theirs ? *theirs : *base);
        std::string merged = "(kicad_symbol_lib";
        for (const auto& header : header_owner.header_slices) {
            if (merged.size() + header.size() + 3 > library_bytes) {
                over_budget("Merged symbol library exceeds its size limit");
            }
            merged += '\n';
            merged += '\t';
            merged.append(header);
        }
        for (const auto& item : decided) {
            if (check) check();
            const ParsedSymbolEntry* chosen =
                item.pick == Pick::Ours ? find_entry(ours, item.name) : find_entry(theirs, item.name);
            if (!chosen) continue;
            if (merged.size() + chosen->slice.size() + 4 > library_bytes) {
                over_budget("Merged symbol library exceeds its size limit");
            }
            merged += '\n';
            merged += '\t';
            merged.append(chosen->slice);
        }
        merged += "\n)\n";

        // Validate that the merged output still parses cleanly as a valid KiCad symbol library
        // (syntax, duplicate checks, and extends inheritance integrity).
        SymbolLibrary validated(merged, check);
        (void)validated;
        result.merged_content = std::move(merged);
    }

    return result;
}

}  // namespace kforge::graphics
