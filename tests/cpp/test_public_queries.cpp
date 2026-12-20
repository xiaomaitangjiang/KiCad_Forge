#include <doctest/doctest.h>
#include <httplib.h>
#include <algorithm>
#include <array>
#include <atomic>
#include <condition_variable>
#include <fstream>
#include <future>
#include <limits>
#include <mutex>
#include <nlohmann/json.hpp>
#include <thread>

#include "classifier/type_matching.h"
#include "core/db/database.h"
#include "core/io/parser/footprint_parser.h"
#include "core/io/source_mutation.h"
#include "core/repo/repositories.h"
#include "correspondence/footprint_matching.h"
#include "interface/api/footprint_matching.h"
#include "interface/api/routes.h"
#include "interface/api/symbol_page.h"
#include "interface/api/status_counts.h"
#include "interface/service/correspondence/service.h"
#include "interface/service/classification/duplicates.h"
#include "interface/service/library/binding.h"
#include "interface/service/library/service.h"
#include "../support/database_test_access.h"
#include "../support/test_environment.h"

using namespace kforge;

TEST_CASE("Import repositories use migrated tables and read only identity fields on reimport")
{
    test_support::TempDirectory temp;
    auto opened = storage::Database::open(temp.path() / "identities.db");
    REQUIRE(opened.has_value());
    auto& db = **opened;
    REQUIRE(db.execute("INSERT INTO libraries(id,name,file_path,component_library_id) "
                       "VALUES('user-lib','User','',NULL)").has_value());
    int denied = 0;
    auto session = db.session();
    storage::SymbolRepository symbols(session);
    core::Symbol symbol;
    symbol.set_name("Part");
    REQUIRE(symbols.insert(symbol).has_value());  // Fresh database, default library.
    sqlite3_set_authorizer(session.handle(), [](void* denied_count, int action, const char* table,
                                                const char* column, const char*, const char*) {
        const std::string_view name = table ? table : "";
        if (action == SQLITE_CREATE_TABLE || (action == SQLITE_INSERT && name == "libraries")
            || (action == SQLITE_READ && name == "symbols" && column && std::string_view(column) == "properties_json")) {
            ++*static_cast<int*>(denied_count);
            return SQLITE_DENY;
        }
        return SQLITE_OK;
    }, &denied);
    symbol.set_library_id("user-lib");
    symbol.set_id("original");
    symbol.set_Kicad_Forge_ID("kf");
    symbol.set_Pre_Kicad_Forge_ID("previous");
    symbol.component_type_id = "legacy:unknown";
    symbol.package_type_id = "package:unknown";
    REQUIRE(symbols.insert(symbol).has_value());
    auto rows = symbols.import_identities_by_name("user-lib");
    REQUIRE(rows.has_value());
    REQUIRE(rows->size() == 1);
    const auto& row = rows->at("Part");
    CHECK(row.id == "original");
    CHECK(row.component_type_id == symbol.component_type_id);
    CHECK(row.package_type_id == symbol.package_type_id);
    CHECK(row.kf_id == "kf");
    CHECK(row.pre_kf_id == "previous");
    storage::ImportedFilesRepository snapshots(session);
    REQUIRE(snapshots.upsert("source", 42).has_value());
    auto single = snapshots.find_mtime("source");
    REQUIRE(single.has_value());
    CHECK(*single == 42);
    auto all = snapshots.all();
    REQUIRE(all.has_value());
    CHECK(all->at("source") == 42);
    sqlite3_set_authorizer(session.handle(), nullptr, nullptr);
    CHECK(denied == 0);
}

TEST_CASE("SDKQUERY type facets merge NULL and empty before ordering counts")
{
    test_support::TempDirectory temp;
    auto opened = storage::Database::open(temp.path() / "facet-types.db");
    REQUIRE(opened.has_value());
    auto& db = **opened;
    REQUIRE(db.execute("INSERT INTO libraries(id,name,file_path,component_library_id) "
                       "VALUES('facet-library','Facets','',NULL)").has_value());
    REQUIRE(db.execute(
        "WITH fixture(id,t) AS (VALUES('1',NULL),('2',''),('3','B'),('4','B'),('5','A')) "
        "INSERT INTO symbols(id,library_id,name,lib_id,component_type) "
        "SELECT id,'facet-library',id,id,t FROM fixture").has_value());
    auto session = db.session();
    auto counts = storage::SymbolRepository(session).count_summary_types({});
    REQUIRE(counts.has_value());
    const std::vector<std::pair<std::string, int64_t>> expected{{"", 2}, {"B", 2}, {"A", 1}};
    CHECK(*counts == expected);
}

TEST_CASE("SDKQUERY pages order ties by UUID and separate the two facet scopes")
{
    using nlohmann::json;
    test_support::TempDirectory temp;
    auto opened = storage::Database::open(temp.path() / "paging.db");
    REQUIRE(opened.has_value());
    auto& db = **opened;
    {
        auto session = db.session();
        storage::ComponentLibraryRepository::ComponentLibrary package;
        package.id = "package-a";
        package.name = "Package A";
        package.locked = true;
        REQUIRE(storage::ComponentLibraryRepository(session).insert(package).has_value());
        storage::LibraryRepository libraries(session);
        core::LibraryMeta a, b;
        a.id = "library-a";
        a.name = "A";
        a.component_library_id = package.id;
        b.id = "library-b";
        b.name = "A";
        REQUIRE(libraries.insert(a).has_value());
        REQUIRE(libraries.insert(b).has_value());
        storage::SymbolRepository symbols(session);
        for (const auto* id : {"first", "other"})
        {
            core::Symbol symbol;
            const bool other = id == std::string_view("other");
            symbol.set_id(id);
            symbol.set_name(other ? "Other" : "Same");
            symbol.set_mpn("needle");
            symbol.set_library_id(other ? b.id : a.id);
            symbol.component_type_id = other ? "Resistor" : "legacy:unknown";
            REQUIRE(symbols.insert(symbol).has_value());
        }
        // Legacy storage allows ties across sublibraries, not inside one physical library.
        core::LibraryMeta sibling = a;
        sibling.id = "library-c";
        sibling.name = "C";
        REQUIRE(libraries.insert(sibling).has_value());
        core::Symbol tie;
        tie.set_id("tie");
        tie.set_name("Same");
        tie.set_mpn("needle");
        tie.set_library_id(sibling.id);
        tie.component_type_id = "legacy:unknown";
        REQUIRE(symbols.insert(tie).has_value());
    }

    api::SymbolPageReader pages(db);
    api::SymbolPageRequest query;
    query.filter = {.keyword = "needle", .component_library_id = "package-a", .type_id = "legacy:unknown"};
    query.limit = 1;
    query.include_facets = true;
    auto first = pages.read(query);
    REQUIRE(first.has_value());
    REQUIRE(first->at("items").size() == 1);
    CHECK(first->at("items")[0]["id"] == "first");
    CHECK(first->at("items")[0]["locked"] == true);
    CHECK(first->at("total") == 2);
    CHECK(first->at("facets") == json{{"workspace_total", 2},
        {"type_counts", json::array({{{"type_id", "legacy:unknown"}, {"count", 2}},
                                       {{"type_id", "Resistor"}, {"count", 1}}})},
        {"workspace_type_counts", json::array({{{"type_id", "legacy:unknown"}, {"count", 2}}})}});

    query.filter.library_id = "library-a";
    auto scoped = pages.read(query);
    REQUIRE(scoped.has_value());
    CHECK(scoped->at("facets").at("workspace_type_counts") ==
        json::array({{{"type_id", "legacy:unknown"}, {"count", 1}}}));
    query.filter.library_id.clear();

    query.ids_only = true;
    query.locate_id = "tie";
    auto located = pages.read(query);
    REQUIRE(located.has_value());
    CHECK(located->at("ids") == json::array({"tie"}));
    CHECK(located->at("offset") == 1);
    CHECK(located->at("located_index") == 1);
    CHECK_FALSE(located->contains("items"));
    query.filter.library_id = "library-a";
    query.offset = 99;
    auto absent = pages.read(query);
    REQUIRE(absent.has_value());
    CHECK(absent->at("located_index").is_null());
    CHECK(absent->at("ids").empty());
    CHECK(absent->at("total") == 1);

    auto verified = pages.verify({query.filter, {"tie", "other", "first"}, "first"});
    REQUIRE(verified.has_value());
    CHECK(verified->at("matched_ids") == json::array({"first"}));
    CHECK(verified->at("anchor_index") == 0);
    CHECK(verified->at("data_revision") == absent->at("data_revision"));
}

TEST_CASE("SDKQUERY external file changes can change issue membership without changing total or revision")
{
    using nlohmann::json;
    test_support::TempDirectory temp;
    auto opened = storage::Database::open(temp.path() / "issues.db");
    REQUIRE(opened.has_value());
    auto& db = **opened;
    const auto a_file = temp.path() / "A.kicad_mod";
    const auto b_file = temp.path() / "B.kicad_mod";
    const auto model_a = temp.path() / "A.step";
    const auto model_b = temp.path() / "B.step";
    std::ofstream(a_file) << "(footprint A)";
    std::ofstream(b_file) << "(footprint B)";
    std::ofstream(model_a) << "STEP";
    {
        auto session = db.session();
        REQUIRE(session.begin().has_value());
        core::LibraryMeta lib;
        lib.id = "library";
        REQUIRE(storage::LibraryRepository(session).insert(lib).has_value());
        storage::RelationshipRepository relationships(session);
        for (const auto* name : {"A", "B"})
        {
            core::Symbol sym;
            sym.set_id(name);
            sym.set_name(name);
            sym.set_library_id(lib.id);
            sym.set_footprint(std::string("Pkg:") + name);
            REQUIRE(storage::SymbolRepository(session).insert(sym).has_value());
            core::Footprint fp;
            fp.set_name(name);
            fp.set_footprint_lib_name("Pkg");
            fp.set_library_path((temp.path() / (std::string(name) + ".kicad_mod")).string());
            auto saved = storage::FootprintRepository(session).insert(fp);
            REQUIRE(saved.has_value());
            REQUIRE(relationships.link_symbol_to_footprint(name, saved->id(), "explicit", 1.0).has_value());
            core::Model3D model;
            model.set_file_path(name == std::string_view("A") ? model_a : model_b);
            auto saved_model = storage::Model3DRepository(session).insert(model);
            REQUIRE(saved_model.has_value());
            REQUIRE(relationships.link_footprint_to_model(saved->id(), saved_model->id()).has_value());
        }
        REQUIRE(session.commit().has_value());
    }
    api::SymbolPageReader pages(db);
    const api::SymbolPageRequest query{.issue_only = true, .ids_only = true};
    auto before = pages.read(query);
    REQUIRE(before.has_value());
    CHECK(before->at("ids") == json::array({"B"}));

    REQUIRE(std::filesystem::remove(a_file));
    std::ofstream(model_b) << "STEP";
    auto missing_a = pages.read(query);
    REQUIRE(missing_a.has_value());
    CHECK(missing_a->at("ids") == json::array({"A"}));
    CHECK(missing_a->at("data_revision") == before->at("data_revision"));
    CHECK(missing_a->at("total") == before->at("total"));
    CHECK(missing_a->at("result_signature") != before->at("result_signature"));
    auto verified = pages.verify({{}, {"A", "B"}, "B", true});
    REQUIRE(verified.has_value());
    CHECK(verified->at("matched_ids") == json::array({"A"}));
    CHECK(verified->at("anchor_index").is_null());
    CHECK(verified->at("result_signature") == missing_a->at("result_signature"));
}

TEST_CASE("SDKQUERY publishes only committed changes before a queued reader can see them")
{
    test_support::TempDirectory temp;
    auto opened = storage::Database::open(temp.path() / "revision.db");
    REQUIRE(opened.has_value());
    auto& db = **opened;
    api::SymbolPageReader pages(db);
    std::future<util::Result<nlohmann::json>> first_read;
    {
        auto session = db.session();
        REQUIRE(session.begin().has_value());
        core::LibraryMeta library;
        library.id = "revision-library";
        REQUIRE(storage::LibraryRepository(session).insert(library).has_value());
        core::Symbol symbol;
        symbol.set_id("revision-symbol");
        symbol.set_name("Revision");
        symbol.set_library_id(library.id);
        REQUIRE(storage::SymbolRepository(session).insert(symbol).has_value());
        first_read = std::async(std::launch::async, [&] { return pages.read({}); });
        CHECK(db.data_version() == 0);
        REQUIRE(session.commit().has_value());
        CHECK(db.data_version() == 1);
    }
    auto committed = first_read.get();
    REQUIRE(committed.has_value());
    const auto observed_rev = committed->at("data_revision").get<std::int64_t>();
    const auto observed_total = committed->at("total").get<std::int64_t>();
    // WAL 独立读连接不阻塞于写事务：提交前固定快照见 (0, 0)，提交后固定快照见 (1, 1)，绝不见未提交脏数据
    CHECK((observed_rev == 0 || observed_rev == 1));
    CHECK(observed_total == observed_rev);
    auto post_commit = pages.read({});
    REQUIRE(post_commit.has_value());
    CHECK(post_commit->at("data_revision") == 1);
    CHECK(post_commit->at("total") == 1);
    {
        auto session = db.session();
        REQUIRE(session.begin().has_value());
        REQUIRE(sqlite3_exec(session.handle(), "UPDATE symbols SET name=name", nullptr, nullptr, nullptr) == SQLITE_OK);
        REQUIRE(session.commit().has_value());
        REQUIRE(session.begin().has_value());
        REQUIRE(storage::SymbolRepository(session).remove("revision-symbol").has_value());
        REQUIRE(session.rollback().has_value());
    }
    auto after = pages.read({});
    REQUIRE(after.has_value());
    CHECK(after->at("data_revision") == 1);
    CHECK(after->at("total") == 1);

    {
        auto session = db.session();
        REQUIRE(session.begin().has_value());
        REQUIRE(sqlite3_exec(session.handle(), "UPDATE symbols SET name='Changed'", nullptr, nullptr, nullptr)
                == SQLITE_OK);
        REQUIRE(session.commit().has_value());
        CHECK(db.data_version() == 2);

        REQUIRE(session.begin().has_value());
        REQUIRE(sqlite3_exec(session.handle(), "PRAGMA defer_foreign_keys = ON", nullptr, nullptr, nullptr)
                == SQLITE_OK);
        REQUIRE(sqlite3_exec(session.handle(), "UPDATE symbols SET library_id='missing-library'",
                             nullptr, nullptr, nullptr) == SQLITE_OK);
        CHECK_FALSE(session.commit().has_value());
        CHECK(db.data_version() == 2);
    }
    auto after_failed_commit = pages.read({});
    REQUIRE(after_failed_commit.has_value());
    CHECK(after_failed_commit->at("data_revision") == 2);
    CHECK(after_failed_commit->at("items")[0]["library_id"] == "revision-library");
    CHECK(after_failed_commit->at("items")[0]["name"] == "Changed");
}

TEST_CASE("SDKQUERY search combines text and library filters before returning rows")
{
    test_support::TempDirectory temp;
    auto opened = storage::Database::open(temp.path() / "queries.db");
    REQUIRE(opened.has_value());
    auto db = std::move(*opened);
    auto session = db->session();
    storage::LibraryRepository libraries(session);
    core::LibraryMeta a, b;
    a.name = "QueryA";
    b.name = "QueryB";
    auto first = libraries.insert(a);
    auto second = libraries.insert(b);
    REQUIRE(first.has_value());
    REQUIRE(second.has_value());
    storage::SymbolRepository symbols(session);
    for (const auto& library : {*first, *second})
    {
        core::Symbol symbol;
        symbol.set_name("SamePart");
        symbol.set_library_id(library.id);
        REQUIRE(symbols.insert(symbol).has_value());
    }
    auto all = symbols.search("SamePart");
    REQUIRE(all.has_value());
    CHECK(all->size() == 2);
    auto filtered = symbols.search("SamePart", first->id);
    REQUIRE(filtered.has_value());
    REQUIRE(filtered->size() == 1);
    CHECK(filtered->front().library_id() == first->id);
    auto absent = symbols.search("SamePart", "unknown-library");
    REQUIRE(absent.has_value());
    CHECK(absent->empty());
}

TEST_CASE("SDKQUERY single-symbol matches preserve not-found and database failures")
{
    test_support::TempDirectory temp;
    auto opened = storage::Database::open(temp.path() / "errors.db");
    REQUIRE(opened.has_value());
    auto db = std::move(*opened);
    services::CorrespondenceService service(db.get());
    auto missing = service.suggest_matches_for("missing-symbol", 10);
    REQUIRE_FALSE(missing.has_value());
    CHECK(missing.error().kind() == util::Error::Kind::NotFound);
    std::string symbol_id;
    {
        auto session = db->session();
        core::LibraryMeta library;
        library.name = "QueryErrors";
        auto inserted = storage::LibraryRepository(session).insert(library);
        REQUIRE(inserted.has_value());
        core::Symbol symbol;
        symbol.set_name("Present");
        symbol.set_library_id(inserted->id);
        auto row = storage::SymbolRepository(session).insert(symbol);
        REQUIRE(row.has_value());
        symbol_id = row->id();
    }
    REQUIRE(db->execute("DROP TABLE footprints").has_value());
    auto failed = service.suggest_matches_for(symbol_id, 10);
    REQUIRE_FALSE(failed.has_value());
    CHECK(failed.error().kind() == util::Error::Kind::DbError);
}

TEST_CASE("SDKQUERY single-symbol lock lookup preserves false true and failures")
{
    test_support::TempDirectory temp;
    auto opened = storage::Database::open(temp.path() / "locked.db");
    REQUIRE(opened.has_value());
    auto db = std::move(*opened);
    auto session = db->session();
    storage::ComponentLibraryRepository components(session);
    storage::ComponentLibraryRepository::ComponentLibrary group;
    group.name = "QueryLocks";
    auto added = components.insert(group);
    REQUIRE(added.has_value());
    core::LibraryMeta library;
    library.name = "QueryLocks";
    library.component_library_id = added->id;
    auto inserted = storage::LibraryRepository(session).insert(library);
    REQUIRE(inserted.has_value());
    core::Symbol symbol;
    symbol.set_name("LockState");
    symbol.set_library_id(inserted->id);
    storage::SymbolRepository symbols(session);
    auto row = symbols.insert(symbol);
    REQUIRE(row.has_value());
    auto unlocked = symbols.is_library_locked(row->id());
    REQUIRE(unlocked.has_value());
    CHECK_FALSE(*unlocked);
    added->locked = true;
    REQUIRE(components.update(*added).has_value());
    auto locked = symbols.is_library_locked(row->id());
    REQUIRE(locked.has_value());
    CHECK(*locked);
    auto missing = symbols.is_library_locked("absent");
    REQUIRE_FALSE(missing.has_value());
    CHECK(missing.error().kind() == util::Error::Kind::NotFound);
}

