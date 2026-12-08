#include <doctest/doctest.h>

#include "core/db/database.h"
#include "core/repo/repositories.h"
#include "interface/service/graphics/service.h"
#include "interface/service/library/footprint_resolver.h"
#include "../support/test_environment.h"

#include <fstream>

using namespace kforge;
using services::graphics::Operation;
using services::graphics::execute;

TEST_CASE("graphics lookup disambiguates exact symbol names and reads a Unicode filename") {
    test_support::TempDirectory directory;
    auto opened = storage::Database::open(directory.path() / "graphics.db");
    REQUIRE(opened);
    auto& db = **opened;
    std::vector<std::string> ids;
    for (int index : {1, 2}) {
        auto sub = directory.path() / std::to_string(index);
        std::filesystem::create_directory(sub);
        auto filename = sub / std::filesystem::path(u8"图形.kicad_sym");
        {
            std::ofstream file(filename, std::ios::binary);
            file << R"((kicad_symbol_lib (symbol "Part" (symbol "Part_1_1" (circle (center 0 0) (radius 1))))))";
            REQUIRE(file.good());
        }
        auto session = db.session();
        core::LibraryMeta library;
        library.name = "Local";
        library.file_path = filename;
        auto inserted = storage::LibraryRepository(session).insert(library);
        REQUIRE(inserted);
        core::Symbol symbol;
        symbol.set_id("symbol-" + std::to_string(index));
        symbol.set_library_id(inserted->id);
        symbol.set_name("Part");
        REQUIRE(storage::SymbolRepository(session).insert(symbol));
        ids.push_back(inserted->id);
    }
    nlohmann::json source{{"mode", "lookup"}, {"name", "Part"}};
    const auto ambiguous = execute(db, Operation::Symbol, {{"source", source}});
    CHECK(ambiguous["code"] == "ambiguous");
    CHECK(ambiguous["candidates"].size() == 2);
    source["library_id"] = ids.front();
    const auto resolved = execute(db, Operation::Symbol, {{"source", source}}, [&] {
        CHECK(db.try_session(std::chrono::milliseconds(0)).has_value());
    });
    CHECK(resolved["resolved"]["id"] == "symbol-1");
    CHECK(resolved["svg"].get<std::string>().find("<path") != std::string::npos);
    CHECK_THROWS_AS(execute(db, Operation::FootprintDiff, {{"before", nullptr}, {"after", nullptr}}),
                    graphics::Error);
}

TEST_CASE("graphics API extracts inheritance chains and rejects corrupted or unsupported inputs") {
    test_support::TempDirectory directory;
    auto opened = storage::Database::open(directory.path() / "graphics.db");
    REQUIRE(opened);
    const auto content = R"((kicad_symbol_lib (version 20231120) (symbol "Child" (extends "Parent"))
    (symbol "Parent" (symbol "Parent_1_1" (rectangle (start -1 -1) (end 1 1)))) (symbol "Other")))";
    const auto result = execute(**opened, Operation::Extract, {{"symbol_name", "Child"}, {"content", content}});
    REQUIRE(result["ancestors"].size() == 1);
    CHECK(result["ancestors"][0] == "Parent");
    CHECK(result["content"].get<std::string>().find("Other") == std::string::npos);
    CHECK_THROWS_AS(execute(**opened, Operation::LibraryDiff, {{"before_content", ""}, {"after_content", nullptr}}),
                    graphics::Error);
    const nlohmann::json unsupported{{"mode", "content"}, {"content",
        R"((footprint "Unsupported" (pad "1" smd rect (at 0 0) (size 1 1) (padstack (mode custom)))))"}};
    try {
        (void)execute(**opened, Operation::Footprint, {{"source", unsupported}});
        FAIL("Unsupported pad geometry was accepted");
    } catch (const graphics::Error& error) {
        CHECK(error.status == 422);
        CHECK(error.code == "unsupported_format");
    }
}
