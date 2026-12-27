#include "core/db/db_service.hpp"
#include "core/model/type_registry.h"
#include "interface/api/api_server.h"
#include "interface/api/footprint_matching.h"
#include "interface/api/import_manager.h"
#include "interface/api/type_matching.h"
#include "platform/app_window.h"
#include "util/config_store.h"
#include "util/file_write.h"
#include "util/lifecycle.h"
#include "util/logger.h"
#include "util/stacktrace.h"
#include "util/platform.h"

#include <cstdlib>
#include <vector>
#include <charconv>
#include <chrono>
#include <cstdio>
#include <filesystem>
#include <launcher/launcher.hpp>
#include <nlohmann/json.hpp>
#include <string>
#include <string_view>
#include <thread>


#ifdef _WIN32
#include <windows.h>
#include <shellapi.h>
#endif

// --------------- main entry point ---------------

namespace
{
struct InstanceRecord
{
    std::filesystem::path path;

    ~InstanceRecord()
    {
        if (!path.empty())
        {
            std::error_code error;
            std::filesystem::remove(path, error);
        }
    }
};
}

static bool parse_heartbeat_timeout(std::string_view text, int64_t& out)
{
    if (text.empty())
        return false;
    int64_t value = 0;
    const auto* begin = text.data();
    const auto* end = begin + text.size();
    auto [ptr, ec] = std::from_chars(begin, end, value);
    if (ec != std::errc{} || ptr != end || value < 1000 || value > 3600000)
        return false;
    out = value;
    return true;
}

static int run_server(bool headless, bool auto_import, int64_t heartbeat_timeout_ms,
                      const std::vector<std::filesystem::path>& dev_dirs)
{
    (void) setvbuf(stdout, nullptr, _IONBF, 0);

    using namespace kforge;

    // --- 初始化全部在 main：服务实例先构造 ---
    auto data_dir = util::get_data_dir();
    std::filesystem::create_directories(data_dir);
    util::set_crash_log_path(std::filesystem::path(data_dir) / "crash.log");

    util::ConfigStore cfg(data_dir + "/config.json");
    auto plugins = plugin::PluginManager::create_default(dev_dirs);

    // ---- Launcher 编排：声明序 build（logger→db→…→apiserver，依赖注入）。
    //      借用外部左值（cfg/*plugins/TypeRegistry）+ own/emplace 托管服务实例
    auto l = launcher::make_launcher(
        launcher::emplace<util::Logger>(), launcher::own(storage::DbService{data_dir + "/meta.db"}),
        cfg, *plugins, core::TypeRegistry::instance(),
        launcher::emplace<api::TypeMatchingStartup>(
            classifier::TypeMatchingStore::instance(),
            (std::filesystem::path(data_dir) / "config" / "component_type_matching.json").string(),
            (std::filesystem::path(util::get_resource_dir()) / "config" / "component_type_matching.json")
                .string()),
        launcher::emplace<api::FootprintMatchingStartup>(
            correspondence::FootprintMatchingStore::instance(),
            (std::filesystem::path(data_dir) / "config" / "footprint_matching.json").string(),
            (std::filesystem::path(util::get_resource_dir()) / "config" / "footprint_matching.json")
                .string()),
        launcher::emplace<api::ImportManager>(), launcher::emplace<api::ApiServer>());

    auto r = l.launch_all();  // 经 Launcher 触发各服务 build；失败带服务类型
    if (!r.ok())
    {
        kforge::util::log_error{}("Launch failed: {}", r.error().format_message());
        kforge::util::shutdown_logger();
        return 1;
    }

    int PORT = l.get<api::ApiServer>().port();
    kforge::util::log_info{}("Server started on port {}", PORT);

    // 等待服务器响应
    {
        using std::chrono::milliseconds;
        using std::chrono::seconds;
        using std::chrono::steady_clock;
        auto deadline = steady_clock::now() + seconds(8);
        bool ready = false;
        while (steady_clock::now() < deadline)
        {
            httplib::Client cli("127.0.0.1", PORT);
            cli.set_connection_timeout(0, 200000);
            if (cli.Get("/api/status"))
            {
                ready = true;
                break;
            }
            std::this_thread::sleep_for(milliseconds(200));
        }
        if (!ready)
        {
            kforge::util::log_error{}("Server did not respond within 8s");
            return 1;
        }
    }
    kforge::util::log_info{}("Server responding on http://127.0.0.1:{}", PORT);

    InstanceRecord instance;
    try
    {
        const auto& id = storage::Database::instance_id();
        const auto directory = std::filesystem::path(data_dir) / "run";
        std::filesystem::create_directories(directory);
        auto path = directory / (id + ".json");
        util::replace_file(path, nlohmann::json{{"instance_id", id}, {"port", PORT}}.dump());
        instance.path = std::move(path);
    }
    catch (const std::exception& error)
    {
        util::log_warn{}("CLI instance registration failed: {}", error.what());
    }

    // CI 和无界面运行共用正常服务、心跳及 /api/bye 退出流程。
    if (headless)
    {
        if (auto_import)
            l.get<api::ImportManager>().start_async();
        while (!l.get<api::ApiServer>().should_stop() &&
               util::frontend_alive(l.get<api::ApiServer>().ms_since_heartbeat(), false,
                                    heartbeat_timeout_ms))
        {
            std::this_thread::sleep_for(std::chrono::milliseconds(100));
        }
        return 0;
    }

    //打开应用界面, 界面关闭时关闭后端进程
    kforge::platform::WindowConfig win_cfg;
    win_cfg.url = "http://127.0.0.1:" + std::to_string(PORT);

    kforge::platform::NativeWindow win(win_cfg);
    if (!win.open())
    {
        kforge::util::log_error{}("Failed to open browser window");
        return 1;
    }
    kforge::util::log_info{}("Browser window opened");
    if (auto_import)
    {
        l.get<api::ImportManager>().start_async();  // 导入归 ImportManager（窗口后启动）
    }
    win.monitor(
        [&]
        {
            return !l.get<api::ApiServer>().should_stop() &&
                   util::frontend_alive(l.get<api::ApiServer>().ms_since_heartbeat(),
                                        win.is_minimized(), heartbeat_timeout_ms);
        });
    kforge::util::log_info{}("Shutting down (heartbeat stopped or bye signal received)");
    // 栈析构：~Launcher → 自动调用destroy_all（忽略报错）
    return 0;
}

