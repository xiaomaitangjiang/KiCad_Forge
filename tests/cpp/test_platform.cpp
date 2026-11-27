#define DOCTEST_CONFIG_IMPLEMENT_WITH_MAIN
#include <doctest/doctest.h>

#include "interface/api/app_info_route.h"
#include "interface/api/log_directory_route.h"
#include "util/platform.h"
#include <chrono>
#include <fstream>
#include <stdexcept>
#include <thread>

namespace
{
struct HttpServerFixture
{
    httplib::Server server;
    std::thread worker;

    ~HttpServerFixture()
    {
        server.stop();
        if (worker.joinable()) worker.join();
    }
};

// Starts the fixture on a local port and returns a ready client.
struct ReadyServer
{
    HttpServerFixture fixture;
    int port = 0;
    httplib::Client client;

    ReadyServer()
        : port(fixture.server.bind_to_any_port("127.0.0.1")),
          client("127.0.0.1", port)
    {
        fixture.worker = std::thread([&] { fixture.server.listen_after_bind(); });
        fixture.server.wait_until_ready();
        client.set_connection_timeout(3);
        client.set_read_timeout(3);
    }
};
}

TEST_CASE("log directory HTTP endpoint opens the application data directory and reports failures")
{
    int calls = 0;
    std::string opened_path;
    bool open_succeeds = true;
    bool throws = false;
    HttpServerFixture fixture;
    SUBCASE("successful open") {}
    SUBCASE("system opener refuses the directory") { open_succeeds = false; }
    SUBCASE("system opener throws") { throws = true; }

    kforge::api::register_log_directory_route(fixture.server,
        [&](const std::string& path)
        {
            ++calls;
            opened_path = path;
            if (throws) throw std::runtime_error("test opener failure");
            return open_succeeds;
        });
    const int port = fixture.server.bind_to_any_port("127.0.0.1");
    REQUIRE(port > 0);
    fixture.worker = std::thread([&] { fixture.server.listen_after_bind(); });
    fixture.server.wait_until_ready();
    httplib::Client client("127.0.0.1", port);
    client.set_connection_timeout(3);
    client.set_read_timeout(3);

    // Only the application's log directory may be opened, even if a client
    // sends an arbitrary path. No actual file manager is launched by this test.
    const auto response = client.Post("/api/open-log-dir", R"({"path":"untrusted-directory"})",
                                      "application/json");
    REQUIRE(response);
    CHECK(response->status == 200);
    CHECK(response->get_header_value("Content-Type") == "application/json");
    const auto result = nlohmann::json::parse(response->body);
    CHECK(result.at("ok") == (open_succeeds && !throws));
    if (throws)
        CHECK(result.at("error") == "Could not open the log directory: test opener failure");
    else if (!open_succeeds)
        CHECK(result.at("error") == "Could not open the log directory");
    else
        CHECK_FALSE(result.contains("error"));

    const auto read_response = client.Get("/api/open-log-dir");
    REQUIRE(read_response);
    CHECK(read_response->status == 404);

    fixture.server.stop();
    fixture.worker.join();
    CHECK(calls == 1);
    CHECK(opened_path == kforge::util::get_data_dir());
}

TEST_CASE("macOS bundle resolves immutable resources and writable user data separately")
{
    const std::filesystem::path exe = "/Applications/KiCad Forge.app/Contents/MacOS";
    CHECK(kforge::util::get_resource_dir(exe) ==
          std::filesystem::path("/Applications/KiCad Forge.app/Contents/Resources"));
    const char* home = std::getenv("HOME");
    if (home)
        CHECK(std::filesystem::path(kforge::util::get_data_dir(exe)) ==
              std::filesystem::path(home) / "Library/Application Support/KiCad_Forge/data");
    CHECK(kforge::util::get_python_executable(exe) ==
          std::filesystem::path("/Applications/KiCad Forge.app/Contents/Helpers/python/bin/python3"));
}

TEST_CASE("ordinary and similarly named directories preserve portable resource layout")
{
    for (const auto* dir : {"/tmp/build", "/tmp/app/Contents/MacOS", "/tmp/app.app/MacOS"})
        CHECK(kforge::util::get_resource_dir(dir) == std::filesystem::path(dir));
    CHECK_FALSE(kforge::util::get_exe_dir().empty());
    CHECK_FALSE(kforge::util::get_data_dir().empty());
}

