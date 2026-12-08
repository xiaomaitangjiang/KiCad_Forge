#define DOCTEST_CONFIG_IMPLEMENT_WITH_MAIN
#include <doctest/doctest.h>

#include "core/db/source_key.h"
#include "interface/api/app_info_route.h"
#include "interface/api/log_directory_route.h"
#include "interface/service/import/source_path.h"
#include "platform/kicad_detect.h"
#include "util/platform.h"
#include <chrono>
#include <fstream>
#include <stdexcept>
#include <thread>
#ifdef _WIN32
#include <windows.h>
#endif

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
          std::filesystem::path("/Applications/KiCad Forge.app/Contents/Resources/python/bin/python3"));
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

namespace
{
struct ScopedTempDir
{
    std::filesystem::path root;
    ScopedTempDir()
    {
        const auto suffix = std::to_string(std::chrono::steady_clock::now().time_since_epoch().count());
        root = std::filesystem::temp_directory_path() / ("kforge-platform-test-" + suffix);
        std::filesystem::create_directories(root);
    }
    ~ScopedTempDir()
    {
        std::error_code ec;
        std::filesystem::remove_all(root, ec);
    }
};
}  // namespace

TEST_CASE("KiCad detector version parsing, filtering, and official path rules")
{
    using namespace kforge::platform::detail;

    CHECK(parse_version(L"10.0.4") == std::vector<int>{10, 0, 4});
    CHECK(parse_version(L"KiCad 9.0") == std::vector<int>{9, 0});
    CHECK(parse_version(L"KiCad 10.0") == std::vector<int>{10, 0});
    CHECK(parse_version(L"no version").empty());
    CHECK(compare_versions({10, 0}, {9, 0}) > 0);
    CHECK(compare_versions({10, 0, 4}, {10, 0}) > 0);
    CHECK(compare_versions({9, 99}, {10, 0}) < 0);
    CHECK(compare_versions({10, 0}, {10, 0, 0}) == 0);

    CHECK(is_kicad_entry(L"KiCad 10.0", L"KiCad"));
    CHECK(is_kicad_entry(L"KiCad 9.0", L""));
    CHECK(is_kicad_entry(L"KiCad (64-bit)", L""));
    CHECK(is_kicad_entry(L"KiCad", L""));
    CHECK(is_kicad_entry(L"KiCad Nightly", L"KiCad"));
    CHECK_FALSE(is_kicad_entry(L"KiCad Forge", L""));
    CHECK_FALSE(is_kicad_entry(L"KiCad Helper", L"ThirdParty"));

    CHECK(parse_command_exe(LR"("D:\Program Files\KiCad\10.0\uninstall.exe" /allusers)") ==
          LR"(D:\Program Files\KiCad\10.0\uninstall.exe)");
    CHECK(parse_command_exe(LR"(D:\Program Files\KiCad\10.0\uninstall.exe /S)") ==
          LR"(D:\Program Files\KiCad\10.0\uninstall.exe)");
    CHECK(parse_icon_path(LR"(D:\Program Files\KiCad\10.0\bin/kicad.exe,0)") ==
          LR"(D:\Program Files\KiCad\10.0\bin/kicad.exe)");
    CHECK(parse_icon_path(LR"("D:\Program Files\KiCad\10.0\bin\kicad.exe",-1)") ==
          LR"(D:\Program Files\KiCad\10.0\bin\kicad.exe)");

    CHECK(kforge::storage::is_official_kicad_utf8("D:/Program Files/KiCad/10.0/share/kicad/symbols"));
    CHECK(kforge::storage::is_official_kicad_utf8("/opt/中文路径/share/kicad/footprints"));
#ifdef _WIN32
    CHECK(kforge::storage::is_official_kicad_utf8("D:\\中文路径\\Share\\KiCad\\footprints"));
#endif
    CHECK_FALSE(kforge::storage::is_official_kicad_utf8("D:/my_share/kicad_user/symbols"));
    CHECK_FALSE(kforge::storage::is_official_kicad_utf8(""));
}

TEST_CASE("KiCad detector cross-platform directory helpers handle subdirs and UTF-8 paths")
{
    using namespace kforge::platform::detail;
    ScopedTempDir temp;
    const auto share = temp.root / std::filesystem::path(u8"中文KiCad") / "share" / "kicad";
    std::filesystem::create_directories(share);
    CHECK_FALSE(has_library_subdirs(share));
    std::filesystem::create_directories(share / "symbols");
    CHECK(has_library_subdirs(share));

    const auto with_slash = share / "";
    const std::string normalized = path_to_utf8_generic(with_slash);
    CHECK_FALSE(normalized.empty());
    CHECK(normalized.back() != '/');
    CHECK(normalized.find("中文KiCad/share/kicad") != std::string::npos);
}

