#pragma once

#include <atomic>
#include <chrono>
#include <memory>
#include <string>
#include <thread>

#include <nlohmann/json.hpp>

#include "../third_party/httplib.h"
#include "core/db/database.h"
#include "core/db/db_service.hpp"
#include "interface/api/status_counts.h"
#include "plugin/plugin_manager.h"
#include "interface/api/import_manager.h"
#include "util/config_store.h"
#include "util/error.h"

namespace kforge::services { class LibraryService; class SymbolBindingManager; }
namespace kforge::plugin { class TaskService; }

namespace kforge::api {
class EventHub;
class SymbolPageReader;
struct TypeMatchingStartup;
struct FootprintMatchingStartup;

class ApiServer {
public:
    // Launcher 服务接口：在托管槽位中原位构造，build/destroy 按成员函数运行。
    util::Result<void> build(storage::DbService& db, util::ConfigStore& cfg,
                             plugin::PluginManager& plugins, ImportManager& imports,
                             TypeMatchingStartup& type_matching,
                             FootprintMatchingStartup& footprint_matching);
    util::Result<void> destroy();

    explicit ApiServer(int port = 0);  // 0 = OS 自动分配
    ApiServer(const ApiServer&) = delete;
    ApiServer& operator=(const ApiServer&) = delete;
    ApiServer(ApiServer&&) = delete;
    ApiServer& operator=(ApiServer&&) = delete;
    ~ApiServer();

    // HTTP 业务装配（仅自身：routes/mount/CORS/端口线程），依赖以指针注入
    util::Result<void> init(storage::DbService& db, util::ConfigStore* cfg,
                            plugin::PluginManager* plugins, ImportManager* imports,
                            const TypeMatchingStartup* type_matching = nullptr,
                            const FootprintMatchingStartup* footprint_matching = nullptr);
    void wait();
    void shutdown();  // 停 srv_/线程 + 停依赖（import/plugins）

    int port() const { return port_; }

    int64_t ms_since_heartbeat() const;
    bool should_stop() const { return shutting_down_.load(std::memory_order_relaxed); }

    // For route handler access
    storage::Database& database() { return *db_; }
    plugin::PluginManager* plugins() { return plugins_; }

private:
    void setup_routes();
    void touch_heartbeat();

    void serve_plugin_icon(const std::filesystem::path& plugin_dir,
                           const std::string& filename,
                           httplib::Response& r);

    int port_;
    std::unique_ptr<httplib::Server> srv_;
    std::unique_ptr<std::thread> thread_;
    storage::Database* db_{nullptr};
    StatusCountsCache status_counts_;
    std::shared_ptr<services::SymbolBindingManager> binding_manager_;
    std::shared_ptr<SymbolPageReader> symbol_page_reader_;
    plugin::PluginManager* plugins_{nullptr};
    std::unique_ptr<plugin::TaskService> tasks_;  // owns async plugin/import tasks
    std::shared_ptr<EventHub> events_;
    util::ConfigStore* config_{nullptr};
    ImportManager* import_manager_{nullptr};
    const TypeMatchingStartup* type_matching_{nullptr};
    const FootprintMatchingStartup* footprint_matching_{nullptr};
    std::atomic<bool> shutting_down_{false};
    std::atomic<int64_t> last_heartbeat_{0};
    // Unstarted and stopped instances have no cleanup responsibility.
    // In particular, a preceding service can fail before init() is attempted;
    // that instance must not touch the logger during destruction.
    std::atomic<bool> closed_{true};
};

}  // namespace kforge::api
