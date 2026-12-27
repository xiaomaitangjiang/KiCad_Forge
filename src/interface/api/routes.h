// Route groups — extracted from setup_routes()
#pragma once

#include <memory>

#include "interface/api/staged_import.h"
#include "plugin/task_service.h"

namespace httplib { class Server; struct Request; struct Response; }
namespace kforge::plugin { class PluginManager; }
namespace kforge::api { class ImportManager; class SymbolPageReader; struct TypeMatchingStartup; }
namespace kforge::services { class SymbolBindingManager; }
namespace kforge::storage { class Database; }
namespace kforge::util { class ConfigStore; }
namespace kforge::classifier { class TypeMatchingStore; }

namespace kforge::api {

// 路由只拿连接持有者；每次数据库操作在处理器内自取 session / ReadSnapshot
void register_library_routes(httplib::Server&, storage::Database& db);
void register_symbol_routes(
    httplib::Server&, storage::Database& db,
    std::shared_ptr<services::SymbolBindingManager> binding_manager = nullptr,
    std::shared_ptr<SymbolPageReader> symbol_page_reader = nullptr);
void register_library_manifest_routes(httplib::Server&, storage::Database& db);
void register_plugin_routes(httplib::Server&, plugin::PluginManager*, storage::Database& db);
void register_plugin_task_routes(httplib::Server&, plugin::TaskService* tasks,
                                 plugin::PluginManager* plugins, storage::Database& db,
                                 util::ConfigStore* config,
                                 classifier::TypeMatchingStore* matching_store = nullptr);
void register_settings_routes(httplib::Server&, storage::Database& db, class ImportManager* import_manager = nullptr,
                              util::ConfigStore* config = nullptr);
void register_type_routes(httplib::Server&, storage::Database& db, const TypeMatchingStartup* type_matching = nullptr);
void register_status_routes(httplib::Server&, storage::Database& db);
void register_classify_routes(httplib::Server&, storage::Database& db, class ImportManager* import_manager = nullptr);

/// 生产暂存导入任务适配入口：与任务提交路由共用同一执行器逻辑（含 phase/cancel/uncertain 透传）。
plugin::TaskService::Runner make_staged_import_task_runner(
    StagedImporter::Request request, plugin::PluginManager& plugins, storage::Database& db,
    classifier::TypeMatchingStore* matching_store = nullptr);

}  // namespace kforge::api