TEST_CASE("installed distributions resolve private Python even when its executable is missing")
{
    const auto root = std::filesystem::temp_directory_path() /
        ("kforge-private-python-" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
    std::filesystem::create_directories(root);
    struct Cleanup
    {
        std::filesystem::path path;
        ~Cleanup() { std::error_code error; std::filesystem::remove_all(path, error); }
    } cleanup{root};
    std::ofstream(root / "kforge-distribution.json") << "{}";
#ifdef _WIN32
    CHECK(kforge::util::get_python_executable(root) == root / "runtime/python/python.exe");
#else
    CHECK(kforge::util::get_python_executable(root) == root / "runtime/python/bin/python3");
#endif
    std::filesystem::remove(root / "kforge-distribution.json");
    std::filesystem::create_directories(root / "runtime/python");
#ifdef _WIN32
    CHECK(kforge::util::get_python_executable(root) == root / "runtime/python/python.exe");
#else
    CHECK(kforge::util::get_python_executable(root) == root / "runtime/python/bin/python3");
#endif
}

TEST_CASE("app info endpoint reports the application version and data directory")
{
    ReadyServer ready;
    kforge::api::register_app_info_route(ready.fixture.server);

    const auto response = ready.client.Get("/api/app-info");
    REQUIRE(response);
    CHECK(response->status == 200);
    CHECK(response->get_header_value("Content-Type") == "application/json");
    const auto result = nlohmann::json::parse(response->body);
    CHECK(result.at("ok") == true);
    CHECK(result.at("version") == kforge::kAppVersion);
    CHECK(result.at("log_dir") == kforge::util::get_data_dir());

    const auto wrong_method = ready.client.Post("/api/app-info", "{}", "application/json");
    REQUIRE(wrong_method);
    CHECK(wrong_method->status == 404);
}

TEST_CASE("open url endpoint only hands allow-listed http(s) URLs to the opener")
{
    std::string opened;
    int calls = 0;
    bool open_succeeds = true;
    ReadyServer ready;
    kforge::api::register_open_url_route(ready.fixture.server,
        [&](const std::string& url)
        {
            ++calls;
            opened = url;
            return open_succeeds;
        });

    const auto post = [&](const std::string& body)
    { return ready.client.Post("/api/open-url", body, "application/json"); };

    SUBCASE("valid https URL is opened verbatim")
    {
        const auto response = post(R"({"url":"https://github.com/xiaomaitangjiang/KiCad_Forge"})");
        REQUIRE(response);
        CHECK(response->status == 200);
        const auto result = nlohmann::json::parse(response->body);
        CHECK(result.at("ok") == true);
        CHECK_FALSE(result.contains("error"));
        CHECK(calls == 1);
        CHECK(opened == "https://github.com/xiaomaitangjiang/KiCad_Forge");
    }
    SUBCASE("valid http URL with a path is opened")
    {
        const auto response = post(R"({"url":"http://example.com/releases/latest"})");
        REQUIRE(response);
        const auto result = nlohmann::json::parse(response->body);
        CHECK(result.at("ok") == true);
        CHECK(calls == 1);
        CHECK(opened == "http://example.com/releases/latest");
    }
    SUBCASE("uppercase scheme is still http(s) only")
    {
        const auto response = post(R"({"url":"HTTPS://Example.COM"})");
        REQUIRE(response);
        const auto result = nlohmann::json::parse(response->body);
        CHECK(result.at("ok") == true);
        CHECK(calls == 1);
        CHECK(opened == "HTTPS://Example.COM");
    }
    SUBCASE("file scheme is rejected without calling the opener")
    {
        const auto response = post(R"({"url":"file:///C:/Windows/System32/cmd.exe"})");
        REQUIRE(response);
        const auto result = nlohmann::json::parse(response->body);
        CHECK(result.at("ok") == false);
        CHECK(result.at("error") == "URL is not allowed");
        CHECK(calls == 0);
    }
    SUBCASE("javascript scheme is rejected")
    {
        const auto response = post(R"x({"url":"javascript:alert(1)"})x");
        REQUIRE(response);
        const auto result = nlohmann::json::parse(response->body);
        CHECK(result.at("ok") == false);
        CHECK(calls == 0);
    }
    SUBCASE("whitespace and control characters are rejected")
    {
        const auto response = post(R"({"url":"https://example.com/a b"})");
        REQUIRE(response);
        const auto result = nlohmann::json::parse(response->body);
        CHECK(result.at("ok") == false);
        CHECK(calls == 0);
    }
    SUBCASE("userinfo is rejected")
    {
        const auto response = post(R"({"url":"https://user:pass@example.com"})");
        REQUIRE(response);
        const auto result = nlohmann::json::parse(response->body);
        CHECK(result.at("ok") == false);
        CHECK(calls == 0);
    }
    SUBCASE("scheme-only URL without a host is rejected")
    {
        const auto response = post(R"({"url":"https://"})");
        REQUIRE(response);
        const auto result = nlohmann::json::parse(response->body);
        CHECK(result.at("ok") == false);
        CHECK(calls == 0);
    }
    SUBCASE("missing url field is rejected")
    {
        const auto response = post("{}");
        REQUIRE(response);
        const auto result = nlohmann::json::parse(response->body);
        CHECK(result.at("ok") == false);
        CHECK(calls == 0);
    }
    SUBCASE("broken JSON is rejected")
    {
        const auto response = post("not-json");
        REQUIRE(response);
        const auto result = nlohmann::json::parse(response->body);
        CHECK(result.at("ok") == false);
        CHECK(result.at("error") == "URL is not allowed");
        CHECK(calls == 0);
    }
    SUBCASE("opener failure keeps the ok:false shape")
    {
        open_succeeds = false;
        const auto response = post(R"({"url":"https://example.com"})");
        REQUIRE(response);
        const auto result = nlohmann::json::parse(response->body);
        CHECK(result.at("ok") == false);
        CHECK(result.at("error") == "Could not open the URL");
        CHECK(calls == 1);
    }

    const auto wrong_method = ready.client.Get("/api/open-url");
    REQUIRE(wrong_method);
    CHECK(wrong_method->status == 404);
}