static int run_application(int argc, char* argv[])
{
    kforge::util::install_crash_handlers();
    std::vector<std::filesystem::path> dev_dirs;
    bool headless = false;
    bool auto_import = true;
    int64_t heartbeat_timeout_ms = kforge::util::kHeartbeatTimeoutMs;
    for (int i = 1; i < argc; ++i)
    {
        const std::string_view arg(argv[i]);
        if (arg == "--dev-plugin-dir" || arg.starts_with("--dev-plugin-dir="))
        {
            std::string_view value;
            if (arg != "--dev-plugin-dir") value = arg.substr(std::string_view("--dev-plugin-dir=").size());
            else if (i + 1 < argc && !std::string_view(argv[i+1]).starts_with("--")) value = argv[++i];
            if (value.empty())
            {
                std::fprintf(stderr, "Usage: --dev-plugin-dir <path>\n");
                return 1;
            }
            dev_dirs.emplace_back(std::u8string(value.begin(), value.end()));
        }
        else if (arg == "--headless")
        {
            headless = true;
        }
        else if (arg == "--no-auto-import")
        {
            auto_import = false;
        }
        else if (arg == "--heartbeat-timeout-ms")
        {
            if (i + 1 >= argc || !parse_heartbeat_timeout(argv[++i], heartbeat_timeout_ms))
            {
                std::fprintf(stderr, "Invalid --heartbeat-timeout-ms (expected 1000..3600000)\n");
                return 1;
            }
        }
        else if (arg.starts_with("--heartbeat-timeout-ms="))
        {
            if (!parse_heartbeat_timeout(
                    arg.substr(std::string_view("--heartbeat-timeout-ms=").size()),
                    heartbeat_timeout_ms))
            {
                std::fprintf(stderr, "Invalid --heartbeat-timeout-ms (expected 1000..3600000)\n");
                return 1;
            }
        }
    }
#ifdef _WIN32
    const wchar_t* paths = _wgetenv(L"KFORGE_DEV_PLUGIN_DIRS");
    constexpr wchar_t separator = L';';
#else
    const char* paths = std::getenv("KFORGE_DEV_PLUGIN_DIRS");
    constexpr char separator = ':';
#endif
    if (paths)
    {
        std::basic_string_view remaining(paths);
        while (!remaining.empty())
        {
            const auto end = remaining.find(separator);
            const auto part = remaining.substr(0, end);
            if (!part.empty()) dev_dirs.emplace_back(part);
            if (end == remaining.npos) break;
            remaining.remove_prefix(end + 1);
        }
    }
#ifdef _WIN32
    CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
    int ret = run_server(headless, auto_import, heartbeat_timeout_ms, dev_dirs);
    CoUninitialize();
    return ret;
#else
    return run_server(headless, auto_import, heartbeat_timeout_ms, dev_dirs);
#endif
}

#ifdef _WIN32
static int run_windows_application()
{
    int argc{};
    auto** wide_args = CommandLineToArgvW(GetCommandLineW(), &argc);
    if (!wide_args) return 1;
    std::vector<std::string> strings;
    strings.reserve(argc);
    for (int i = 0; i < argc; ++i)
    {
        const auto utf8 = std::filesystem::path(wide_args[i]).u8string();
        strings.emplace_back(utf8.begin(), utf8.end());
    }
    LocalFree(wide_args);
    std::vector<char*> args;
    for (auto& value : strings) args.push_back(value.data());
    return run_application(argc, args.data());
}

int main() { return run_windows_application(); }

int WINAPI WinMain(HINSTANCE, HINSTANCE, LPSTR, int)
{
    return run_windows_application();
}
#else
int main(int argc, char* argv[])
{
    return run_application(argc, argv);
}
#endif
