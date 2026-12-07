#include "core/graphics/scene.h"

#include <array>
#include <charconv>
#include <ranges>
#ifdef __APPLE__
#include <fast_float/fast_float.h>
#endif

namespace kforge::graphics {
namespace {
auto parse_float(std::string_view text, double& result) {
#ifdef __APPLE__
    return fast_float::from_chars(text.data(), text.data() + text.size(), result);
#else
    return std::from_chars(text.data(), text.data() + text.size(), result);
#endif
}
}

[[noreturn]] void invalid_geometry(std::string message) {
    throw Error(422, "parse_error", std::move(message));
}
[[noreturn]] void unsupported(std::string_view construct) {
    throw Error(422, "unsupported_format", "Unsupported KiCad geometry: " + std::string(construct));
}
[[noreturn]] void over_budget(std::string message) {
    throw Error(413, "payload_too_large", std::move(message));
}

void Scene::add(Primitive primitive) {
    if (items.size() >= scene_limit) over_budget("Scene contains too many primitives");
    items.push_back(std::move(primitive));
}

AstNode parse_document(std::string_view source, size_t limit, const Checkpoint& check) {
    if (source.size() > limit) over_budget("KiCad source exceeds its size limit");
    size_t offset = 0;
    while (offset < source.size()) {
        if ((offset & 0x3fff) == 0 && check) check();
        const auto first = static_cast<unsigned char>(source[offset++]);
        if (first < 0x80) {
            if (first < 0x20 && first != '\r' && first != '\n' && first != '\t')
                invalid_geometry("Invalid control character in KiCad source");
            continue;
        }
        const size_t count = first >= 0xf0 ? 3 : first >= 0xe0 ? 2 : 1;
        if (first < 0xc2 || first > 0xf4 || count > source.size() - offset)
            invalid_geometry("Invalid UTF-8 in KiCad source");
        const auto second = static_cast<unsigned char>(source[offset]);
        if ((first == 0xe0 && second < 0xa0) || (first == 0xed && second >= 0xa0) ||
            (first == 0xf0 && second < 0x90) || (first == 0xf4 && second >= 0x90))
            invalid_geometry("Invalid UTF-8 in KiCad source");
        for (size_t byte = 0; byte < count; ++byte)
            if ((static_cast<unsigned char>(source[offset++]) & 0xc0) != 0x80)
                invalid_geometry("Invalid UTF-8 in KiCad source");
    }
    try {
        return sexpr::parse_ast(source, check);
    } catch (const sexpr::AstError& error) {
        if (error.limit) over_budget(error.what());
        invalid_geometry(error.what());
    }
}

double number(const AstNode& node, size_t position) {
    if (position >= node.children.size()) invalid_geometry("Missing numeric coordinate");
    auto token = node.children[position].token;
    if (token.starts_with('+')) token.remove_prefix(1);
    if (token.empty()) invalid_geometry("Missing numeric coordinate");
    double value{};
    const auto* end = token.data() + token.size();
    const auto parsed = parse_float(token, value);
    if (parsed.ec != std::errc{} || parsed.ptr != end || !std::isfinite(value) || std::abs(value) > 1e7)
        invalid_geometry("Invalid or out-of-range coordinate");
    return value;
}

double parameter(const AstNode& node, std::string_view key, double fallback) {
    if (const auto* child = node.find(key)) return number(*child, 1);
    return fallback;
}

Point point(const AstNode& node, size_t index) {
    return {number(node, index), number(node, index + 1)};
}
Point position(const AstNode& node, std::string_view key) {
    if (const auto* child = node.find(key)) return point(*child);
    invalid_geometry("Missing " + std::string(key));
}
bool flag(const AstNode& node, std::string_view key) {
    if (const auto* child = node.find(key)) return child->value(1) != "no";
    return std::ranges::any_of(node.children, [key](const AstNode& child) {
        return child.kind == AstNode::Kind::Atom && child.token == key;
    });
}

std::string decimal(double value) {
    if (!std::isfinite(value) || std::abs(value) > 1e9) invalid_geometry("Invalid transformed coordinate");
    const auto scale = std::llround(value * 10'000);
    const auto magnitude = std::abs(scale);
    auto text = std::to_string(magnitude / 10'000);
    if (scale < 0) text.insert(text.begin(), '-');
    if (magnitude % 10'000) {
        auto fraction = std::to_string(10'000 + magnitude % 10'000).substr(1);
        while (fraction.back() == '0') fraction.pop_back();
        text += '.' + fraction;
    }
    return text;
}

std::string canonical(const AstNode& root) {
    std::string output;
    auto append = [&](auto&& self, const AstNode& node) -> void {
        if (node.kind != AstNode::Kind::List) {
            if (node.kind == AstNode::Kind::Atom && !node.token.empty()) {
                double value;
                const auto* end = node.token.data() + node.token.size();
                const auto parsed = parse_float(node.token, value);
                if (parsed.ptr == end && parsed.ec == std::errc{} && std::isfinite(value) &&
                    std::abs(value) <= 1e7) {
                    const auto text = decimal(value);
                    output += 'a' + std::to_string(text.size()) + ':' + text;
                    return;
                }
            }
            output += node.kind == AstNode::Kind::String ? 's' : 'a';
            output += std::to_string(node.token.size()) + ':';
            output += node.token;
            return;
        }
        if (node.head() == "uuid" || node.head() == "tstamp") return;
        output += '(';
        for (const auto& child : node.children) self(self, child);
        output += ')';
    };
    append(append, root);
    return output;
}

namespace {
std::string xy(Point point) { return decimal(point.x) + " " + decimal(point.y); }
constexpr double full_circle = 2 * std::numbers::pi;
double positive_angle(double angle) {
    const double reduced = std::fmod(angle, full_circle);
    return reduced < 0 ? reduced + full_circle : reduced;
}

void append_arc(Ink& ink, Point center, Point start, double sweep) {
    const double radius = length(start - center);
    if (radius <= 0 || std::abs(sweep) < 1e-12) return;
    const auto end = center + rotate(start - center, sweep);
    ink.path += " A" + decimal(radius) + ' ' + decimal(radius) + " 0 " +
                (std::abs(sweep) > std::numbers::pi ? "1 " : "0 ") +
                (sweep > 0 ? "1 " : "0 ") + xy(end);
    ink.box.add(start);
    ink.box.add(end);
    const double start_angle = std::atan2(start.y - center.y, start.x - center.x);
    for (int cardinal = 0; cardinal < 4; ++cardinal) {
        const auto angle = cardinal * std::numbers::pi / 2;
        const auto distance = positive_angle(sweep > 0 ? angle - start_angle : start_angle - angle);
        if (distance <= std::abs(sweep) + 1e-9) ink.box.add(center + polar(angle, radius));
    }
}

Point cubic_at(const std::array<Point, 4>& points, double t) {
    const auto u = 1 - t;
    return points[0] * (u*u*u) + points[1] * (3*u*u*t) +
           points[2] * (3*u*t*t) + points[3] * (t*t*t);
}

void cubic_extrema(Ink& ink, const std::array<Point, 4>& points, double Point::*axis) {
    const auto [a, b, c, d] = points;
    const double cubic = -(a.*axis) + 3*b.*axis - 3*c.*axis + d.*axis;
    const double quadratic = 2*(a.*axis - 2*b.*axis + c.*axis);
    const double linear = b.*axis - a.*axis;
    auto add = [&](double root) {
        if (root > 0 && root < 1) ink.box.add(cubic_at(points, root));
    };
    if (std::abs(cubic) < 1e-12) {
        if (std::abs(quadratic) >= 1e-12) add(-linear / quadratic);
        return;
    }
    const double discriminant = quadratic * quadratic - 4*cubic*linear;
    if (discriminant < 0) return;
    const auto radical = std::sqrt(discriminant);
    add((-quadratic + radical) / (2*cubic));
    add((-quadratic - radical) / (2*cubic));
}
}

Ink polygon(const std::vector<Point>& points, bool closed) {
    if (points.empty()) invalid_geometry("Empty path");
    Ink ink;
    ink.path = "M" + xy(points.front());
    for (size_t i = 1; i < points.size(); ++i) {
        ink.path += " L" + xy(points[i]);
        if (ink.path.size() > svg_bytes) over_budget("Drawing path exceeds the SVG budget");
    }
    if (closed) ink.path += " Z";
    for (const auto p : points) ink.box.add(p);
    return ink;
}
Ink line(Point start, Point end) { return polygon({start, end}, false); }

Ink ellipse(Point center, double rx, double ry, double angle) {
    if (rx <= 0 || ry <= 0) invalid_geometry("Ellipse radii must be positive");
    Ink ink;
    const Point delta = polar(angle, rx);
    const std::string arc_command = " A" + decimal(rx) + ' ' + decimal(ry) + ' ' +
        decimal(angle * 180 / std::numbers::pi) + " 0 1 ";
    ink.path = "M" + xy(center + delta) + arc_command + xy(center - delta) +
               arc_command + xy(center + delta) + " Z";
    const Point extents{std::hypot(rx * std::cos(angle), ry * std::sin(angle)),
                        std::hypot(rx * std::sin(angle), ry * std::cos(angle))};
    ink.box.add(center - extents);
    ink.box.add(center + extents);
    return ink;
}

Ink arc(Point center, Point start, double sweep) {
    const auto end = center + rotate(start - center, sweep);
    if (length(start - center) < 1e-9) return line(start, end);
    Ink ink;
    ink.box.add(start);
    ink.path = "M" + xy(start);
    if (std::abs(sweep) >= full_circle - 1e-9) {
        const auto midpoint = center + rotate(start - center, sweep / 2);
        append_arc(ink, center, start, sweep / 2);
        append_arc(ink, center, midpoint, sweep / 2);
    } else {
        append_arc(ink, center, start, sweep);
    }
    return ink;
}

Ink arc_through(Point start, Point middle, Point end) {
    const auto u = middle - start;
    const auto v = end - start;
    const double determinant = 2 * (u.x * v.y - u.y * v.x);
    if (std::abs(determinant) < 1e-12) return polygon({start, middle, end}, false);
    const double uu = u.x*u.x + u.y*u.y;
    const double vv = v.x*v.x + v.y*v.y;
    const auto center = start + Point{(uu*v.y - vv*u.y) / determinant,
                                     (vv*u.x - uu*v.x) / determinant};
    auto angle = [center](Point p) { return std::atan2(p.y - center.y, p.x - center.x); };
    const double origin_angle = angle(start);
    const double middle_angle = positive_angle(angle(middle) - origin_angle);
    double sweep = positive_angle(angle(end) - origin_angle);
    if (middle_angle > sweep) sweep -= full_circle;
    return arc(center, start, sweep);
}

Ink bezier(const std::vector<Point>& points) {
    if (points.size() < 4 || (points.size() - 1) % 3 != 0) invalid_geometry("Invalid cubic path");
    Ink ink;
    ink.path = "M" + xy(points.front());
    ink.box.add(points.front());
    for (size_t i = 1; i < points.size(); i += 3) {
        ink.path += " C" + xy(points[i]) + ' ' + xy(points[i+1]) + ' ' + xy(points[i+2]);
        const std::array segment{points[i-1], points[i], points[i+1], points[i+2]};
        ink.box.add(segment.back());
        cubic_extrema(ink, segment, &Point::x);
        cubic_extrema(ink, segment, &Point::y);
    }
    return ink;
}

Ink rounded_pad(Point half, double radius, double chamfer, unsigned corners, Transform transform) {
    if (half.x <= 0 || half.y <= 0) invalid_geometry("Pad dimensions must be positive");
    const std::array points{Point{-half.x, -half.y}, Point{half.x, -half.y},
                            Point{half.x, half.y}, Point{-half.x, half.y}};
    radius = std::clamp(radius, 0., std::min(half.x, half.y));
    chamfer = std::clamp(chamfer, 0., std::min(half.x, half.y));
    Ink ink;
    for (size_t i = 0; i < points.size(); ++i) {
        const auto corner = points[i];
        const bool cut = corners & (1u << i);
        const auto distance = cut ? chamfer : radius;
        const auto previous = points[(i + 3) % 4] - corner;
        const auto next = points[(i + 1) % 4] - corner;
        const auto start = transform(corner + previous * (distance / length(previous)));
        const auto end = transform(corner + next * (distance / length(next)));
        ink.path += (i == 0 ? "M" : " L") + xy(start);
        if (!cut && radius > 0)
            ink.path += " A" + decimal(radius) + ' ' + decimal(radius) + " 0 0 1 " + xy(end);
        else
            ink.path += " L" + xy(end);
        ink.box.add(transform(corner));
    }
    ink.path += " Z";
    return ink;
}

Ink label(std::string value, Point anchor, double size, double angle) {
    if (size <= 0) invalid_geometry("Text size must be positive");
    Ink ink;
    ink.text = std::move(value);
    ink.anchor = anchor;
    ink.size = size;
    ink.angle = angle;
    ink.stroke = 0;
    return ink;
}

void apply_stroke(const AstNode& node, Ink& ink, double default_width) {
    const auto* stroke = node.find("stroke");
    const auto width = stroke ? parameter(*stroke, "width", default_width)
                              : parameter(node, "width", default_width);
    ink.stroke = width == 0 ? default_width : width;
    if (ink.stroke < 0) {
        if (!node.head().starts_with("fp_") && !node.head().starts_with("gr_"))
            ink.stroke = 0; // KiCad symbols use negative width for an un-stroked outline.
        else invalid_geometry("Stroke width must be non-negative");
    }
    if (stroke) {
        if (auto type = stroke->find("type")) ink.line_type = type->value(1);
        if (ink.line_type == "default" || ink.line_type == "solid") ink.line_type.clear();
    }
    if (auto fill = node.find("fill")) {
        auto type = fill->find("type");
        const auto value = type ? type->value(1) : fill->value(1);
        if (value == "outline" || value == "solid" || value == "yes") ink.fill = Fill::Outline;
        else if (value == "background") ink.fill = Fill::Background;
        else if (!value.empty() && value != "none" && value != "no") unsupported("fill " + value);
    }
}

Ink shape(const AstNode& node, Transform transform, double default_width) {
    auto kind = node.head();
    if (kind.starts_with("fp_") || kind.starts_with("gr_")) kind.remove_prefix(3);
    if (kind == "rectangle") kind = "rect";
    auto get = [&](std::string_view key) { return transform(position(node, key)); };
    Ink ink;
    if (kind == "line") {
        ink = line(get("start"), get("end"));
    } else if (kind == "rect") {
        const auto start = position(node, "start"), end = position(node, "end");
        ink = polygon({transform(start), transform({end.x, start.y}),
                       transform(end), transform({start.x, end.y})}, true);
    } else if (kind == "circle") {
        const auto center = get("center");
        const auto radius = node.find("radius") ? parameter(node, "radius") : length(get("end") - center);
        ink = ellipse(center, radius, radius);
    } else if (kind == "arc") {
        if (node.find("mid")) {
            ink = arc_through(get("start"), get("mid"), get("end"));
        } else {
            ink = arc(get("start"), get("end"), radians(-parameter(node, "angle")));
        }
    } else if (kind == "poly" || kind == "polyline" || kind == "bezier" || kind == "curve") {
        const auto* points = node.find("pts");
        if (!points) invalid_geometry("Missing path points");
        std::vector<Point> coordinates;
        for (const auto& xy_node : points->children)
            if (xy_node.head() == "xy") coordinates.push_back(transform(point(xy_node)));
        ink = (kind == "bezier" || kind == "curve") ? bezier(coordinates) :
              polygon(coordinates, kind == "poly");
    } else {
        unsupported(node.head());
    }
    apply_stroke(node, ink, default_width);
    if (auto layer = node.find("layer")) ink.layers.push_back(layer->value(1));
    return ink;
}

Ink text(const AstNode& node, size_t position, Transform transform, bool property) {
    const auto* effects = node.find("effects");
    const auto* font = effects ? effects->find("font") : nullptr;
    const auto* dimensions = font ? font->find("size") : nullptr;
    const auto* at = node.find("at");
    const auto* start = node.find("start");
    const auto anchor = at ? transform(point(*at)) : start ? transform(point(*start)) : transform({});
    auto angle = at && at->children.size() >= 4 && at->children[3].token != "unlocked" ?
        number(*at, 3) : parameter(node, "angle");
    if (transform.flip_y && node.head() == "text") angle /= 10;
    auto ink = label(node.value(position), anchor, dimensions ? number(*dimensions, 2) : 1,
                     std::remainder(-angle, 180.));
    if (effects) {
        if (const auto* justify = effects->find("justify")) {
            if (flag(*justify, "left")) ink.align = "start";
            if (flag(*justify, "right")) ink.align = "end";
            ink.mirror = flag(*justify, "mirror");
        }
        if (flag(*effects, "hide")) ink.text.clear();
    }
    if (flag(node, "hide")) ink.text.clear();
    if (auto layer = node.find("layer")) ink.layers.push_back(layer->value(1));
    if (property && ink.text.empty()) ink.layers.clear();
    return ink;
}

std::vector<const Primitive*> select_primitives(const Scene& scene, View view) {
    std::vector<const Primitive*> selected;
    for (const auto& primitive : scene.items) {
        if (!scene.symbol || ((!primitive.unit || primitive.unit == view.unit) &&
                             (!primitive.style || primitive.style == view.style)))
            selected.push_back(&primitive);
    }
    return selected;
}

std::string visual_key(const Primitive& primitive) {
    std::string key = std::to_string(static_cast<int>(primitive.role)) + '|';
    for (const auto& ink : primitive.marks) {
        if (ink.path.empty() && ink.text.empty()) continue;
        key += ink.path + '|' + std::to_string(ink.text.size()) + ':' + ink.text + '|' +
            xy(ink.anchor) + '|' + decimal(ink.size) + '|' + decimal(ink.angle) + '|' +
            decimal(ink.stroke) + '|' + ink.line_type + '|' + ink.align + '|' +
            std::to_string(static_cast<int>(ink.fill)) + (ink.drill ? "d" : "") +
            (ink.label ? "l" : "") + (ink.mirror ? "m" : "");
        for (const auto& layer : ink.layers) key += '|' + layer;
        key += '\n';
    }
    return key;
}

}
