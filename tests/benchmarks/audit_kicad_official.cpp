#define DOCTEST_CONFIG_IMPLEMENT_WITH_MAIN
#include "../cpp/workflows_fixture.h"

TEST_CASE("KICAD official symbol library full audit meets generic rule coverage with zero conflicts and zero PCRE2 limits")
{
    const char* env_dir = std::getenv("KFORGE_KICAD_SYMBOLS_DIR");
    if (env_dir == nullptr || *env_dir == '\0')
        return;

    const fs::path sym_dir(env_dir);
    REQUIRE(fs::exists(sym_dir));
    REQUIRE(fs::is_directory(sym_dir));

    u04a_load_full_registry();
    test_support::TempDirectory temp;
    classifier::TypeMatchingStore store;
    REQUIRE(store.load((temp.path() / "matching.json").string(), u04a_project_seed_path().string()).has_value());
    const auto snapshot = store.current();

    std::vector<fs::path> lib_files;
    for (const auto& entry : fs::directory_iterator(sym_dir))
    {
        if (entry.is_regular_file() && entry.path().extension() == ".kicad_sym")
            lib_files.push_back(entry.path());
    }
    std::sort(lib_files.begin(), lib_files.end());
    REQUIRE_FALSE(lib_files.empty());

    std::size_t total = 0;
    std::size_t matched = 0;
    std::size_t unmatched = 0;
    std::size_t documented = 0;
    std::size_t documented_unmatched = 0;
    std::size_t conflicts = 0;
    std::size_t eval_limit = 0;
    std::size_t eval_error = 0;
    std::size_t too_long = 0;
    std::map<std::string, std::size_t> type_counts;

    const auto start = std::chrono::steady_clock::now();
    for (const auto& lib_path : lib_files)
    {
        auto parsed = parser::SymbolLibParser::parse(lib_path);
        if (!parsed)
        {
            MESSAGE("Parse failed for ", lib_path.string(), ": ", parsed.error().format_message());
            REQUIRE(parsed.has_value());
        }
        const std::string lib_stem = lib_path.stem().string();
        for (const auto& sym : parsed->items)
        {
            ++total;
            const bool has_text = !sym.description().empty() ||
                !sym.property("keywords").value_or("").empty();
            documented += has_text;
            const auto decision = snapshot->evaluate(classifier::MatchSample::from_symbol(sym));
            switch (decision.status)
            {
                case classifier::MatchStatus::Matched:
                    ++matched;
                    ++type_counts[decision.type_id];
                    break;
                case classifier::MatchStatus::Unmatched:
                    ++unmatched;
                    documented_unmatched += has_text;
                    MESSAGE((std::string_view(has_text ? "[UNMATCHED_TEXT] " : "[UNMATCHED] ")), lib_stem, "/", sym.name(),
                                " ref=", sym.property("reference").value_or("<none>"),
                                " desc=", sym.description(),
                                " kw=", sym.property("keywords").value_or(""));
                    break;
                case classifier::MatchStatus::Conflict:
                    ++conflicts;
                    if (conflicts <= 20)
                        MESSAGE("[CONFLICT] ", lib_stem, "/", sym.name(), " -> ", decision.reason);
                    break;
                case classifier::MatchStatus::EvaluationLimit:
                    ++eval_limit;
                    MESSAGE("[EVAL_LIMIT] ", lib_stem, "/", sym.name(), " -> ", decision.reason);
                    break;
                case classifier::MatchStatus::EvaluationError:
                    ++eval_error;
                    MESSAGE("[EVAL_ERROR] ", lib_stem, "/", sym.name(), " -> ", decision.reason);
                    break;
                case classifier::MatchStatus::InputTooLong:
                    ++too_long;
                    MESSAGE("[TOO_LONG] ", lib_stem, "/", sym.name(), " -> ", decision.reason);
                    break;
            }
        }
    }
    const auto elapsed_ms =
        std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - start)
            .count();
    const double pct = total > 0 ? (static_cast<double>(matched) * 100.0 / static_cast<double>(total)) : 0.0;
    std::printf("[KICAD_AUDIT] files=%zu total=%zu matched=%zu (%.3f%%) unmatched=%zu "
                "conflicts=%zu limit=%zu err=%zu too_long=%zu elapsed_ms=%lld\n",
                lib_files.size(), total, matched, pct, unmatched, conflicts, eval_limit, eval_error,
                too_long, static_cast<long long>(elapsed_ms));
    for (const auto& [tid, cnt] : type_counts)
        std::printf("[KICAD_TYPE] %-20s %zu\n", tid.c_str(), cnt);
    std::fflush(stdout);

    std::printf("[KICAD_AUDIT] documented=%zu documented_unmatched=%zu\n", documented, documented_unmatched);
    REQUIRE(lib_files.size() == 222);
    REQUIRE(total == 22776);
    REQUIRE(documented > 0);
    CHECK(conflicts == 0);
    CHECK(eval_limit == 0);
    CHECK(eval_error == 0);
    CHECK(too_long == 0);
    CHECK(matched * 1000 >= total * 985);
    CHECK(documented_unmatched * 1000 <= documented);
}
