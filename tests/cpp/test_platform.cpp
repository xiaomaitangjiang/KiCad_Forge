#include <doctest/doctest.h>

#include "core/db/source_key.h"
#include "interface/api/app_info_route.h"
#include "interface/api/log_directory_route.h"
#include "interface/service/import/source_path.h"
#include "platform/kicad_detect.h"
#include "core/filesystem/digest.h"
#include "core/filesystem/identity.h"
#include "core/filesystem/lock.h"
#include "core/filesystem/path.h"
#include "util/error.h"
#include "util/platform.h"
#include "../support/test_environment.h"
#include <nlohmann/json.hpp>
#include <atomic>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <optional>
#include <stdexcept>
#include <string>
#include <system_error>
#include <thread>
#include <type_traits>
#include <unordered_map>
#include <utility>
#include <vector>
#ifdef _WIN32
#include <windows.h>
#endif

namespace
{
namespace fs = std::filesystem;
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


TEST_CASE("FILES-STL P0 legacy storage path rules preserve UTF-8 validation, source keys, hardlinks and containment")
{
    using namespace kforge::storage;
    using namespace kforge::platform::detail;

    // UTF-8 validation: valid forms accepted, malformed encodings rejected.
    CHECK(is_valid_utf8(""));
    CHECK(is_valid_utf8("ascii/path.kicad_sym"));
    CHECK(is_valid_utf8("中文 路径/器件.kicad_sym"));
    CHECK(is_valid_utf8("\xF0\x9F\x93\xA6"));
    CHECK_FALSE(is_valid_utf8("\xC3\x28"));
    CHECK_FALSE(is_valid_utf8("\x80"));
    CHECK_FALSE(is_valid_utf8("\xC0\xAF"));
    CHECK_FALSE(is_valid_utf8("\xE0\x80\xAF"));
    CHECK_FALSE(is_valid_utf8("\xED\xA0\x80"));
    CHECK_FALSE(is_valid_utf8("\xF4\x90\x80\x80"));
    CHECK_FALSE(is_valid_utf8("\xE4\xB8"));

    // try_path_from_utf8 accepts valid text and rejects invalid UTF-8 or embedded NUL.
    auto empty = try_path_from_utf8("");
    REQUIRE(empty.has_value());
    CHECK(empty->empty());
    CHECK_FALSE(try_path_from_utf8("\xC3\x28").has_value());
    CHECK_FALSE(try_path_from_utf8(std::string("a\0b", 3)).has_value());
    const std::string utf8_path = "中文 路径/器件.KiCad_Sym";
    auto parsed = try_path_from_utf8(utf8_path);
    REQUIRE(parsed.has_value());
    CHECK(path_to_utf8(*parsed) == utf8_path);

    // Real files with non-ASCII names round-trip and compute stable source keys.
    test_support::TempDirectory temp;
    const auto root = temp.path() / fs::path(u8"库 目录");
    const auto nested = root / fs::path(u8"子目录");
    const auto sym = nested / fs::path(u8"器件.KiCad_Sym");
    fs::create_directories(nested);
    {
        std::ofstream out(sym, std::ios::binary);
        out << "(kicad_symbol_lib)";
    }
    REQUIRE(fs::is_regular_file(sym));
    const fs::path roundtrip = path_from_utf8(path_to_utf8(sym));
    CHECK(path_to_utf8(roundtrip) == path_to_utf8(sym));
    CHECK(fs::is_regular_file(roundtrip));

    const std::string key = source_key(sym);
    CHECK_FALSE(key.empty());
    CHECK(key.find("器件") != std::string::npos);
    CHECK(key.find('\\') == std::string::npos);
    CHECK(source_key(sym) == source_key(sym));
    CHECK(source_key(fs::path("relative/不存在.kicad_sym")).size() > 0);

    const std::string generic = path_to_utf8_generic(sym);
    CHECK(generic.find("器件.KiCad_Sym") != std::string::npos);  // case preserved, no fold
    CHECK(generic.find('\\') == std::string::npos);
    CHECK(generic.find('/') != std::string::npos);
    CHECK(path_to_utf8_generic(sym).back() != '/');

#ifdef _WIN32
    // Windows source keys fold ASCII only, never non-ASCII bytes.
    CHECK(key.find("KiCad_Sym") == std::string::npos);
    CHECK(key.find("kicad_sym") != std::string::npos);
    const auto case_file = root / "CaseMix.KiCad_Sym";
    CHECK(source_key(case_file) == source_key(root / "casemix.kicad_sym"));
#endif

    // existing_source_key: regular file only; directory and missing path stay empty.
    const std::string existing = existing_source_key(sym);
    CHECK(existing == key);
    CHECK(existing_source_key(nested).empty());
    CHECK(existing_source_key(nested / "missing.kicad_sym").empty());

    // Hard links share content but keep distinct path keys.
    const auto alias = root / fs::path(u8"别名.KiCad_Sym");
    std::error_code link_ec;
    fs::create_hard_link(sym, alias, link_ec);
    REQUIRE_FALSE(link_ec);
    CHECK(fs::equivalent(sym, alias));
    CHECK_FALSE(existing_source_key(alias).empty());
    CHECK(existing_source_key(alias) != existing_source_key(sym));
    CHECK(source_key(alias) != source_key(sym));

    // Containment compares path components, never string prefixes.
    CHECK(path_belongs_to(nested, root));
    CHECK(path_belongs_to(sym, root));
    CHECK(path_belongs_to(root, root));
    CHECK(path_belongs_to(sym, temp.path()));
    CHECK_FALSE(path_belongs_to(root / "sibling.kicad_sym", nested));
    const auto sibling_root = temp.path() / fs::path(u8"库 目录2");
    CHECK_FALSE(path_belongs_to(sibling_root / "x.kicad_sym", root));
    CHECK_FALSE(path_belongs_to(fs::path{}, root));
    CHECK_FALSE(path_belongs_to(sym, fs::path{}));
    CHECK(path_belongs_to(root / "sub" / ".." / "x.kicad_sym", root));
}

TEST_CASE("FILES-STL P1 files path helpers match legacy storage rules byte for byte")
{
    namespace files = kforge::files;
    using namespace kforge::storage;

    const std::vector<std::string> valid{
        "",
        "ascii/path.kicad_sym",
        "中文 路径/器件.KiCad_Sym",
        "\xF0\x9F\x93\xA6",
    };
    for (const auto& text : valid)
    {
        CAPTURE(text);
        CHECK_EQ(files::is_valid_utf8(text), is_valid_utf8(text));
        CHECK(files::is_valid_utf8(text));
        auto file_path = files::try_path_from_utf8(text);
        auto legacy_path = try_path_from_utf8(text);
        REQUIRE(file_path.has_value());
        REQUIRE(legacy_path.has_value());
        CHECK_EQ(files::path_to_utf8(*file_path), path_to_utf8(*legacy_path));
        CHECK_EQ(files::path_to_utf8(files::path_from_utf8(text)),
                 path_to_utf8(path_from_utf8(text)));
    }

    const std::vector<std::string> malformed{
        "\xC3\x28",       "\x80",           "\xC0\xAF", "\xE0\x80\xAF",
        "\xED\xA0\x80",   "\xF4\x90\x80\x80", "\xE4\xB8",
    };
    for (const auto& text : malformed)
    {
        CAPTURE(text);
        CHECK_EQ(files::is_valid_utf8(text), is_valid_utf8(text));
        CHECK_FALSE(files::is_valid_utf8(text));
        CHECK_FALSE(files::try_path_from_utf8(text).has_value());
        CHECK_FALSE(try_path_from_utf8(text).has_value());
    }
    const std::string with_nul("a\0b", 3);
    CHECK_EQ(files::is_valid_utf8(with_nul), is_valid_utf8(with_nul));
    CHECK_FALSE(files::try_path_from_utf8(with_nul).has_value());
    CHECK_FALSE(try_path_from_utf8(with_nul).has_value());

    test_support::TempDirectory temp;
    const auto root = temp.path() / fs::path(u8"文件目录");
    const auto sym = root / fs::path(u8"文件Ä.KiCad_Sym");
    fs::create_directories(sym.parent_path());
    {
        std::ofstream out(sym, std::ios::binary);
        out << "payload";
    }
    REQUIRE(fs::is_regular_file(sym));

    CHECK_EQ(files::path_to_utf8(sym), path_to_utf8(sym));
    CHECK_EQ(files::source_key(sym), source_key(sym));
    CHECK_EQ(files::existing_source_key(sym), existing_source_key(sym));
    CHECK_EQ(files::existing_source_key(root), existing_source_key(root));
    CHECK_EQ(files::existing_source_key(root / "missing.kicad_sym"),
             existing_source_key(root / "missing.kicad_sym"));
    CHECK(files::source_key(sym).find("文件") != std::string::npos);
    CHECK(files::source_key(sym).find("Ä") != std::string::npos);
    CHECK(files::path_to_utf8(sym).find("KiCad_Sym") != std::string::npos);

#ifdef _WIN32
    // Windows folds ASCII only: KiCad_Sym and kicad_sym map to one key, non-ASCII is preserved.
    CHECK_EQ(files::source_key(sym), files::source_key(root / fs::path(u8"文件Ä.kicad_sym")));
    CHECK(files::source_key(sym).find("KiCad_Sym") == std::string::npos);
    CHECK(files::source_key(sym).find("Ä") != std::string::npos);
#endif

    const auto sibling = temp.path() / fs::path(u8"文件目录2") / "x.kicad_sym";
    CHECK_EQ(files::path_belongs_to(sym, root), path_belongs_to(sym, root));
    CHECK_EQ(files::path_belongs_to(sibling, root), path_belongs_to(sibling, root));
    CHECK_EQ(files::path_belongs_to(root, root), path_belongs_to(root, root));
    CHECK_EQ(files::path_belongs_to(sym, temp.path()), path_belongs_to(sym, temp.path()));
    CHECK_EQ(files::path_belongs_to(fs::path{}, root), path_belongs_to(fs::path{}, root));
    CHECK_EQ(files::path_belongs_to(sym, fs::path{}), path_belongs_to(sym, fs::path{}));
    CHECK(files::path_belongs_to(sym, root));
    CHECK_FALSE(files::path_belongs_to(sibling, root));
    CHECK(files::path_belongs_to(root, root));

    // Relative paths, drive/unix roots and backslash boundaries preserve legacy behavior.
    const fs::path relative("relative/missing.kicad_sym");
    CHECK_EQ(files::source_key(relative), source_key(relative));
    CHECK_EQ(files::path_belongs_to(relative, fs::path("relative")),
             path_belongs_to(relative, fs::path("relative")));
    const fs::path unix_root("/");
    CHECK_EQ(files::source_key(unix_root), source_key(unix_root));
    CHECK(files::path_belongs_to(unix_root / "libs" / "x.kicad_sym", unix_root));
    CHECK_EQ(files::path_belongs_to(unix_root / "libs" / "x.kicad_sym", unix_root),
             path_belongs_to(unix_root / "libs" / "x.kicad_sym", unix_root));
#ifdef _WIN32
    const fs::path drive_root("D:/");
    CHECK_EQ(files::source_key(drive_root), source_key(drive_root));
    CHECK(files::path_belongs_to(fs::path("D:/libs/x.kicad_sym"), drive_root));
    CHECK_EQ(files::path_belongs_to(fs::path("D:/libs/x.kicad_sym"), drive_root),
             path_belongs_to(fs::path("D:/libs/x.kicad_sym"), drive_root));
    CHECK_FALSE(files::path_belongs_to(fs::path("D:/libs2/x.kicad_sym"), fs::path("D:/libs")));
    CHECK_EQ(files::path_belongs_to(fs::path("D:/libs2/x.kicad_sym"), fs::path("D:/libs")),
             path_belongs_to(fs::path("D:/libs2/x.kicad_sym"), fs::path("D:/libs")));
#endif
    const auto backslash_child =
        files::path_from_utf8(files::path_to_utf8(root) + "\\sub\\x.kicad_sym");
    CHECK_EQ(files::path_belongs_to(backslash_child, root),
             path_belongs_to(backslash_child, root));
    CHECK(files::path_belongs_to(backslash_child, root));
}

TEST_CASE("FILES-STL P1 files identity and digest track hardlinks, replacement, same-stamp edits and errors")
{
    namespace files = kforge::files;

    test_support::TempDirectory temp;
    auto write_bytes = [](const fs::path& path, const std::string& bytes)
    {
        fs::create_directories(path.parent_path());
        std::ofstream out(path, std::ios::binary | std::ios::trunc);
        out.write(bytes.data(), static_cast<std::streamsize>(bytes.size()));
        REQUIRE(out.good());
    };

    const auto src = temp.path() / fs::path(u8"原文件.step");
    const std::string payload = "payload123";
    write_bytes(src, payload);

    auto identity = files::query_file_identity(src);
    REQUIRE(identity.has_value());
    auto digest = files::file_content_digest(src, payload.size());
    REQUIRE(digest.has_value());
    CHECK_EQ(digest->size(), 16u);
    CHECK_EQ(*digest, files::content_digest(payload));

    // Same-content placeholder-based copies have distinct identities but equal digests.
    const auto copy = temp.path() / "copy.step";
    write_bytes(copy, payload);
    auto copy_identity = files::query_file_identity(copy);
    REQUIRE(copy_identity.has_value());
    CHECK_FALSE(*identity == *copy_identity);
    auto copy_digest = files::file_content_digest(copy, payload.size());
    REQUIRE(copy_digest.has_value());
    CHECK_EQ(*copy_digest, *digest);

    // Hard links share identity and hash/equality while keeping distinct paths.
    const auto alias = temp.path() / fs::path(u8"别名.step");
    std::error_code link_ec;
    fs::create_hard_link(src, alias, link_ec);
    REQUIRE_FALSE(link_ec);
    auto alias_identity = files::query_file_identity(alias);
    REQUIRE(alias_identity.has_value());
    CHECK(*identity == *alias_identity);
    CHECK_EQ(files::FileIdentityHash{}(*identity), files::FileIdentityHash{}(*alias_identity));
    std::unordered_map<files::FileIdentity, int, files::FileIdentityHash> seen;
    seen[*identity] = 1;
    REQUIRE(seen.contains(*alias_identity));
    CHECK_EQ(seen.at(*alias_identity), 1);

    // Replacement at the same path (remove + rename) with identical content changes identity.
    const auto incoming = temp.path() / "incoming.step";
    write_bytes(incoming, payload);
    fs::remove(src);
    fs::rename(incoming, src);
    auto replaced_identity = files::query_file_identity(src);
    REQUIRE(replaced_identity.has_value());
    CHECK_FALSE(*replaced_identity == *identity);
    auto replaced_digest = files::file_content_digest(src, payload.size());
    REQUIRE(replaced_digest.has_value());
    CHECK_EQ(*replaced_digest, *digest);

    // Same timestamp and same length in-place edit keeps identity but changes digest.
    const auto stamp = fs::last_write_time(src);
    write_bytes(src, "PAYLOAD456");
    fs::last_write_time(src, stamp);
    auto edited_identity = files::query_file_identity(src);
    REQUIRE(edited_identity.has_value());
    CHECK(*edited_identity == *replaced_identity);
    auto edited_digest = files::file_content_digest(src, payload.size());
    REQUIRE(edited_digest.has_value());
    CHECK(*edited_digest != *replaced_digest);
    CHECK_EQ(*edited_digest, files::content_digest("PAYLOAD456"));

    // Error mapping: empty -> ValidationError; missing/file-as-parent -> NotFound.
    auto empty = files::query_file_identity(fs::path{});
    REQUIRE_FALSE(empty.has_value());
    CHECK(empty.error().kind() == kforge::util::Error::Kind::ValidationError);
    auto missing = files::query_file_identity(temp.path() / fs::path(u8"不存在.step"));
    REQUIRE_FALSE(missing.has_value());
    CHECK(missing.error().kind() == kforge::util::Error::Kind::NotFound);
    const auto plain = temp.path() / "plain.bin";
    write_bytes(plain, "x");
    auto child = files::query_file_identity(plain / "child.bin");
    REQUIRE_FALSE(child.has_value());
    CHECK(child.error().kind() == kforge::util::Error::Kind::NotFound);
    const auto deleted = temp.path() / "deleted.step";
    write_bytes(deleted, "x");
    fs::remove(deleted);
    auto gone = files::query_file_identity(deleted);
    REQUIRE_FALSE(gone.has_value());
    CHECK(gone.error().kind() == kforge::util::Error::Kind::NotFound);

#ifdef _WIN32
    // Metadata-only queries (dwDesiredAccess = 0) still succeed while another handle
    // holds the file exclusively, matching the P0 import contract.
    const auto before_exclusive = files::query_file_identity(src);
    REQUIRE(before_exclusive.has_value());
    HANDLE exclusive = ::CreateFileW(src.c_str(), GENERIC_READ | GENERIC_WRITE, 0, nullptr,
                                     OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    REQUIRE(exclusive != INVALID_HANDLE_VALUE);
    auto while_exclusive = files::query_file_identity(src);
    ::CloseHandle(exclusive);
    REQUIRE(while_exclusive.has_value());
    CHECK(*while_exclusive == *before_exclusive);
    CHECK(*while_exclusive == *edited_identity);

    auto check_windows_io_error = [](const kforge::util::Result<files::FileIdentity>& result,
                                     const std::string& filename, const std::string& code)
    {
        REQUIRE_FALSE(result.has_value());
        CHECK(result.error().kind() == kforge::util::Error::Kind::IoError);
        const std::string message = result.error().format_message();
        CHECK(files::is_valid_utf8(message));
        CHECK(message.find(filename) != std::string::npos);
        CHECK(message.find(code) != std::string::npos);
        nlohmann::json serializable{{"error", message}};
        CHECK_EQ(nlohmann::json::parse(serializable.dump()).at("error").get<std::string>(),
                 message);
    };

    // Delete-pending handle -> ERROR_ACCESS_DENIED (5) for metadata queries.
    const auto pending = temp.path() / fs::path(u8"删除挂起_中文.step");
    write_bytes(pending, "pending");
    HANDLE pending_handle =
        ::CreateFileW(pending.c_str(), DELETE,
                      FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
                      OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    REQUIRE(pending_handle != INVALID_HANDLE_VALUE);
    FILE_DISPOSITION_INFO disposition{};
    disposition.DeleteFile = TRUE;
    REQUIRE(::SetFileInformationByHandle(pending_handle, FileDispositionInfo, &disposition,
                                         sizeof(disposition)));
    auto denied = files::query_file_identity(pending);
    ::CloseHandle(pending_handle);
    check_windows_io_error(denied, files::path_to_utf8(pending.filename()), "5");

    // Invalid filename characters -> ERROR_INVALID_NAME (123).
    const auto invalid = temp.path() / fs::path(u8"中文非法?.step");
    auto bad_name = files::query_file_identity(invalid);
    check_windows_io_error(bad_name, files::path_to_utf8(invalid.filename()), "123");

    // Lone UTF-16 surrogates cannot be encoded as UTF-8. Error paths must never throw,
    // keep the Result error classification and produce JSON-safe messages with the OS code.
    const fs::path lone_surrogate =
        temp.path() / fs::path(std::wstring(L"surrogate_") + wchar_t{0xD800} + L".step");
    auto check_surrogate_error = [](const kforge::util::Error& error)
    {
        const std::string message = error.format_message();
        CHECK(files::is_valid_utf8(message));
        CHECK(message.find_first_of("0123456789") != std::string::npos);
        nlohmann::json serializable{{"error", message}};
        CHECK_EQ(nlohmann::json::parse(serializable.dump()).at("error").get<std::string>(),
                 message);
    };

    std::optional<kforge::util::Result<files::FileIdentity>> surrogate_identity;
    CHECK_NOTHROW(surrogate_identity.emplace(files::query_file_identity(lone_surrogate)));
    if (surrogate_identity.has_value())
    {
        REQUIRE_FALSE(surrogate_identity->has_value());
        CHECK(surrogate_identity->error().kind() == kforge::util::Error::Kind::NotFound);
        check_surrogate_error(surrogate_identity->error());
    }

    std::optional<kforge::util::Result<std::string>> surrogate_digest;
    CHECK_NOTHROW(surrogate_digest.emplace(files::file_content_digest(lone_surrogate, 4)));
    if (surrogate_digest.has_value())
    {
        REQUIRE_FALSE(surrogate_digest->has_value());
        CHECK(surrogate_digest->error().kind() == kforge::util::Error::Kind::IoError);
        check_surrogate_error(surrogate_digest->error());
    }
#endif

    // Digest boundaries and failures match the streamed reader contract.
    for (const std::size_t size : {std::size_t{0}, std::size_t{65535}, std::size_t{65536},
                                   std::size_t{65537}, std::size_t{131073}})
    {
        std::string bytes;
        bytes.reserve(size);
        for (std::size_t i = 0; i < size; ++i)
            bytes.push_back(static_cast<char>((i * 131u + 17u) % 256u));
        const auto path = temp.path() / ("blob_" + std::to_string(size) + ".bin");
        write_bytes(path, bytes);
        auto streamed = files::file_content_digest(path, size);
        REQUIRE(streamed.has_value());
        CHECK_EQ(*streamed, files::content_digest(bytes));
        CHECK_FALSE(files::file_content_digest(path, size + 1).has_value());
        if (size > 0)
            CHECK_FALSE(files::file_content_digest(path, size - 1).has_value());
    }
    CHECK_FALSE(files::file_content_digest(temp.path() / "missing.bin", 0).has_value());
    CHECK_FALSE(files::file_content_digest(temp.path(), 0).has_value());
}

TEST_CASE("FILES-STL P1 files source path locks are move-only RAII and count contention")
{
    namespace files = kforge::files;

    {
        files::SourcePathLockGuard empty;
        CHECK(empty.empty());
        auto guard = files::acquire_source_path_locks({"", "", "files-stl-p1-a", "files-stl-p1-a",
                                                       "files-stl-p1-b"});
        CHECK_FALSE(guard.empty());
        auto moved = std::move(guard);
        CHECK(guard.empty());
        CHECK_FALSE(moved.empty());
        moved.unlock();
        CHECK(moved.empty());
    }
    static_assert(noexcept(std::declval<files::SourcePathLockGuard&>().unlock()));
    static_assert(!std::is_copy_constructible_v<files::SourcePathLockGuard>);
    static_assert(std::is_move_constructible_v<files::SourcePathLockGuard>);

    // Reverse-order acquisition by two threads must not deadlock or self-block.
    {
        std::atomic<int> done{0};
        auto worker = [&](std::vector<std::string> keys)
        {
            for (int i = 0; i < 50; ++i)
            {
                auto guard = files::acquire_source_path_locks(keys);
                CHECK_FALSE(guard.empty());
            }
            done.fetch_add(1);
        };
        std::thread first(worker, std::vector<std::string>{"files-stl-p1-a", "files-stl-p1-b"});
        std::thread second(worker, std::vector<std::string>{"files-stl-p1-b", "files-stl-p1-a"});
        first.join();
        second.join();
        CHECK_EQ(done.load(), 2);
    }

    // Blocking acquisition observes contention; releasing unblocks the waiter.
    {
        const auto before = files::source_path_lock_contention_count();
        auto held = files::acquire_source_path_lock("files-stl-p1-contended");
        std::atomic<bool> acquired{false};
        std::thread waiter([&]
        {
            auto guard = files::acquire_source_path_lock("files-stl-p1-contended");
            acquired.store(true);
        });
        for (int i = 0; i < 300 && files::source_path_lock_contention_count() == before; ++i)
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        CHECK_FALSE(acquired.load());
        CHECK(files::source_path_lock_contention_count() > before);
        held.unlock();
        waiter.join();
        CHECK(acquired.load());
    }

    // Exception unwinding releases every acquired key.
    {
        bool threw = false;
        try
        {
            auto guard = files::acquire_source_path_locks({"files-stl-p1-unwind-a", "files-stl-p1-unwind-b"});
            throw std::runtime_error("unwind");
        }
        catch (const std::runtime_error&)
        {
            threw = true;
        }
        CHECK(threw);
        auto again = files::acquire_source_path_locks({"files-stl-p1-unwind-b", "files-stl-p1-unwind-a"});
        CHECK_FALSE(again.empty());
    }
}
