#pragma once

namespace httplib { class Server; }
namespace kforge::storage { class Database; }

namespace kforge::api {
void register_graphics_routes(httplib::Server& server, storage::Database& database);
}
