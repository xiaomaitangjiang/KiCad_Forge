#define DOCTEST_CONFIG_IMPLEMENT_WITH_MAIN
#include <doctest/doctest.h>

#include "core/graphics/scene_diff.h"
#include "core/graphics/symbol_lib_merge.h"
#include "core/graphics/symbol_scene_parser.h"
#include "core/graphics/footprint_scene_parser.h"
#include "core/graphics/svg_renderer.h"
#include "core/io/sexpr/ast/sexpr_ast.h"

using namespace kforge;

namespace {
const auto symbols = R"((kicad_symbol_lib (version 20250827) (generator kicad_symbol_editor)
  (symbol "Child" (extends "Base") (property "Value" "" (at 0 0 0) (effects (hide yes))))
  (symbol "Base" (body_styles "Standard" "Alt" "IEC")
    (property "Value" "Base" (at 0 0 0) (effects (hide yes)))
    (symbol "Base_0_0" (circle (center 0 0) (radius 1) (stroke (width 0) (type default)) (fill (type none))))
    (symbol "Base_1_1" (rectangle (start -2 -1) (end 2 1)))
    (symbol "Base_2_3" (pin input clock (at -4 1 0) (length 2)
      (name "~{RST}" (effects (font (size 1 1)))) (number "1" (effects (font (size 1 1)))))))))";

const auto footprint = R"((module "A"
  (fp_arc (start 0 0) (end 1 0) (angle 90) (layer F.SilkS) (width 0.15))
  (pad "1" thru_hole roundrect (at 2 1 90) (size 2 3)
    (roundrect_rratio 0.2) (chamfer_ratio 0.1) (chamfer top_right)
    (drill oval 0.5 1 (offset 0.25 0)) (layers "*.Cu" "*.Mask"))))";
}

TEST_CASE("AST keeps positional values, escaped strings and original slices") {
    const std::string source = "\xef\xbb\xbf# comment\r\n(node \"x\\\"y\" (at -1 2 90) hide)";
    const auto tree = sexpr::parse_ast(source);
    CHECK(tree.head() == "node");
    CHECK(tree.value(1) == "x\"y");
    REQUIRE(tree.find("at"));
    CHECK(tree.find("at")->value(3) == "90");
    CHECK(tree.value(3) == "hide");
    CHECK(tree.slice(source).starts_with("(node"));
    CHECK_THROWS_AS(sexpr::parse_ast("(a) (b)"), sexpr::AstError);
    CHECK_THROWS_AS(sexpr::parse_ast(std::string(65, '(')), sexpr::AstError);
}

TEST_CASE("forward symbol inheritance preserves views and explicit empty overrides") {
    const graphics::SymbolLibrary library(symbols);
    const auto scene = library.scene("Child");
    CHECK(scene.properties.at("Value").empty());
    CHECK(scene.styles.at(3) == "IEC");
    CHECK(scene.units.contains(2));
    CHECK(graphics::select_primitives(scene, {2, 3}).size() == 3);
    const auto snippet = library.extract("Child");
    CHECK(graphics::SymbolLibrary(snippet).scene("Child").styles.at(3) == "IEC");
    CHECK_THROWS_AS(graphics::SymbolLibrary(
        R"((kicad_symbol_lib (symbol "A" (extends "B")) (symbol "B" (extends "A"))))"),
        graphics::Error);
}

TEST_CASE("lookup renders inherited geometry when unrelated symbols exceed the AST budget") {
    std::string source = "(kicad_symbol_lib (symbol \"Other\" (property ";
    for (int i = 0; i < 500'000; ++i) source += "x ";
    source += R"()) (symbol "Child" (extends "Gate"))
        (symbol "Gate" (circle (center 0 0) (radius 1)
            (stroke (width -0.0001)) (fill (type background))))))";
    const auto scene = graphics::lookup_symbol_scene(source, "Child", false, {});
    REQUIRE(scene.items.size() == 1);
    CHECK(scene.items.front().marks.front().stroke == 0);
}

TEST_CASE("a parent edit affects descendants and focuses the changed view") {
    std::string changed(symbols);
    changed.replace(changed.find("(at -4 1 0)"), 11, "(at -5 1 0)");
    const graphics::SymbolLibrary before(symbols), after(changed);
    const auto changes = graphics::compare_libraries(&before, &after, false, true);
    REQUIRE(changes["items"].size() == 2);
    CHECK(changes["items"][1]["inherited_change"] == true);
    const auto old_scene = before.scene("Child");
    const auto new_scene = after.scene("Child");
    const auto result = graphics::render_diff(&old_scene, &new_scene);
    CHECK(result["active_unit"] == 2);
    CHECK(result["active_body_style"] == 3);
    CHECK(result["summary"]["pins_changed"] == 1);
    CHECK(result["before_svg"].get<std::string>().find("kf-diff-removed") != std::string::npos);
    CHECK(result["after_svg"].get<std::string>().find("kf-diff-added") != std::string::npos);
}

