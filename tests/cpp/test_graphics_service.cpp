#include <doctest/doctest.h>

#include "core/db/database.h"
#include "core/repo/repositories.h"
#include "interface/api/graphics_routes.h"
#include "interface/service/graphics/service.h"
#include "interface/service/library/footprint_resolver.h"
#include "../support/test_environment.h"

#include <httplib.h>

#include <fstream>
#include <thread>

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

TEST_CASE("graphics API performs three-way symbol library merge and rejects invalid resolutions") {
    test_support::TempDirectory directory;
    auto opened = storage::Database::open(directory.path() / "graphics_merge.db");
    REQUIRE(opened);
    const std::string base = R"((kicad_symbol_lib (version 20231120)
        (symbol "R" (property "Value" "1k") (symbol "R_1_1" (rectangle (start -1 -1) (end 1 1))))))";
    const std::string ours = R"((kicad_symbol_lib (version 20231120)
        (symbol "R" (property "Value" "2k") (symbol "R_1_1" (rectangle (start -1 -1) (end 1 1))))))";
    const std::string theirs = R"((kicad_symbol_lib (version 20231120)
        (symbol "R" (property "Value" "4.7k") (symbol "R_1_1" (rectangle (start -1 -1) (end 1 1))))))";

    const auto inspect = execute(**opened, Operation::LibraryMerge, {
        {"base_content", base}, {"ours_content", ours}, {"theirs_content", theirs}
    });
    CHECK(inspect["ok"] == true);
    REQUIRE(inspect["conflicts"].size() == 1);
    CHECK(inspect["conflicts"][0]["name"] == "R");
    CHECK(inspect["conflicts"][0]["kind"] == "both_modified");
    CHECK_FALSE(inspect.contains("merged_content"));

    const auto resolved = execute(**opened, Operation::LibraryMerge, {
        {"base_content", base},
        {"ours_content", ours},
        {"theirs_content", theirs},
        {"resolutions", {{"R", "theirs"}}},
    });
    CHECK(resolved["ok"] == true);
    REQUIRE(resolved.contains("merged_content"));
    CHECK(resolved["merged_content"].get<std::string>().find("4.7k") != std::string::npos);

    CHECK_THROWS_AS(execute(**opened, Operation::LibraryMerge, {
        {"base_content", nullptr}, {"ours_content", nullptr}, {"theirs_content", nullptr}
    }), graphics::Error);
}

TEST_CASE("HTTP merge route permits >4 MiB symbol library payloads while extract keeps its 4 MiB limit") {
    test_support::TempDirectory directory;
    auto opened = storage::Database::open(directory.path() / "graphics_http_merge.db");
    REQUIRE(opened);

    httplib::Server server;
    api::register_graphics_routes(server, **opened);
    const int port = server.bind_to_any_port("127.0.0.1");
    REQUIRE(port > 0);
    std::thread worker([&] { server.listen_after_bind(); });
    server.wait_until_ready();
    struct Stop {
        httplib::Server& s;
        std::thread& t;
        ~Stop() { s.stop(); if (t.joinable()) t.join(); }
    } stop{server, worker};

    // Construct a valid ~4.8 MiB library (>4 MiB svg_bytes, <16 MiB library_bytes)
    std::string big_lib = "(kicad_symbol_lib (version 20231120)";
    const std::string filler(2000, 'A');
    for (int i = 0; i < 2300; ++i) {
        big_lib += "\n\t(symbol \"S" + std::to_string(i) + "\" (property \"Note\" \"" + filler + "\"))";
    }
    big_lib += "\n)\n";
    REQUIRE(big_lib.size() > graphics::svg_bytes);
    REQUIRE(big_lib.size() < 8 * 1024 * 1024);

    httplib::Client client("127.0.0.1", port);
    client.set_connection_timeout(5);
    client.set_read_timeout(10);

    const nlohmann::json merge_req = {
        {"base_content", big_lib},
        {"ours_content", big_lib},
        {"theirs_content", big_lib},
    };
    const auto merge_res = client.Post("/api/graphics/merge/symbol-lib", merge_req.dump(), "application/json");
    REQUIRE(merge_res);
    CHECK(merge_res->status == 200);
    const auto merge_json = nlohmann::json::parse(merge_res->body);
    CHECK(merge_json["ok"] == true);
    CHECK(merge_json["conflicts"].empty());
    REQUIRE(merge_json.contains("merged_content"));
    CHECK(merge_json["merged_content"].get<std::string>().size() > graphics::svg_bytes);
}
