// Tests for kforge::util logging: level mapping, formatting, and
// source_location correctness (must point at the call site, not logger.h).
#define DOCTEST_CONFIG_IMPLEMENT_WITH_MAIN
#include <doctest/doctest.h>

#include "../src/util/logger.h"
#include "../support/test_environment.h"

#include <memory>
#include <fstream>
#include <set>
#include <thread>
#include <string>
#include <vector>

#include <spdlog/sinks/callback_sink.h>
#include <spdlog/spdlog.h>

namespace
{
struct Entry
{
    std::string payload;
    spdlog::level::level_enum lvl;
    int line;
    std::string file;
};

std::vector<Entry> g_msgs;

// Must install a default logger before any log call — spdlog dereferences
// default_logger_raw() which is null until set.
void capture()
{
    g_msgs.clear();
    auto sink = std::make_shared<spdlog::sinks::callback_sink_mt>(
        [](const spdlog::details::log_msg& m)
        {
            g_msgs.push_back({std::string(m.payload.data(), m.payload.size()),
                              m.level, m.source.line,
                              m.source.filename != nullptr ? m.source.filename : ""});
        });
    auto logger = std::make_shared<spdlog::logger>("test", sink);
    logger->set_level(spdlog::level::debug);
    spdlog::set_default_logger(logger);
}
}  // namespace

struct LoggerFixture
{
    test_support::RestoreDefaultLogger restore;
    LoggerFixture() { capture(); }
};

TEST_CASE_FIXTURE(LoggerFixture, "level mapping + payload")
{
    kforge::util::log_debug{}("d");
    kforge::util::log_info{}("i");
    kforge::util::log_warn{}("w");
    kforge::util::log_error{}("e");
    REQUIRE_EQ(g_msgs.size(), 4u);
    CHECK(g_msgs[0].lvl == spdlog::level::debug);
    CHECK(g_msgs[1].lvl == spdlog::level::info);
    CHECK(g_msgs[2].lvl == spdlog::level::warn);
    CHECK(g_msgs[3].lvl == spdlog::level::err);
    CHECK_EQ(g_msgs[0].payload, "d");
    CHECK_EQ(g_msgs[1].payload, "i");
    CHECK_EQ(g_msgs[2].payload, "w");
    CHECK_EQ(g_msgs[3].payload, "e");
}

TEST_CASE_FIXTURE(LoggerFixture, "formatting with args")
{
    kforge::util::log_info{}("payload {} {}", 1, "x");
    REQUIRE_FALSE(g_msgs.empty());
    CHECK_EQ(g_msgs.back().payload, "payload 1 x");
}

TEST_CASE_FIXTURE(LoggerFixture, "error location == call site")
{
    int expected = __LINE__;
    kforge::util::log_error{}("loc marker {}", 7);  // must stay directly below
    REQUIRE_FALSE(g_msgs.empty());
    auto& e = g_msgs.back();
    CHECK_EQ(e.line, expected + 1);
    CHECK(e.file.find("test_logger.cpp") != std::string::npos);
    CHECK(e.file.find("logger.h") == std::string::npos);
}

TEST_CASE_FIXTURE(LoggerFixture, "info has no location")
{
    kforge::util::log_info{}("plain");
    REQUIRE_FALSE(g_msgs.empty());
    CHECK_EQ(g_msgs.back().line, 0);
    CHECK(g_msgs.back().file.empty());
}

TEST_CASE_FIXTURE(LoggerFixture, "zero-arg call")
{
    kforge::util::log_warn{}("bare");
    REQUIRE_FALSE(g_msgs.empty());
    CHECK_EQ(g_msgs.back().payload, "bare");
}

TEST_CASE("production logger uses one worker and drains before returning")
{
    test_support::TempDirectory dir;
    test_support::RestoreDefaultLogger restore;
    for (int cycle = 0; cycle < 3; ++cycle)
    {
        const auto folder = dir.path() / std::to_string(cycle);
        std::filesystem::create_directories(folder);
        const auto crash = folder / "crash.log";
        std::ofstream(crash) << "previous crash";
        std::filesystem::last_write_time(crash, std::filesystem::file_time_type::clock::now()
                                                - std::chrono::hours(24 * 8));
        kforge::util::init_logger((folder / "forge.log").string());
        auto logger = spdlog::default_logger();
        std::set<std::thread::id> workers;
        const auto main_thread = std::this_thread::get_id();
        logger->sinks().back() = std::make_shared<spdlog::sinks::callback_sink_mt>(
            [&](const spdlog::details::log_msg& message) {
                workers.insert(std::this_thread::get_id());
                if (std::string_view(message.payload.data(), message.payload.size()) == "tail" &&
                    std::this_thread::get_id() != main_thread)
                    kforge::util::shutdown_logger();
            });
        logger->set_pattern("%v");
        std::vector<std::thread> producers;
        for (int i = 0; i < 8; ++i)
            producers.emplace_back([i] {
                for (int j = 0; j < 500; ++j)
                    kforge::util::log_debug{}("{}", i * 500 + j);
            });
        // Apple's libc++ hides std::jthread behind _LIBCPP_ENABLE_EXPERIMENTAL,
        // so join the workers explicitly before the shutdown sequence.
        for (auto& producer : producers) producer.join();
        producers.clear();
        kforge::util::log_debug{}("tail");
        kforge::util::shutdown_logger();
        REQUIRE(workers.size() == 1);
        CHECK(std::filesystem::exists(crash));
        CHECK(*workers.begin() != main_thread);
        std::set<std::string> messages;
        std::size_t count = 0;
        for (const auto& item : std::filesystem::directory_iterator(folder))
        {
            if (item.path() == crash) continue;
            std::ifstream stream(item.path());
            for (std::string line; std::getline(stream, line); ++count)
                messages.insert(line);
        }
        REQUIRE(count == 4001);
        CHECK(messages.contains("tail"));
        for (int i = 0; i < 4000; ++i)
            REQUIRE(messages.contains(std::to_string(i)));
        CHECK_NOTHROW(kforge::util::log_warn{}("logger is closed"));
        CHECK_NOTHROW(kforge::util::log_error{}("logger is closed"));
        CHECK_NOTHROW(kforge::util::log_debug{}("logger is closed"));
        CHECK_NOTHROW(kforge::util::log_info{}("logger is closed"));
    }
}