TEST_CASE("footprint layer copies count once and a moved pad is a modification") {
    const auto before = graphics::footprint_scene(footprint);
    std::string changed(footprint);
    changed.replace(changed.find("(at 2 1 90)"), 11, "(at 3 1 90)");
    const auto after = graphics::footprint_scene(changed);
    const auto diff = graphics::render_diff(&before, &after);
    CHECK(diff["summary"]["pads_changed"] == 1);
    CHECK(diff["layers"].size() >= 4);
    CHECK(diff["before_svg"].get<std::string>().find("viewBox=") != std::string::npos);
    CHECK(diff["after_svg"].get<std::string>().find("Drill") != std::string::npos);
}

TEST_CASE("displayed text is escaped and an absent side stays absent") {
    const auto scene = graphics::footprint_scene(R"((footprint "F"
        (fp_text user "<script> & test" (at 0 0) (layer "F.SilkS")
         (effects (font (size 1 1) (thickness 0.1))))))");
    const auto diff = graphics::render_diff(nullptr, &scene);
    CHECK(diff["change_kind"] == "added");
    CHECK(diff["before_svg"].is_null());
    auto svg = diff["after_svg"].get<std::string>();
    CHECK(svg.find("&lt;script&gt; &amp; test") != std::string::npos);
    CHECK(svg.find("<script>") == std::string::npos);
}

TEST_CASE("formatting and numeric spellings preserve drawing equivalence across supported library versions") {
    for (std::string version : {"20211014", "20220914", "20231120", "20241209", "20250827"}) {
        const auto prefix = "(kicad_symbol_lib (version " + version + ") ";
        const auto first = prefix + R"((symbol "R" (symbol "R_1_1"
          (pin passive line (at -4 0 0) (length 2) (name "~") (number "1"))
          (rectangle (start -2 -1) (end 2 1))))))";
        const auto second = prefix + R"((symbol "R" (symbol "R_1_1" (pin passive line
          (at -4.0 0.0 0) (length 2.000) (name "~") (number "1"))
          (rectangle (start -2 -1) (end 2 1.000))))))";
        const graphics::SymbolLibrary before(first), after(second);
        CHECK(graphics::compare_libraries(&before, &after, false, true)["items"].empty());
    }
}