TEST_CASE("SDKQUERY matching projections keep name order, limits and score fields")
{
    test_support::TempDirectory temp;
    auto opened = storage::Database::open(temp.path() / "matching.db");
    REQUIRE(opened.has_value());
    auto db = std::move(*opened);
    auto session = db->session();

    core::LibraryMeta library;
    library.name = "MatchingLib";
    auto library_row = storage::LibraryRepository(session).insert(library);
    REQUIRE(library_row.has_value());

    core::Symbol zeta;
    zeta.set_name("Zeta");
    zeta.set_library_id(library_row->id);
    zeta.set_footprint("Pkg:Zeta");
    zeta.set_property("_pin_count", "2");
    REQUIRE(storage::SymbolRepository(session).insert(zeta).has_value());

    core::Symbol alpha;
    alpha.set_name("Alpha");
    alpha.set_library_id(library_row->id);
    alpha.set_property("_pin_count", "4");
    REQUIRE(storage::SymbolRepository(session).insert(alpha).has_value());

    core::Symbol power;
    power.set_name("Power");
    power.set_library_id(library_row->id);
    power.set_power(true);
    power.set_property("_pin_count", "1");
    REQUIRE(storage::SymbolRepository(session).insert(power).has_value());

    core::Footprint zfoot;
    zfoot.set_name("ZFoot");
    zfoot.set_property("_pad_count", "2");
    REQUIRE(storage::FootprintRepository(session).insert(zfoot).has_value());

    core::Footprint afoot;
    afoot.set_name("AFoot");
    afoot.set_property("_pad_count", "4");
    REQUIRE(storage::FootprintRepository(session).insert(afoot).has_value());

    auto symbols = storage::SymbolRepository(session).find_for_matching(2);
    REQUIRE(symbols.has_value());
    REQUIRE(symbols->size() == 2);
    CHECK(symbols->at(0).name() == "Alpha");
    CHECK(symbols->at(0).pin_count() == 4);
    CHECK(symbols->at(1).name() == "Power");
    CHECK(symbols->at(1).is_power());

    auto all_symbols = storage::SymbolRepository(session).find_for_matching(0);
    REQUIRE(all_symbols.has_value());
    CHECK(all_symbols->size() == 3);

    auto footprints = storage::FootprintRepository(session).find_for_matching(1);
    REQUIRE(footprints.has_value());
    REQUIRE(footprints->size() == 1);
    CHECK(footprints->at(0).name() == "AFoot");
    CHECK(footprints->at(0).pad_count() == 4);

    auto all_footprints = storage::FootprintRepository(session).find_for_matching(0);
    REQUIRE(all_footprints.has_value());
    CHECK(all_footprints->size() == 2);
}

TEST_CASE("SDKQUERY footprint parser keeps positional pad fields")
{
    // KiCad v6+ writes pad type/shape and at/size/drill as positional atoms.
    // The parser must not lose them when the DOM stores them as key/value pairs.
    constexpr std::string_view text = R"(
(footprint "PADFIELDS"
  (pad "" smd roundrect (at 0 0) (size 1 1))
  (pad "1" smd roundrect (at 1.5 -2) (size 0.5 1.25))
  (pad "2" thru_hole circle (at 0 0) (size 1 1) (drill 0.6))
  (model "part.step" (offset (xyz 1 2 3)))
)
)";
    auto parsed = parser::FootprintParser::parse_buffer(text);
    REQUIRE(parsed.has_value());
    REQUIRE(parsed->pads().size() == 2);
    const auto& first = parsed->pads()[0];
    CHECK(first.number == "1");
    CHECK(first.type == "smd");
    CHECK(first.shape == "roundrect");
    CHECK(first.x == doctest::Approx(1.5));
    CHECK(first.y == doctest::Approx(-2.0));
    CHECK(first.width == doctest::Approx(0.5));
    CHECK(first.height == doctest::Approx(1.25));
    const auto& second = parsed->pads()[1];
    CHECK(second.number == "2");
    CHECK(second.type == "thru_hole");
    CHECK(second.shape == "circle");
    CHECK(second.drill == doctest::Approx(0.6));
}


TEST_CASE("Status count snapshots distinguish failure, zero, and revision changes")
{
    test_support::TempDirectory temp;
    auto opened = storage::Database::open(temp.path() / "status.db");
    REQUIRE(opened.has_value());
    auto& db = **opened;
    api::StatusCountsCache cache;
    using namespace std::chrono_literals;
    const auto first = cache.read(db);
    REQUIRE(first.has_value());
    REQUIRE(*first);
    CHECK((*first)->symbols == 0);
    CHECK((*first)->footprints == 0);

    {
        auto held = db.session();
        auto reader = std::async(std::launch::async, [&] { return cache.read(db, 5ms); });
        REQUIRE(reader.wait_for(1s) == std::future_status::ready);
        const auto result = reader.get();
        REQUIRE(result.has_value());
        CHECK(*result == *first);
    }

    {
        auto session = db.session();
        core::Footprint footprint;
        footprint.set_name("After initial counts");
        REQUIRE(storage::FootprintRepository(session).insert(footprint).has_value());
    }
    // 占用独立 reader 时超过预算应返回 busy（空指针），不伪装为错误
    {
        auto held_reader = storage::DatabaseTestAccess::lock_reader(db);
        auto reader = std::async(std::launch::async, [&] { return cache.read(db, 5ms); });
        REQUIRE(reader.wait_for(1s) == std::future_status::ready);
        const auto result = reader.get();
        REQUIRE(result.has_value());
        CHECK_FALSE(*result);
    }
    // 在实际执行读查询的连接（WAL 独立 reader）上注入 authorizer 拒绝 footprints 读取，核对命中次数
    {
        int denied_hits = 0;
        storage::DatabaseTestAccess::ScopedReadAuthorizer deny(
            db,
            [](void* ctx, int op, const char* table, const char*, const char*, const char*) {
                if (op == SQLITE_READ && table && std::string_view(table) == "footprints")
                {
                    ++(*static_cast<int*>(ctx));
                    return SQLITE_DENY;
                }
                return SQLITE_OK;
            },
            &denied_hits);
        REQUIRE(deny.installed());
        const auto failed = cache.read(db);
        CHECK_FALSE(failed.has_value());
        CHECK(denied_hits > 0);
    }
    const auto fresh = cache.read(db);
    REQUIRE(fresh.has_value());
    REQUIRE(*fresh);
    CHECK((*fresh)->data_revision > (*first)->data_revision);
    CHECK((*fresh)->data_revision == db.data_version());
    CHECK((*fresh)->symbols == 0);
    CHECK((*fresh)->footprints == 1);
}

TEST_CASE("Duplicate scan separates material evidence and verifies complete inherited symbol content")
{
    test_support::TempDirectory temp;
    auto opened = storage::Database::open(temp.path() / "dup.db");
    REQUIRE(opened.has_value());
    auto& db = **opened;
    const auto first = temp.path() / "first.kicad_sym";
    const auto second = temp.path() / "second.kicad_sym";
    const auto third = temp.path() / "third.kicad_sym";
    const std::string header = "(kicad_symbol_lib (version 20231120) ";
    const std::string parent = R"((symbol "Parent" (symbol "Parent_1_1" (rectangle (start 0 0) (end 2 2)))))";
    const std::string changed_parent = R"((symbol "Parent" (symbol "Parent_1_1" (rectangle (start 0 0) (end 3 3)))))";
    const auto fixture = [&](const std::filesystem::path& file, const std::string& base, int tag) {
        std::ofstream(file) << header << base << "\n"
            << "(symbol \"Shared\" (extends \"Parent\") (property \"Kicad_Forge_ID\" \"" << tag << "\")))";
    };
    fixture(first, parent, 1);
    fixture(second, parent, 2);
    fixture(third, changed_parent, 3);

    {
        auto session = db.session();
        storage::ComponentLibraryRepository packages(session);
        for (const std::string id : {"package-a", "package-b"})
        {
            storage::ComponentLibraryRepository::ComponentLibrary pkg;
            pkg.id = id;
            pkg.name = id;
            REQUIRE(packages.insert(pkg).has_value());
        }
        storage::LibraryRepository libraries(session);
        storage::SymbolRepository symbols(session);
        const std::array paths{first, second, third, temp.path() / "missing.kicad_sym"};
        for (int index = 0; index < 4; ++index)
        {
            core::LibraryMeta lib;
            lib.id = "library-" + std::to_string(index);
            lib.name = "Child";
            lib.component_library_id = index == 0 || index == 3 ? "package-a" : "package-b";
            lib.file_path = paths[index];
            REQUIRE(libraries.insert(lib).has_value());
            core::Symbol symbol;
            symbol.set_id("symbol-" + std::to_string(index));
            symbol.set_library_id(lib.id);
            symbol.set_name("Shared");
            symbol.set_mpn("Model-1A");
            if (index < 3) symbol.set_property("manufacturer", index == 2 ? "other" : " Vendor ");
            if (index == 0) symbol.set_property("lcsc_id", " c007 ");
            if (index == 2) symbol.set_property("lcsc_id", "007");
            symbol.set_footprint(index == 2 ? "Pkg:B" : "Pkg:A");
            REQUIRE(symbols.insert(symbol).has_value());
        }
    }

    const auto before = db.data_version();
    auto scan = services::scan_duplicate_symbols(db, {});
    REQUIRE(scan.has_value());
    CHECK(db.data_version() == before);
    CHECK(scan->unchecked_count == 1);
    const auto group = [&](std::string_view evidence) {
        return std::find_if(scan->groups.begin(), scan->groups.end(),
                           [&](const auto& item) { return item.evidence == evidence; });
    };
    const auto material = group("lcsc_id");
    REQUIRE(material != scan->groups.end());
    CHECK(material->members.size() == 2);
    CHECK(material->differences.contains("footprint"));
    const auto maker = group("manufacturer_mpn");
    REQUIRE(maker != scan->groups.end());
    CHECK(maker->members.size() == 2);
    const auto content = group("symbol_content");
    REQUIRE(content != scan->groups.end());
    CHECK(content->members.size() == 2);
    CHECK(services::check_duplicate_scan(db, *scan).has_value());

    auto limited = services::scan_duplicate_symbols(db, {.component_library_id = "package-a"});
    REQUIRE(limited.has_value());
    CHECK(limited->groups.size() == 1);
    CHECK(limited->groups.front().evidence == "unverified");
    CHECK_FALSE(services::scan_duplicate_symbols(db, {}, [] { return true; }).has_value());

    fixture(second, changed_parent, 2);
    CHECK_FALSE(services::check_duplicate_scan(db, *scan).has_value());
    REQUIRE(db.execute("DELETE FROM symbols WHERE id = 'symbol-3'").has_value());
    CHECK_FALSE(services::check_duplicate_scan(db, *limited).has_value());
}


