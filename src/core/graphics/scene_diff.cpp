#include "core/graphics/scene_diff.h"

#include <array>
#include <deque>
#include <set>
#include <unordered_map>

namespace kforge::graphics {
using nlohmann::json;

namespace {
std::string group(const Primitive& primitive, bool effective_view) {
    auto key = std::to_string(static_cast<int>(primitive.role)) + ':' + primitive.id;
    if (!effective_view) key += '|' + std::to_string(primitive.unit) + '|' + std::to_string(primitive.style);
    return key;
}

std::string signature(const Primitive& primitive, bool effective_view) {
    auto identity = group(primitive, effective_view);
    return std::to_string(identity.size()) + ':' + identity +
        std::to_string(primitive.semantic.size()) + ':' + primitive.semantic + visual_key(primitive);
}

bool can_pair(const Primitive& primitive) {
    return !primitive.id.empty() &&
        (primitive.role == Role::Pin || primitive.role == Role::Pad || primitive.role == Role::Property);
}

std::vector<const Primitive*> all(const Scene* scene) {
    std::vector<const Primitive*> result;
    if (scene) for (const auto& primitive : scene->items) result.push_back(&primitive);
    return result;
}

bool has_ink(const Primitive* primitive) {
    if (!primitive) return false;
    return std::ranges::any_of(primitive->marks, [](const Ink& ink) {
        return !ink.path.empty() || !ink.text.empty();
    });
}

bool visual_difference(Match match) {
    if (match.change == Change::Unchanged) return false;
    if (has_ink(match.before) != has_ink(match.after)) return true;
    return has_ink(match.before) && visual_key(*match.before) != visual_key(*match.after);
}

json fields(const std::map<std::string, std::string>& before,
            const std::map<std::string, std::string>& after) {
    std::set<std::string_view> keys;
    for (const auto& [key, value] : before) keys.insert(key);
    for (const auto& [key, value] : after) keys.insert(key);
    json changes = json::array();
    for (auto key : keys) {
        const auto old = before.find(std::string(key));
        const auto current = after.find(std::string(key));
        if (old != before.end() && current != after.end() && old->second == current->second) continue;
        if (changes.size() == 500) over_budget("Too many attribute changes");
        changes.push_back({{"name", key}, {"before", old == before.end() ? json{} : json(old->second)},
                           {"after", current == after.end() ? json{} : json(current->second)}});
    }
    return changes;
}

void ignore_id(Scene& scene) {
    scene.properties.erase("Kicad_Forge_ID");
    std::erase_if(scene.items, [](const Primitive& primitive) {
        return primitive.role == Role::Property && primitive.id == "Kicad_Forge_ID";
    });
}

bool definition_changed(const SymbolLibrary* before, const SymbolLibrary* after, std::string_view name) {
    if (!before || !after || before->version() != after->version()) return true;
    auto b = before->symbols().find(name);
    auto a = after->symbols().find(name);
    return b == before->symbols().end() || a == after->symbols().end() ||
        canonical(*b->second) != canonical(*a->second);
}
}

std::vector<Match> compare_items(const std::vector<const Primitive*>& before,
                                 const std::vector<const Primitive*>& after,
                                 bool view, const Checkpoint& check) {
    std::unordered_map<std::string, std::deque<size_t>> signatures;
    std::vector<bool> consumed(after.size());
    std::vector<Match> matches;
    std::vector<const Primitive*> pending;
    for (size_t i = 0; i < after.size(); ++i) {
        if (check) check();
        signatures[signature(*after[i], view)].push_back(i);
    }
    for (auto* item : before) {
        if (check) check();
        auto found = signatures.find(signature(*item, view));
        if (found == signatures.end() || found->second.empty()) {
            pending.push_back(item);
            continue;
        }
        const auto index = found->second.front();
        found->second.pop_front();
        consumed[index] = true;
        matches.push_back({item, after[index], Change::Unchanged});
    }

    std::unordered_map<std::string, size_t> group_sizes;
    std::unordered_map<std::string, std::vector<size_t>> available;
    for (auto* item : pending) if (can_pair(*item)) ++group_sizes[group(*item, view)];
    for (size_t i = 0; i < after.size(); ++i)
        if (!consumed[i] && can_pair(*after[i])) available[group(*after[i], view)].push_back(i);

    for (auto* item : pending) {
        if (check) check();
        const auto key = group(*item, view);
        const auto found = available.find(key);
        if (can_pair(*item) && group_sizes[key] == 1 &&
            found != available.end() && found->second.size() == 1) {
            const auto index = found->second.front();
            consumed[index] = true;
            matches.push_back({item, after[index], Change::Modified});
        } else {
            matches.push_back({item, nullptr, Change::Removed});
        }
    }
    for (size_t i = 0; i < after.size(); ++i)
        if (!consumed[i]) matches.push_back({nullptr, after[i], Change::Added});
    return matches;
}

json summarize(const Scene* before, const Scene* after, const Checkpoint& check) {
    std::array<int, 5> counts{};
    bool graphics = false;
    for (const auto match : compare_items(all(before), all(after), false, check)) {
        if (match.change == Change::Unchanged) continue;
        const auto* primitive = match.before ? match.before : match.after;
        ++counts[static_cast<size_t>(primitive->role)];
        graphics |= visual_difference(match);
    }
    const std::map<std::string, std::string> empty;
    auto properties = fields(before ? before->properties : empty, after ? after->properties : empty);
    auto metadata = fields(before ? before->metadata : empty, after ? after->metadata : empty);
    const bool view_changed = before && after && (before->units != after->units || before->styles != after->styles);
    return {{"graphics_changed", graphics}, {"pins_changed", counts[1]}, {"pads_changed", counts[2]},
            {"shapes_changed", counts[0]}, {"texts_changed", counts[3]},
            {"properties_changed", properties.size()}, {"properties", std::move(properties)},
            {"metadata", std::move(metadata)}, {"changed", graphics || view_changed ||
              std::ranges::any_of(counts, [](int count) { return count != 0; }) ||
              (before && after && (before->name != after->name || before->metadata != after->metadata ||
                                   before->properties != after->properties))}};
}

json compare_libraries(const SymbolLibrary* before, const SymbolLibrary* after,
                       bool include_unchanged, bool ignore_kf_id, const Checkpoint& check) {
    if (!before && !after) throw Error(400, "invalid_request", "At least one library is required");
    std::set<std::string> names;
    std::map<std::string, std::vector<std::string>> descendants;
    for (const auto* library : {before, after}) {
        if (!library) continue;
        for (const auto& [name, definition] : library->symbols()) {
            if (check) check();
            names.insert(name);
            auto parent = library->parent(name);
            if (!parent.empty()) descendants[parent].push_back(name);
        }
    }
    std::set<std::string> direct;
    for (const auto& name : names) {
        if (check) check();
        if (definition_changed(before, after, name)) direct.insert(name);
    }
    auto candidates = direct;
    std::deque<std::string> queue(direct.begin(), direct.end());
    while (!queue.empty()) {
        if (check) check();
        auto name = std::move(queue.front());
        queue.pop_front();
        for (const auto& child : descendants[name])
            if (candidates.insert(child).second) queue.push_back(child);
    }

    json items = json::array();
    bool truncated = false;
    size_t bytes = 0;
    for (const auto& name : include_unchanged ? names : candidates) {
        if (check) check();
        const bool old = before && before->symbols().contains(name);
        const bool current = after && after->symbols().contains(name);
        json summary = {{"graphics_changed", false}, {"pins_changed", 0}, {"properties_changed", 0}};
        bool changed = false;
        if (candidates.contains(name)) {
            auto b = old ? std::optional(before->scene(name, false, check)) : std::nullopt;
            auto a = current ? std::optional(after->scene(name, false, check)) : std::nullopt;
            if (ignore_kf_id) {
                if (b) ignore_id(*b);
                if (a) ignore_id(*a);
            }
            const auto detail = summarize(b ? &*b : nullptr, a ? &*a : nullptr, check);
            changed = detail["changed"].get<bool>();
            for (auto key : {"graphics_changed", "pins_changed", "properties_changed"})
                summary[key] = detail[key];
        }
        if (old && current && !changed && !include_unchanged) continue;
        const auto parent = current ? after->parent(name) : before->parent(name);
        json item{{"name", name}, {"status", !old ? "added" : !current ? "removed" :
                    changed ? "modified" : "unchanged"}, {"summary", std::move(summary)}};
        if (!parent.empty()) item["extends_parent"] = parent;
        if (changed && !direct.contains(name)) item["inherited_change"] = true;
        bytes += item.dump().size();
        if (items.size() >= 500 || bytes > 2 * 1024 * 1024) {
            truncated = true;
            break;
        }
        items.push_back(std::move(item));
    }
    return {{"ok", true}, {"items", std::move(items)}, {"truncated", truncated}, {"warnings", json::array()}};
}

}