#ifdef _WIN32
TEST_CASE("KiCad detector prefers valid higher version and populated directories with UTF-8 paths")
{
    using namespace kforge::platform::detail;
    ScopedTempDir temp;

    const auto kicad9 = temp.root / std::filesystem::path(u8"安装目录") / L"9.0";
    const auto kicad10 = temp.root / std::filesystem::path(u8"中文安装") / L"10.0";
    std::filesystem::create_directories(kicad9 / L"share" / L"kicad" / L"symbols");
    std::filesystem::create_directories(kicad10 / L"share" / L"kicad" / L"symbols");

    SUBCASE("stale higher version does not shadow valid lower version")
    {
        const auto stale11 = temp.root / L"11.0-stale";
        std::vector<InstallRecord> records{
            {.display_name = L"KiCad 11.0", .display_version = L"11.0.0", .install_location = stale11.wstring()},
            {.display_name = L"KiCad 9.0", .display_version = L"9.0.1", .install_location = kicad9.wstring()},
            {.display_name = L"KiCad Forge", .install_location = kicad10.wstring()},
        };
        const std::string found = select_share_path(records);
        CHECK(found == path_to_utf8_generic(kicad9 / L"share" / L"kicad"));
    }

    SUBCASE("numeric version 10.0 beats 9.0 and validates as UTF-8 symbol source")
    {
        std::vector<InstallRecord> records{
            {.display_name = L"KiCad 9.0", .display_version = L"9.0.5", .install_location = kicad9.wstring()},
            {.display_name = L"KiCad 10.0", .display_version = L"10.0.4", .install_location = kicad10.wstring()},
        };
        const std::string found = select_share_path(records);
        CHECK(found == path_to_utf8_generic(kicad10 / L"share" / L"kicad"));
        const auto valid = kforge::services::validate_library_source_path(
            found + "/symbols", kforge::services::LibrarySourceKind::Symbols);
        CHECK(valid.has_value());
    }

    SUBCASE("populated 9.0 beats empty share/kicad 10.0")
    {
        const auto empty10 = temp.root / L"10.0-empty";
        std::filesystem::create_directories(empty10 / L"share" / L"kicad");
        std::vector<InstallRecord> records{
            {.display_name = L"KiCad 9.0", .display_version = L"9.0.5", .install_location = kicad9.wstring()},
            {.display_name = L"KiCad 10.0", .display_version = L"10.0.4", .install_location = empty10.wstring()},
        };
        const std::string found = select_share_path(records);
        CHECK(found == path_to_utf8_generic(kicad9 / L"share" / L"kicad"));
    }

    SUBCASE("UninstallString and DisplayIcon fallbacks work when InstallLocation is missing or stale")
    {
        const auto by_uninst = temp.root / L"by-uninst";
        const auto by_icon = temp.root / L"by-icon";
        std::filesystem::create_directories(by_uninst / L"share" / L"kicad" / L"symbols");
        std::filesystem::create_directories(by_icon / L"share" / L"kicad" / L"symbols");

        std::vector<InstallRecord> only_uninst{
            {.display_name = L"KiCad 10.0",
             .display_version = L"10.0.1",
             .install_location = (temp.root / L"missing").wstring(),
             .uninstall_string = L"\"" + (by_uninst / L"uninstall.exe").wstring() + L"\" /allusers"},
        };
        CHECK(select_share_path(only_uninst) == path_to_utf8_generic(by_uninst / L"share" / L"kicad"));

        std::vector<InstallRecord> only_icon{
            {.display_name = L"KiCad 10.0",
             .display_version = L"10.0.2",
             .display_icon = (by_icon / L"bin").wstring() + L"/kicad.exe,0"},
        };
        CHECK(select_share_path(only_icon) == path_to_utf8_generic(by_icon / L"share" / L"kicad"));
    }

    SUBCASE("standard install root fallback picks highest valid version")
    {
        const auto fallback_root = temp.root / L"StandardKiCad";
        std::filesystem::create_directories(fallback_root / L"9.0" / L"share" / L"kicad" / L"symbols");
        std::filesystem::create_directories(fallback_root / L"10.0" / L"share" / L"kicad" / L"symbols");
        const auto records = scan_install_roots({fallback_root});
        CHECK(select_share_path(records) ==
              path_to_utf8_generic(fallback_root / L"10.0" / L"share" / L"kicad"));
    }
}