TEST_CASE("Classification projection preserves property decoding without interpreting pins")
{
    test_support::TempDirectory temp;
    auto opened = storage::Database::open(temp.path() / "projection.db");
    REQUIRE(opened.has_value());
    auto& db = **opened;
    auto session = db.session();
    core::LibraryMeta lib;
    lib.id = "library";
    lib.name = "Projection";
    REQUIRE(storage::LibraryRepository(session).insert(lib).has_value());
    storage::SymbolRepository repo(session);
    core::Symbol symbol;
    symbol.set_id("projected");
    symbol.set_name("Sample");
    symbol.set_library_id(lib.id);
    REQUIRE(repo.insert(symbol).has_value());
    sqlite3_stmt* statement{};
    REQUIRE(sqlite3_prepare_v2(session.handle(),
        "UPDATE symbols SET properties_json = ? WHERE id = 'projected'",
        -1, &statement, nullptr) == SQLITE_OK);
    const std::unique_ptr<sqlite3_stmt, decltype(&sqlite3_finalize)> update(statement, sqlite3_finalize);
    for (auto serialized : {"{}", "{", R"({"reference":"","keywords":17})",
             R"({"reference":"first","reference":"R\u0000Z","keywords":{"a":2},"_pins_json":"[not pins"})"})
    {
        CAPTURE(serialized);
        REQUIRE(sqlite3_bind_text(statement, 1, serialized, -1, SQLITE_TRANSIENT) == SQLITE_OK);
        REQUIRE(sqlite3_step(statement) == SQLITE_DONE);
        REQUIRE(sqlite3_reset(statement) == SQLITE_OK);
        const auto full = repo.find_by_id(symbol.id());
        const auto light = repo.classification_row(symbol.id());
        REQUIRE(full.has_value());
        REQUIRE(light.has_value());
        const auto old_sample = classifier::MatchSample::from_symbol(*full);
        const auto new_sample = classifier::MatchSample::from_symbol(light->symbol);
        CHECK(new_sample.reference == old_sample.reference);
        CHECK(new_sample.keywords == old_sample.keywords);
        CHECK_FALSE(light->symbol.property("_pins_json"));
    }
}

TEST_CASE("Correspondence check and symbol page issues exempt power/non-PCB symbols and unify issue codes")
{
    test_support::TempDirectory temp;
    auto opened = storage::Database::open(temp.path() / "check-exempt.db");
    REQUIRE(opened.has_value());
    auto& db = **opened;

    const auto fp_dir = temp.path() / "Pkg.pretty";
    std::filesystem::create_directories(fp_dir);
    const auto fp_file = fp_dir / "R_0603.kicad_mod";
    std::ofstream(fp_file) << "(footprint \"R_0603\")\n";
    const auto orphan_fp_file = fp_dir / "Orphan_FP.kicad_mod";
    std::ofstream(orphan_fp_file) << "(footprint \"Orphan_FP\")\n";

    {
        auto session = db.session();
        storage::ComponentLibraryRepository packages(session);
        storage::ComponentLibraryRepository::ComponentLibrary pkg_a;
        pkg_a.id = "pkg-a";
        pkg_a.name = "Package A";
        REQUIRE(packages.insert(pkg_a).has_value());

        storage::ComponentLibraryRepository::ComponentLibrary pkg_b;
        pkg_b.id = "pkg-b";
        pkg_b.name = "Package B";
        REQUIRE(packages.insert(pkg_b).has_value());

        storage::LibraryRepository libs(session);
        core::LibraryMeta lib_a;
        lib_a.id = "lib-a";
        lib_a.name = "PowerAndParts";
        lib_a.component_library_id = "pkg-a";
        REQUIRE(libs.insert(lib_a).has_value());

        core::LibraryMeta lib_b;
        lib_b.id = "lib-b";
        lib_b.name = "OtherLib";
        lib_b.component_library_id = "pkg-b";
        REQUIRE(libs.insert(lib_b).has_value());

        storage::FootprintRepository fps(session);
        core::Footprint fp;
        fp.set_id("fp-r0603");
        fp.set_name("R_0603");
        fp.set_footprint_lib_name("Pkg");
        fp.set_library_path(fp_file.string());
        REQUIRE(fps.insert(fp).has_value());

        core::Footprint orphan_fp;
        orphan_fp.set_id("fp-orphan");
        orphan_fp.set_name("Orphan_FP");
        orphan_fp.set_footprint_lib_name("Pkg");
        orphan_fp.set_library_path(orphan_fp_file.string());
        REQUIRE(fps.insert(orphan_fp).has_value());

        storage::SymbolRepository symbols(session);
        // 1. Legacy power symbol: is_power=false in DB, only reference_prefix=#PWR
        core::Symbol legacy_pwr;
        legacy_pwr.set_id("sym-pwr-ref");
        legacy_pwr.set_library_id("lib-a");
        legacy_pwr.set_name("GND");
        legacy_pwr.set_power(false);
        legacy_pwr.set_reference_prefix("#PWR");
        REQUIRE(symbols.insert(legacy_pwr).has_value());

        // 2. PowerSymbol component_type
        core::Symbol pwr_type;
        pwr_type.set_id("sym-pwr-type");
        pwr_type.set_library_id("lib-a");
        pwr_type.set_name("+3V3");
        pwr_type.set_power(false);
        pwr_type.component_type_id = "PowerSymbol";
        REQUIRE(symbols.insert(pwr_type).has_value());

        // 3. Non-PCB symbol with _on_board=no and empty footprint
        core::Symbol non_pcb;
        non_pcb.set_id("sym-non-pcb");
        non_pcb.set_library_id("lib-a");
        non_pcb.set_name("LogoGraphic");
        non_pcb.set_property("_on_board", "no");
        REQUIRE(symbols.insert(non_pcb).has_value());

        // 4. Normal symbol with no footprint assigned -> footprint_unassigned
        core::Symbol missing_fp;
        missing_fp.set_id("sym-no-fp");
        missing_fp.set_library_id("lib-a");
        missing_fp.set_name("R_NoFP");
        missing_fp.set_reference_prefix("R");
        REQUIRE(symbols.insert(missing_fp).has_value());

        // 5. Normal symbol with available footprint but no 3D model -> model_unassigned
        core::Symbol missing_model;
        missing_model.set_id("sym-no-model");
        missing_model.set_library_id("lib-a");
        missing_model.set_name("R_NoModel");
        missing_model.set_reference_prefix("R");
        missing_model.set_footprint("Pkg:R_0603");
        REQUIRE(symbols.insert(missing_model).has_value());

        // 6. Normal symbol in pkg-b with broken footprint ref -> footprint_not_found
        core::Symbol bad_fp;
        bad_fp.set_id("sym-bad-fp");
        bad_fp.set_library_id("lib-b");
        bad_fp.set_name("U_BadFP");
        bad_fp.set_footprint("Pkg:Missing_SOIC");
        REQUIRE(symbols.insert(bad_fp).has_value());
    }

    // Default check_all: excludes all 3 exempt symbols and excludes orphan footprints.
    services::CorrespondenceService svc(&db);
    auto all_issues = svc.check_all();
    REQUIRE(all_issues.has_value());
    REQUIRE(all_issues->size() == 3);
    for (const auto& issue : *all_issues)
    {
        CHECK(issue.entity_kind == "symbol");
        CHECK(issue.entity_id != "sym-pwr-ref");
        CHECK(issue.entity_id != "sym-pwr-type");
        CHECK(issue.entity_id != "sym-non-pcb");
        CHECK_FALSE(issue.library_id.empty());
        CHECK_FALSE(issue.library_name.empty());
        CHECK_FALSE(issue.component_library_id.empty());
    }

    // Scoped check_all for pkg-a returns only the 2 issues in pkg-a.
    auto scoped_issues = svc.check_all({.component_library_id = "pkg-a"});
    REQUIRE(scoped_issues.has_value());
    REQUIRE(scoped_issues->size() == 2);
    CHECK((*scoped_issues)[0].component_library_id == "pkg-a");
    CHECK((*scoped_issues)[1].component_library_id == "pkg-a");
    std::vector<std::string> codes;
    for (const auto& issue : *scoped_issues) codes.push_back(issue.issue_code);
    std::sort(codes.begin(), codes.end());
    CHECK(codes == std::vector<std::string>{"footprint_unassigned", "model_unassigned"});

    // Opt-in include_orphans appends Orphan_FP.
    auto with_orphans = svc.check_all({.component_library_id = "pkg-a", .include_orphans = true});
    REQUIRE(with_orphans.has_value());
    CHECK(with_orphans->size() == 3);
    CHECK(std::any_of(with_orphans->begin(), with_orphans->end(), [](const auto& item) {
        return item.entity_kind == "footprint" && item.issue_code == "orphan_footprint" &&
               item.entity_id == "fp-orphan";
    }));

    // SymbolPageReader issue_only matches the exact same non-exempt symbols and exposes footprint_exempt.
    api::SymbolPageReader reader(db);
    api::SymbolPageRequest issue_req;
    issue_req.filter.component_library_id = "pkg-a";
    issue_req.issue_only = true;
    auto issue_page = reader.read(issue_req);
    REQUIRE(issue_page.has_value());
    CHECK(issue_page->at("total") == 2);

    api::SymbolPageRequest all_req;
    all_req.filter.component_library_id = "pkg-a";
    auto all_page = reader.read(all_req);
    REQUIRE(all_page.has_value());
    REQUIRE(all_page->at("items").size() == 5);
    int exempt_count = 0;
    for (const auto& item : all_page->at("items"))
        if (item.at("footprint_exempt").get<bool>()) ++exempt_count;
    CHECK(exempt_count == 3);
}

TEST_CASE("SymbolPageReader supports multi-dimensional issue_type filtering, sorting, locate, and verify")
{
    test_support::TempDirectory temp;
    auto opened = storage::Database::open(temp.path() / "filter-sort.db");
    REQUIRE(opened.has_value());
    auto& db = **opened;

    const auto fp_dir = temp.path() / "Pkg.pretty";
    std::filesystem::create_directories(fp_dir);
    const auto fp_file = fp_dir / "FP_OK.kicad_mod";
    std::ofstream(fp_file) << "(footprint \"FP_OK\")\n";
    const auto model_file = temp.path() / "FP_OK.step";
    std::ofstream(model_file) << "ISO-10303-21;\n";

    {
        auto session = db.session();
        storage::LibraryRepository libs(session);
        core::LibraryMeta lib;
        lib.id = "lib-1";
        lib.name = "Main";
        REQUIRE(libs.insert(lib).has_value());

        storage::FootprintRepository fps(session);
        core::Footprint fp_ok;
        fp_ok.set_id("fp-ok");
        fp_ok.set_name("FP_OK");
        fp_ok.set_footprint_lib_name("Pkg");
        fp_ok.set_library_path(fp_file.string());
        REQUIRE(fps.insert(fp_ok).has_value());

        core::Footprint fp_nomodel;
        fp_nomodel.set_id("fp-nomodel");
        fp_nomodel.set_name("FP_NoModel");
        fp_nomodel.set_footprint_lib_name("Pkg");
        fp_nomodel.set_library_path(fp_file.string());
        REQUIRE(fps.insert(fp_nomodel).has_value());

        storage::Model3DRepository models(session);
        core::Model3D model;
        model.set_id("m-1");
        model.set_file_path(model_file);
        REQUIRE(models.insert(model).has_value());

        storage::RelationshipRepository rels(session);
        REQUIRE(rels.link_footprint_to_model("fp-ok", "m-1").has_value());

        storage::SymbolRepository symbols(session);
        auto add_sym = [&](std::string id, std::string name, int pins, std::string type_id,
                           std::string fp, std::string mpn) {
            core::Symbol s;
            s.set_id(std::move(id));
            s.set_library_id("lib-1");
            s.set_name(std::move(name));
            s.set_property("_pin_count", std::to_string(pins));
            s.component_type_id = std::move(type_id);
            s.set_footprint(std::move(fp));
            s.set_mpn(std::move(mpn));
            REQUIRE(symbols.insert(s).has_value());
        };
        add_sym("s-ok", "Alpha_OK", 2, "Resistor", "Pkg:FP_OK", "MPN-100");
        add_sym("s-nomodel", "Beta_NoModel", 8, "IC", "Pkg:FP_NoModel", "MPN-300");
        add_sym("s-nofp", "Gamma_NoFP", 4, "Capacitor", "", "MPN-200");
        add_sym("s-badfp", "Delta_BadFP", 16, "IC", "Pkg:Missing", "MPN-050");
    }

    api::SymbolPageReader reader(db);

    // 1. Sort by pins DESC + locate_summary accuracy
    api::SymbolPageRequest pins_desc;
    pins_desc.filter.sort_by = "pins";
    pins_desc.filter.sort_desc = true;
    pins_desc.limit = 2;
    pins_desc.locate_id = "s-nofp";
    auto p1 = reader.read(pins_desc);
    REQUIRE(p1.has_value());
    CHECK(p1->at("located_index") == 2);
    CHECK(p1->at("offset") == 2);
    REQUIRE(p1->at("items").size() == 2);
    CHECK(p1->at("items")[0]["id"] == "s-nofp");
    CHECK(p1->at("items")[1]["id"] == "s-ok");

    // 2. Sort by status ASC: error (s-badfp) < warning (s-nomodel, s-nofp) < ok (s-ok)
    api::SymbolPageRequest status_asc;
    status_asc.filter.sort_by = "status";
    status_asc.filter.sort_desc = false;
    auto p_status = reader.read(status_asc);
    REQUIRE(p_status.has_value());
    REQUIRE(p_status->at("items").size() == 4);
    CHECK(p_status->at("items")[0]["id"] == "s-badfp");
    CHECK(p_status->at("items")[3]["id"] == "s-ok");
    CHECK(p_status->contains("result_signature"));

    // 3. Specific issue_type filters
    auto read_ids = [&](const std::string& issue_type) {
        api::SymbolPageRequest req;
        req.issue_type = issue_type;
        req.ids_only = true;
        auto res = reader.read(req);
        REQUIRE(res.has_value());
        return res->at("ids").get<std::vector<std::string>>();
    };
    CHECK(read_ids("ok") == std::vector<std::string>{"s-ok"});
    CHECK(read_ids("footprint_not_found") == std::vector<std::string>{"s-badfp"});
    CHECK(read_ids("footprint_unassigned") == std::vector<std::string>{"s-nofp"});
    CHECK(read_ids("model_unassigned") == std::vector<std::string>{"s-nomodel"});
    CHECK(read_ids("footprint_any").size() == 2);
    CHECK(read_ids("any").size() == 3);

    // 4. verify-selection respects issue_type and sort_by/sort_dir
    auto parsed_verify = api::parse_verify_symbol_selection({
        {"query", {{"q", ""}, {"library", ""}, {"component_library_id", ""}, {"type_id", ""},
                   {"issue_only", false}, {"issue_type", "any"}, {"sort_by", "pins"}, {"sort_dir", "desc"}}},
        {"ids", {"s-ok", "s-badfp", "s-nofp"}},
        {"anchor_id", "s-nofp"},
    });
    REQUIRE(parsed_verify.has_value());
    auto verified = reader.verify(*parsed_verify);
    REQUIRE(verified.has_value());
    CHECK(verified->at("matched_ids") == nlohmann::json::array({"s-badfp", "s-nofp"}));
    CHECK(verified->at("anchor_index") == 2);

    // 5. Reject invalid parameters
    CHECK_FALSE(api::parse_verify_symbol_selection({
        {"query", {{"issue_type", "bogus"}}},
        {"ids", {"s-ok"}},
    }).has_value());
    CHECK_FALSE(api::parse_verify_symbol_selection({
        {"query", {{"sort_by", "drop_table"}}},
        {"ids", {"s-ok"}},
    }).has_value());
    CHECK_FALSE(api::parse_verify_symbol_selection({
        {"query", {{"sort_dir", "sideways"}}},
        {"ids", {"s-ok"}},
    }).has_value());
}

TEST_CASE("FootprintMatchingStore seeds, validates CAS revisions, degrades cleanly on bad JSON, and evaluates rule engine")
{
    test_support::TempDirectory temp;
    const auto user_cfg = temp.path() / "config" / "footprint_matching.json";
    const auto seed_cfg = std::filesystem::path(KFORGE_TEST_PROJECT_ROOT) / "config" / "footprint_matching.json";
    REQUIRE(std::filesystem::exists(seed_cfg));

    correspondence::FootprintMatchingStore store;
    REQUIRE(store.load(user_cfg.string(), seed_cfg.string()).has_value());
    CHECK(std::filesystem::exists(user_cfg));
    CHECK(store.status().healthy);
    CHECK(store.status().revision == 0);
    auto snap0 = store.acquire_snapshot();
    REQUIRE(snap0.has_value());
    CHECK_FALSE((*snap0)->config().rules.empty());
    CHECK_FALSE((*snap0)->config().package_aliases.empty());

    // CAS save increments revision; stale expected_revision fails
    auto modified = (*snap0)->config();
    modified.exceptions.push_back({
        .id = "exc-lm358",
        .enabled = true,
        .field = "name",
        .key = "LM358_Custom",
        .pin_count = 8,
        .target_footprint = "Package_SO:SOIC-8_3.9x4.9mm_P1.27mm",
    });
    auto rev1 = store.save(user_cfg.string(), modified, 0);
    REQUIRE(rev1.has_value());
    CHECK(*rev1 == 1);
    CHECK_FALSE(store.save(user_cfg.string(), modified, 0).has_value());

    // Bad JSON reload preserves previous snapshot while marking unhealthy + load_error
    {
        std::ofstream bad(user_cfg);
        bad << "{not valid json";
    }
    CHECK_FALSE(store.reload(user_cfg.string(), seed_cfg.string()).has_value());
    CHECK_FALSE(store.status().healthy);
    CHECK_FALSE(store.status().load_error.empty());
    CHECK(store.current_snapshot() != nullptr);

    // Restore valid JSON & reload
    {
        std::ofstream restored(user_cfg);
        restored << correspondence::serialize_footprint_matching_json(modified).dump(2);
    }
    REQUIRE(store.reload(user_cfg.string(), seed_cfg.string()).has_value());
    CHECK(store.status().healthy);

    // Build test DB with footprints (valid + stale) and symbols (ki_fp_filters, rule, EP pad, power, already assigned)
    auto opened = storage::Database::open(temp.path() / "fp-match.db");
    REQUIRE(opened.has_value());
    auto& db = **opened;

    const auto res_dir = temp.path() / "Resistor_SMD.pretty";
    const auto so_dir = temp.path() / "Package_SO.pretty";
    const auto qfn_dir = temp.path() / "Package_DFN_QFN.pretty";
    std::filesystem::create_directories(res_dir);
    std::filesystem::create_directories(so_dir);
    std::filesystem::create_directories(qfn_dir);
    const auto r0603_file = res_dir / "R_0603_1608Metric.kicad_mod";
    const auto soic8_file = so_dir / "SOIC-8_3.9x4.9mm_P1.27mm.kicad_mod";
    const auto qfn16_ep_file = qfn_dir / "QFN-16-1EP_3x3mm_P0.5mm.kicad_mod";
    std::ofstream(r0603_file) << "(footprint \"R_0603_1608Metric\")\n";
    std::ofstream(soic8_file) << "(footprint \"SOIC-8_3.9x4.9mm_P1.27mm\")\n";
    std::ofstream(qfn16_ep_file) << "(footprint \"QFN-16-1EP_3x3mm_P0.5mm\")\n";

    {
        auto session = db.session();
        storage::LibraryRepository libs(session);
        core::LibraryMeta lib;
        lib.id = "lib-m";
        lib.name = "MatchLib";
        REQUIRE(libs.insert(lib).has_value());

        storage::FootprintRepository fps(session);
        auto add_fp = [&](std::string id, std::string name, std::string lib_name,
                          const std::filesystem::path& path, int pads) {
            core::Footprint fp;
            fp.set_id(std::move(id));
            fp.set_name(std::move(name));
            fp.set_footprint_lib_name(std::move(lib_name));
            fp.set_library_path(path.string());
            fp.set_property("_pad_count", std::to_string(pads));
            REQUIRE(fps.insert(fp).has_value());
        };
        add_fp("fp-r0603", "R_0603_1608Metric", "Resistor_SMD", r0603_file, 2);
        add_fp("fp-soic8", "SOIC-8_3.9x4.9mm_P1.27mm", "Package_SO", soic8_file, 8);
        add_fp("fp-qfn16-ep", "QFN-16-1EP_3x3mm_P0.5mm", "Package_DFN_QFN", qfn16_ep_file, 17);
        add_fp("fp-stale", "SOIC-8_Stale", "Package_SO", so_dir / "Missing.kicad_mod", 8);

        storage::SymbolRepository syms(session);
        // 1. Resistor matched by rule + pin count
        core::Symbol r_sym;
        r_sym.set_id("sym-r0603");
        r_sym.set_library_id("lib-m");
        r_sym.set_name("R_0603");
        r_sym.component_type_id = "Resistor";
        r_sym.set_property("_pin_count", "2");
        REQUIRE(syms.insert(r_sym).has_value());

        // 2. QFN-16 matched via ki_fp_filters + EP pad delta (16 pins -> 17 pads)
        core::Symbol qfn_sym;
        qfn_sym.set_id("sym-qfn16");
        qfn_sym.set_library_id("lib-m");
        qfn_sym.set_name("Sensor_QFN16");
        qfn_sym.component_type_id = "IC";
        qfn_sym.set_property("_pin_count", "16");
        qfn_sym.set_property("ki_fp_filters", "QFN*16*3x3*");
        REQUIRE(syms.insert(qfn_sym).has_value());

        // 3. Exception match
        core::Symbol exc_sym;
        exc_sym.set_id("sym-exc");
        exc_sym.set_library_id("lib-m");
        exc_sym.set_name("LM358_Custom");
        exc_sym.set_property("_pin_count", "8");
        REQUIRE(syms.insert(exc_sym).has_value());

        // 4. Power symbol must be skipped
        core::Symbol pwr_sym;
        pwr_sym.set_id("sym-pwr");
        pwr_sym.set_library_id("lib-m");
        pwr_sym.set_name("GND");
        pwr_sym.set_power(true);
        REQUIRE(syms.insert(pwr_sym).has_value());

        // 5. Already available footprint must be skipped in batch automatch
        core::Symbol ok_sym;
        ok_sym.set_id("sym-ok");
        ok_sym.set_library_id("lib-m");
        ok_sym.set_name("R_0603_Bound");
        ok_sym.component_type_id = "Resistor";
        ok_sym.set_property("_pin_count", "2");
        ok_sym.set_footprint("Resistor_SMD:R_0603_1608Metric");
        REQUIRE(syms.insert(ok_sym).has_value());
    }

    auto active_snap = store.acquire_snapshot();
    REQUIRE(active_snap.has_value());
    services::CorrespondenceService svc(&db);
    auto suggestions = svc.suggest_matches({}, active_snap->get());
    REQUIRE(suggestions.has_value());
    REQUIRE(suggestions->size() == 3);

    auto find_for = [&](std::string_view sym_id) -> const correspondence::MatchSuggestion* {
        for (const auto& m : *suggestions)
            if (m.symbol_id == sym_id) return &m;
        return nullptr;
    };

    const auto* m_exc = find_for("sym-exc");
    REQUIRE(m_exc != nullptr);
    CHECK(m_exc->footprint_id == "fp-soic8");
    CHECK(m_exc->matched_rule_id == "exc-lm358");
    CHECK(m_exc->footprint_status == "available");

    const auto* m_r = find_for("sym-r0603");
    REQUIRE(m_r != nullptr);
    CHECK(m_r->footprint_id == "fp-r0603");
    CHECK(m_r->footprint_ref == "Resistor_SMD:R_0603_1608Metric");

    const auto* m_qfn = find_for("sym-qfn16");
    REQUIRE(m_qfn != nullptr);
    CHECK(m_qfn->footprint_id == "fp-qfn16-ep");
    CHECK(std::find(m_qfn->reasons.begin(), m_qfn->reasons.end(), "ki_fp_filter") != m_qfn->reasons.end());
    CHECK(std::find(m_qfn->reasons.begin(), m_qfn->reasons.end(), "pin_count_ep") != m_qfn->reasons.end());

    // API preview helper for an ad-hoc sample
    api::FootprintMatchingContext ctx{db, store, user_cfg.string(), seed_cfg.string()};
    auto [preview_status, preview_body] = api::footprint_matching_preview(ctx, {
        {"sample", {{"name", "R_0603"}, {"component_type", "Resistor"}, {"pin_count", 2}}},
        {"limit", 5},
    });
    CHECK(preview_status == 200);
    CHECK(preview_body.at("ok") == true);
    REQUIRE_FALSE(preview_body.at("matches").empty());
    CHECK(preview_body.at("matches")[0].at("footprint_id") == "fp-r0603");
}

TEST_CASE("SymbolBindingManager filters footprints by library, pad count, workspace and models by format")
{
    test_support::TempDirectory temp;
    auto opened = storage::Database::open(temp.path() / "binding-search.db");
    REQUIRE(opened.has_value());
    auto& db = **opened;

    const auto pkg_a_fp = temp.path() / "pkg_a" / "footprints";
    const auto pkg_b_fp = temp.path() / "pkg_b" / "footprints";
    const auto pkg_a_3d = temp.path() / "pkg_a" / "models";
    std::filesystem::create_directories(pkg_a_fp / "Resistor_SMD.pretty");
    std::filesystem::create_directories(pkg_a_fp / "Package_SO.pretty");
    std::filesystem::create_directories(pkg_b_fp / "Package_QFN.pretty");
    std::filesystem::create_directories(pkg_a_3d);

    const auto r_file = pkg_a_fp / "Resistor_SMD.pretty" / "R_0603.kicad_mod";
    const auto so_file = pkg_a_fp / "Package_SO.pretty" / "SOIC-8.kicad_mod";
    const auto qfn_file = pkg_b_fp / "Package_QFN.pretty" / "QFN-16.kicad_mod";
    const auto step_file = pkg_a_3d / "R_0603.step";
    const auto wrl_file = pkg_a_3d / "R_0603.wrl";
    std::ofstream(r_file) << "(footprint \"R_0603\")\n";
    std::ofstream(so_file) << "(footprint \"SOIC-8\")\n";
    std::ofstream(qfn_file) << "(footprint \"QFN-16\")\n";
    std::ofstream(step_file) << "STEP\n";
    std::ofstream(wrl_file) << "#VRML\n";

    {
        auto session = db.session();
        storage::ComponentLibraryRepository pkgs(session);
        storage::ComponentLibraryRepository::ComponentLibrary a;
        a.id = "pkg-a";
        a.name = "PkgA";
        a.footprint_path = pkg_a_fp.string();
        a.model_3d_path = pkg_a_3d.string();
        REQUIRE(pkgs.insert(a).has_value());

        storage::ComponentLibraryRepository::ComponentLibrary b;
        b.id = "pkg-b";
        b.name = "PkgB";
        b.footprint_path = pkg_b_fp.string();
        REQUIRE(pkgs.insert(b).has_value());

        storage::FootprintRepository fps(session);
        auto add_fp = [&](std::string id, std::string name, std::string lib_name,
                          const std::filesystem::path& file, int pads) {
            core::Footprint fp;
            fp.set_id(std::move(id));
            fp.set_name(std::move(name));
            fp.set_footprint_lib_name(std::move(lib_name));
            fp.set_library_path(file.string());
            fp.set_property("_pad_count", std::to_string(pads));
            REQUIRE(fps.insert(fp).has_value());
        };
        add_fp("fp-r", "R_0603", "Resistor_SMD", r_file, 2);
        add_fp("fp-so", "SOIC-8", "Package_SO", so_file, 8);
        add_fp("fp-qfn", "QFN-16", "Package_QFN", qfn_file, 17);

        storage::Model3DRepository models(session);
        core::Model3D m_step;
        m_step.set_id("m-step");
        m_step.set_file_path(step_file);
        m_step.set_format("step");
        REQUIRE(models.insert(m_step).has_value());

        core::Model3D m_wrl;
        m_wrl.set_id("m-wrl");
        m_wrl.set_file_path(wrl_file);
        m_wrl.set_format("wrl");
        REQUIRE(models.insert(m_wrl).has_value());
    }

    services::SymbolBindingManager mgr(db);

    auto all_libs = mgr.list_footprint_libraries();
    REQUIRE(all_libs.has_value());
    CHECK(*all_libs == std::vector<std::string>{"Package_QFN", "Package_SO", "Resistor_SMD"});

    auto pkg_a_libs = mgr.list_footprint_libraries("pkg-a");
    REQUIRE(pkg_a_libs.has_value());
    CHECK(*pkg_a_libs == std::vector<std::string>{"Package_SO", "Resistor_SMD"});

    auto by_lib = mgr.search_footprints({.limit = 10, .library = "Package_SO"});
    REQUIRE(by_lib.has_value());
    REQUIRE(by_lib->size() == 1);
    CHECK((*by_lib)[0].id == "fp-so");

    auto by_pads = mgr.search_footprints({.limit = 10, .pad_count = 16, .pad_tolerance = 1});
    REQUIRE(by_pads.has_value());
    REQUIRE(by_pads->size() == 1);
    CHECK((*by_pads)[0].id == "fp-qfn");

    auto by_pkg = mgr.search_footprints({.limit = 10, .component_library_id = "pkg-a"});
    REQUIRE(by_pkg.has_value());
    CHECK(by_pkg->size() == 2);

    auto step_only = mgr.search_models({.limit = 10, .format = "step", .component_library_id = "pkg-a"});
    REQUIRE(step_only.has_value());
    REQUIRE(step_only->size() == 1);
    CHECK((*step_only)[0].id == "m-step");

    auto wrl_only = mgr.search_models({.limit = 10, .format = "wrl"});
    REQUIRE(wrl_only.has_value());
    REQUIRE(wrl_only->size() == 1);
    CHECK((*wrl_only)[0].id == "m-wrl");
}

TEST_CASE("HTTP /api/symbols?format=page rejects invalid issue_type with 400 and accepts valid filters")
{
    test_support::TempDirectory temp;
    auto opened = storage::Database::open(temp.path() / "symbol-page-http.db");
    REQUIRE(opened.has_value());
    auto& db = **opened;

    httplib::Server server;
    api::register_symbol_routes(server, db);
    const int port = server.bind_to_any_port("127.0.0.1");
    REQUIRE(port > 0);
    std::thread worker([&] { server.listen_after_bind(); });
    server.wait_until_ready();
    struct Stop
    {
        httplib::Server& s;
        std::thread& t;
        ~Stop()
        {
            s.stop();
            if (t.joinable()) t.join();
        }
    } stop{server, worker};

    httplib::Client client("127.0.0.1", port);
    client.set_connection_timeout(5);
    client.set_read_timeout(10);

    for (const char* invalid : {"invalid_xyz", "orphan_footprint", "orphan_model"})
    {
        const auto res = client.Get(std::string("/api/symbols?format=page&issue_type=") + invalid);
        REQUIRE(res);
        CHECK(res->status == 400);
        const auto body = nlohmann::json::parse(res->body);
        CHECK(body.contains("error"));
    }

    for (const char* valid : {"", "ok", "any", "footprint_any", "model_any", "footprint_check_failed", "model_check_failed"})
    {
        const auto res = client.Get(std::string("/api/symbols?format=page&issue_type=") + valid);
        REQUIRE(res);
        CHECK(res->status == 200);
        const auto body = nlohmann::json::parse(res->body);
        CHECK(body.contains("items"));
    }
}

TEST_CASE("SDKQUERY type_id=Unknown matches NULL, empty, and Unknown across sublibraries while keeping other types exact")
{
    using nlohmann::json;
    test_support::TempDirectory temp;
    auto opened = storage::Database::open(temp.path() / "unclassified-query.db");
    REQUIRE(opened.has_value());
    auto& db = **opened;

    {
        auto session = db.session();
        storage::ComponentLibraryRepository::ComponentLibrary pkg;
        pkg.id = "pkg-unclassified";
        pkg.name = "Unclassified Pkg";
        REQUIRE(storage::ComponentLibraryRepository(session).insert(pkg).has_value());

        storage::LibraryRepository libraries(session);
        core::LibraryMeta lib_a, lib_b;
        lib_a.id = "lib-u-a";
        lib_a.name = "SubA";
        lib_a.component_library_id = pkg.id;
        lib_b.id = "lib-u-b";
        lib_b.name = "SubB";
        lib_b.component_library_id = pkg.id;
        REQUIRE(libraries.insert(lib_a).has_value());
        REQUIRE(libraries.insert(lib_b).has_value());
    }

    // Insert 3 unclassified rows (NULL, "", "Unknown") across two sublibraries with same-named symbols,
    // plus one normal built-in type ("Resistor") and one unregistered legacy ID ("legacy:custom").
    REQUIRE(db.execute(
        "INSERT INTO symbols(id, library_id, name, lib_id, component_type) VALUES "
        "('u-null',    'lib-u-a', 'SamePart', 'lib-u-a:SamePart', NULL),"
        "('u-empty',   'lib-u-b', 'SamePart', 'lib-u-b:SamePart', ''),"
        "('u-unknown', 'lib-u-b', 'ZUnknown', 'lib-u-b:ZUnknown', 'Unknown'),"
        "('k-res',     'lib-u-a', 'R1',       'lib-u-a:R1',       'Resistor'),"
        "('k-legacy',  'lib-u-a', 'OldPart',  'lib-u-a:OldPart',  'legacy:custom')"
    ).has_value());

    api::SymbolPageReader pages(db);
    api::SymbolPageRequest req;
    req.filter = {.component_library_id = "pkg-unclassified", .type_id = "Unknown"};
    req.limit = 10;
    req.include_facets = true;

    auto page = pages.read(req);
    REQUIRE(page.has_value());
    CHECK(page->at("total") == 3);
    REQUIRE(page->at("items").size() == 3);
    std::vector<std::string> item_ids;
    for (const auto& item : page->at("items"))
        item_ids.push_back(item.at("id").get<std::string>());
    CHECK(item_ids == std::vector<std::string>{"u-empty", "u-null", "u-unknown"});

    // Facets preserve raw grouping (merging NULL + "" into "", separate from "Unknown").
    CHECK(page->at("facets").at("workspace_total") == 5);
    CHECK(page->at("facets").at("workspace_type_counts") == json::array({
        {{"type_id", ""}, {"count", 2}},
        {{"type_id", "Resistor"}, {"count", 1}},
        {{"type_id", "Unknown"}, {"count", 1}},
        {{"type_id", "legacy:custom"}, {"count", 1}},
    }));

    // fields=ids & locate_id with type_id=Unknown
    api::SymbolPageRequest id_req = req;
    id_req.ids_only = true;
    id_req.limit = 2;
    id_req.locate_id = "u-unknown";
    auto located = pages.read(id_req);
    REQUIRE(located.has_value());
    CHECK(located->at("total") == 3);
    CHECK(located->at("located_index") == 2);
    CHECK(located->at("offset") == 2);
    CHECK(located->at("ids") == json::array({"u-unknown"}));

    // verify-selection with type_id=Unknown matches all 3 unclassified rows only
    auto verified = pages.verify({
        .filter = req.filter,
        .ids = {"u-null", "u-empty", "u-unknown", "k-res", "k-legacy"},
        .anchor_id = "u-null",
    });
    REQUIRE(verified.has_value());
    CHECK(verified->at("matched_ids") == json::array({"u-empty", "u-null", "u-unknown"}));
    CHECK(verified->at("anchor_index") == 1);

    // Other types remain exact match
    api::SymbolPageRequest legacy_req;
    legacy_req.filter = {.component_library_id = "pkg-unclassified", .type_id = "legacy:custom"};
    auto legacy_page = pages.read(legacy_req);
    REQUIRE(legacy_page.has_value());
    CHECK(legacy_page->at("total") == 1);
    CHECK(legacy_page->at("items")[0].at("id") == "k-legacy");

    api::SymbolPageRequest res_req;
    res_req.filter = {.component_library_id = "pkg-unclassified", .type_id = "Resistor"};
    auto res_page = pages.read(res_req);
    REQUIRE(res_page.has_value());
    CHECK(res_page->at("total") == 1);
    CHECK(res_page->at("items")[0].at("id") == "k-res");
}

// ============================================================
// Phase 1 Acceptance: R1, R8, R14 — 单次发布版本协议、事务边界与失败收尾
// ============================================================
TEST_CASE("PHASE1 R1/R8/R14 single-publish revision covers noop, revert, file-only, default lib, library delete, and failure injections")
{
    test_support::TempDirectory temp;
    const auto db_path = temp.path() / "phase1_tx.db";
    auto opened = storage::Database::open(db_path, std::string(""));
    REQUIRE(opened.has_value());
    auto& db = **opened;

    auto read_main_rev = [&]() -> int64_t
    {
        auto session = db.session();
        auto rev = session.current_revision();
        REQUIRE(rev.has_value());
        return *rev;
    };
    auto check_integrity = [&]()
    {
        auto session = db.session();
        sqlite3_stmt* stmt = nullptr;
        REQUIRE(sqlite3_prepare_v2(session.handle(), "PRAGMA integrity_check", -1, &stmt, nullptr) == SQLITE_OK);
        REQUIRE(sqlite3_step(stmt) == SQLITE_ROW);
        CHECK(std::string(reinterpret_cast<const char*>(sqlite3_column_text(stmt, 0))) == "ok");
        sqlite3_finalize(stmt);

        stmt = nullptr;
        REQUIRE(sqlite3_prepare_v2(session.handle(), "PRAGMA foreign_key_check", -1, &stmt, nullptr) == SQLITE_OK);
        CHECK(sqlite3_step(stmt) == SQLITE_DONE);
        sqlite3_finalize(stmt);
    };

    std::vector<int64_t> observed;
    db.set_data_observer([&](int64_t rev) { observed.push_back(rev); });

    CHECK(db.data_version() == 0);
    CHECK(read_main_rev() == 0);

    // 1. 默认库补建：单条 SymbolRepository::insert(library_id="default") 显式提交，只增版一次
    {
        auto session = db.session();
        core::Symbol sym;
        sym.set_id("sym-def-1");
        sym.set_library_id("default");
        sym.set_name("R_Default");
        sym.set_lib_id("default:R_Default");
        REQUIRE(storage::SymbolRepository(session).insert(sym).has_value());
    }
    CHECK(db.data_version() == 1);
    CHECK(read_main_rev() == 1);
    REQUIRE(observed.size() == 1);
    CHECK(observed.back() == 1);

    // 2. 原值 UPDATE、零行 UPDATE、仅时间戳 UPDATE、保存点回滚、外层回滚：零增版、零通知
    {
        auto session = db.session();
        REQUIRE(session.begin().has_value());
        REQUIRE(sqlite3_exec(session.handle(), "UPDATE symbols SET name = name WHERE id='sym-def-1'",
                             nullptr, nullptr, nullptr) == SQLITE_OK);
        REQUIRE(sqlite3_exec(session.handle(), "UPDATE symbols SET name = 'Ghost' WHERE id='no-such'",
                             nullptr, nullptr, nullptr) == SQLITE_OK);
        REQUIRE(sqlite3_exec(session.handle(), "UPDATE libraries SET updated_at = '2099-01-01 00:00:00' WHERE id='default'",
                             nullptr, nullptr, nullptr) == SQLITE_OK);
        REQUIRE(session.savepoint("sp_undo").has_value());
        REQUIRE(sqlite3_exec(session.handle(), "UPDATE symbols SET name = 'Temp' WHERE id='sym-def-1'",
                             nullptr, nullptr, nullptr) == SQLITE_OK);
        REQUIRE(session.rollback_to_savepoint("sp_undo").has_value());
        REQUIRE(session.release_savepoint("sp_undo").has_value());
        REQUIRE(session.commit().has_value());

        // 外层回滚同样不增版、不通知
        REQUIRE(session.begin().has_value());
        REQUIRE(sqlite3_exec(session.handle(), "UPDATE symbols SET name = 'Aborted' WHERE id='sym-def-1'",
                             nullptr, nullptr, nullptr) == SQLITE_OK);
        REQUIRE(session.rollback().has_value());
    }
    CHECK(db.data_version() == 1);
    CHECK(read_main_rev() == 1);
    CHECK(observed.size() == 1);

    // 3. 先改后还原（保守失效）：同一事务只增版一次
    {
        auto session = db.session();
        REQUIRE(session.begin().has_value());
        REQUIRE(sqlite3_exec(session.handle(), "UPDATE symbols SET name = 'Flip' WHERE id='sym-def-1'",
                             nullptr, nullptr, nullptr) == SQLITE_OK);
        REQUIRE(sqlite3_exec(session.handle(), "UPDATE symbols SET name = 'R_Default' WHERE id='sym-def-1'",
                             nullptr, nullptr, nullptr) == SQLITE_OK);
        REQUIRE(session.commit().has_value());
    }
    CHECK(db.data_version() == 2);
    CHECK(read_main_rev() == 2);
    CHECK(observed.size() == 2);

    // 4. 仅文件变更（SourceMutationService 空业务回调）：事务内定版递增一次并通知
    const auto sym_dir = temp.path() / "user_syms";
    std::filesystem::create_directories(sym_dir);
    const auto sym_file = sym_dir / "FileOnly.kicad_sym";
    {
        std::ofstream out(sym_file, std::ios::binary);
        out << "(kicad_symbol_lib (version 20231120) (symbol \"A\"))";
        REQUIRE(out.good());
    }
    std::string pkg_id;
    {
        auto session = db.session();
        storage::ComponentLibraryRepository::ComponentLibrary cl;
        cl.name = "UserPkg";
        cl.symbol_path = storage::path_to_utf8(sym_dir);
        auto ins = storage::ComponentLibraryRepository(session).insert(cl);
        REQUIRE(ins.has_value());
        pkg_id = ins->id;
    }
    CHECK(db.data_version() == 3);
    {
        io::SourceMutationService mut(db);
        auto res = mut.apply(
            {io::FileChange{.path = sym_file,
                            .content = "(kicad_symbol_lib (version 20231120) (symbol \"B\"))",
                            .owner = pkg_id}},
            [](storage::DbSession&) -> util::Result<void> { return {}; });
        REQUIRE(res.has_value());
    }
    CHECK(db.data_version() == 4);
    CHECK(read_main_rev() == 4);
    CHECK(observed.back() == 4);

    // 5. 重复定版幂等（不双增）+ 定版后违规写业务表/文件意图/版本表被拒绝
    {
        auto session = db.session();
        REQUIRE(session.begin().has_value());
        REQUIRE(sqlite3_exec(session.handle(), "UPDATE symbols SET description = 'v5' WHERE id='sym-def-1'",
                             nullptr, nullptr, nullptr) == SQLITE_OK);
        auto r1 = session.finalize_revision();
        REQUIRE(r1.has_value());
        CHECK(*r1 == 5);
        auto r2 = session.finalize_revision();
        REQUIRE(r2.has_value());
        CHECK(*r2 == 5);  // 重复定版不双增
        REQUIRE(session.commit().has_value());
    }
    CHECK(db.data_version() == 5);
    CHECK(read_main_rev() == 5);

    {
        // 定版后再改业务表 → commit 拒绝并回滚
        auto session = db.session();
        REQUIRE(session.begin().has_value());
        REQUIRE(sqlite3_exec(session.handle(), "UPDATE symbols SET description = 'ok' WHERE id='sym-def-1'",
                             nullptr, nullptr, nullptr) == SQLITE_OK);
        auto fin = session.finalize_revision();
        REQUIRE(fin.has_value());
        CHECK(*fin == 6);
        REQUIRE(sqlite3_exec(session.handle(), "UPDATE symbols SET description = 'illegal-after-finalize' WHERE id='sym-def-1'",
                             nullptr, nullptr, nullptr) == SQLITE_OK);
        CHECK_FALSE(session.commit().has_value());
        CHECK(sqlite3_get_autocommit(session.handle()) == 1);
    }
    CHECK(db.data_version() == 5);
    CHECK(read_main_rev() == 5);

    {
        // 定版后再设文件意图 → commit 拒绝并回滚
        auto session = db.session();
        REQUIRE(session.begin().has_value());
        auto fin = session.finalize_revision();
        REQUIRE(fin.has_value());
        CHECK(*fin == 5);
        REQUIRE(session.mark_file_change_intent().has_value());
        CHECK_FALSE(session.commit().has_value());
        CHECK(sqlite3_get_autocommit(session.handle()) == 1);
    }
    CHECK(db.data_version() == 5);
    CHECK(read_main_rev() == 5);

    // 6. 自动回滚（INSERT OR ROLLBACK 撞唯一约束）+ 延迟外键 COMMIT 失败 + applied 写失败
    {
        auto session = db.session();
        REQUIRE(session.begin().has_value());
        const int rc = sqlite3_exec(
            session.handle(),
            "INSERT OR ROLLBACK INTO libraries(id,name,file_path) VALUES('default','Dup','');",
            nullptr, nullptr, nullptr);
        CHECK(rc != SQLITE_OK);
        CHECK(sqlite3_get_autocommit(session.handle()) == 1);
        CHECK_FALSE(session.transaction_active());
        CHECK_FALSE(session.savepoint("sp_after_auto").has_value());
        CHECK(session.rollback().has_value());  // 不重复执行 ROLLBACK 报错
    }
    CHECK(db.data_version() == 5);

    // 6b. 延迟外键在 COMMIT 时失败 → 显式回滚，不增版不通知，下一会话干净
    {
        const size_t obs_before = observed.size();
        auto session = db.session();
        REQUIRE(session.begin().has_value());
        REQUIRE(sqlite3_exec(session.handle(), "PRAGMA defer_foreign_keys = ON;",
                             nullptr, nullptr, nullptr) == SQLITE_OK);
        REQUIRE(sqlite3_exec(session.handle(),
                             "INSERT INTO symbols(id,library_id,name,lib_id) "
                             "VALUES('sym-bad-fk','no-such-lib','BadFK','Bad:FK');",
                             nullptr, nullptr, nullptr) == SQLITE_OK);
        auto c = session.commit();
        CHECK_FALSE(c.has_value());
        CHECK(sqlite3_get_autocommit(session.handle()) == 1);
        CHECK(observed.size() == obs_before);
    }
    CHECK(db.data_version() == 5);
    CHECK(read_main_rev() == 5);

    // 6c. applied 状态写失败 → 整笔业务事务与文件替换一起回滚，不增版不通知
    {
        const size_t obs_before = observed.size();
        REQUIRE(db.execute(
            "CREATE TRIGGER block_applied_update BEFORE UPDATE OF state ON file_mutations "
            "WHEN NEW.state='applied' BEGIN SELECT RAISE(ABORT, 'applied write failed'); END;").has_value());
        io::SourceMutationService mut(db);
        auto res = mut.apply(
            {io::FileChange{.path = sym_file,
                            .content = "(kicad_symbol_lib (version 20231120) (symbol \"SHOULD_ROLLBACK\"))",
                            .owner = pkg_id}},
            [](storage::DbSession& s) -> util::Result<void>
            {
                if (sqlite3_exec(s.handle(),
                                 "UPDATE symbols SET description='rollback-with-applied' WHERE id='sym-def-1'",
                                 nullptr, nullptr, nullptr) != SQLITE_OK)
                    return std::unexpected(util::Error::make<util::Error::Kind::DbError>("update failed"));
                return {};
            });
        CHECK_FALSE(res.has_value());
        REQUIRE(db.execute("DROP TRIGGER block_applied_update").has_value());
        CHECK(db.data_version() == 5);
        CHECK(read_main_rev() == 5);
        CHECK(observed.size() == obs_before);
        // 源文件被恢复为 B，库行未被改写
        std::ifstream in(sym_file, std::ios::binary);
        std::string content((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
        CHECK(content.find("SHOULD_ROLLBACK") == std::string::npos);
        CHECK(content.find("(symbol \"B\")") != std::string::npos);
    }

    // 7. 整库删除入口（虚拟库、不存在库、仅注销、实删文件、行删除失败传播）
    {
        services::LibraryService svc(&db);
        // 不存在的库报 NotFound
        auto missing = svc.delete_library("does-not-exist", true);
        REQUIRE_FALSE(missing.has_value());
        CHECK(missing.error().kind() == util::Error::Kind::NotFound);

        // 空路径虚拟库可正常删行（不走 apply）
        auto del_virtual = svc.delete_library("default", true);
        REQUIRE(del_virtual.has_value());
        CHECK(del_virtual->symbols_removed == 1);
        CHECK(del_virtual->deleted_file.empty());
        CHECK(db.data_version() == 6);

        // 带真实源文件的库：行删除失败必须整笔传播并保留文件
        std::string lib_file_id;
        {
            auto session = db.session();
            core::LibraryMeta meta;
            meta.id = "lib-real-file";
            meta.name = "FileOnly";
            meta.file_path = sym_file;
            meta.component_library_id = pkg_id;
            REQUIRE(storage::LibraryRepository(session).insert(meta).has_value());
            core::Symbol s;
            s.set_id("sym-block-del");
            s.set_library_id("lib-real-file");
            s.set_name("B");
            s.set_lib_id("FileOnly:B");
            REQUIRE(storage::SymbolRepository(session).insert(s).has_value());
            lib_file_id = meta.id;
        }
        REQUIRE(db.execute(
            "CREATE TRIGGER block_sym_delete BEFORE DELETE ON symbols "
            "WHEN OLD.id='sym-block-del' BEGIN SELECT RAISE(ABORT, 'row delete failed'); END;").has_value());
        auto blocked_del = svc.delete_library(lib_file_id, true);
        CHECK_FALSE(blocked_del.has_value());
        CHECK(std::filesystem::exists(sym_file));  // 文件被安全还原保留
        REQUIRE(db.execute("DROP TRIGGER block_sym_delete").has_value());

        // 仅注销（delete_file=false）保留磁盘文件
        auto unreg = svc.delete_library(lib_file_id, false);
        REQUIRE(unreg.has_value());
        CHECK(unreg->deleted_file.empty());
        CHECK(std::filesystem::exists(sym_file));

        // 真实删文件（delete_file=true）经 SourceMutationService::apply 原子删行并删盘，只增版一次
        {
            auto session = db.session();
            core::LibraryMeta meta;
            meta.id = "lib-real-delete-disk";
            meta.name = "FileOnly";
            meta.file_path = sym_file;
            meta.component_library_id = pkg_id;
            REQUIRE(storage::LibraryRepository(session).insert(meta).has_value());
        }
        const int64_t rev_before_real_del = db.data_version();
        const size_t obs_before_real_del = observed.size();
        auto real_del = svc.delete_library("lib-real-delete-disk", true);
        REQUIRE(real_del.has_value());
        CHECK_FALSE(real_del->deleted_file.empty());
        CHECK_FALSE(std::filesystem::exists(sym_file));
        CHECK(db.data_version() == rev_before_real_del + 1);
        CHECK(read_main_rev() == rev_before_real_del + 1);
        CHECK(observed.size() == obs_before_real_del + 1);

        // P1 #4：非普通文件（目录路径）探测失败不得被误判为「源文件缺失」直接删库行
        const auto fake_dir = sym_dir / "NotAFile.kicad_sym";
        std::filesystem::create_directories(fake_dir);
        {
            auto session = db.session();
            core::LibraryMeta meta;
            meta.id = "lib-dir-error";
            meta.name = "DirError";
            meta.file_path = fake_dir;
            meta.component_library_id = pkg_id;
            REQUIRE(storage::LibraryRepository(session).insert(meta).has_value());
        }
        auto dir_del = svc.delete_library("lib-dir-error", true);
        REQUIRE_FALSE(dir_del.has_value());
        CHECK(dir_del.error().kind() == util::Error::Kind::IoError);
        {
            auto session = db.session();
            auto libs = storage::LibraryRepository(session).find_all();
            REQUIRE(libs.has_value());
            CHECK(std::any_of(libs->begin(), libs->end(),
                              [](const core::LibraryMeta& l) { return l.id == "lib-dir-error"; }));
        }
        // 真实缺失文件（delete_file=true）才可走数据库删行分支
        {
            auto session = db.session();
            core::LibraryMeta meta;
            meta.id = "lib-genuinely-missing";
            meta.name = "MissingFile";
            meta.file_path = sym_dir / "Gone.kicad_sym";
            meta.component_library_id = pkg_id;
            REQUIRE(storage::LibraryRepository(session).insert(meta).has_value());
        }
        auto missing_file_del = svc.delete_library("lib-genuinely-missing", true);
        REQUIRE(missing_file_del.has_value());
        CHECK(missing_file_del->deleted_file.empty());
    }

    // 7b. P2：维护 execute 严禁以首词 PRAGMA 夹带后续 DML 绕过定版协议
    {
        const int64_t rev_before = db.data_version();
        const size_t obs_before = observed.size();
        auto mixed = db.execute(
            "PRAGMA foreign_keys=ON; INSERT INTO libraries(id,name,file_path) VALUES('p2-bypass','Bypass','');");
        REQUIRE_FALSE(mixed.has_value());
        CHECK(mixed.error().kind() == util::Error::Kind::ValidationError);
        CHECK(db.data_version() == rev_before);
        CHECK(read_main_rev() == rev_before);
        CHECK(observed.size() == obs_before);
        // 确认单条 PRAGMA 仍可正常执行
        CHECK(db.execute("PRAGMA foreign_keys=ON; -- trailing comment").has_value());
    }

    // 8. 重开读取原持久化版本（无变化不增版，启动期不发 SSE）
    const int64_t rev_before_reopen = db.data_version();
    check_integrity();
    opened->reset();
    {
        auto reopened = storage::Database::open(db_path, std::string(""));
        REQUIRE(reopened.has_value());
        CHECK((*reopened)->data_version() == rev_before_reopen);
    }

    // 9. 永久拒绝 ROLLBACK（连析构兜底也被拒）→ 触发停写门禁，禁止下一会话借用 writer
    {
        auto halt_db = storage::Database::open(temp.path() / "halt_rollback.db", std::string(""));
        REQUIRE(halt_db.has_value());
        {
            auto session = (*halt_db)->session();
            REQUIRE(session.begin().has_value());
            sqlite3_set_authorizer(
                session.handle(),
                [](void*, int action, const char* arg1, const char*, const char*, const char*) -> int
                {
                    if (action == SQLITE_TRANSACTION && arg1 && std::string_view(arg1) == "ROLLBACK")
                        return SQLITE_DENY;
                    return SQLITE_OK;
                },
                nullptr);
            CHECK_FALSE(session.rollback().has_value());
        }
        // 析构兜底 ROLLBACK 也被拒 → 事务仍活动 → 必须停写
        CHECK((*halt_db)->writer_halted());
        CHECK_FALSE((*halt_db)->borrow_writer().has_value());
        {
            auto next = (*halt_db)->session();
            CHECK_FALSE(next.begin().has_value());
            // 释放授权器以便正常析构关闭连接
            sqlite3_set_authorizer(next.handle(), nullptr, nullptr);
            (void) sqlite3_exec(next.handle(), "ROLLBACK", nullptr, nullptr, nullptr);
        }
    }
}

namespace kforge::api
{
struct SymbolPageReaderTestAccess
{
    static void set_before_index_build_hook(SymbolPageReader& reader,
                                            std::function<void(std::int64_t)> hook)
    {
        reader.before_index_build_hook_ = std::move(hook);
    }

    static std::weak_ptr<const services::Snapshot> weak_cached_snapshot(SymbolPageReader& reader)
    {
        std::lock_guard lock(reader.cache_mutex_);
        return reader.cached_snapshot_;
    }
};
}  // namespace kforge::api

TEST_CASE("PHASE2 R6 SymbolPageReader version consistency, stale build rejection, cold concurrency, failure recovery, reopen isolation, and GC")
{
    namespace fs = std::filesystem;
    test_support::TempDirectory temp;
    const fs::path db_path = temp.path() / "phase2_r6_page.db";

    auto write_file = [](const fs::path& p, std::string_view content) {
        std::error_code ec;
        fs::create_directories(p.parent_path(), ec);
        std::ofstream out(p, std::ios::binary | std::ios::trunc);
        REQUIRE(out.good());
        out.write(content.data(), static_cast<std::streamsize>(content.size()));
    };

    const fs::path pretty_dir = temp.path() / "R6Pkg.pretty";
    write_file(pretty_dir / "FpV6.kicad_mod", "(footprint \"FpV6\" (layer \"F.Cu\"))");
    write_file(pretty_dir / "FpV7.kicad_mod", "(footprint \"FpV7\" (layer \"F.Cu\"))");
    write_file(pretty_dir / "FpV8.kicad_mod", "(footprint \"FpV8\" (layer \"F.Cu\"))");

    auto opened = storage::Database::open(db_path, std::string(""));
    REQUIRE(opened.has_value());
    auto& db = **opened;

    auto check_db_healthy = [&]() {
        auto session = db.session();
        sqlite3_stmt* st = nullptr;
        REQUIRE(sqlite3_prepare_v2(session.handle(), "PRAGMA integrity_check", -1, &st, nullptr) ==
                SQLITE_OK);
        REQUIRE(sqlite3_step(st) == SQLITE_ROW);
        const auto* ok = reinterpret_cast<const char*>(sqlite3_column_text(st, 0));
        CHECK(std::string(ok ? ok : "") == "ok");
        sqlite3_finalize(st);
        st = nullptr;
        REQUIRE(sqlite3_prepare_v2(session.handle(), "PRAGMA foreign_key_check", -1, &st, nullptr) ==
                SQLITE_OK);
        CHECK(sqlite3_step(st) == SQLITE_DONE);
        sqlite3_finalize(st);
    };

    // 1. 种子数据（初始版本 V6）：1 个组件库、1 个符号库、1 个符号 + 3 个封装
    {
        auto session = db.session();
        REQUIRE(session.begin().has_value());
        storage::ComponentLibraryRepository::ComponentLibrary pkg;
        pkg.id = "pkg-r6";
        pkg.name = "R6Package";
        pkg.locked = false;
        REQUIRE(storage::ComponentLibraryRepository(session).insert(pkg).has_value());

        core::LibraryMeta lib;
        lib.id = "lib-r6";
        lib.name = "R6Lib";
        lib.file_path = temp.path() / "R6Lib.kicad_sym";
        lib.component_library_id = pkg.id;
        REQUIRE(storage::LibraryRepository(session).insert(lib).has_value());

        auto add_fp = [&](const std::string& id, const std::string& name) {
            core::Footprint fp;
            fp.set_id(id);
            fp.set_name(name);
            fp.set_library_path(storage::path_to_utf8(pretty_dir / (name + ".kicad_mod")));
            REQUIRE(storage::FootprintRepository(session).insert(fp).has_value());
        };
        add_fp("fp-v6", "FpV6");
        add_fp("fp-v7", "FpV7");
        add_fp("fp-v8", "FpV8");

        core::Symbol sym;
        sym.set_id("sym-r6-1");
        sym.set_library_id(lib.id);
        sym.set_name("R6Part");
        sym.set_lib_id("R6Lib:R6Part");
        sym.set_footprint("R6Pkg:FpV6");
        sym.component_type_id = "Inductor";
        REQUIRE(storage::SymbolRepository(session).insert(sym).has_value());
        REQUIRE(storage::RelationshipRepository(session)
                    .link_symbol_to_footprint(sym.id(), "fp-v6", "explicit", 1.0)
                    .has_value());
        REQUIRE(session.commit().has_value());
    }
    const std::int64_t v_preheat = db.data_version();

    // 2. 空页与无需关联的纯 ID 请求不触发快照加载/建索引
    {
        api::SymbolPageReader skipped_reader(db);
        api::SymbolPageRequest empty_req;
        empty_req.offset = 500;
        empty_req.limit = 20;
        auto empty_res = skipped_reader.read(empty_req);
        REQUIRE(empty_res.has_value());
        CHECK((*empty_res)["items"].empty());
        CHECK(skipped_reader.snapshot_builds() == 0);

        api::SymbolPageRequest ids_req;
        ids_req.ids_only = true;
        ids_req.limit = 20;
        auto ids_res = skipped_reader.read(ids_req);
        REQUIRE(ids_res.has_value());
        REQUIRE((*ids_res)["ids"].size() == 1);
        CHECK((*ids_res)["ids"][0] == "sym-r6-1");
        CHECK(skipped_reader.snapshot_builds() == 0);
    }

    // 3. 预热 V_preheat（捕获旧快照 weak_ptr 以验证后续锁外释放回收）
    api::SymbolPageReader reader(db);
    api::SymbolPageRequest full_req;
    full_req.include_facets = true;
    full_req.limit = 20;
    {
        auto warm = reader.read(full_req);
        REQUIRE(warm.has_value());
        CHECK((*warm)["data_revision"].get<std::int64_t>() == v_preheat);
        CHECK(reader.snapshot_builds() == 1);
        CHECK(reader.cached_revision() == v_preheat);
    }
    auto weak_preheat = api::SymbolPageReaderTestAccess::weak_cached_snapshot(reader);
    CHECK_FALSE(weak_preheat.expired());

    // 4. 提交 V7（Resistor, locked=false, FpV7），暂停 V7 构建，
    //    经第二连接真实提交 V8（Capacitor, locked=true, FpV8，推进持久化版本但尚未更新内存镜像），
    //    在内存镜像更新前固定新读者 V8 → 断言各自版本/行/锁/facets/关联一致、旧结果不覆盖 V8、旧引用回收
    {
        auto session = db.session();
        REQUIRE(session.begin().has_value());
        REQUIRE(sqlite3_exec(session.handle(),
                             "UPDATE symbols SET component_type='Resistor', footprint_ref='R6Pkg:FpV7' "
                             "WHERE id='sym-r6-1';"
                             "DELETE FROM symbol_footprint_links WHERE symbol_id='sym-r6-1';"
                             "INSERT INTO symbol_footprint_links(symbol_id,footprint_id,link_type,confidence) "
                             "VALUES('sym-r6-1','fp-v7','explicit',1.0);",
                             nullptr, nullptr, nullptr) == SQLITE_OK);
        REQUIRE(session.commit().has_value());
    }
    const std::int64_t v7 = db.data_version();
    REQUIRE(v7 == v_preheat + 1);

    std::mutex gate_mu;
    std::condition_variable gate_cv;
    bool v7_paused = false;
    bool release_v7 = false;
    api::SymbolPageReaderTestAccess::set_before_index_build_hook(
        reader,
        [&](std::int64_t rev)
        {
            if (rev != v7)
                return;
            std::unique_lock lk(gate_mu);
            v7_paused = true;
            gate_cv.notify_all();
            gate_cv.wait(lk, [&] { return release_v7; });
        });

    util::Result<nlohmann::json> v7_result = nlohmann::json{};
    std::thread t_v7([&] { v7_result = reader.read(full_req); });
    {
        std::unique_lock lk(gate_mu);
        REQUIRE(gate_cv.wait_for(lk, std::chrono::seconds(5), [&] { return v7_paused; }));
    }

    // 经独立第二连接提交 V8，此时主库 kforge_data_revision 已变为 v7+1，但 db.data_version() 镜像仍为 v7
    const std::int64_t v8 = v7 + 1;
    {
        sqlite3* ext = nullptr;
        REQUIRE(sqlite3_open_v2(storage::path_to_utf8(db_path).c_str(), &ext,
                                SQLITE_OPEN_READWRITE, nullptr) == SQLITE_OK);
        sqlite3_busy_timeout(ext, 3000);
        char* err = nullptr;
        const int rc = sqlite3_exec(
            ext,
            "BEGIN IMMEDIATE;"
            "UPDATE component_libraries SET locked=1 WHERE id='pkg-r6';"
            "UPDATE symbols SET component_type='Capacitor', footprint_ref='R6Pkg:FpV8' WHERE id='sym-r6-1';"
            "DELETE FROM symbol_footprint_links WHERE symbol_id='sym-r6-1';"
            "INSERT INTO symbol_footprint_links(symbol_id,footprint_id,link_type,confidence) "
            "VALUES('sym-r6-1','fp-v8','explicit',1.0);"
            "UPDATE kforge_data_revision SET revision = revision + 1 WHERE id = 1;"
            "COMMIT;",
            nullptr, nullptr, &err);
        if (err)
        {
            MESSAGE("ext V8 commit err: ", err);
            sqlite3_free(err);
        }
        CHECK(rc == SQLITE_OK);
        sqlite3_close(ext);
    }
    // 明确验证：此时内存镜像尚未更新（仍停在 v7）
    CHECK(db.data_version() == v7);

    // 在镜像更新前发起新读者 → 必须读到 SQLite 真实持久化版本 V8 及一致行/锁/facets/关联
    auto v8_result = reader.read(full_req);
    REQUIRE(v8_result.has_value());
    CHECK((*v8_result)["data_revision"].get<std::int64_t>() == v8);
    REQUIRE((*v8_result)["items"].size() == 1);
    CHECK((*v8_result)["items"][0]["type_id"] == "Capacitor");
    CHECK((*v8_result)["items"][0]["locked"] == true);
    CHECK((*v8_result)["items"][0]["footprint_id"] == "fp-v8");
    CHECK((*v8_result)["items"][0]["footprint_status"] == "available");
    REQUIRE((*v8_result)["facets"]["type_counts"].size() == 1);
    CHECK((*v8_result)["facets"]["type_counts"][0]["type_id"] == "Capacitor");
    CHECK(reader.cached_revision() == v8);
    // 旧预热快照引用已在锁外释放并被回收
    CHECK(weak_preheat.expired());

    // 放行被暂停的 V7 构建 → V7 仍返回完全一致的 V7 视图，且绝不覆盖已发布的 V8 缓存
    {
        std::lock_guard lk(gate_mu);
        release_v7 = true;
    }
    gate_cv.notify_all();
    t_v7.join();
    api::SymbolPageReaderTestAccess::set_before_index_build_hook(reader, {});

    REQUIRE(v7_result.has_value());
    CHECK((*v7_result)["data_revision"].get<std::int64_t>() == v7);
    REQUIRE((*v7_result)["items"].size() == 1);
    CHECK((*v7_result)["items"][0]["type_id"] == "Resistor");
    CHECK((*v7_result)["items"][0]["locked"] == false);
    CHECK((*v7_result)["items"][0]["footprint_id"] == "fp-v7");
    CHECK((*v7_result)["items"][0]["footprint_status"] == "available");
    REQUIRE((*v7_result)["facets"]["type_counts"].size() == 1);
    CHECK((*v7_result)["facets"]["type_counts"][0]["type_id"] == "Resistor");
    CHECK(reader.cached_revision() == v8);

    // 5. 同版并发冷读：允许同版重复构建，先发布者保留，记录 redundant_builds
    {
        api::SymbolPageReader cold_reader(db);
        std::mutex cold_mu;
        std::condition_variable cold_cv;
        int entered = 0;
        api::SymbolPageReaderTestAccess::set_before_index_build_hook(
            cold_reader,
            [&](std::int64_t)
            {
                std::unique_lock lk(cold_mu);
                ++entered;
                cold_cv.notify_all();
                cold_cv.wait(lk, [&] { return entered >= 2; });
            });

        util::Result<nlohmann::json> r1 = nlohmann::json{};
        util::Result<nlohmann::json> r2 = nlohmann::json{};
        std::thread c1([&] { r1 = cold_reader.read(full_req); });
        std::thread c2([&] { r2 = cold_reader.read(full_req); });
        c1.join();
        c2.join();
        api::SymbolPageReaderTestAccess::set_before_index_build_hook(cold_reader, {});

        REQUIRE(r1.has_value());
        REQUIRE(r2.has_value());
        CHECK((*r1)["data_revision"].get<std::int64_t>() == v8);
        CHECK((*r2)["data_revision"].get<std::int64_t>() == v8);
        CHECK(cold_reader.snapshot_builds() == 2);
        CHECK(cold_reader.redundant_builds() == 1);
        CHECK(cold_reader.cached_revision() == v8);

        auto hit_res = cold_reader.read(full_req);
        REQUIRE(hit_res.has_value());
        CHECK(cold_reader.cache_hits() == 1);
        CHECK(cold_reader.snapshot_builds() == 2);
    }

    // 6. 失败保留已有好缓存，故障解除后同版可重试恢复（核对实际读连接钩子命中次数 > 0）
    {
        auto session = db.session();
        REQUIRE(session.begin().has_value());
        REQUIRE(sqlite3_exec(session.handle(),
                             "UPDATE symbols SET component_type='Diode' WHERE id='sym-r6-1';",
                             nullptr, nullptr, nullptr) == SQLITE_OK);
        REQUIRE(session.commit().has_value());
    }
    const std::int64_t v9 = db.data_version();
    REQUIRE(v9 > v8);
    {
        int deny_hits = 0;
        storage::DatabaseTestAccess::ScopedReadAuthorizer deny(
            db,
            [](void* data, int action, const char* table, const char*, const char*,
               const char*) -> int
            {
                if (action == SQLITE_READ && table && std::string_view(table) == "footprints")
                {
                    ++*static_cast<int*>(data);
                    return SQLITE_DENY;
                }
                return SQLITE_OK;
            },
            &deny_hits);
        REQUIRE(deny.installed());
        auto failed = reader.read(full_req);
        CHECK_FALSE(failed.has_value());
        CHECK(deny_hits > 0);
        // 保留原有好缓存 V8
        CHECK(reader.cached_revision() == v8);
    }
    // 故障解除，不改库、同版 V9 可重试恢复
    {
        auto recovered = reader.read(full_req);
        REQUIRE(recovered.has_value());
        CHECK((*recovered)["data_revision"].get<std::int64_t>() == v9);
        CHECK((*recovered)["items"][0]["type_id"] == "Diode");
        CHECK(reader.cached_revision() == v9);
    }

    // 7. 持续写入期间并发查询（含慢读者持有旧版本）：每次响应内部版本/总数/facets 自洽
    {
        std::atomic<bool> stop_writing{false};
        std::atomic<int> writes_done{0};
        std::thread writer_thread([&] {
            for (int i = 0; i < 6; ++i)
            {
                auto session = db.session();
                if (!session.begin())
                    continue;
                core::Symbol extra;
                extra.set_id("sym-stream-" + std::to_string(i));
                extra.set_library_id("lib-r6");
                extra.set_name("StreamPart_" + std::to_string(i));
                extra.set_lib_id("R6Lib:StreamPart_" + std::to_string(i));
                extra.set_footprint("R6Pkg:FpV8");
                extra.component_type_id = "Diode";
                if (storage::SymbolRepository(session).insert(extra) && session.commit())
                    writes_done.fetch_add(1, std::memory_order_release);
            }
            stop_writing.store(true, std::memory_order_release);
        });

        int queries_checked = 0;
        while (!stop_writing.load(std::memory_order_acquire) || queries_checked < 4)
        {
            auto page = reader.read(full_req);
            REQUIRE(page.has_value());
            const int64_t total = (*page)["total"].get<int64_t>();
            const int64_t facet_total = (*page)["facets"]["workspace_total"].get<int64_t>();
            CHECK(total == facet_total);
            CHECK(static_cast<int64_t>((*page)["items"].size()) == total);
            ++queries_checked;
            if (stop_writing.load(std::memory_order_acquire) && queries_checked >= 4)
                break;
        }
        writer_thread.join();
        CHECK(writes_done.load() == 6);
        auto final_page = reader.read(full_req);
        REQUIRE(final_page.has_value());
        CHECK((*final_page)["total"].get<int64_t>() == 7);
    }

    // 8. 同版本跨库重开隔离：不同打开周期 open_epoch 不同，独立 reader 实例互不串用
    const std::uint64_t epoch_first = db.open_epoch();
    const std::int64_t rev_before_reopen = db.data_version();
    check_db_healthy();
    opened->reset();

    auto reopened = storage::Database::open(db_path, std::string(""));
    REQUIRE(reopened.has_value());
    CHECK((*reopened)->open_epoch() != epoch_first);
    CHECK((*reopened)->data_version() == rev_before_reopen);
    api::SymbolPageReader reopened_reader(**reopened);
    CHECK(reopened_reader.cached_revision() == -1);
    auto reopened_page = reopened_reader.read(full_req);
    REQUIRE(reopened_page.has_value());
    CHECK((*reopened_page)["data_revision"].get<std::int64_t>() == rev_before_reopen);
    CHECK((*reopened_page)["total"].get<int64_t>() == 7);
    CHECK(reopened_reader.snapshot_builds() == 1);
}

TEST_CASE("PHASE2 A full revision counter rejects a change atomically and still permits no-ops")
{
    test_support::TempDirectory temp;
    auto file = temp.path() / "full-revision.db";
    {
        auto opened = storage::Database::open(file, std::string(""));
        REQUIRE(opened.has_value());
        auto session = (*opened)->session();
        REQUIRE(sqlite3_exec(session.handle(),
                             "UPDATE kforge_data_revision SET revision=9223372036854775807",
                             nullptr, nullptr, nullptr) == SQLITE_OK);
    }
    auto opened = storage::Database::open(file, std::string(""));
    REQUIRE(opened.has_value());
    auto& db = **opened;
    constexpr auto max_revision = std::numeric_limits<int64_t>::max();
    REQUIRE(db.data_version() == max_revision);

    int notifications = 0;
    db.set_data_observer([&](int64_t) { ++notifications; });
    const auto change = db.execute("INSERT INTO footprints(id,name) VALUES('max','Max')");
    REQUIRE_FALSE(change.has_value());
    CHECK(change.error().message().find("exhausted") != std::string::npos);
    CHECK_FALSE(db.writer_halted());

    // 无实际变更的空操作不递增版本，仍正常成功
    REQUIRE(db.execute("DELETE FROM footprints WHERE id='absent'").has_value());
    REQUIRE(db.with_read_snapshot([](const storage::ReadSnapshot& snap) -> util::Result<void> {
        CHECK(snap.revision() == std::numeric_limits<int64_t>::max());
        auto cnt = storage::FootprintRepository(snap).count_checked();
        REQUIRE(cnt.has_value());
        CHECK(*cnt == 0);
        return {};
    }).has_value());
    CHECK(db.data_version() == max_revision);
    CHECK(notifications == 0);

    {
        auto session = db.session();
        sqlite3_stmt* st = nullptr;
        REQUIRE(sqlite3_prepare_v2(session.handle(), "PRAGMA integrity_check", -1, &st, nullptr) ==
                SQLITE_OK);
        REQUIRE(sqlite3_step(st) == SQLITE_ROW);
        CHECK(std::string(reinterpret_cast<const char*>(sqlite3_column_text(st, 0))) == "ok");
        sqlite3_finalize(st);
        st = nullptr;
        REQUIRE(sqlite3_prepare_v2(session.handle(), "PRAGMA foreign_key_check", -1, &st, nullptr) ==
                SQLITE_OK);
        CHECK(sqlite3_step(st) == SQLITE_DONE);
        sqlite3_finalize(st);
    }
}

TEST_CASE("PHASE2 Serial readers detect an ignored restoration of query_only before lending the writer")
{
    auto opened = storage::Database::open(":memory:", std::string(""));
    REQUIRE(opened.has_value());
    auto& db = **opened;
    int ignored = 0;
    {
        storage::DatabaseTestAccess::ScopedReadAuthorizer guard(
            db,
            [](void* ctx, int action, const char* pragma, const char* arg, const char*,
               const char*) -> int
            {
                if (action == SQLITE_PRAGMA && pragma && arg &&
                    std::string_view(pragma) == "query_only" && std::string_view(arg) == "OFF")
                {
                    ++*static_cast<int*>(ctx);
                    return SQLITE_IGNORE;
                }
                return SQLITE_OK;
            },
            &ignored);
        REQUIRE(guard.installed());
        auto result = db.with_read_snapshot(
            [](const storage::ReadSnapshot&) -> util::Result<void> { return {}; });
        CHECK_FALSE(result.has_value());
    }
    CHECK(ignored == 1);
    CHECK(db.writer_halted());
    CHECK_FALSE(db.borrow_writer().has_value());
}

TEST_CASE("PHASE2 Status counts distinguish databases reopened with identical revision and instance ID")
{
    test_support::TempDirectory temp;
    api::StatusCountsCache cache;
    for (int index = 1; index <= 2; ++index)
    {
        auto opened = storage::Database::open(temp.path() / (std::to_string(index) + ".db"),
                                              std::string(""));
        REQUIRE(opened.has_value());
        REQUIRE((*opened)->execute(index == 1
            ? "INSERT INTO footprints(id,name) VALUES('a','A')"
            : "INSERT INTO footprints(id,name) VALUES('b','B'),('c','C')").has_value());
        auto counts = cache.read(**opened);
        REQUIRE(counts.has_value());
        REQUIRE(*counts);
        CHECK((*counts)->footprints == index);
        CHECK((*counts)->data_revision == 1);
        auto session = (*opened)->session();
        sqlite3_stmt* st = nullptr;
        REQUIRE(sqlite3_prepare_v2(session.handle(), "PRAGMA integrity_check", -1, &st, nullptr) ==
                SQLITE_OK);
        REQUIRE(sqlite3_step(st) == SQLITE_ROW);
        CHECK(std::string(reinterpret_cast<const char*>(sqlite3_column_text(st, 0))) == "ok");
        sqlite3_finalize(st);
        st = nullptr;
        REQUIRE(sqlite3_prepare_v2(session.handle(), "PRAGMA foreign_key_check", -1, &st, nullptr) ==
                SQLITE_OK);
        CHECK(sqlite3_step(st) == SQLITE_DONE);
        sqlite3_finalize(st);
    }
}

TEST_CASE("PHASE2 P1-4 legacy /api/symbols and CorrespondenceService::suggest_matches_for propagate read errors strictly")
{
    test_support::TempDirectory temp;
    auto opened = storage::Database::open(temp.path() / "p1_4_errors.db", std::string(""));
    REQUIRE(opened.has_value());
    auto& db = **opened;

    // 种子数据
    {
        auto session = db.session();
        REQUIRE(session.begin().has_value());
        storage::ComponentLibraryRepository::ComponentLibrary pkg;
        pkg.id = "pkg-p14";
        pkg.name = "P14Pkg";
        pkg.locked = true;
        REQUIRE(storage::ComponentLibraryRepository(session).insert(pkg).has_value());

        core::LibraryMeta lib;
        lib.id = "lib-p14";
        lib.name = "P14Lib";
        lib.file_path = temp.path() / "P14Lib.kicad_sym";
        lib.component_library_id = pkg.id;
        REQUIRE(storage::LibraryRepository(session).insert(lib).has_value());

        core::Symbol sym;
        sym.set_id("sym-p14");
        sym.set_library_id(lib.id);
        sym.set_name("R_P14");
        sym.set_lib_id("P14Lib:R_P14");
        REQUIRE(storage::SymbolRepository(session).insert(sym).has_value());
        REQUIRE(session.commit().has_value());
    }

    // 1. GET /api/symbols 拒读 component_libraries -> 必须返回 500，绝不降级为 locked=false 的 200
    {
        httplib::Server srv;
        auto binding = std::make_shared<services::SymbolBindingManager>(db);
        auto page_reader = std::make_shared<api::SymbolPageReader>(db);
        api::register_symbol_routes(srv, db, binding, page_reader);
        const int port = srv.bind_to_any_port("127.0.0.1");
        REQUIRE(port > 0);
        std::thread server_thread([&] { srv.listen_after_bind(); });
        srv.wait_until_ready();

        int deny_hits = 0;
        httplib::Client client("127.0.0.1", port);
        {
            storage::DatabaseTestAccess::ScopedReadAuthorizer deny(
                db,
                [](void* ctx, int action, const char* table, const char*, const char*,
                   const char*) -> int
                {
                    if (action == SQLITE_READ && table &&
                        std::string_view(table) == "component_libraries")
                    {
                        ++*static_cast<int*>(ctx);
                        return SQLITE_DENY;
                    }
                    return SQLITE_OK;
                },
                &deny_hits);
            REQUIRE(deny.installed());
            auto res = client.Get("/api/symbols");
            REQUIRE(res != nullptr);
            CHECK(res->status == 500);
        }
        CHECK(deny_hits > 0);

        // 恢复后返回 200 且 locked=true
        auto ok_res = client.Get("/api/symbols");
        REQUIRE(ok_res != nullptr);
        CHECK(ok_res->status == 200);
        auto arr = nlohmann::json::parse(ok_res->body);
        REQUIRE(arr.size() == 1);
        CHECK(arr[0]["locked"] == true);

        srv.stop();
        server_thread.join();
    }

    // 2. CorrespondenceService::suggest_matches_for 拒读 libraries -> 必须返回 DbError，绝不丢包归属继续打分
    {
        correspondence::FootprintMatchingStore fp_store;
        const auto fp_cfg = temp.path() / "fp_matching.json";
        {
            std::ifstream src(std::filesystem::path(KFORGE_TEST_PROJECT_ROOT) /
                              "config/footprint_matching.json",
                              std::ios::binary);
            REQUIRE(src.good());
            std::ofstream dst(fp_cfg, std::ios::binary);
            dst << src.rdbuf();
        }
        REQUIRE(fp_store.load(fp_cfg.string()).has_value());
        auto fp_snap = fp_store.current_snapshot();
        REQUIRE(fp_snap != nullptr);
        services::CorrespondenceService corr(&db);

        int deny_hits = 0;
        {
            storage::DatabaseTestAccess::ScopedReadAuthorizer deny(
                db,
                [](void* ctx, int action, const char* table, const char*, const char*,
                   const char*) -> int
                {
                    if (action == SQLITE_READ && table && std::string_view(table) == "libraries")
                    {
                        ++*static_cast<int*>(ctx);
                        return SQLITE_DENY;
                    }
                    return SQLITE_OK;
                },
                &deny_hits);
            REQUIRE(deny.installed());
            auto denied = corr.suggest_matches_for("sym-p14", 5, fp_snap.get());
            CHECK_FALSE(denied.has_value());
            if (!denied)
                CHECK(denied.error().kind() == util::Error::Kind::DbError);
        }
        CHECK(deny_hits > 0);
        auto ok = corr.suggest_matches_for("sym-p14", 5, fp_snap.get());
        CHECK(ok.has_value());
    }

    {
        auto session = db.session();
        sqlite3_stmt* st = nullptr;
        REQUIRE(sqlite3_prepare_v2(session.handle(), "PRAGMA integrity_check", -1, &st, nullptr) ==
                SQLITE_OK);
        REQUIRE(sqlite3_step(st) == SQLITE_ROW);
        CHECK(std::string(reinterpret_cast<const char*>(sqlite3_column_text(st, 0))) == "ok");
        sqlite3_finalize(st);
        st = nullptr;
        REQUIRE(sqlite3_prepare_v2(session.handle(), "PRAGMA foreign_key_check", -1, &st, nullptr) ==
                SQLITE_OK);
        CHECK(sqlite3_step(st) == SQLITE_DONE);
        sqlite3_finalize(st);
    }
}

TEST_CASE("PHASE3 repository writes cannot escape an automatically rolled back outer transaction")
{
    test_support::TempDirectory temp;
    auto db = storage::Database::open(temp.path() / "phase3-auto-rollback.db", "");
    REQUIRE(db.has_value());
    auto session = (*db)->session();
    REQUIRE(sqlite3_exec(session.handle(),
                         "CREATE TRIGGER p3_stop_model BEFORE INSERT ON models_3d "
                         "WHEN NEW.id='stop' BEGIN SELECT RAISE(ROLLBACK,'stop batch'); END",
                         nullptr, nullptr, nullptr) == SQLITE_OK);
    storage::Model3DRepository models(session);
    storage::ImportedFilesRepository snapshots(session);
    core::Model3D model;
    model.set_file_path("part.step");
    model.set_id("part");
    REQUIRE(session.begin().has_value());
    REQUIRE(models.insert(model).has_value());
    REQUIRE(snapshots.upsert("part.step", 11).has_value());

    core::Model3D blocked;
    blocked.set_id("stop");
    blocked.set_file_path("stop.step");
    REQUIRE_FALSE(models.insert(blocked).has_value());
    REQUIRE(sqlite3_get_autocommit(session.handle()) == 1);

    // 外层尚未收尾前，同一会话的后续仓储写不能逃逸为无版本跟踪的隐式自动提交
    CHECK_FALSE(models.insert(model).has_value());
    CHECK_FALSE(snapshots.upsert("part.step", 12).has_value());
    REQUIRE(session.rollback().has_value());
    CHECK(models.count_checked().value() == 0);
    CHECK(snapshots.all().value().empty());
    CHECK((*db)->data_version() == 0);

    REQUIRE(session.begin().has_value());
    REQUIRE(models.insert(model).has_value());
    REQUIRE(snapshots.upsert("part.step", 13).has_value());
    REQUIRE(session.commit().has_value());
    CHECK((*db)->data_version() == 1);
    CHECK(models.find_by_id("part")->file_path() == "part.step");
    CHECK(snapshots.find_mtime("part.step").value() == 13);
}

TEST_CASE("PHASE3 repository statement reuse validates bindings, ignored inserts, missing updates and recovery")
{
    test_support::TempDirectory temp;
    const auto path = temp.path() / "phase3-repo-reuse.db";
    const std::string large(32768, 'q');
    const std::string escaped = "电阻 \"Ω\" \\ value\nnext\tline";

    {
        auto opened = storage::Database::open(path, "");
        REQUIRE(opened.has_value());
        auto session = (*opened)->session();
        sqlite3* sql = session.handle();

        storage::SymbolRepository symbols(session);
        storage::FootprintRepository footprints(session);
        storage::Model3DRepository models(session);
        storage::RelationshipRepository rels(session);
        storage::ImportedFilesRepository snapshots(session);

        REQUIRE(session.begin().has_value());

        core::Symbol sym;
        sym.set_id("sym-original");
        sym.set_library_id("default");
        sym.set_name("Part");
        sym.set_description(large);
        sym.add_pin({"1", "信号", "input", 1.5, -2.25});
        sym.set_property("quoted", escaped);
        sym.set_Kicad_Forge_ID("KF1");
        sym.set_Pre_Kicad_Forge_ID("KF0");

        core::Footprint fp;
        fp.set_id("fp-original");
        fp.set_name("Body");
        fp.set_source_key("file-fp");
        fp.set_description(large);

        core::Model3D model;
        model.set_id("model-original");
        model.set_file_path("model.step");
        model.set_description(large);

        // 1. 限制 SQLITE_LIMIT_LENGTH 注入部分绑定失败（SQLITE_TOOBIG），核对保留首因扩展码且不污染后续复用
        const int old_limit = sqlite3_limit(sql, SQLITE_LIMIT_LENGTH, 4096);
        auto bad_sym = symbols.insert(sym);
        auto bad_fp = footprints.insert(fp);
        auto bad_model = models.insert(model);
        auto bad_snap = snapshots.upsert(large, 100);
        sqlite3_limit(sql, SQLITE_LIMIT_LENGTH, old_limit);

        CHECK_FALSE(bad_sym.has_value());
        CHECK_FALSE(bad_fp.has_value());
        CHECK_FALSE(bad_model.has_value());
        CHECK_FALSE(bad_snap.has_value());
        if (!bad_sym)
            CHECK(bad_sym.error().sqlite_extended_code() == SQLITE_TOOBIG);
        if (!bad_fp)
            CHECK(bad_fp.error().sqlite_extended_code() == SQLITE_TOOBIG);
        if (!bad_model)
            CHECK(bad_model.error().sqlite_extended_code() == SQLITE_TOOBIG);
        if (!bad_snap)
            CHECK(bad_snap.error().sqlite_extended_code() == SQLITE_TOOBIG);
        CHECK(symbols.count_checked().value() == 0);
        CHECK(footprints.count_checked().value() == 0);
        CHECK(models.count_checked().value() == 0);
        CHECK(snapshots.all()->empty());
        REQUIRE(session.transaction_active());

        // 2. 同一复用语句下一行立即正常插入（32KB 长文本、转义与 Unicode、NULL/空串与引脚）
        REQUIRE(symbols.insert(sym).has_value());
        REQUIRE(footprints.insert(fp).has_value());
        REQUIRE(models.insert(model).has_value());
        REQUIRE(snapshots.upsert("file-fp", 101).has_value());
        REQUIRE(snapshots.upsert(large, 102).has_value());
        sqlite3_limit(sql, SQLITE_LIMIT_LENGTH, 4096);
        const auto bad_lookup = snapshots.find_mtime(large);
        const auto partial_all = snapshots.all();
        sqlite3_limit(sql, SQLITE_LIMIT_LENGTH, old_limit);
        CHECK_FALSE(bad_lookup.has_value());
        if (!bad_lookup)
            CHECK(bad_lookup.error().sqlite_extended_code() == SQLITE_TOOBIG);
        CHECK_FALSE(partial_all.has_value());
        if (!partial_all)
            CHECK(partial_all.error().sqlite_extended_code() == SQLITE_TOOBIG);
        CHECK(snapshots.all()->size() == 2);
        CHECK(snapshots.find_mtime(large).value() == 102);
        CHECK_FALSE(snapshots.find_mtime("absent").value().has_value());
        REQUIRE(rels.link_symbol_to_footprint("sym-original", "fp-original", "explicit", 1.0).has_value());
        REQUIRE(rels.link_footprint_to_model("fp-original", "model-original", "explicit").has_value());

        // 3. 重复键（INSERT OR IGNORE 实际 0 行）与更新目标消失必须报错，绝不把忽略项计作新增
        auto dup_sym = sym;
        dup_sym.set_id("sym-dup-other");
        CHECK_FALSE(symbols.insert(dup_sym).has_value());
        CHECK_FALSE(symbols.find_by_id("sym-dup-other").has_value());
        CHECK_FALSE(symbols.update(dup_sym).has_value());

        // 清空引脚与描述后在同一复用语句插入第二行，确认无残留绑定且显式移除旧 _pins_json
        dup_sym.set_name("PartNext");
        dup_sym.set_description("");
        dup_sym.pins().clear();
        dup_sym.set_property("_pins_json", "stale");
        REQUIRE(symbols.insert(dup_sym).has_value());

        // 更新已有行保留原 UUID 与 KF/Pre 链
        sym.set_Pre_Kicad_Forge_ID("KF1");
        sym.set_Kicad_Forge_ID("KF2");
        REQUIRE(symbols.update(sym).has_value());

        auto dup_fp = fp;
        dup_fp.set_id("fp-missing");
        CHECK_FALSE(footprints.insert(dup_fp).has_value());
        CHECK_FALSE(footprints.find_by_id("fp-missing").has_value());
        CHECK_FALSE(footprints.update(dup_fp).has_value());
        dup_fp.set_source_key("");  // NULL source_key（虚拟封装）允许插入
        REQUIRE(footprints.insert(dup_fp).has_value());

        auto missing_model = model;
        missing_model.set_id("model-absent");
        CHECK_FALSE(models.update(missing_model).has_value());

        // 4. 触发器 RAISE(IGNORE) 导致 INSERT OR IGNORE 0 行变更时同样必须拒绝
        REQUIRE(sqlite3_exec(sql,
                             "CREATE TRIGGER p3_block_one BEFORE INSERT ON symbols "
                             "WHEN NEW.name='IgnoredPart' BEGIN SELECT RAISE(IGNORE); END",
                             nullptr, nullptr, nullptr) == SQLITE_OK);
        dup_sym.set_id("sym-ignored");
        dup_sym.set_name("IgnoredPart");
        CHECK_FALSE(symbols.insert(dup_sym).has_value());
        CHECK_FALSE(symbols.find_by_id("sym-ignored").has_value());

        REQUIRE(sqlite3_exec(
                    sql,
                    "CREATE TRIGGER p3_skip_sfl BEFORE INSERT ON symbol_footprint_links "
                    "WHEN NEW.link_type='blocked' BEGIN SELECT RAISE(IGNORE); END;"
                    "CREATE TRIGGER p3_skip_fml BEFORE INSERT ON footprint_model_links "
                    "WHEN NEW.link_type='blocked' BEGIN SELECT RAISE(IGNORE); END;",
                    nullptr, nullptr, nullptr) == SQLITE_OK);
        CHECK_FALSE(rels.link_symbol_to_footprint("sym-dup-other", "fp-original", "blocked", 1.0).has_value());
        CHECK_FALSE(rels.link_footprint_to_model("fp-missing", "model-original", "blocked").has_value());
        CHECK_FALSE(rels.find_footprint_for_symbol("sym-dup-other").value().has_value());
        CHECK(rels.find_models_for_footprint("fp-missing")->empty());

        REQUIRE(session.commit().has_value());
        CHECK((*opened)->data_version() == 1);
    }

    // 5. 重开核对持久化、原 UUID、KF/Pre、手工关系、长文本与完整性
    auto reopened = storage::Database::open(path, "");
    REQUIRE(reopened.has_value());
    auto session = (*reopened)->session();
    storage::SymbolRepository symbols(session);
    REQUIRE(symbols.count_checked().value() == 2);

    auto first = symbols.find_by_id("sym-original");
    REQUIRE(first.has_value());
    CHECK(first->description() == large);
    CHECK(first->name() == "Part");
    CHECK(first->property("quoted") == escaped);
    CHECK(first->Kicad_Forge_ID() == "KF2");
    CHECK(first->Pre_Kicad_Forge_ID() == "KF1");
    REQUIRE(first->pins().size() == 1);
    CHECK(first->pins().front().name == "信号");
    CHECK(first->pins().front().x == 1.5);

    auto second = symbols.find_by_id("sym-dup-other");
    REQUIRE(second.has_value());
    CHECK(second->pins().empty());
    CHECK_FALSE(second->property("_pins_json").has_value());
    CHECK(second->description().empty());

    auto fp = storage::FootprintRepository(session).find_by_source_key("file-fp");
    REQUIRE(fp.has_value());
    CHECK(fp->id() == "fp-original");
    CHECK(fp->description() == large);
    CHECK(storage::Model3DRepository(session).find_by_id("model-original")->description() == large);
    CHECK(storage::ImportedFilesRepository(session).find_mtime("file-fp").value() == 101);
    auto sym_link = storage::RelationshipRepository(session).find_footprint_for_symbol("sym-original");
    REQUIRE(sym_link.has_value());
    CHECK(*sym_link == std::optional<core::Uuid>{"fp-original"});
    auto mod_links = storage::RelationshipRepository(session).find_models_for_footprint("fp-original");
    REQUIRE(mod_links.has_value());
    CHECK(*mod_links == std::vector<core::Uuid>{"model-original"});

    {
        sqlite3_stmt* st = nullptr;
        REQUIRE(sqlite3_prepare_v2(session.handle(), "PRAGMA integrity_check", -1, &st, nullptr) ==
                SQLITE_OK);
        REQUIRE(sqlite3_step(st) == SQLITE_ROW);
        CHECK(std::string(reinterpret_cast<const char*>(sqlite3_column_text(st, 0))) == "ok");
        sqlite3_finalize(st);
        st = nullptr;
        REQUIRE(sqlite3_prepare_v2(session.handle(), "PRAGMA foreign_key_check", -1, &st, nullptr) ==
                SQLITE_OK);
        CHECK(sqlite3_step(st) == SQLITE_DONE);
        sqlite3_finalize(st);
    }
}

TEST_CASE("PHASE3 v7 redundant index removal migrates v6 DBs, preserves query plans, ordering and smaller size")
{
    test_support::TempDirectory temp;
    const auto path = temp.path() / "phase3-v7-indexes.db";
    const auto bloated_copy = temp.path() / "phase3-v7-with-legacy-indexes.db";

    auto has_index = [](sqlite3* h, const char* name) -> bool {
        sqlite3_stmt* st = nullptr;
        REQUIRE(sqlite3_prepare_v2(
                    h, "SELECT COUNT(*) FROM sqlite_master WHERE type='index' AND name=?1", -1, &st,
                    nullptr) == SQLITE_OK);
        REQUIRE(sqlite3_bind_text(st, 1, name, -1, SQLITE_STATIC) == SQLITE_OK);
        REQUIRE(sqlite3_step(st) == SQLITE_ROW);
        const int cnt = sqlite3_column_int(st, 0);
        sqlite3_finalize(st);
        return cnt > 0;
    };
    auto explain_text = [](sqlite3* h, const char* sql) -> std::string {
        sqlite3_stmt* st = nullptr;
        const std::string q = std::string("EXPLAIN QUERY PLAN ") + sql;
        REQUIRE(sqlite3_prepare_v2(h, q.c_str(), -1, &st, nullptr) == SQLITE_OK);
        std::string out;
        while (sqlite3_step(st) == SQLITE_ROW) {
            const char* d = reinterpret_cast<const char*>(sqlite3_column_text(st, 3));
            if (d) {
                if (!out.empty()) out += "\n";
                out += d;
            }
        }
        sqlite3_finalize(st);
        return out;
    };
    const char* removed_indexes[] = {
        "idx_models_3d_path",
        "idx_sfl_symbol",
        "idx_fml_footprint",
        "idx_symbols_library",
        "idx_symbols_name",
    };

    // 1. 先建新库并填充代表性数据（含同名符号、封装、模型、关系与 KF/Pre），再将其降级伪装成 v6 含 5 个旧索引的库
    {
        auto opened = storage::Database::open(path, "");
        REQUIRE(opened.has_value());
        CHECK((*opened)->schema_version() == 7);
        auto session = (*opened)->session();
        sqlite3* h = session.handle();
        for (const char* idx : removed_indexes)
            CHECK_FALSE(has_index(h, idx));

        REQUIRE(session.begin().has_value());
        REQUIRE(sqlite3_exec(h,
                             "INSERT INTO libraries(id,name,file_path) VALUES('lib-a','LibA','a.kicad_sym');"
                             "INSERT INTO libraries(id,name,file_path) VALUES('lib-b','LibB','b.kicad_sym');",
                             nullptr, nullptr, nullptr) == SQLITE_OK);
        storage::SymbolRepository syms(session);
        storage::FootprintRepository fps(session);
        storage::Model3DRepository models(session);
        storage::RelationshipRepository rels(session);

        for (int i = 0; i < 64; ++i) {
            core::Footprint fp;
            fp.set_id("fp-" + std::to_string(i));
            fp.set_name("FP_" + std::to_string(i));
            fp.set_source_key("src-fp-" + std::to_string(i));
            REQUIRE(fps.insert(fp).has_value());

            core::Model3D m;
            m.set_id("m-" + std::to_string(i));
            m.set_file_path("models/m_" + std::to_string(i) + ".step");
            REQUIRE(models.insert(m).has_value());
            REQUIRE(rels.link_footprint_to_model(fp.id(), m.id(), "explicit").has_value());
        }
        // 同名不同库的符号（校验 ORDER BY name ASC, id ASC 的稳定 tie-break 排序）
        for (int i = 0; i < 64; ++i) {
            for (const char* lib_id : {"lib-a", "lib-b"}) {
                core::Symbol s;
                s.set_id(std::string(lib_id) + "-sym-" + std::to_string(i));
                s.set_library_id(lib_id);
                s.set_name("SameName_" + std::to_string(i));
                s.set_lib_id(std::string(lib_id) + ":SameName_" + std::to_string(i));
                s.set_Kicad_Forge_ID("KF-" + s.id());
                s.set_Pre_Kicad_Forge_ID("PRE-" + s.id());
                REQUIRE(syms.insert(s).has_value());
                REQUIRE(rels.link_symbol_to_footprint(s.id(), "fp-" + std::to_string(i), "explicit", 1.0)
                            .has_value());
            }
        }
        REQUIRE(session.commit().has_value());

        // 模拟既有 v6 库：删掉 v7 迁移登记、恢复 5 个历史冗余索引并设 revision=5
        REQUIRE(sqlite3_exec(h,
                             "DELETE FROM schema_migrations WHERE version = 7;"
                             "UPDATE kforge_data_revision SET revision = 5 WHERE id = 1;"
                             "CREATE INDEX idx_models_3d_path ON models_3d(file_path);"
                             "CREATE INDEX idx_sfl_symbol ON symbol_footprint_links(symbol_id);"
                             "CREATE INDEX idx_fml_footprint ON footprint_model_links(footprint_id);"
                             "CREATE INDEX idx_symbols_library ON symbols(library_id);"
                             "CREATE INDEX idx_symbols_name ON symbols(name);",
                             nullptr, nullptr, nullptr) == SQLITE_OK);
        REQUIRE(sqlite3_exec(h, "VACUUM", nullptr, nullptr, nullptr) == SQLITE_OK);
        REQUIRE(sqlite3_exec(h, "PRAGMA wal_checkpoint(TRUNCATE)", nullptr, nullptr, nullptr) ==
                SQLITE_OK);
    }

    // 1b. 在升级前直接以只读方式采集 v6（含 5 个冗余索引）的生产 SQL 查询计划，作为迁后 v7 零退化基线
    const char* kProdKeywordSql =
        "SELECT s.id FROM symbols s WHERE 1=1 "
        "AND (s.name LIKE '%SameName%' OR s.description LIKE '%SameName%' OR s.mpn LIKE '%SameName%') "
        "ORDER BY s.name ASC, s.id ASC LIMIT 20";
    const char* kDeleteCompLibSql = "DELETE FROM component_libraries WHERE id='cl-0'";
    std::string v6_keyword_plan;
    std::string v6_del_comp_lib_plan;
    std::string v6_del_comp_lib_child_plan;
    {
        sqlite3* v6_raw = nullptr;
        REQUIRE(sqlite3_open_v2(path.string().c_str(), &v6_raw, SQLITE_OPEN_READONLY, nullptr) ==
                SQLITE_OK);
        REQUIRE(sqlite3_exec(v6_raw, "PRAGMA foreign_keys=ON", nullptr, nullptr, nullptr) ==
                SQLITE_OK);
        v6_keyword_plan = explain_text(v6_raw, kProdKeywordSql);
        v6_del_comp_lib_plan = explain_text(v6_raw, kDeleteCompLibSql);
        // 同步核对 ON DELETE SET DEFAULT 对应子表 libraries.component_library_id 查找路径
        v6_del_comp_lib_child_plan =
            explain_text(v6_raw, "SELECT id FROM libraries WHERE component_library_id='cl-0'");
        sqlite3_close(v6_raw);
    }

    // 保存一份带 5 个冗余索引的副本以客观对比 VACUUM 后库体积
    std::filesystem::copy_file(path, bloated_copy);
    const auto bloated_size = std::filesystem::file_size(bloated_copy);

    // 2. 打开 v6 旧库：必须自动升级至 v7、移除全部 5 个冗余索引、保留 revision=5 与全部数据/UUID/KF/关系
    {
        auto upgraded = storage::Database::open(path, "");
        REQUIRE(upgraded.has_value());
        CHECK((*upgraded)->schema_version() == 7);
        CHECK((*upgraded)->data_version() == 5);
        auto session = (*upgraded)->session();
        sqlite3* h = session.handle();
        for (const char* idx : removed_indexes)
            CHECK_FALSE(has_index(h, idx));
        // 确认自动唯一索引与必要索引均保持
        CHECK(has_index(h, "idx_symbols_name_id"));
        CHECK(has_index(h, "idx_symbols_component_type"));
        CHECK(has_index(h, "idx_sfl_footprint"));
        CHECK(has_index(h, "idx_fml_model"));

        // 验证执行计划使用剩余唯一/覆盖索引，无退化（含查询、分页、locate、分组、facets、生产关键词与级联删除）
        CHECK(explain_text(h, "SELECT id FROM models_3d WHERE file_path='models/m_0.step'")
                  .find("sqlite_autoindex_models_3d_2") != std::string::npos);
        CHECK(explain_text(h, "SELECT id FROM symbols WHERE library_id='lib-a' ORDER BY name")
                  .find("sqlite_autoindex_symbols_2") != std::string::npos);
        CHECK(explain_text(h, "SELECT id FROM symbols ORDER BY name ASC, id ASC LIMIT 20")
                  .find("idx_symbols_name_id") != std::string::npos);
        CHECK(explain_text(h, "SELECT COUNT(*) FROM symbols WHERE name < 'SameName_5'")
                  .find("idx_symbols_name_id") != std::string::npos);
        CHECK(explain_text(h, "SELECT library_id, COUNT(*) FROM symbols GROUP BY library_id")
                  .find("sqlite_autoindex_symbols_2") != std::string::npos);
        CHECK(explain_text(h, "SELECT component_type, COUNT(*) FROM symbols GROUP BY component_type")
                  .find("idx_symbols_component_type") != std::string::npos);
        // 生产关键词 SQL（含 name/description/mpn 与 ORDER BY name, id）：v7 命中 idx_symbols_name_id 且与 v6 零退化
        const auto v7_keyword_plan = explain_text(h, kProdKeywordSql);
        CHECK(v7_keyword_plan.find("idx_symbols_name_id") != std::string::npos);
        CHECK(v7_keyword_plan == v6_keyword_plan);
        CHECK(explain_text(h, "SELECT footprint_id FROM symbol_footprint_links WHERE symbol_id='lib-a-sym-0'")
                  .find("sqlite_autoindex_symbol_footprint_links_2") != std::string::npos);
        CHECK(explain_text(h, "SELECT model_id FROM footprint_model_links WHERE footprint_id='fp-0'")
                  .find("sqlite_autoindex_footprint_model_links_2") != std::string::npos);
        // 级联删除（ON DELETE CASCADE / ON DELETE SET DEFAULT）执行计划命中覆盖/唯一索引且与 v6 零退化
        CHECK(explain_text(h, "DELETE FROM libraries WHERE id='lib-a'")
                  .find("sqlite_autoindex_symbols_2") != std::string::npos);
        CHECK(explain_text(h, "DELETE FROM symbols WHERE id='lib-a-sym-0'")
                  .find("sqlite_autoindex_symbol_footprint_links_2") != std::string::npos);
        const auto del_fp_plan = explain_text(h, "DELETE FROM footprints WHERE id='fp-0'");
        CHECK(del_fp_plan.find("idx_sfl_footprint") != std::string::npos);
        CHECK(del_fp_plan.find("sqlite_autoindex_footprint_model_links_2") != std::string::npos);
        CHECK(explain_text(h, "DELETE FROM models_3d WHERE id='m-0'")
                  .find("idx_fml_model") != std::string::npos);
        const auto v7_del_comp_lib_plan = explain_text(h, kDeleteCompLibSql);
        CHECK(v7_del_comp_lib_plan.find("sqlite_autoindex_component_libraries_1") != std::string::npos);
        CHECK(v7_del_comp_lib_plan == v6_del_comp_lib_plan);
        const auto v7_del_comp_lib_child_plan =
            explain_text(h, "SELECT id FROM libraries WHERE component_library_id='cl-0'");
        CHECK(v7_del_comp_lib_child_plan == v6_del_comp_lib_child_plan);

        // 验证同名排序、locate_summary、KF/Pre 与手工关系等价
        storage::SymbolRepository syms(session);
        storage::SymbolQueryFilter flt;
        auto page = syms.page_summaries(flt, 0, 10);
        REQUIRE(page.has_value());
        REQUIRE(page->size() == 10);
        CHECK((*page)[0].symbol.name() == "SameName_0");
        CHECK((*page)[0].symbol.id() == "lib-a-sym-0");
        CHECK((*page)[1].symbol.name() == "SameName_0");
        CHECK((*page)[1].symbol.id() == "lib-b-sym-0");
        auto located = syms.locate_summary(flt, "lib-b-sym-0");
        REQUIRE(located.has_value());
        CHECK(*located == std::optional<int64_t>{1});

        auto sym0 = syms.find_by_id("lib-a-sym-0");
        REQUIRE(sym0.has_value());
        CHECK(sym0->Kicad_Forge_ID() == "KF-lib-a-sym-0");
        CHECK(sym0->Pre_Kicad_Forge_ID() == "PRE-lib-a-sym-0");
        auto sfl = storage::RelationshipRepository(session).find_footprint_for_symbol("lib-a-sym-0");
        REQUIRE(sfl.has_value());
        CHECK(*sfl == std::optional<core::Uuid>{"fp-0"});

        REQUIRE(sqlite3_exec(h, "VACUUM", nullptr, nullptr, nullptr) == SQLITE_OK);
        REQUIRE(sqlite3_exec(h, "PRAGMA wal_checkpoint(TRUNCATE)", nullptr, nullptr, nullptr) ==
                SQLITE_OK);
    }

    const auto slim_size = std::filesystem::file_size(path);
    CHECK(slim_size < bloated_size);

    // 3. 再次重开 v7 库：绝不重建已移除的 5 个索引，且完整性和外键均干净
    {
        auto reopened = storage::Database::open(path, "");
        REQUIRE(reopened.has_value());
        CHECK((*reopened)->schema_version() == 7);
        CHECK((*reopened)->data_version() == 5);
        auto session = (*reopened)->session();
        sqlite3* h = session.handle();
        for (const char* idx : removed_indexes)
            CHECK_FALSE(has_index(h, idx));
        sqlite3_stmt* st = nullptr;
        REQUIRE(sqlite3_prepare_v2(h, "PRAGMA integrity_check", -1, &st, nullptr) == SQLITE_OK);
        REQUIRE(sqlite3_step(st) == SQLITE_ROW);
        CHECK(std::string(reinterpret_cast<const char*>(sqlite3_column_text(st, 0))) == "ok");
        sqlite3_finalize(st);
        st = nullptr;
        REQUIRE(sqlite3_prepare_v2(h, "PRAGMA foreign_key_check", -1, &st, nullptr) == SQLITE_OK);
        CHECK(sqlite3_step(st) == SQLITE_DONE);
        sqlite3_finalize(st);
    }
}

TEST_CASE("PHASE3 direct JSON serialization matches nlohmann reference for properties, escaping, Unicode, pins, empty pins, and non-finite coords")
{
    test_support::TempDirectory temp;
    auto opened = storage::Database::open(temp.path() / "phase3-json-equiv.db", "");
    REQUIRE(opened.has_value());
    auto& db = **opened;

    auto read_raw_json = [&](storage::DbSession& s, const char* table,
                             const std::string& id) -> std::string
    {
        sqlite3_stmt* st = nullptr;
        const std::string sql = std::string("SELECT properties_json FROM ") + table + " WHERE id=?1";
        REQUIRE(sqlite3_prepare_v2(s.handle(), sql.c_str(), -1, &st, nullptr) == SQLITE_OK);
        REQUIRE(sqlite3_bind_text(st, 1, id.c_str(), -1, SQLITE_TRANSIENT) == SQLITE_OK);
        REQUIRE(sqlite3_step(st) == SQLITE_ROW);
        const auto* txt = reinterpret_cast<const char*>(sqlite3_column_text(st, 0));
        std::string out = txt ? txt : "";
        sqlite3_finalize(st);
        return out;
    };

    auto reference_symbol_json = [](const core::Symbol& sym) -> std::string
    {
        auto props = sym.properties();
        if (sym.pins().empty())
            props.erase("_pins_json");
        else
        {
            nlohmann::json pins_arr = nlohmann::json::array();
            for (const auto& p : sym.pins())
            {
                nlohmann::json pj;
                pj["name"] = p.name;
                pj["number"] = p.number;
                pj["electrical_type"] = p.electrical_type;
                pj["x"] = p.x;
                pj["y"] = p.y;
                pins_arr.push_back(std::move(pj));
            }
            props["_pins_json"] = pins_arr.dump();
        }
        if (props.empty())
            return "{}";
        nlohmann::json j = nlohmann::json::object();
        for (const auto& [k, v] : props)
            j[k] = v;
        return j.dump();
    };

    auto session = db.session();
    core::LibraryMeta lib;
    lib.id = "lib-json";
    lib.name = "JsonLib";
    lib.file_path = temp.path() / "json.kicad_sym";
    REQUIRE(storage::LibraryRepository(session).insert(lib).has_value());

    storage::SymbolRepository syms(session);
    core::Symbol s;
    s.set_id("sym-json-1");
    s.set_library_id(lib.id);
    s.set_name("EscapedPart");
    s.set_lib_id("JsonLib:EscapedPart");
    s.set_property("Quote\\Backslash", std::string("a\"b\\c\b\f\n\r\t") + std::string("\x01\x1f", 2));
    s.set_property("中文属性", "电阻器 Ω ±1% 🚀");
    s.set_property("EmptyVal", "");
    s.set_property("_pins_json", "stale-should-be-replaced");
    s.add_pin({.number = "1", .name = "VCC/\"电源\"", .electrical_type = "power_in", .x = 0.0, .y = -0.0});
    s.add_pin({.number = "A1", .name = "LINE\nBREAK\\TAB\t", .electrical_type = "bidirectional", .x = 2.54, .y = -10.0});
    s.add_pin({.number = "98", .name = "DECIMAL", .electrical_type = "input", .x = 0.0001, .y = 1000000.0});
    s.add_pin({.number = "99", .name = "EXTREME", .electrical_type = "passive", .x = 1e-7, .y = 1e20});

    auto inserted = syms.insert(s);
    REQUIRE(inserted.has_value());

    const std::string actual_raw = read_raw_json(session, "symbols", s.id());
    const std::string ref_raw = reference_symbol_json(s);
    CHECK(actual_raw == ref_raw);
    CHECK(actual_raw.find("0.0001") != std::string::npos);
    CHECK(nlohmann::json::parse(actual_raw) == nlohmann::json::parse(ref_raw));

    auto reloaded = syms.find_by_id(s.id());
    REQUIRE(reloaded.has_value());
    CHECK(reloaded->properties().at("Quote\\Backslash") == s.properties().at("Quote\\Backslash"));
    CHECK(reloaded->properties().at("中文属性") == "电阻器 Ω ±1% 🚀");
    CHECK(reloaded->properties().at("EmptyVal").empty());
    CHECK_FALSE(reloaded->properties().contains("_pins_json"));
    REQUIRE(reloaded->pins().size() == 4);
    CHECK(reloaded->pins()[0].name == "VCC/\"电源\"");
    CHECK(reloaded->pins()[1].name == "LINE\nBREAK\\TAB\t");
    CHECK(reloaded->pins()[1].x == doctest::Approx(2.54));
    CHECK(reloaded->pins()[1].y == doctest::Approx(-10.0));
    CHECK(reloaded->pins()[2].x == doctest::Approx(0.0001));
    CHECK(reloaded->pins()[2].y == doctest::Approx(1000000.0));
    CHECK(reloaded->pins()[3].x == doctest::Approx(1e-7));
    CHECK(reloaded->pins()[3].y == doctest::Approx(1e20));

    // 非有限浮点坐标（NaN / Inf）与 nlohmann::json::dump() 一致输出为 null
    {
        core::Symbol nf;
        nf.set_id("sym-json-nonfinite");
        nf.set_library_id(lib.id);
        nf.set_name("NonFinitePart");
        nf.set_lib_id("JsonLib:NonFinitePart");
        nf.add_pin({"NONFINITE", "100", "unspecified",
                    std::numeric_limits<double>::quiet_NaN(),
                    std::numeric_limits<double>::infinity()});
        REQUIRE(syms.insert(nf).has_value());
        const std::string nf_actual = read_raw_json(session, "symbols", nf.id());
        const std::string nf_ref = reference_symbol_json(nf);
        CHECK(nf_actual == nf_ref);
    }

    // 清空 pins 后 update 必须清除旧 _pins_json（防止幽灵引脚复活）
    core::Symbol empty_pins;
    empty_pins.set_id(reloaded->id());
    empty_pins.set_library_id(reloaded->library_id());
    empty_pins.set_name(reloaded->name());
    empty_pins.set_lib_id(reloaded->lib_id());
    for (const auto& [k, v] : reloaded->properties())
        empty_pins.set_property(k, v);
    empty_pins.set_property("_pins_json", "stale-ghost");
    REQUIRE(syms.update(empty_pins).has_value());
    const std::string cleared_raw = read_raw_json(session, "symbols", s.id());
    CHECK(cleared_raw == reference_symbol_json(empty_pins));
    auto reloaded_empty = syms.find_by_id(s.id());
    REQUIRE(reloaded_empty.has_value());
    CHECK(reloaded_empty->pins().empty());
    CHECK_FALSE(reloaded_empty->properties().contains("_pins_json"));

    // Footprint properties_to_json 等价核对
    storage::FootprintRepository fps(session);
    core::Footprint fp;
    fp.set_id("fp-json-1");
    fp.set_name("SOIC-8");
    fp.set_property("Desc", "贴片\"封装\"\\0.65mm\n第二行");
    fp.set_property("Control", std::string("\x02\x0b", 2));
    REQUIRE(fps.insert(fp).has_value());
    nlohmann::json ref_fp = nlohmann::json::object();
    for (const auto& [k, v] : fp.properties())
        ref_fp[k] = v;
    const std::string fp_before_invalid = read_raw_json(session, "footprints", fp.id());
    CHECK(fp_before_invalid == ref_fp.dump());

    // 严格 RFC 3629 UTF-8 校验：非法字节序列（孤立续字节/过长编码/代理项/超 U+10FFFF/截断序列）
    // 必须拒绝整行写入且不破坏原有行
    const std::array<std::string, 5> bad_utf8 = {
        std::string("\x80", 1),
        std::string("\xC0\xAF", 2),
        std::string("\xED\xA0\x80", 3),
        std::string("\xF4\x90\x80\x80", 4),
        std::string("\xE2\x82", 2),
    };
    const std::string sym_before_invalid = read_raw_json(session, "symbols", s.id());
    for (std::size_t idx = 0; idx < bad_utf8.size(); ++idx)
    {
        const auto& bad = bad_utf8[idx];
        // Symbol property key
        {
            core::Symbol bad_sym;
            bad_sym.set_id("sym-bad-key-" + std::to_string(idx));
            bad_sym.set_library_id(lib.id);
            bad_sym.set_name("BadKey_" + std::to_string(idx));
            bad_sym.set_lib_id("JsonLib:BadKey_" + std::to_string(idx));
            bad_sym.set_property(bad, "ok");
            auto r = syms.insert(bad_sym);
            CHECK_FALSE(r.has_value());
            CHECK(r.error().kind() == util::Error::Kind::ValidationError);
            CHECK_FALSE(syms.find_by_id(bad_sym.id()).has_value());
        }
        // Symbol property value on update must preserve existing row
        {
            core::Symbol bad_upd = empty_pins;
            bad_upd.set_property("Note", bad);
            auto r = syms.update(bad_upd);
            CHECK_FALSE(r.has_value());
            CHECK(r.error().kind() == util::Error::Kind::ValidationError);
            CHECK(read_raw_json(session, "symbols", s.id()) == sym_before_invalid);
        }
        // Pin name / number / electrical_type
        for (int field = 0; field < 3; ++field)
        {
            core::Symbol bad_pin = empty_pins;
            core::PinDefinition p{.number = "1", .name = "P1", .electrical_type = "passive", .x = 0.0, .y = 0.0};
            if (field == 0) p.name = bad;
            else if (field == 1) p.number = bad;
            else p.electrical_type = bad;
            bad_pin.add_pin(std::move(p));
            auto r = syms.update(bad_pin);
            CHECK_FALSE(r.has_value());
            CHECK(r.error().kind() == util::Error::Kind::ValidationError);
            CHECK(read_raw_json(session, "symbols", s.id()) == sym_before_invalid);
        }
        // Footprint property key & value
        {
            core::Footprint bad_fp = fp;
            bad_fp.set_property("BadVal", bad);
            auto r = fps.update(bad_fp);
            CHECK_FALSE(r.has_value());
            CHECK(r.error().kind() == util::Error::Kind::ValidationError);
            CHECK(read_raw_json(session, "footprints", fp.id()) == fp_before_invalid);

            core::Footprint bad_fp_ins;
            bad_fp_ins.set_id("fp-bad-key-" + std::to_string(idx));
            bad_fp_ins.set_name("BadFp_" + std::to_string(idx));
            bad_fp_ins.set_property(bad, "ok");
            auto ri = fps.insert(bad_fp_ins);
            CHECK_FALSE(ri.has_value());
            CHECK(ri.error().kind() == util::Error::Kind::ValidationError);
            CHECK_FALSE(fps.find_by_id(bad_fp_ins.id()).has_value());
        }
    }

    sqlite3_stmt* st = nullptr;
    REQUIRE(sqlite3_prepare_v2(session.handle(), "PRAGMA main.synchronous", -1, &st, nullptr) == SQLITE_OK);
    REQUIRE(sqlite3_step(st) == SQLITE_ROW);
    CHECK(sqlite3_column_int(st, 0) == 2);  // FULL 绝不降级
    sqlite3_finalize(st);
    st = nullptr;
    REQUIRE(sqlite3_prepare_v2(session.handle(), "PRAGMA temp_store", -1, &st, nullptr) == SQLITE_OK);
    REQUIRE(sqlite3_step(st) == SQLITE_ROW);
    CHECK(sqlite3_column_int(st, 0) == 2);  // MEMORY，早于 TEMP 版本跟踪建立
    sqlite3_finalize(st);
    st = nullptr;
    REQUIRE(sqlite3_prepare_v2(session.handle(), "PRAGMA integrity_check", -1, &st, nullptr) == SQLITE_OK);
    REQUIRE(sqlite3_step(st) == SQLITE_ROW);
    CHECK(std::string(reinterpret_cast<const char*>(sqlite3_column_text(st, 0))) == "ok");
    sqlite3_finalize(st);
    st = nullptr;
    REQUIRE(sqlite3_prepare_v2(session.handle(), "PRAGMA foreign_key_check", -1, &st, nullptr) == SQLITE_OK);
    CHECK(sqlite3_step(st) == SQLITE_DONE);
    sqlite3_finalize(st);
}