TEST_CASE("three-way symbol library merge handles auto-merge, conflicts, resolutions, and syntax errors") {
    const std::string base = R"((kicad_symbol_lib (version 20231120) (generator kicad_symbol_editor)
  (symbol "R1" (property "Value" "10k") (symbol "R1_1_1" (rectangle (start -1 -1) (end 1 1))))
  (symbol "C1" (property "Value" "100n") (symbol "C1_1_1" (circle (center 0 0) (radius 1))))
  (symbol "U1" (property "Value" "Old") (symbol "U1_1_1" (rectangle (start -2 -2) (end 2 2))))
  (symbol "D1" (property "Value" "1N4148") (symbol "D1_1_1" (circle (center 0 0) (radius 0.5))))))";

    // Ours modifies R1, deletes D1, adds OursNew; Theirs modifies C1, modifies U1, adds TheirsNew.
    const std::string ours_clean = R"((kicad_symbol_lib (version 20231120) (generator kicad_symbol_editor)
  (symbol "R1" (property "Value" "22k") (symbol "R1_1_1" (rectangle (start -1 -1) (end 1 1))))
  (symbol "C1" (property "Value" "100n") (symbol "C1_1_1" (circle (center 0 0) (radius 1))))
  (symbol "U1" (property "Value" "Old") (symbol "U1_1_1" (rectangle (start -2 -2) (end 2 2))))
  (symbol "OursNew" (property "Value" "AddedByOurs") (symbol "OursNew_1_1" (circle (center 0 0) (radius 2))))))";

    const std::string theirs_clean = R"((kicad_symbol_lib (version 20231120) (generator kicad_symbol_editor)
  (symbol "R1" (property "Value" "10k") (symbol "R1_1_1" (rectangle (start -1 -1) (end 1 1))))
  (symbol "C1" (property "Value" "220n") (symbol "C1_1_1" (circle (center 0 0) (radius 1))))
  (symbol "U1" (property "Value" "NewTheirs") (symbol "U1_1_1" (rectangle (start -2 -2) (end 2 2))))
  (symbol "D1" (property "Value" "1N4148") (symbol "D1_1_1" (circle (center 0 0) (radius 0.5))))
  (symbol "TheirsNew" (property "Value" "AddedByTheirs") (symbol "TheirsNew_1_1" (circle (center 0 0) (radius 3))))))";

    const auto auto_merged = graphics::merge_symbol_libraries(base, ours_clean, theirs_clean);
    CHECK(auto_merged.conflicts.empty());
    REQUIRE(auto_merged.merged_content.has_value());
    CHECK(auto_merged.auto_merged_count == 6);
    const graphics::SymbolLibrary parsed_clean(*auto_merged.merged_content);
    CHECK(parsed_clean.scene("R1").properties.at("Value") == "22k");
    CHECK(parsed_clean.scene("C1").properties.at("Value") == "220n");
    CHECK(parsed_clean.scene("U1").properties.at("Value") == "NewTheirs");
    CHECK(parsed_clean.symbols().contains("OursNew"));
    CHECK(parsed_clean.symbols().contains("TheirsNew"));
    CHECK_FALSE(parsed_clean.symbols().contains("D1"));

    // Conflict cases: R1 both_modified, D1 modify_delete (ours deleted, theirs modified), X1 both_added
    const std::string ours_conflict = R"((kicad_symbol_lib (version 20231120)
  (symbol "R1" (property "Value" "OursVal") (symbol "R1_1_1" (rectangle (start -1 -1) (end 1 1))))
  (symbol "C1" (property "Value" "100n") (symbol "C1_1_1" (circle (center 0 0) (radius 1))))
  (symbol "U1" (property "Value" "Old") (symbol "U1_1_1" (rectangle (start -2 -2) (end 2 2))))
  (symbol "X1" (property "Value" "OursX1") (symbol "X1_1_1" (circle (center 0 0) (radius 1))))))";

    const std::string theirs_conflict = R"((kicad_symbol_lib (version 20231120)
  (symbol "R1" (property "Value" "TheirsVal") (symbol "R1_1_1" (rectangle (start -1 -1) (end 2 2))))
  (symbol "C1" (property "Value" "100n") (symbol "C1_1_1" (circle (center 0 0) (radius 1))))
  (symbol "U1" (property "Value" "Old") (symbol "U1_1_1" (rectangle (start -2 -2) (end 2 2))))
  (symbol "D1" (property "Value" "D1Mod") (symbol "D1_1_1" (circle (center 0 0) (radius 0.8))))
  (symbol "X1" (property "Value" "TheirsX1") (symbol "X1_1_1" (circle (center 0 0) (radius 2))))))";

    const auto detected = graphics::merge_symbol_libraries(base, ours_conflict, theirs_conflict);
    CHECK_FALSE(detected.merged_content.has_value());
    REQUIRE(detected.conflicts.size() == 3);
    CHECK(detected.conflicts[0].name == "R1");
    CHECK(detected.conflicts[0].kind == "both_modified");
    REQUIRE(detected.conflicts[0].ours_source.has_value());
    REQUIRE(detected.conflicts[0].theirs_source.has_value());
    CHECK(graphics::SymbolLibrary(*detected.conflicts[0].ours_source).scene("R1").properties.at("Value") == "OursVal");
    CHECK(detected.conflicts[1].name == "X1");
    CHECK(detected.conflicts[1].kind == "both_added");
    CHECK(detected.conflicts[2].name == "D1");
    CHECK(detected.conflicts[2].kind == "modify_delete");
    CHECK_FALSE(detected.conflicts[2].ours_source.has_value());
    REQUIRE(detected.conflicts[2].theirs_source.has_value());

    const auto resolved = graphics::merge_symbol_libraries(
        base, ours_conflict, theirs_conflict,
        {{"R1", "theirs"}, {"X1", "ours"}, {"D1", "ours"}});
    REQUIRE(resolved.merged_content.has_value());
    const graphics::SymbolLibrary parsed_resolved(*resolved.merged_content);
    CHECK(parsed_resolved.scene("R1").properties.at("Value") == "TheirsVal");
    CHECK(parsed_resolved.scene("X1").properties.at("Value") == "OursX1");
    CHECK_FALSE(parsed_resolved.symbols().contains("D1"));

    CHECK_THROWS_AS(graphics::merge_symbol_libraries(base, "(kicad_symbol_lib (broken", theirs_clean), graphics::Error);
    CHECK_THROWS_AS(graphics::merge_symbol_libraries(base, ours_conflict, theirs_conflict, {{"R1", "invalid"}}),
                    graphics::Error);
}
