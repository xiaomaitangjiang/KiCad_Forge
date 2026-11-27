#pragma once

namespace httplib { class Server; }
namespace kforge::storage { class Database; }

namespace kforge::api
{

void register_duplicate_scan_routes(httplib::Server& server, storage::Database& db);

}  // namespace kforge::api
