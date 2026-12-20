#include "interface/api/duplicate_scan.h"
#include "core/model/type_registry.h"
#include "core/repo/repositories.h"
#include "interface/api/api_server.h"
#include "interface/api/event_hub.h"
#include "interface/api/import_progress_throttle.h"
#include "interface/api/graphics_routes.h"
#include "interface/api/routes.h"
#include "interface/api/symbol_page.h"
#include "interface/api/footprint_matching.h"
#include "interface/api/type_matching.h"
#include "interface/service/classification/service.h"
#include "interface/service/correspondence/service.h"
#include "interface/service/editing/history.h"
#include "interface/service/library/binding.h"
#include "interface/service/library/service.h"
#include "plugin/plugin_manager.h"
#include "plugin/task_service.h"
#include "util/logger.h"
#include "util/stacktrace.h"
#include "util/platform.h"
#include "util/result.h"

#include <filesystem>
#include <fstream>
#include <memory>
#include <nlohmann/json.hpp>
#include <sqlite3.h>
#include <sstream>
#include <string_view>


using json = nlohmann::json;

namespace kforge::api
{

// Implemented in routes.cpp. Declared here because routes.h is outside this
// change's write scope; ApiServer owns the TaskService and hands it to the
// route group before the HTTP server starts.
void register_plugin_task_routes(httplib::Server& srv, plugin::TaskService* tasks,
                                 plugin::PluginManager* plugins, storage::Database& db,
                                 util::ConfigStore* config);

namespace
{
// ---- Local-request guard: the server binds 127.0.0.1 and serves the webui
//      same-origin. CORS headers are echoed only for local origins, and any
//      request carrying a foreign Origin/Host (malicious web page, DNS
//      rebinding) is rejected before it reaches a handler — browsers still
//      send simple requests without a preflight, so header-only CORS is not
//      enough.

bool is_local_hostname(const std::string& host)
{
    return host == "127.0.0.1" || host == "localhost" || host == "[::1]";
}

// "http://host[:port][/path]" → true when host is a loopback address.
bool is_local_origin(const std::string& origin)
{
    constexpr std::string_view kHttpPrefix = "http://";
    if (!origin.starts_with(kHttpPrefix))
    {
        return false;
    }
    auto rest = origin.substr(kHttpPrefix.size());
    auto host_end = rest.find_first_of(":/");
    auto host = rest.substr(0, host_end);
    return is_local_hostname(host);
}

// Host header "host[:port]" → true when host is loopback (DNS-rebinding guard).
bool is_local_host(const std::string& host)
{
    auto colon = host.find(':');
    return is_local_hostname(host.substr(0, colon));
}

std::string find_webui_dir()
{
    auto exe_dir = kforge::util::get_resource_dir();
    auto pkg_dist = exe_dir / "webui" / "dist";
    if (std::filesystem::exists(pkg_dist / "index.html"))
    {
        return pkg_dist.string();
    }
    auto pkg = exe_dir / "webui";
    if (std::filesystem::exists(pkg / "index.html"))
    {
        return pkg.string();
    }

    kforge::util::log_error_trace("FATAL: webui/index.html not found next to exe at " + exe_dir.string());
    kforge::util::shutdown_logger();
    std::abort();
}

}  // anonymous namespace

ApiServer::ApiServer(int port) : port_(port), srv_(std::make_unique<httplib::Server>())
{
}

ApiServer::~ApiServer()
{
    // launcher destroy() 已完成 — dependencies may already be gone,
    // do NOT touch anything in a still-open fallback only if caller skipped launcher.
    if (closed_.load(std::memory_order_acquire))
    {
        return;
    }
    try
    {
        shutdown();
    }
    catch (const std::exception& e)
    {
        kforge::util::log_error{}("Shutdown error in destructor: {}", e.what());
    }
    catch (...)
    {
        kforge::util::log_error{}("Shutdown error in destructor: unknown exception");
    }
}

// ---- Launcher 服务接口 ----
util::Result<void> ApiServer::build(storage::DbService& db, util::ConfigStore& cfg,
                                    plugin::PluginManager& plugins, ImportManager& imports,
                                    TypeMatchingStartup& type_matching,
                                    FootprintMatchingStartup& footprint_matching)
{
    return init(db, &cfg, &plugins, &imports, &type_matching, &footprint_matching);
}

util::Result<void> ApiServer::destroy()
{
    shutdown();
    return {};
}

util::Result<void> ApiServer::init(storage::DbService& db, util::ConfigStore* cfg,
                                   plugin::PluginManager* plugins, ImportManager* imports,
                                   const TypeMatchingStartup* type_matching,
                                   const FootprintMatchingStartup* footprint_matching)
{
    closed_.store(false, std::memory_order_release);
    db_ = db.db.get();
    config_ = cfg;
    plugins_ = plugins;
    import_manager_ = imports;
    type_matching_ = type_matching;
    footprint_matching_ = footprint_matching;

    // 绑定服务、分页读取器与状态计数缓存全部归本次打开的 ApiServer 所有，
    // 重开创建新实例，旧请求无法访问新缓存。
    status_counts_.reset();
    binding_manager_ = std::make_shared<services::SymbolBindingManager>(*db_);
    symbol_page_reader_ = std::make_shared<SymbolPageReader>(*db_);

    // TaskService owns async plugin actions and admission; it is created before
    // route registration so handlers can be wired to the same instance.
    events_ = std::make_shared<EventHub>(storage::Database::instance_id());
    const std::weak_ptr hub = events_;
    tasks_ = std::make_unique<plugin::TaskService>(config_, plugin::TaskLimits{}, [hub](const plugin::TaskUpdate& task)
    {
        if (auto events = hub.lock())
        {
            json payload = {{"task_id", task.id}, {"state", plugin::task_state_name(task.state)},
                            {"cancelable", task.cancelable}, {"cancel_requested", task.cancel_requested},
                            {"revision", task.revision}};
            if (task.phase != plugin::TaskPhase::None)
                payload["phase"] = plugin::task_phase_name(task.phase);
            events->publish("task.updated", payload);
        }
    });
    db_->set_data_observer([hub](int64_t revision)
    {
        if (auto events = hub.lock())
            events->publish("data.changed", {{"instance_id", storage::Database::instance_id()},
                                             {"data_revision", revision}}, "data.changed");
    });
    if (import_manager_)
        import_manager_->attach_task_service(tasks_.get());
    if (auto* orchestrator = import_manager_ ? import_manager_->orchestrator() : nullptr)
        orchestrator->set_progress_observer([hub, throttle = std::make_shared<ImportProgressThrottle>()](
                                                const auto& progress, bool importing)
        {
            if (!throttle->should_publish(progress.phase, progress.completed, progress.total, importing))
                return;
            if (auto events = hub.lock())
                events->publish("import.progress", {{"importing", importing}, {"phase", progress.phase},
                                 {"completed", progress.completed}, {"total", progress.total}},
                                "import.progress");
        });

    setup_routes();
    srv_->set_exception_handler([](const httplib::Request& req, httplib::Response& res,
                                   std::exception_ptr exception) {
        try { if (exception) std::rethrow_exception(exception); }
        catch (const std::exception& e)
        {
            util::log_error{}("{} {}: {}: {}", req.method, req.path, typeid(e).name(), e.what());
        }
        catch (...) { util::log_error{}("{} {}: unknown exception", req.method, req.path); }
        res.status = 500;
        res.set_content(R"({"ok":false,"error":"Internal server error"})", "application/json");
    });
    srv_->set_mount_point("/", find_webui_dir());

    // CORS: 仅对本机 origin 回显响应头；外来 Origin/Host 请求直接拒绝。
    srv_->set_pre_routing_handler(
        [](const httplib::Request& req, httplib::Response& res)
        {
            if (req.has_header("Origin") &&
                !is_local_origin(req.get_header_value("Origin")))
            {
                res.status = httplib::StatusCode::Forbidden_403;
                res.set_content("Forbidden", "text/plain");
                return httplib::Server::HandlerResponse::Handled;
            }
            if (req.has_header("Host") && !is_local_host(req.get_header_value("Host")))
            {
                res.status = httplib::StatusCode::Forbidden_403;
                res.set_content("Forbidden", "text/plain");
                return httplib::Server::HandlerResponse::Handled;
            }
            if (req.method == "OPTIONS")
            {
                auto origin = req.get_header_value("Origin");
                if (!origin.empty())
                {
                    res.set_header("Access-Control-Allow-Origin", origin);
                }
                res.set_header("Access-Control-Allow-Methods", "GET, POST, OPTIONS");
                res.set_header("Access-Control-Allow-Headers", "Content-Type");
                res.status = 204;
                return httplib::Server::HandlerResponse::Handled;
            }
            return httplib::Server::HandlerResponse::Unhandled;
        });
    srv_->set_post_routing_handler(
        [](const httplib::Request& req, httplib::Response& res)
        {
            if (req.has_header("Origin"))
            {
                auto origin = req.get_header_value("Origin");
                if (is_local_origin(origin))
                {
                    res.set_header("Access-Control-Allow-Origin", origin);
                }
            }
        });

    // port 0 = auto-assign
    if (port_ == 0)
    {
        port_ = srv_->bind_to_any_port("127.0.0.1");
        if (port_ < 0)
        {
            kforge::util::log_error{}("Failed to bind to any port");
            return std::unexpected(
                kforge::util::Error::make<kforge::util::Error::Kind::ServiceError>("bind failed"));
        }
        thread_ = std::make_unique<std::thread>(
            [this]()
            {
                srv_->listen_after_bind();
            });
    }
    else
    {
        thread_ = std::make_unique<std::thread>(
            [this]()
            {
                srv_->listen("127.0.0.1", port_);
            });
    }
    kforge::util::log_info{}("Server bound to 127.0.0.1:{}", port_);

    // Expose the host API to plugin subprocesses (search APIs etc.)
    if (plugins_)
    {
        plugins_->set_api_port(port_);
    }
    return {};
}

void ApiServer::wait()
{
    if (thread_ && thread_->joinable())
    {
        thread_->join();
    }
}
// 停机顺序：先停接新请求（同时通知 SSE 与导入取消以唤醒在途处理器）→ 等待 HTTP 线程退出 →
// 停止任务、插件与全部导入并等待退出 → 释放本实例缓存/服务与 reader → 最后由 DbService 释放 writer。
void ApiServer::shutdown()
{
    // Claim cleanup once, while Launcher still owns the dependent services.
    // An unopened instance (including skipped startup) has nothing to stop.
    if (closed_.exchange(true, std::memory_order_acq_rel))
        return;
    if (events_)
        events_->close();
    if (db_)
        db_->set_data_observer(nullptr);
    if (auto* orchestrator = import_manager_ ? import_manager_->orchestrator() : nullptr)
        orchestrator->set_progress_observer(nullptr);
    if (import_manager_)
        import_manager_->request_shutdown_cancel();

    // 1. 先停接新 HTTP 请求并等待在途 HTTP 调用退出（不持工作线程所需的锁）
    kforge::util::log_info{}("Shutdown: stopping HTTP server...");
    if (srv_)
    {
        srv_->stop();
    }

    if (thread_ && thread_->joinable())
    {
        kforge::util::log_info{}("Shutdown: joining server thread...");
        try
        {
            thread_->join();
        }
        catch (const std::exception& e)
        {
            kforge::util::log_error{}("Thread join error: {}", e.what());
        }
        catch (...)
        {
            kforge::util::log_error{}("Thread join error: unknown");
        }
        thread_.reset();
    }

    // 2. 停止任务、插件与全部导入（后台/手动/目录），等待全部在途及排队调用退出
    if (tasks_)
    {
        try
        {
            tasks_->shutdown_all();
        }
        catch (const std::exception& e)
        {
            kforge::util::log_error{}("Task service shutdown error: {}", e.what());
        }
    }

    kforge::util::log_info{}("Shutdown: stopping plugins...");
    if (plugins_)
    {
        try
        {
            plugins_->shutdown_all();
        }
        catch (const std::exception& e)
        {
            kforge::util::log_error{}("Plugin shutdown error: {}", e.what());
        }
        catch (...)
        {
            kforge::util::log_error{}("Plugin shutdown error: unknown.Please send log to us");
        }
    }

    if (import_manager_)
    {
        import_manager_->attach_task_service(nullptr);
        import_manager_->stop_all_and_close();
    }

    // 3. 释放本实例拥有的服务与缓存，再关闭独立 reader（最后由 DbService 释放 writer 长期语句与连接）
    tasks_.reset();
    binding_manager_.reset();
    symbol_page_reader_.reset();
    status_counts_.reset();
    if (db_)
        db_->close_reader();
}

void ApiServer::touch_heartbeat()
{
    last_heartbeat_.store(std::chrono::steady_clock::now().time_since_epoch().count(),
                          std::memory_order_relaxed);
}

int64_t ApiServer::ms_since_heartbeat() const
{
    if (events_ && events_->active_subscribers() > 0)
    {
        return 0;
    }
    auto last = last_heartbeat_.load(std::memory_order_relaxed);
    if (last == 0)
    {
        return 0;  // no heartbeat yet → treat as fresh (give browser time to connect)
    }
    auto now = std::chrono::steady_clock::now().time_since_epoch().count();
    return (now - last) / 1000000;  // ns → ms
}


// tool: send JSON response
static void json_response(httplib::Response& r, const json& j)
{
    r.set_content(j.dump(), "application/json");
}

static std::string read_file_str(const std::string& path)
{
    std::ifstream f(path, std::ios::binary);
    if (!f.is_open())
    {
        return {};
    }
    std::ostringstream ss;
    ss << f.rdbuf();
    return ss.str();
}

void ApiServer::serve_plugin_icon(const std::filesystem::path& plugin_dir,
                                  const std::string& filename, httplib::Response& r)
{
    auto icon_path = plugin_dir / filename;
    if (!std::filesystem::exists(icon_path))
    {
        r.status = 404;
        return;
    }

    std::string ext = icon_path.extension().string();
    if (ext == ".svg")
    {
        r.set_content(read_file_str(icon_path.string()), "image/svg+xml");
    }
    else if (ext == ".png")
    {
        r.set_content(read_file_str(icon_path.string()), "image/png");
    }
    else
    {
        r.status = 404;
    }
}

void ApiServer::setup_routes()  // NOLINT(readability-function-cognitive-complexity)
{
    // ---- Route groups (extracted to src/api/routes.cpp) ----
    register_library_routes(*srv_, *db_);
    register_symbol_routes(*srv_, *db_, binding_manager_, symbol_page_reader_);
    register_library_manifest_routes(*srv_, *db_);
    register_graphics_routes(*srv_, *db_);
    register_plugin_routes(*srv_, plugins_, *db_);
    register_plugin_task_routes(*srv_, tasks_.get(), plugins_, *db_, config_);
    register_settings_routes(*srv_, *db_, import_manager_, config_);
    register_type_routes(*srv_, *db_, type_matching_);
    register_duplicate_scan_routes(*srv_, *db_);
    register_status_routes(*srv_, *db_);
    register_classify_routes(*srv_, *db_, import_manager_);
    register_event_route(*srv_, events_, [this] { touch_heartbeat(); });

    // ---- Heartbeat + import status (need ApiServer internals) ----
    srv_->Get("/api/status",
             [this](const httplib::Request&, httplib::Response& r)
             {
                 touch_heartbeat();
                 json j;
                 j["ok"] = true;
                 j["instance_id"] = storage::Database::instance_id();
                 const auto counts = status_counts_.read(*db_);
                 if (!counts)
                 {
                     j["ok"] = false;
                     j["error"] = counts.error().format_message();
                 }
                 else if (*counts)
                 {
                     const auto& snapshot = **counts;
                     j["data_revision"] = snapshot.data_revision;
                     j["symbols"] = snapshot.symbols;
                     j["footprints"] = snapshot.footprints;
                 }
                 else
                 {
                     j["busy"] = true;
                 }
                 r.set_content(j.dump(), "application/json");
             });

    srv_->Get("/api/import-status",
             [this](const httplib::Request&, httplib::Response& r)
             {
                 json j;
                 j["importing"] = import_manager_ && import_manager_->is_running();
                 // This endpoint describes the current task, entirely from memory.
                 // Database totals belong to /api/status and must not delay progress.
                 if (auto* orchestrator = import_manager_ ? import_manager_->orchestrator() : nullptr)
                 {
                     const auto progress = orchestrator->progress_snapshot();
                     j["progress"] = {{"phase", progress.phase},
                                      {"completed", progress.completed}, {"total", progress.total}};
                 }
                 else
                 {
                     j["progress"] = {{"phase", "idle"}, {"completed", 0}, {"total", 0}};
                 }
                 r.set_content(j.dump(), "application/json");
             });

    srv_->Post("/api/bye",
              [this](const httplib::Request&, httplib::Response& r)
              {
                  shutting_down_.store(true, std::memory_order_relaxed);
                  r.set_content(R"({"ok":true})", "application/json");
              });

    // ---- Classify / Check / Automatch (need Database*) ----
    const auto matching_context = configured_type_matching_context(*db_, type_matching_);
    srv_->Post("/api/classify",
              [matching_context](const httplib::Request& req, httplib::Response& r)
              {
                  auto body = type_matching_parse_request_body(req.body.empty() ? "{}" : req.body);
                  auto j = !body ? type_matching_error(body.error().format_message())
                      : matching_context ? type_matching_classify(*matching_context, *body)
                      : type_matching_error(matching_context.error().format_message());
                  if (j.contains("summary") &&
                      j["summary"].value("type_updated", 0) > 0)
                      services::note_successful_edit();
                  r.set_content(j.dump(), "application/json");
              });

    srv_->Post("/api/check",
              [this](const httplib::Request& req, httplib::Response& r)
              {
                  services::CheckOptions options;
                  if (!req.body.empty())
                  {
                      auto body = json::parse(req.body, nullptr, false);
                      if (body.is_discarded() || !body.is_object())
                      {
                          r.status = 400;
                          r.set_content(json{{"error", "Expected JSON object"}}.dump(),
                                        "application/json");
                          return;
                      }
                      if (body.contains("component_library_id") && !body["component_library_id"].is_null())
                      {
                          if (!body["component_library_id"].is_string())
                          {
                              r.status = 400;
                              r.set_content(json{{"error", "component_library_id must be a string"}}.dump(),
                                            "application/json");
                              return;
                          }
                          options.component_library_id = body["component_library_id"].get<std::string>();
                      }
                      if (body.contains("library_id") && !body["library_id"].is_null())
                      {
                          if (!body["library_id"].is_string())
                          {
                              r.status = 400;
                              r.set_content(json{{"error", "library_id must be a string"}}.dump(),
                                            "application/json");
                              return;
                          }
                          options.library_id = body["library_id"].get<std::string>();
                      }
                      if (body.contains("include_orphans"))
                      {
                          if (!body["include_orphans"].is_boolean())
                          {
                              r.status = 400;
                              r.set_content(json{{"error", "include_orphans must be a boolean"}}.dump(),
                                            "application/json");
                              return;
                          }
                          options.include_orphans = body["include_orphans"].get<bool>();
                      }
                  }

                  services::CorrespondenceService svc(db_);
                  auto issues = svc.check_all(options);
                  if (!issues)
                  {
                      r.status = issues.error().kind() == util::Error::Kind::ValidationError ? 400 : 500;
                      r.set_content(json{{"error", issues.error().format_message()}}.dump(),
                                    "application/json");
                      return;
                  }
                  auto severity_wire = [](correspondence::Issue::Severity sev) -> const char* {
                      switch (sev) {
                          case correspondence::Issue::Severity::Error: return "error";
                          case correspondence::Issue::Severity::Warning: return "warning";
                          case correspondence::Issue::Severity::Info: return "info";
                          default: return "warning";
                      }
                  };
                  json arr = json::array();
                  for (const auto& issue : *issues)
                  {
                      const std::string symbol_id = issue.entity_kind == "symbol" ? issue.entity_id : "";
                      const std::string issue_id = issue.issue_code + ":" + issue.entity_id;
                      arr.push_back({
                          {"id", issue_id},
                          {"entity_kind", issue.entity_kind},
                          {"symbol_id", symbol_id},
                          {"symbol", issue.entity_name},
                          {"library_id", issue.library_id},
                          {"library_name", issue.library_name},
                          {"component_library_id", issue.component_library_id},
                          {"issue_type", issue.issue_code},
                          {"severity", severity_wire(issue.severity)},
                          {"issue", issue.message},
                          {"suggested_fix", issue.suggested_fix},
                      });
                  }
                  r.set_content(arr.dump(), "application/json");
              });

    const auto make_fp_ctx = [this]() -> std::optional<FootprintMatchingContext> {
        if (!footprint_matching_ || !footprint_matching_->store) return std::nullopt;
        return FootprintMatchingContext{
            *db_, *footprint_matching_->store,
            footprint_matching_->configured_path, footprint_matching_->seed_path,
        };
    };

    srv_->Get("/api/footprint-matching",
              [make_fp_ctx](const httplib::Request&, httplib::Response& r)
              {
                  auto ctx = make_fp_ctx();
                  if (!ctx)
                  {
                      r.status = 500;
                      r.set_content(json{{"ok", false}, {"error", "Footprint matching not configured"}}.dump(),
                                    "application/json");
                      return;
                  }
                  r.set_content(footprint_matching_get(*ctx).dump(), "application/json");
              });

    srv_->Post("/api/footprint-matching",
               [make_fp_ctx](const httplib::Request& req, httplib::Response& r)
               {
                   auto ctx = make_fp_ctx();
                   if (!ctx)
                   {
                       r.status = 500;
                       r.set_content(json{{"ok", false}, {"error", "Footprint matching not configured"}}.dump(),
                                     "application/json");
                       return;
                   }
                   auto body = json::parse(req.body, nullptr, false);
                   if (body.is_discarded())
                   {
                       r.status = 400;
                       r.set_content(json{{"ok", false}, {"error", "Invalid JSON body"}}.dump(),
                                     "application/json");
                       return;
                   }
                   auto [status, payload] = footprint_matching_save(*ctx, body);
                   r.status = status;
                   r.set_content(payload.dump(), "application/json");
               });

    srv_->Post("/api/footprint-matching/reload",
               [make_fp_ctx](const httplib::Request&, httplib::Response& r)
               {
                   auto ctx = make_fp_ctx();
                   if (!ctx)
                   {
                       r.status = 500;
                       r.set_content(json{{"ok", false}, {"error", "Footprint matching not configured"}}.dump(),
                                     "application/json");
                       return;
                   }
                   auto [status, payload] = footprint_matching_reload(*ctx);
                   r.status = status;
                   r.set_content(payload.dump(), "application/json");
               });

    srv_->Post("/api/footprint-matching/preview",
               [make_fp_ctx](const httplib::Request& req, httplib::Response& r)
               {
                   auto ctx = make_fp_ctx();
                   if (!ctx)
                   {
                       r.status = 500;
                       r.set_content(json{{"ok", false}, {"error", "Footprint matching not configured"}}.dump(),
                                     "application/json");
                       return;
                   }
                   auto body = json::parse(req.body.empty() ? "{}" : req.body, nullptr, false);
                   if (body.is_discarded())
                   {
                       r.status = 400;
                       r.set_content(json{{"ok", false}, {"error", "Invalid JSON body"}}.dump(),
                                     "application/json");
                       return;
                   }
                   auto [status, payload] = footprint_matching_preview(*ctx, body);
                   r.status = status;
                   r.set_content(payload.dump(), "application/json");
               });

    srv_->Post("/api/automatch",
              [this](const httplib::Request& req, httplib::Response& r)
              {
                  services::AutoMatchOptions opts;
                  if (!req.body.empty())
                  {
                      auto body = json::parse(req.body, nullptr, false);
                      if (body.is_discarded() || !body.is_object())
                      {
                          r.status = 400;
                          r.set_content(json{{"error", "Expected JSON object"}}.dump(),
                                        "application/json");
                          return;
                      }
                      if (body.contains("component_library_id") && body["component_library_id"].is_string())
                          opts.component_library_id = body["component_library_id"].get<std::string>();
                      if (body.contains("library_id") && body["library_id"].is_string())
                          opts.library_id = body["library_id"].get<std::string>();
                      if (body.contains("limit") && body["limit"].is_number_integer())
                          opts.limit = static_cast<std::size_t>(std::clamp(body["limit"].get<int>(), 1, 1000));
                      if (body.contains("min_score") && body["min_score"].is_number())
                          opts.min_score = std::clamp(body["min_score"].get<double>(), 0.0, 1.0);
                  }

                  std::shared_ptr<const correspondence::FootprintMatchingSnapshot> snap;
                  if (footprint_matching_ && footprint_matching_->store)
                      snap = footprint_matching_->store->current_snapshot();

                  services::CorrespondenceService svc(db_);
                  auto sug = svc.suggest_matches(opts, snap.get());
                  if (!sug)
                  {
                      r.status = sug.error().kind() == util::Error::Kind::ValidationError ? 400 : 500;
                      r.set_content(json{{"error", sug.error().format_message()}}.dump(),
                                    "application/json");
                      return;
                  }
                  json arr = json::array();
                  for (const auto& match : *sug)
                  {
                      arr.push_back({
                          {"symbol_id", match.symbol_id},
                          {"symbol", match.symbol_name},
                          {"library_id", match.library_id},
                          {"library_name", match.library_name},
                          {"component_library_id", match.component_library_id},
                          {"pin_count", match.pin_count},
                          {"footprint_id", match.footprint_id},
                          {"footprint", match.footprint_name},
                          {"footprint_ref", match.footprint_ref},
                          {"pad_count", match.pad_count},
                          {"score", static_cast<int>(match.score * 100.0 + 0.5)},
                          {"matched_rule_id", match.matched_rule_id},
                          {"reasons", match.reasons},
                          {"footprint_status", match.footprint_status},
                          {"locked", match.locked},
                      });
                  }
                  r.set_content(arr.dump(), "application/json");
              });

    // Per-symbol match suggestions — lazy, computed on click
    srv_->Post("/api/symbols/([^/]+)/matches",
              [this](const httplib::Request& req, httplib::Response& r)
              {
                  auto id = req.matches[1];
                  std::shared_ptr<const correspondence::FootprintMatchingSnapshot> snap;
                  if (footprint_matching_ && footprint_matching_->store)
                      snap = footprint_matching_->store->current_snapshot();

                  services::CorrespondenceService svc(db_);
                  auto sug = svc.suggest_matches_for(id, 10, snap.get());
                  if (!sug)
                  {
                      r.status = sug.error().kind() == util::Error::Kind::NotFound ? 404 : 500;
                      r.set_content(json{{"error", sug.error().format_message()}}.dump(),
                                    "application/json");
                      return;
                  }
                  json arr = json::array();
                  for (const auto& s : *sug)
                  {
                      arr.push_back({
                          {"footprint_id", s.footprint_id},
                          {"footprint", s.footprint_name},
                          {"footprint_ref", s.footprint_ref},
                          {"pad_count", s.pad_count},
                          {"score", static_cast<int>(s.score * 100.0 + 0.5)},
                          {"matched_rule_id", s.matched_rule_id},
                          {"reasons", s.reasons},
                          {"footprint_status", s.footprint_status},
                      });
                  }
                  r.set_content(arr.dump(), "application/json");
              });
}

}  // namespace kforge::api
