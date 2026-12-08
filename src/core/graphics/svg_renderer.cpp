#include "core/graphics/svg_renderer.h"

#include <set>

namespace kforge::graphics {
using nlohmann::json;

namespace {
std::string escape_xml(std::string_view value) {
    std::string escaped;
    for (unsigned char c : value) {
        switch (c) {
        case '&': escaped += "&amp;"; break;
        case '<': escaped += "&lt;"; break;
        case '>': escaped += "&gt;"; break;
        case '"': escaped += "&quot;"; break;
        case '\'': escaped += "&apos;"; break;
        case '\n': case '\r': case '\t': escaped += static_cast<char>(c); break;
        default: if (c >= 0x20) escaped += static_cast<char>(c);
        }
    }
    return escaped;
}

bool visible(const Ink& ink, const RenderOptions& options) {
    if (ink.label && !options.show_pad_numbers) return false;
    return (!ink.path.empty() || !ink.text.empty()) &&
        (ink.layers.empty() || options.layers.empty() ||
         std::ranges::any_of(ink.layers, [&](const auto& name) {
             return std::ranges::find(options.layers, name) != options.layers.end();
         }));
}

Box bounds(const Ink& ink) {
    if (ink.text.empty()) return ink.box.padded(ink.stroke / 2);
    size_t columns = 0, current_columns = 0, rows = 1;
    for (unsigned char c : ink.text) {
        if (c == '\n') {
            columns = std::max(columns, current_columns);
            current_columns = 0;
            ++rows;
        } else if ((c & 0xc0) != 0x80) {
            ++current_columns;
        }
    }
    columns = std::max(columns, current_columns);
    const double width = ink.size * columns;
    const double height = ink.size * 1.2 * rows;
    const double left = ink.align == "start" ? 0 : ink.align == "end" ? -width : -width / 2;
    Box box;
    for (Point point : {Point{left, -ink.size/2}, Point{left+width, -ink.size/2},
                        Point{left+width, height}, Point{left, height}})
        box.add(ink.anchor + rotate(point, radians(ink.angle)));
    return box;
}

Box bounds(const std::vector<const Primitive*>& primitives, const RenderOptions& options) {
    Box box;
    for (const auto* primitive : primitives)
        for (const auto& ink : primitive->marks)
            if (visible(ink, options)) box.include(bounds(ink));
    return box;
}

json box_json(Box box) {
    return box.empty() ? json{} : json::array({box.left, box.top, box.width(), box.height()});
}
Box viewport(Box box) {
    if (box.empty()) return {-5, -5, 5, 5};
    return box.padded(std::max(1.27, 0.08 * std::max(box.width(), box.height())));
}

std::string layer_group(std::string_view layer) {
    for (const auto group : {"Cu", "SilkS", "Fab", "CrtYd", "Mask", "Paste"}) {
        if (layer.ends_with(std::string(".") + group)) return group;
    }
    return std::string(layer);
}

int layer_rank(std::string_view layer) {
    if (layer == "PadNumber") return 100;
    if (layer == "Drill") return 99;
    const int side = layer.starts_with("F.") ? 40 : layer.starts_with("B.") ? 0 : 20;
    const auto group = layer_group(layer);
    if (group == "CrtYd") return side;
    if (group == "Fab") return side + 1;
    if (group == "Cu") return side + 3;
    if (group == "Mask") return side + 4;
    if (group == "Paste") return side + 5;
    if (group == "SilkS") return side + 6;
    return side + 2;
}

std::string_view color(std::string_view layer) {
    const auto group = layer_group(layer);
    if (group == "Cu") return layer.starts_with("B.") ? "#3269a8" : "#b46c36";
    if (group == "SilkS") return "#8e7023";
    if (group == "Fab") return "#6d7884";
    if (group == "CrtYd") return "#936591";
    if (group == "Mask") return "#56775f";
    if (group == "Paste") return "#7f8995";
    return "#694533";
}

struct Paint {
    const Ink* ink;
    Role role;
    std::string_view layer;
    std::string_view state;
    int priority;
};

using Painting = std::vector<Paint>;

void add(Painting& painting, const Primitive* primitive, std::string_view state,
         int priority, const RenderOptions& options) {
    if (!primitive) return;
    for (const auto& ink : primitive->marks) {
        if (!visible(ink, options)) continue;
        if (ink.layers.empty()) painting.push_back({&ink, primitive->role, {}, state, priority});
        for (const auto& layer : ink.layers) {
            if (!options.layers.empty() && std::ranges::find(options.layers, layer) == options.layers.end())
                continue;
            painting.push_back({&ink, primitive->role, layer, state, priority});
        }
        if (painting.size() > 150'000) over_budget("Expanded scene contains too many drawing operations");
    }
}

std::string overbars(std::string_view input) {
    std::string result;
    while (!input.empty()) {
        const auto marker = input.find("~{");
        if (marker == input.npos) {
            if (input.starts_with('~') && input.size() > 1) {
                auto close = input.find('~', 1);
                if (close == input.npos) close = input.size();
                result += "<tspan text-decoration=\"overline\">" + escape_xml(input.substr(1, close-1)) + "</tspan>";
                if (close < input.size()) result += escape_xml(input.substr(close+1));
            } else {
                result += escape_xml(input);
            }
            break;
        }
        const auto end = input.find('}', marker + 2);
        if (end == input.npos) {
            result += escape_xml(input);
            break;
        }
        result += escape_xml(input.substr(0, marker));
        result += "<tspan text-decoration=\"overline\">" + escape_xml(input.substr(marker+2, end-marker-2)) + "</tspan>";
        input.remove_prefix(end + 1);
    }
    return result;
}

std::string ink_svg(const Paint& paint) {
    const auto& ink = *paint.ink;
    std::string result = "<g class=\"kf-ink";
    if (!paint.state.empty()) result += " kf-diff-" + std::string(paint.state);
    if (ink.drill) result += " kf-drill";
    if (paint.role == Role::Pin) result += " kf-pin";
    if (ink.label) result += " kf-pad-number";
    result += "\"";
    if (!paint.layer.empty()) {
        result += " data-layer=\"" + escape_xml(paint.layer) + "\" data-layer-group=\"" +
                  escape_xml(layer_group(paint.layer)) + '"';
    }
    result += '>';
    const auto pigment = color(paint.layer);
    if (!ink.path.empty()) {
        const auto fill = ink.fill == Fill::Outline ? pigment :
                          ink.fill == Fill::Background ? "#ffffff" : "none";
        result += "<path d=\"" + ink.path + "\" stroke=\"" +
                  std::string(ink.stroke > 0 ? pigment : "none") + "\" stroke-width=\"" +
                  decimal(ink.stroke) + "\" fill=\"" + std::string(fill) + '"';
        if (ink.fill == Fill::Background) result += " class=\"kf-background-fill\"";
        if (ink.line_type == "dash") result += " stroke-dasharray=\"0.9 0.45\"";
        if (ink.line_type == "dot") result += " stroke-dasharray=\"0.15 0.4\"";
        if (ink.line_type == "dash_dot") result += " stroke-dasharray=\"0.9 0.35 0.15 0.35\"";
        if (ink.line_type == "dash_dot_dot")
            result += " stroke-dasharray=\"0.9 0.35 0.15 0.35 0.15 0.35\"";
        result += " stroke-linejoin=\"round\" stroke-linecap=\"round\"/>";
    }
    if (!ink.text.empty()) {
        result += "<text transform=\"translate(" + decimal(ink.anchor.x) + ' ' +
            decimal(ink.anchor.y) + ") rotate(" + decimal(ink.angle) + ')' +
            (ink.mirror ? " scale(-1 1)" : "") + "\" font-size=\"" + decimal(ink.size) +
            "\" text-anchor=\"" + ink.align + "\" dominant-baseline=\"central\" fill=\"" +
            std::string(pigment) + "\">";
        std::string_view remaining = ink.text;
        bool first = true;
        do {
            const auto line_end = remaining.find('\n');
            result += std::string("<tspan x=\"0\" dy=\"") + (first ? "0" : "1.2em") +
                      "\">" + overbars(remaining.substr(0, line_end)) + "</tspan>";
            first = false;
            if (line_end == remaining.npos) break;
            remaining.remove_prefix(line_end + 1);
        } while (!remaining.empty());
        result += "</text>";
    }
    return result + "</g>";
}

std::string svg(Painting painting, Box view, size_t& budget, const Checkpoint& check) {
    std::ranges::stable_sort(painting, [](const Paint& a, const Paint& b) {
        return std::pair(a.priority, layer_rank(a.layer)) < std::pair(b.priority, layer_rank(b.layer));
    });
    std::string result;
    auto append = [&](std::string_view section) {
        if (check) check();
        if (section.size() > budget) over_budget("SVG output budget exceeded");
        budget -= section.size();
        result += section;
    };
    append("<svg xmlns=\"http://www.w3.org/2000/svg\" viewBox=\"" + decimal(view.left) + ' ' +
           decimal(view.top) + ' ' + decimal(view.width()) + ' ' + decimal(view.height()) + "\">");
    for (const auto& item : painting) append(ink_svg(item));
    append("</svg>");
    return result;
}

std::vector<const Primitive*> side(const Scene* scene, View view) {
    if (!scene) return {};
    return select_primitives(*scene, view);
}

bool has_view(const Scene* scene, View view) {
    return scene && (!scene->symbol || (scene->units.contains(view.unit) && scene->styles.contains(view.style)));
}

struct Views {
    std::map<int, std::string> units, styles;
    json changes = json::array(), changed_units = json::array();
    View active;
};

std::vector<std::string> visual_items(const std::vector<const Primitive*>& items) {
    std::vector<std::string> keys;
    for (const auto* item : items)
        if (std::ranges::any_of(item->marks, [](const Ink& ink) {
            return !ink.path.empty() || !ink.text.empty();
        })) keys.push_back(visual_key(*item));
    std::ranges::sort(keys);
    return keys;
}

Views choose_view(const Scene* before, const Scene* after, const RenderOptions& options,
                  const Checkpoint& check) {
    Views views;
    for (const auto* scene : {after, before}) {
        if (!scene || !scene->symbol) continue;
        views.units.insert(scene->units.begin(), scene->units.end());
        views.styles.insert(scene->styles.begin(), scene->styles.end());
    }
    if (views.units.empty()) return views;
    if (views.units.size() * views.styles.size() > 4096) over_budget("Too many symbol views");
    views.active = {views.units.begin()->first, views.styles.begin()->first};
    std::set<int> changed_units;
    std::optional<View> first_change;
    if (before && after) {
        for (const auto& [unit, name] : views.units) {
            for (const auto& [style, label] : views.styles) {
                if (check) check();
                const View view{unit, style};
                const bool old = has_view(before, view), current = has_view(after, view);
                const bool changed = old != current || (old && current &&
                    visual_items(side(before, view)) != visual_items(side(after, view)));
                if (!changed) continue;
                views.changes.push_back({{"unit", unit}, {"body_style", style}});
                changed_units.insert(unit);
                if (!first_change && (!options.unit || *options.unit == unit) &&
                    (!options.body_style || *options.body_style == style)) first_change = view;
            }
        }
    }
    if (first_change) views.active = *first_change;
    if (options.unit) views.active.unit = *options.unit;
    if (options.body_style) views.active.style = *options.body_style;
    if (!has_view(before, views.active) && !has_view(after, views.active)) {
        if (options.unit && options.body_style)
            throw Error(400, "invalid_request", "Selected unit and body style are not available");
        for (const auto* scene : {after, before}) {
            if (!scene || (options.unit && !scene->units.contains(*options.unit)) ||
                (options.body_style && !scene->styles.contains(*options.body_style))) continue;
            views.active = {options.unit.value_or(scene->units.begin()->first),
                            options.body_style.value_or(scene->styles.begin()->first)};
            break;
        }
        if (!has_view(before, views.active) && !has_view(after, views.active))
            throw Error(400, "invalid_request", "Selected unit or body style is not available");
    }
    for (const auto unit : changed_units) views.changed_units.push_back(unit);
    return views;
}

void write_views(json& out, const Views& views) {
    out["units"] = json::array();
    out["body_styles"] = json::array();
    for (const auto& [unit, name] : views.units) out["units"].push_back(unit);
    for (const auto& [id, name] : views.styles) out["body_styles"].push_back({{"id", id}, {"name", name}});
    out["active_unit"] = views.active.unit;
    out["active_body_style"] = views.active.style;
}

json layer_list(const Scene* before, const Scene* after) {
    std::set<std::string> layers;
    for (const auto* scene : {before, after}) if (scene)
        for (const auto& primitive : scene->items)
            for (const auto& ink : primitive.marks)
                for (const auto& layer : ink.layers) layers.insert(layer);
    json output = json::array();
    for (const auto& layer : layers) output.push_back({{"id", layer}, {"group", layer_group(layer)}});
    return output;
}

json check_size(json result) {
    if (result.dump().size() > svg_bytes) over_budget("Graphic result exceeds its output budget");
    return result;
}
}

json render_scene(const Scene& scene, const RenderOptions& options, const Checkpoint& check) {
    const auto views = choose_view(nullptr, &scene, options, check);
    const auto items = side(&scene, views.active);
    const auto box = bounds(items, options);
    const auto view = options.view_box.value_or(viewport(box));
    Painting painting;
    int pads = 0;
    for (const auto* item : items) {
        add(painting, item, {}, 0, options);
        if (item->role == Role::Pad) ++pads;
    }
    size_t budget = svg_bytes;
    json result{{"ok", true}, {"bbox", box_json(box)}, {"view_box", box_json(view)},
                {"svg", svg(std::move(painting), view, budget, check)}, {"primitive_count", items.size()},
                {"truncated", false}, {"warnings", json::array()}};
    if (scene.symbol) write_views(result, views);
    else {
        result["layers"] = layer_list(nullptr, &scene);
        result["pad_count"] = pads;
    }
    return check_size(std::move(result));
}

json render_diff(const Scene* before, const Scene* after, const RenderOptions& options, const Checkpoint& check) {
    if (!before && !after) throw Error(400, "invalid_request", "At least one source is required");
    const auto views = choose_view(before, after, options, check);
    const bool old = has_view(before, views.active), current = has_view(after, views.active);
    const auto b = side(old ? before : nullptr, views.active), a = side(current ? after : nullptr, views.active);
    auto box = bounds(b, options);
    box.include(bounds(a, options));
    const auto view = viewport(box);
    Painting previous, next, overlay;
    for (const auto& item : compare_items(b, a, true, check)) {
        if (check) check();
        const bool visible_change = item.change != Change::Unchanged &&
            (!item.before || !item.after || visual_key(*item.before) != visual_key(*item.after));
        add(previous, item.before, visible_change ? "removed" : "unchanged", 0, options);
        add(next, item.after, visible_change ? "added" : "unchanged", 0, options);
        if (visible_change) {
            add(overlay, item.before, "removed", 1, options);
            add(overlay, item.after, "added", 2, options);
        } else {
            add(overlay, item.after, "unchanged", 0, options);
        }
    }
    auto summary = summarize(before, after, check);
    size_t budget = svg_bytes;
    json result{{"ok", true}, {"change_kind", !before ? "added" : !after ? "removed" :
                summary["changed"].get<bool>() ? "modified" : "unchanged"},
                {"summary", std::move(summary)}, {"union_bbox", box_json(box)}, {"view_box", box_json(view)},
                {"before_svg", old ? json(svg(std::move(previous), view, budget, check)) : json{}},
                {"after_svg", current ? json(svg(std::move(next), view, budget, check)) : json{}},
                {"overlay_svg", svg(std::move(overlay), view, budget, check)}, {"warnings", json::array()}};
    if ((after ? after : before)->symbol) {
        write_views(result, views);
        result["changed_views"] = views.changes;
        result["changed_units"] = views.changed_units;
    } else {
        result["layers"] = layer_list(before, after);
    }
    return check_size(std::move(result));
}

}
