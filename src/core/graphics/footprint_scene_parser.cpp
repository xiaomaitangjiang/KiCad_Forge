#include "core/graphics/footprint_scene_parser.h"

#include <array>
#include <set>

namespace kforge::graphics {
namespace {
std::vector<std::string> layers(const AstNode& pad) {
    std::set<std::string> selected;
    if (const auto* node = pad.find("layers")) {
        for (size_t i = 1; i < node->children.size(); ++i) {
            auto layer = node->value(i);
            if (layer.starts_with("*.")) {
                selected.insert("F." + layer.substr(2));
                selected.insert("B." + layer.substr(2));
                if (layer == "*.Cu") selected.insert("In.Cu");
            } else if (layer == "F&B.Cu") {
                selected.insert("F.Cu");
                selected.insert("B.Cu");
            } else {
                selected.insert(std::move(layer));
            }
        }
    }
    return {selected.begin(), selected.end()};
}

std::vector<Ink> custom_pad(const AstNode& pad, Point half, Transform transform) {
    const auto* options = pad.find("options");
    const auto* anchor = options ? options->find("anchor") : nullptr;
    const auto kind = anchor ? anchor->value(1) : "circle";
    std::vector<Ink> outlines;
    if (kind == "rect") outlines.push_back(rounded_pad(half, 0, 0, 0, transform));
    else if (kind == "circle") outlines.push_back(ellipse(transform.origin, half.x, half.x));
    else unsupported(kind);
    outlines.front().fill = Fill::Outline;
    outlines.front().stroke = 0;
    const auto* primitives = pad.find("primitives");
    if (!primitives) invalid_geometry("Custom pad has no primitives");
    for (const auto& child : primitives->children) {
        if (child.head().empty()) continue;
        auto ink = shape(child, transform, 0);
        if (!child.find("fill") && (child.head() == "gr_poly" ||
            (ink.stroke == 0 && child.head() != "gr_line" && child.head() != "gr_arc")))
            ink.fill = Fill::Outline;
        outlines.push_back(std::move(ink));
    }
    return outlines;
}

Primitive pad(const AstNode& node) {
    for (const auto& child : node.children) {
        const auto head = child.head();
        if (head == "padstack" || head == "backdrill" || head == "backdrill_depth" ||
            head == "front_post_machining" || head == "back_post_machining") unsupported(head);
    }
    Primitive primitive{.role = Role::Pad, .id = node.value(1)};
    const auto type = node.value(2);
    if (type != "smd" && type != "thru_hole" && type != "np_thru_hole" && type != "connect")
        unsupported(type);
    auto shape_name = node.value(3);
    if (shape_name.empty()) invalid_geometry("Pad has no shape");
    auto at = node.find("at");
    if (!at) invalid_geometry("Pad has no location");
    const double angle = at->children.size() > 3 ? -radians(number(*at, 3)) : 0;
    const Transform transform{point(*at), angle};
    const auto half = position(node, "size") * 0.5;
    if (half.x <= 0 || half.y <= 0) invalid_geometry("Pad dimensions must be positive");

    const auto pad_layers = layers(node);
    if (shape_name == "custom") {
        primitive.marks = custom_pad(node, half, transform);
        for (auto& mark : primitive.marks) mark.layers = pad_layers;
    } else {
        Ink outline;
        if (shape_name == "circle") {
            outline = ellipse(transform.origin, half.x, half.x);
        } else if (shape_name == "oval") {
            outline = rounded_pad(half, std::min(half.x, half.y), 0, 0, transform);
        } else if (shape_name == "rect" || shape_name == "roundrect") {
            const double minor = std::min(half.x, half.y) * 2;
            unsigned corners = 0;
            if (auto chamfer = node.find("chamfer")) {
                constexpr std::array<std::string_view, 4> names{"top_left", "top_right", "bottom_right", "bottom_left"};
                for (size_t i = 1; i < chamfer->children.size(); ++i) {
                    const auto key = chamfer->value(i);
                    const auto it = std::ranges::find(names, key);
                    if (it == names.end()) invalid_geometry("Invalid pad chamfer corner");
                    corners |= 1u << static_cast<unsigned>(it - names.begin());
                }
            }
            outline = rounded_pad(half, minor * parameter(node, "roundrect_rratio"),
                                  minor * parameter(node, "chamfer_ratio"), corners, transform);
        } else if (shape_name == "trapezoid") {
            const auto* delta = node.find("rect_delta");
            const auto skew = delta ? point(*delta) * 0.5 : Point{};
            outline = polygon({
                transform({-half.x - skew.y, -half.y + skew.x}),
                transform({ half.x + skew.y, -half.y - skew.x}),
                transform({ half.x - skew.y,  half.y + skew.x}),
                transform({-half.x + skew.y,  half.y - skew.x})
            }, true);
        } else {
            unsupported(shape_name);
        }
        outline.stroke = 0;
        outline.fill = Fill::Outline;
        outline.layers = pad_layers;
        primitive.marks.push_back(std::move(outline));
    }

    if (const auto* drill = node.find("drill")) {
        const bool oval = drill->value(1) == "oval";
        const auto width = number(*drill, oval ? 2 : 1) * 0.5;
        const auto height = oval ? number(*drill, 3) * 0.5 : width;
        const auto* offset = drill->find("offset");
        const auto center = transform(offset ? point(*offset) : Point{});
        auto hole = oval ? rounded_pad({width, height}, std::min(width, height), 0, 0,
                                       {center, angle}) : ellipse(center, width, height);
        hole.layers = {"Drill"};
        hole.drill = true;
        hole.fill = Fill::Background;
        hole.stroke = 0.10;
        primitive.marks.push_back(std::move(hole));
    }

    auto number = label(primitive.id, transform.origin, std::min(1.0, std::min(half.x, half.y)));
    number.layers = {"PadNumber"};
    number.label = true;
    primitive.marks.push_back(std::move(number));
    primitive.semantic = type;
    for (const auto& child : node.children) {
        const auto head = child.head();
        if (head.empty() || head == "uuid" || head == "tstamp" || head == "at" || head == "size" ||
            head == "layers" || head == "drill" || head == "rect_delta" || head == "roundrect_rratio" ||
            head == "chamfer" || head == "chamfer_ratio" || head == "options" || head == "primitives")
            continue;
        primitive.semantic += canonical(child);
    }
    return primitive;
}

bool is_geometry(std::string_view head) {
    if (!head.starts_with("fp_") && !head.starts_with("gr_")) return false;
    constexpr std::array<std::string_view, 6> names{"line", "rect", "circle", "arc", "poly", "curve"};
    return std::ranges::find(names, head.substr(3)) != names.end();
}

size_t value_index(const AstNode& node, size_t position) {
    while (position < node.children.size() && node.children[position].kind == AstNode::Kind::Atom &&
           (node.children[position].token == "locked" || node.children[position].token == "unlocked"))
        ++position;
    return position;
}
}

Scene footprint_scene(std::string_view source, const Checkpoint& check) {
    const auto root = parse_document(source, object_bytes, check);
    if (root.head() != "module" && root.head() != "footprint") invalid_geometry("Expected a footprint");
    Scene scene{.name = root.value(1)};
    if (scene.name.empty()) invalid_geometry("Footprint is missing its name");
    for (const auto& node : root.children) {
        if (check) check();
        const auto head = node.head();
        if (head == "pad") scene.add(pad(node));
        else if (head == "fp_text" || head == "gr_text" || head == "property") {
            const bool property = head == "property";
            const auto kind = value_index(node, 1);
            const auto value = head == "gr_text" ? kind : kind + 1;
            auto mark = text(node, value, {}, property);
            auto id = head == "gr_text" ? std::string{} : node.value(kind);
            if (id == "reference") id = "Reference";
            else if (id == "value") id = "Value";
            if (property) scene.properties[id] = node.value(value);
            const auto role = property || id == "Reference" || id == "Value" ? Role::Property : Role::Text;
            if (role == Role::Property) scene.properties[id] = node.value(value);
            const auto semantic = mark.text.empty() && role == Role::Text ? node.value(value) : "";
            scene.add({.role = role, .id = std::move(id), .semantic = semantic, .marks = {std::move(mark)}});
        } else if (is_geometry(head)) {
            scene.add({.marks = {shape(node, {}, 0.15)}});
        } else if (head.starts_with("fp_") || head.starts_with("gr_") || head == "zone" ||
                   head == "image" || head == "dimension") {
            unsupported(head);
        } else if (!head.empty() && head != "version" && head != "generator" &&
                   head != "generator_version" && head != "uuid" && head != "tstamp" &&
                   head != "embedded_fonts" && head != "embedded_files") {
            scene.metadata[std::string(head)] += canonical(node);
        }
    }
    return scene;
}

}