TEST_CASE("Win32 registry enumeration reads HKCU wide Unicode and REG_EXPAND_SZ entries")
{
    using namespace kforge::platform::detail;
    ScopedTempDir temp;

    const auto nonce = std::to_wstring(GetCurrentProcessId()) + L"_" +
                       std::to_wstring(std::chrono::steady_clock::now().time_since_epoch().count());
    const std::wstring test_root = L"Software\\KiCad_Forge_Test_" + nonce;

    struct RegCleanup
    {
        std::wstring subkey;
        ~RegCleanup() { RegDeleteTreeW(HKEY_CURRENT_USER, subkey.c_str()); }
    } cleanup{test_root};

    auto write_reg_str = [](HKEY key, const wchar_t* name, DWORD type, const std::wstring& value)
    {
        const DWORD bytes = static_cast<DWORD>((value.size() + 1) * sizeof(wchar_t));
        REQUIRE(RegSetValueExW(key, name, 0, type, reinterpret_cast<const BYTE*>(value.c_str()), bytes) ==
                ERROR_SUCCESS);
    };

    const auto chinese_install = temp.root / std::filesystem::path(u8"中文KiCad") / L"9.0";
    std::filesystem::create_directories(chinese_install / L"share" / L"kicad" / L"symbols");

    const wchar_t* temp_env = _wgetenv(L"TEMP");
    const std::filesystem::path expand_base =
        (temp_env && *temp_env) ? std::filesystem::path(temp_env) : std::filesystem::temp_directory_path();
    const std::wstring expand_dir_name = L"kforge-expand-" + nonce;
    const auto expanded_install = expand_base / expand_dir_name / L"KiCad" / L"10.0";
    std::filesystem::create_directories(expanded_install / L"share" / L"kicad" / L"symbols");
    struct ExpandDirCleanup
    {
        std::filesystem::path path;
        ~ExpandDirCleanup()
        {
            std::error_code ec;
            std::filesystem::remove_all(path, ec);
        }
    } expand_cleanup{expand_base / expand_dir_name};

    const auto icon_install = temp.root / L"IconOnly";
    std::filesystem::create_directories(icon_install / L"share" / L"kicad" / L"symbols");

    HKEY root_key = nullptr;
    REQUIRE(RegCreateKeyExW(HKEY_CURRENT_USER, test_root.c_str(), 0, nullptr, 0, KEY_WRITE, nullptr,
                            &root_key, nullptr) == ERROR_SUCCESS);

    // 1. KiCad Forge decoy (must be ignored)
    {
        HKEY sk = nullptr;
        REQUIRE(RegCreateKeyExW(root_key, L"KiCad_Forge", 0, nullptr, 0, KEY_WRITE, nullptr, &sk, nullptr) ==
                ERROR_SUCCESS);
        write_reg_str(sk, L"DisplayName", REG_SZ, L"KiCad Forge");
        write_reg_str(sk, L"DisplayVersion", REG_SZ, L"99.0.0");
        write_reg_str(sk, L"InstallLocation", REG_SZ, chinese_install.wstring());
        RegCloseKey(sk);
    }
    // 2. Quoted Chinese path KiCad 9.0
    {
        HKEY sk = nullptr;
        REQUIRE(RegCreateKeyExW(root_key, L"KiCad 9.0", 0, nullptr, 0, KEY_WRITE, nullptr, &sk, nullptr) ==
                ERROR_SUCCESS);
        write_reg_str(sk, L"DisplayName", REG_SZ, L"KiCad 9.0");
        write_reg_str(sk, L"DisplayVersion", REG_SZ, L"9.0.3");
        write_reg_str(sk, L"InstallLocation", REG_SZ, L"\"" + chinese_install.wstring() + L"\"");
        RegCloseKey(sk);
    }
    // 3. DisplayIcon-only KiCad 10.0
    {
        HKEY sk = nullptr;
        REQUIRE(RegCreateKeyExW(root_key, L"KiCad 10.0 Icon", 0, nullptr, 0, KEY_WRITE, nullptr, &sk, nullptr) ==
                ERROR_SUCCESS);
        write_reg_str(sk, L"DisplayName", REG_SZ, L"KiCad 10.0");
        write_reg_str(sk, L"DisplayVersion", REG_SZ, L"10.0.1");
        write_reg_str(sk, L"DisplayIcon", REG_SZ, (icon_install / L"bin").wstring() + L"/kicad.exe,0");
        RegCloseKey(sk);
    }
    // 4. REG_EXPAND_SZ KiCad 10.0.4 (highest)
    {
        HKEY sk = nullptr;
        REQUIRE(RegCreateKeyExW(root_key, L"KiCad 10.0 Expand", 0, nullptr, 0, KEY_WRITE, nullptr, &sk, nullptr) ==
                ERROR_SUCCESS);
        write_reg_str(sk, L"DisplayName", REG_SZ, L"KiCad 10.0");
        write_reg_str(sk, L"DisplayVersion", REG_SZ, L"10.0.4");
        write_reg_str(sk, L"InstallLocation", REG_EXPAND_SZ,
                      L"%TEMP%\\" + expand_dir_name + L"\\KiCad\\10.0");
        RegCloseKey(sk);
    }
    RegCloseKey(root_key);

    std::vector<InstallRecord> records;
    enum_uninstall_records(HKEY_CURRENT_USER, test_root.c_str(), KEY_WOW64_64KEY, true, records);
    REQUIRE(records.size() == 3);
    CHECK(select_share_path(records) == path_to_utf8_generic(expanded_install / L"share" / L"kicad"));

    // Verify Chinese path entry alone round-trips as UTF-8 and passes source_path validation
    std::vector<InstallRecord> chinese_only;
    for (const auto& r : records)
    {
        if (r.display_version == L"9.0.3")
            chinese_only.push_back(r);
    }
    REQUIRE(chinese_only.size() == 1);
    const std::string chinese_share = select_share_path(chinese_only);
    CHECK(chinese_share == path_to_utf8_generic(chinese_install / L"share" / L"kicad"));
    CHECK(kforge::services::validate_library_source_path(
              chinese_share + "/symbols", kforge::services::LibrarySourceKind::Symbols)
              .has_value());
}
#endif
