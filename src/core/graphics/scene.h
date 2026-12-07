#pragma once

#include "core/graphics/geometry.h"
#include "core/io/sexpr/ast/sexpr_ast.h"

#include <map>
#include <stdexcept>
#include <string>
#include <vector>

namespace kforge::graphics {

inline constexpr size_t library_bytes = 16 * 1024 * 1024;
inline constexpr size_t object_bytes = 2 * 1024 * 1024;
inline constexpr size_t svg_bytes = 4 * 1024 * 1024;
inline constexpr size_t scene_limit = 50'000;

using sexpr::AstNode;
using sexpr::Checkpoint;

struct Error : std::runtime_error {
    int status;
    std::string code;
    Error(int status, std::string code, std::string message)
        : std::runtime_error(std::move(message)), status(status), code(std::move(code)) {}
};

[[noreturn]] void invalid_geometry(std::string message);
[[noreturn]] void unsupported(std::string_view construct);
[[noreturn]] void over_budget(std::string message);

enum class Role { Graphic, Pin, Pad, Text, Property };
enum class Fill { None, Outline, Background };

struct Ink {
    std::string path;
    std::string text;
    Box box;
    Point anchor;
    double size{1};
    double angle{};
    double stroke{0.15};
    std::string line_type;
    std::string align{"middle"};
    std::vector<std::string> layers;
    Fill fill{Fill::None};
    bool drill{};
    bool label{};
    bool mirror{};
};

struct Primitive {
    Role role{Role::Graphic};
    std::string id;
    std::string semantic;
    int unit{}, style{};
    std::vector<Ink> marks;
};

struct Scene {
    std::string name;
    bool symbol{};
    std::vector<Primitive> items;
    std::map<std::string, std::string> properties;
    std::map<std::string, std::string> metadata;
    std::map<int, std::string> units, styles;
    void add(Primitive primitive);
};

struct View {
    int unit{1}, style{1};
    auto operator<=>(const View&) const = default;
};

double number(const AstNode& node, size_t position);
double parameter(const AstNode& node, std::string_view key, double fallback = 0);
Point point(const AstNode& node, size_t position = 1);
Point position(const AstNode& node, std::string_view key);
bool flag(const AstNode& node, std::string_view key);
std::string decimal(double value);
std::string canonical(const AstNode& node);
AstNode parse_document(std::string_view text, size_t limit, const Checkpoint& check);

Ink line(Point start, Point end);
Ink polygon(const std::vector<Point>& points, bool closed);
Ink ellipse(Point center, double rx, double ry, double angle = 0);
Ink arc(Point center, Point start, double sweep);
Ink arc_through(Point start, Point middle, Point end);
Ink bezier(const std::vector<Point>& points);
Ink rounded_pad(Point half_size, double radius, double chamfer, unsigned corners, Transform transform);
Ink label(std::string text, Point anchor, double size, double angle = 0);
Ink shape(const AstNode& node, Transform transform, double default_width);
Ink text(const AstNode& node, size_t value_position, Transform transform, bool property = false);
void apply_stroke(const AstNode& node, Ink& ink, double default_width);

std::vector<const Primitive*> select_primitives(const Scene& scene, View view);
std::string visual_key(const Primitive& primitive);

}
