#include "core/graphics/symbol_scene_parser.h"
#include "core/io/sexpr/token/tokenizer.h"

#include <array>
#include <charconv>
#include <set>

namespace kforge::graphics {
namespace {
constexpr Transform symbol_transform{.flip_y = true};
constexpr double line_width = 0.254;

int index(std::string_view text) {
    int index{};
    const auto result = std::from_chars(text.data(), text.data() + text.size(), index);
    if (result.ec != std::errc{} || result.ptr != text.data() + text.size() ||
        index < 0 || index > 512) invalid_geometry("Invalid symbol unit or body style index");
    return index;
}

View subgroup(std::string_view name) {
    const auto last = name.rfind('_');
    const auto first = last == name.npos || last == 0 ? name.npos : name.rfind('_', last - 1);
    if (first == name.npos) invalid_geometry("Invalid unit symbol name");
    return {index(name.substr(first + 1, last - first - 1)), index(name.substr(last + 1))};
}

double pin_label_size(const AstNode& group) {
    const auto* effects = group.find("effects");
    const auto* font = effects ? effects->find("font") : nullptr;
    const auto* size = font ? font->find("size") : nullptr;
    return size ? number(*size, 2) : 1;
}

bool hidden(const AstNode& node) {
    const auto* effects = node.find("effects");
    return flag(node, "hide") || (effects && flag(*effects, "hide"));
}

Primitive pin(const AstNode& node, const AstNode* names, const AstNode* numbers) {
    const auto* pin_name = node.find("name");
    const auto* pin_number = node.find("number");
    if (!pin_number || !pin_name) invalid_geometry("Pin is missing a name or number");
    const auto* at = node.find("at");
    if (!at) invalid_geometry("Pin is missing its connection point");
    Primitive item{.role = Role::Pin, .id = pin_number->value(1), .semantic = canonical(node)};
    if (hidden(node)) return item;

    const auto origin = symbol_transform(point(*at));
    const auto angle = -radians(number(*at, 3));
    const auto vector = polar(angle, 1);
    const auto normal = Point{-vector.y, vector.x};
    const auto span = parameter(node, "length");
    if (span < 0) invalid_geometry("Pin length cannot be negative");
    const auto tip = origin + vector * span;
    const auto style = node.value(2);
    constexpr double marker = 0.45;
    auto stroke = [&](Point a, Point b) {
        auto mark = line(a, b);
        mark.stroke = line_width;
        item.marks.push_back(std::move(mark));
    };
    const bool inverted = style == "inverted" || style == "inverted_clock";
    stroke(origin, inverted && span > 2*marker ? tip - vector*(2*marker) : tip);
    auto triangle = [&](Point center) {
        stroke(center + normal * marker, center - vector * marker);
        stroke(center - vector * marker, center - normal * marker);
    };
    if (inverted) {
        auto bubble = ellipse(tip - vector*marker, marker, marker);
        bubble.stroke = line_width;
        item.marks.push_back(std::move(bubble));
    }
    if (style == "clock" || style == "inverted_clock" || style == "clock_low" ||
        style == "edge_clock_high") triangle(tip);
    if (style == "input_low" || style == "clock_low" || style == "output_low" ||
        style == "edge_clock_high") {
        stroke(tip - vector * marker, tip + normal * marker);
        stroke(tip + normal * marker, tip);
    }
    if (style == "non_logic") {
        stroke(tip - vector * marker + normal * marker, tip + vector * marker - normal * marker);
        stroke(tip - vector * marker - normal * marker, tip + vector * marker + normal * marker);
    }
    if (node.value(1) == "no_connect") {
        stroke(origin - vector*marker - normal*marker, origin + vector*marker + normal*marker);
        stroke(origin - vector*marker + normal*marker, origin + vector*marker - normal*marker);
    }

    const auto degrees = std::remainder(angle * 180 / std::numbers::pi, 180.);
    const auto center = (origin + tip) * 0.5;
    const auto top = rotate({0, -1}, radians(degrees));
    const double offset = names ? parameter(*names, "offset") : 0.508;
    if ((!names || !flag(*names, "hide")) && !hidden(*pin_name) &&
        pin_name->value(1) != "~" && !pin_name->value(1).empty()) {
        const auto size = pin_label_size(*pin_name);
        auto name = label(pin_name->value(1), offset > 0 ? tip + vector*offset : center - top*size,
                          size, degrees);
        if (offset > 0) name.align = std::cos(angle - radians(degrees)) >= 0 ? "start" : "end";
        item.marks.push_back(std::move(name));
    }
    if ((!numbers || !flag(*numbers, "hide")) && !hidden(*pin_number) && !item.id.empty()) {
        const auto size = pin_label_size(*pin_number);
        item.marks.push_back(label(item.id, center + top*(size*0.75), size, degrees));
    }
    return item;
}

Primitive text_box(const AstNode& node) {
    auto content = text(node, node.value(1) == "private" ? 2 : 1, symbol_transform);
    Point origin, size;
    double angle = 0;
    if (auto at = node.find("at")) {
        origin = point(*at);
        size = position(node, "size");
        angle = radians(number(*at, 3));
    } else {
        origin = position(node, "start");
        size = position(node, "end") - origin;
    }
    if (node.find("at")) size.y = -size.y;
    auto map = [&](Point p) { return symbol_transform(origin + rotate(p, angle)); };
    Ink outline = polygon({map({}), map({size.x, 0}), map(size), map({0, size.y})}, true);
    apply_stroke(node, outline, line_width);
    if (!node.find("stroke")) outline.stroke = 0;
    content.anchor = map(size * 0.5);
    content.align = "middle";
    Primitive primitive{.role = Role::Text, .semantic = canonical(node)};
    primitive.marks = {std::move(outline), std::move(content)};
    return primitive;
}

bool is_shape(std::string_view name) {
    constexpr std::array<std::string_view, 5> shapes{"rectangle", "polyline", "circle", "arc", "bezier"};
    return std::ranges::find(shapes, name) != shapes.end();
}

bool metadata(std::string_view head) {
    constexpr std::array<std::string_view, 14> fields{
        "power", "in_bom", "on_board", "in_pos_files", "exclude_from_sim", "pin_names",
        "pin_numbers", "unit_name", "duplicate_pin_numbers_are_jumpers", "jumper_pin_groups",
        "unit_interchangeable", "associated_footprints", "pin_maps", "fields_autoplaced"
    };
    return std::ranges::find(fields, head) != fields.end();
}
}

Scene lookup_symbol_scene(std::string_view source, std::string_view name,
                          bool show_hidden, const Checkpoint& check) {
    // Index only top-level spans. Materializing every pin in a multi-MB
    // library exhausts the per-document AST budget for a single preview.
    if (source.size() > library_bytes) over_budget("KiCad library exceeds its size limit");
    if (source.starts_with("\xef\xbb\xbf")) source.remove_prefix(3);
    using sexpr::TokenType;
    sexpr::Tokenizer reader(source);
    size_t tokens{};
    auto next = [&] {
        if (++tokens % 1024 == 0 && check) check();
        auto token = reader.next();
        if (!token) invalid_geometry(token.error().format_message());
        return *token;
    };
    if (next().type != TokenType::LParen || next().text != "kicad_symbol_lib")
        invalid_geometry("Expected kicad_symbol_lib");
    std::map<std::string, std::string_view, std::less<>> spans;
    for (auto open = next(); open.type != TokenType::RParen; open = next()) {
        if (open.type != TokenType::LParen) invalid_geometry("Expected a library child");
        auto head = next();
        if (head.type != TokenType::Atom) invalid_geometry("Expected a library child type");
        std::string key;
        if (head.text == "symbol") {
            const auto token = next();
            if (token.type != TokenType::String && token.type != TokenType::Atom)
                invalid_geometry("Expected a symbol name");
            AstNode header{};
            header.children.push_back({token.type == TokenType::String ? AstNode::Kind::String :
                                       AstNode::Kind::Atom, token.text, 0, 0, {}});
            key = header.value(0);
            if (key.empty()) invalid_geometry("Empty symbol name");
        }
        unsigned depth = 1;
        while (depth) {
            auto token = next();
            if (token.type == TokenType::Eof) invalid_geometry("Unterminated library child");
            if (token.type == TokenType::LParen && ++depth > 64)
                over_budget("KiCad library exceeds its nesting limit");
            if (token.type == TokenType::RParen) --depth;
        }
        if (!key.empty()) {
            const auto start = static_cast<size_t>(open.text.data() - source.data());
            const auto end = source.size() - reader.remaining().size();
            if (!spans.emplace(std::move(key), source.substr(start, end - start)).second)
                invalid_geometry("Duplicate symbol name");
        }
    }
    if (next().type != TokenType::Eof) invalid_geometry("Unexpected trailing library content");
    constexpr std::string_view prefix = "(kicad_symbol_lib ";
    std::string selected(prefix);
    std::set<std::string> visited;
    std::string current(name);
    while (!current.empty()) {
        if (!visited.insert(current).second) invalid_geometry("Symbol inheritance cycle");
        auto entry = spans.find(current);
        if (entry == spans.end()) {
            if (visited.size() == 1) throw Error(404, "not_found", "Symbol was not found in the library");
            invalid_geometry("Missing parent for symbol " + current);
        }
        if (selected.size() - prefix.size() + entry->second.size() > object_bytes)
            over_budget("Symbol and its inheritance chain exceed the source limit");
        selected += entry->second;
        const auto node = parse_document(entry->second, object_bytes, check);
        const auto* parent = node.find("extends");
        current = parent ? parent->value(1) : std::string{};
    }
    selected += ')';
    return SymbolLibrary(selected, check).scene(name, show_hidden, check);
}

SymbolLibrary::SymbolLibrary(std::string_view source, const Checkpoint& check)
    : source_(source), root_(parse_document(source, library_bytes, check)) {
    if (root_.head() != "kicad_symbol_lib") invalid_geometry("Expected kicad_symbol_lib");
    for (const auto& node : root_.children) {
        if (node.head() != "symbol") continue;
        auto name = node.value(1);
        if (name.empty() || !symbols_.emplace(std::move(name), &node).second)
            invalid_geometry("Empty or duplicate top-level symbol name");
    }
    for (const auto& [name, node] : symbols_) {
        const auto* extends = node->find("extends");
        if (!extends) continue;
        const auto parent = symbols_.find(extends->value(1));
        if (parent == symbols_.end()) invalid_geometry("Missing parent for symbol " + name);
        parents_.emplace(node, parent->second);
    }
    std::set<const AstNode*> checked;
    for (const auto& [name, node] : symbols_) {
        if (check) check();
        std::set<const AstNode*> visiting;
        auto current = node;
        while (current && !checked.contains(current)) {
            if (!visiting.insert(current).second) invalid_geometry("Symbol inheritance cycle: " + name);
            auto parent = parents_.find(current);
            current = parent == parents_.end() ? nullptr : parent->second;
        }
        checked.merge(visiting);
    }
}

std::vector<const AstNode*> SymbolLibrary::ancestors(std::string_view name) const {
    auto entry = symbols_.find(name);
    if (entry == symbols_.end()) throw Error(404, "not_found", "Symbol was not found in the library");
    std::vector<const AstNode*> chain{entry->second};
    for (auto parent = parents_.find(chain.back()); parent != parents_.end();
         parent = parents_.find(chain.back())) chain.push_back(parent->second);
    std::ranges::reverse(chain);
    return chain;
}

std::string SymbolLibrary::parent(std::string_view name) const {
    auto entry = symbols_.find(name);
    if (entry != symbols_.end())
        if (auto parent = parents_.find(entry->second); parent != parents_.end()) return parent->second->value(1);
    return {};
}

std::string_view SymbolLibrary::version() const {
    const auto* node = root_.find("version");
    return node && node->children.size() > 1 ? node->children[1].token : std::string_view{};
}

std::string SymbolLibrary::extract(std::string_view name) const {
    std::string result = "(kicad_symbol_lib";
    auto append = [&](const AstNode& node) {
        const auto source = node.slice(source_);
        if (result.size() + source.size() + 3 > object_bytes)
            over_budget("Symbol and its inheritance chain exceed the source limit");
        result += '\n';
        result += source;
    };
    for (const auto& child : root_.children) {
        const auto head = child.head();
        if (head == "version" || head == "generator" || head == "generator_version") append(child);
    }
    for (auto* symbol : ancestors(name)) append(*symbol);
    result += "\n)";
    return result;
}

Scene SymbolLibrary::scene(std::string_view name, bool show_hidden, const Checkpoint& check) const {
    auto chain = ancestors(name);
    Scene scene{.name = std::string(name), .symbol = true};
    std::map<std::string, const AstNode*> properties;
    const AstNode* names = nullptr;
    const AstNode* numbers = nullptr;
    size_t bytes = 0;
    for (const auto* symbol : chain) {
        if (check) check();
        bytes += symbol->end - symbol->start;
        if (bytes > object_bytes) over_budget("Symbol and its inheritance chain exceed the source limit");
        if (auto node = symbol->find("pin_names")) names = node;
        if (auto node = symbol->find("pin_numbers")) numbers = node;
        for (const auto& child : symbol->children) {
            const auto head = child.head();
            if (head == "property") properties[child.value(1)] = &child;
            else if (metadata(head) && head != "unit_name")
                scene.metadata[std::string(head)] = canonical(child);
        }
    }

    const auto& base = *chain.front();
    bool declared_styles = false;
    if (const auto* styles = base.find("body_styles")) {
        int index = 1;
        for (size_t i = 1; i < styles->children.size(); ++i) {
            auto value = styles->value(i);
            if (styles->children[i].kind == AstNode::Kind::Atom && value == "demorgan") {
                scene.styles.emplace(1, "");
                scene.styles.emplace(2, "De Morgan");
                continue;
            }
            scene.styles.insert_or_assign(index++, std::move(value));
        }
        declared_styles = !scene.styles.empty();
    }
    scene.styles.try_emplace(1, "");
    scene.units.try_emplace(1, "");

    auto add_item = [&](const AstNode& node, View view) {
        const auto head = node.head();
        if (head.empty() || head == "symbol" || head == "property" || head == "extends" ||
            head == "body_styles" || metadata(head) || head == "embedded_files" || head == "embedded_fonts")
            return;
        Primitive primitive;
        if (head == "pin") primitive = pin(node, names, numbers);
        else if (head == "text") {
            primitive.role = Role::Text;
            primitive.marks.push_back(text(node, node.value(1) == "private" ? 2 : 1, symbol_transform));
            if (primitive.marks.front().text.empty()) primitive.semantic = canonical(node);
        } else if (head == "text_box") primitive = text_box(node);
        else if (is_shape(head)) primitive.marks.push_back(shape(node, symbol_transform, line_width));
        else unsupported(head);
        primitive.unit = view.unit;
        primitive.style = view.style;
        scene.add(std::move(primitive));
    };

    for (const auto& child : base.children) {
        if (check) check();
        if (child.head() != "symbol") {
            add_item(child, {0, 0});
            continue;
        }
        const auto view = subgroup(child.value(1));
        if (view.unit > 0) {
            auto label = child.find("unit_name");
            if (label) scene.units.insert_or_assign(view.unit, label->value(1));
            else scene.units.try_emplace(view.unit);
        }
        if (view.style > 0) {
            if (declared_styles && !scene.styles.contains(view.style)) continue;
            if (view.style > 2 && !declared_styles) unsupported("undeclared body style");
            scene.styles.try_emplace(view.style, view.style == 2 ? "De Morgan" : "");
        }
        for (const auto& item : child.children) add_item(item, view);
    }

    for (const auto& [key, node] : properties) {
        scene.properties[key] = node->value(2);
        Primitive primitive{.role = Role::Property, .id = key};
        auto mark = text(*node, 2, symbol_transform, true);
        if (show_hidden && hidden(*node)) mark.text = node->value(2);
        primitive.marks.push_back(std::move(mark));
        scene.add(std::move(primitive));
    }
    return scene;
}

}
