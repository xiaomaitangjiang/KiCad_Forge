#include "interface/api/graphics_routes.h"
#include "interface/service/graphics/service.h"

#include <httplib.h>

#include <charconv>
#include <semaphore>

namespace kforge::api {
namespace {

using nlohmann::json;
using graphics::Error;
using services::graphics::Operation;

void send(httplib::Response& response, const json& value, int status = 200,
          size_t max_bytes = graphics::svg_bytes) {
    auto encoded = value.dump(-1, ' ', false, json::error_handler_t::replace);
    if (encoded.size() > max_bytes) graphics::over_budget("Graphics response exceeds its byte limit");
    response.status = status;
    response.set_header("Cache-Control", "no-store");
    response.set_header("X-Content-Type-Options", "nosniff");
    response.set_content(std::move(encoded), "application/json; charset=utf-8");
}

void send_error(httplib::Response& response, const Error& error) {
    send(response, {{"ok", false}, {"code", error.code},
                    {"error", std::string_view(error.what()).substr(0, 2048)}}, error.status);
}

void run(httplib::Response& response, const std::function<void()>& operation) {
    try {
        operation();
    } catch (const Error& error) {
        send_error(response, error);
    } catch (const json::parse_error&) {
        send_error(response, {400, "invalid_request", "Expected a JSON request body"});
    } catch (const std::exception&) {
        send_error(response, {500, "internal_error", "Rendering the KiCad source failed"});
    }
}

using Slots = std::counting_semaphore<2>;
struct Permit {
    Slots& slots;
    bool acquired = slots.try_acquire();
    ~Permit() { if (acquired) slots.release(); }
};

graphics::Checkpoint deadline(const httplib::Request& request) {
    const auto start = std::chrono::steady_clock::now();
    const auto limit = start + std::chrono::seconds(8);
    return [&request, limit, next = start]() mutable {
        const auto now = std::chrono::steady_clock::now();
        if (now < next) return;
        next = now + std::chrono::milliseconds(10);
        if (now >= limit || request.is_connection_closed())
            throw Error(503, "graphics_timeout", "Graphics request did not complete in time");
    };
}

json read_body(const httplib::ContentReader& reader, size_t limit, const graphics::Checkpoint& check) {
    std::string body;
    bool exceeded = false;
    bool late = false;
    const bool complete = reader([&](const char* data, size_t count) {
        if (count > limit - body.size()) {
            exceeded = true;
            return false;
        }
        try { check(); } catch (const Error&) { late = true; return false; }
        body.append(data, count);
        return true;
    });
    if (late) throw Error(503, "graphics_timeout", "Graphics request timed out while reading");
    if (exceeded) graphics::over_budget("Graphics request body exceeds the limit");
    if (!complete) throw Error(400, "invalid_request", "Unable to read graphics request body");
    return json::parse(body, [](int depth, json::parse_event_t, json&) {
        if (depth > 24) throw Error(400, "invalid_request", "Graphics request is nested too deeply");
        return true;
    });
}

void respond(httplib::Response& response, const json& result, bool svg,
             size_t max_bytes = graphics::svg_bytes) {
    if (result.value("ok", false) && svg) {
        response.set_header("Cache-Control", "no-store");
        response.set_header("Content-Security-Policy", "default-src 'none'; sandbox");
        response.set_header("X-Content-Type-Options", "nosniff");
        response.set_content(result.at("svg").get<std::string>(), "image/svg+xml; charset=utf-8");
        return;
    }
    send(response, result, result.value("ok", false) ? 200 : 409, max_bytes);
}

}

void register_graphics_routes(httplib::Server& server, storage::Database& database) {
    auto slots = std::make_shared<Slots>(2);
    auto post = [&](const char* path, Operation op, size_t limit = 16 * 1024 * 1024,
                    size_t response_limit = graphics::svg_bytes) {
        server.Post(path, [slots, &database, op, limit, response_limit](const httplib::Request& request,
                     httplib::Response& response, const httplib::ContentReader& reader) {
            bool consumed = false;
            run(response, [&] {
                Permit permit{*slots};
                if (!permit.acquired) throw Error(429, "graphics_busy", "Too many graphics requests");
                if (request.is_multipart_form_data())
                    throw Error(400, "invalid_request", "Expected a JSON graphics request");
                if (request.has_header("Content-Length")) {
                    const auto value = request.get_header_value("Content-Length");
                    std::uint64_t bytes{};
                    const auto* end = value.data() + value.size();
                    const auto parsed = std::from_chars(value.data(), end, bytes);
                    if (parsed.ec == std::errc::result_out_of_range || bytes > limit)
                        graphics::over_budget("Graphics request body exceeds the limit");
                    if (parsed.ec != std::errc{} || parsed.ptr != end)
                        throw Error(400, "invalid_request", "Invalid graphics request content length");
                }
                auto check = deadline(request);
                const auto body = read_body(reader, limit, check);
                consumed = true;
                respond(response, services::graphics::execute(database, op, body, check), false, response_limit);
            });
            if (!consumed) response.set_header("Connection", "close");
        });
    };
    post("/api/graphics/symbol", Operation::Symbol);
    post("/api/graphics/footprint", Operation::Footprint);
    post("/api/graphics/diff/symbol", Operation::SymbolDiff);
    post("/api/graphics/diff/footprint", Operation::FootprintDiff);
    post("/api/graphics/diff/symbol-lib", Operation::LibraryDiff, 40 * 1024 * 1024);
    post("/api/graphics/extract-symbol", Operation::Extract, 40 * 1024 * 1024);
    post("/api/graphics/merge/symbol-lib", Operation::LibraryMerge, 48 * 1024 * 1024,
         graphics::library_bytes);

    for (const bool symbol : {true, false}) {
        server.Get(symbol ? R"(/api/symbols/([^/]+)/graphics)" : R"(/api/footprints/([^/]+)/graphics)",
            [slots, &database, symbol](const httplib::Request& request, httplib::Response& response) {
                run(response, [&] {
                    Permit permit{*slots};
                    if (!permit.acquired) throw Error(429, "graphics_busy", "Too many graphics requests");
                    auto check = deadline(request);
                    const auto format = request.get_param_value("format");
                    if (!format.empty() && format != "svg" && format != "json")
                        throw Error(400, "invalid_request", "Unknown graphics format");
                    json options = json::object();
                    if (symbol) for (const auto key : {"unit", "body_style"}) {
                        if (!request.has_param(key)) continue;
                        const auto value = request.get_param_value(key);
                        int index{};
                        const auto* end = value.data() + value.size();
                        const auto parsed = std::from_chars(value.data(), end, index);
                        if (parsed.ec != std::errc{} || parsed.ptr != end)
                            throw Error(400, "invalid_request", "Invalid graphics view");
                        options[key] = index;
                    }
                    const json body = {{"source", {{"mode", "lookup"},
                        {symbol ? "symbol_id" : "footprint_id", request.matches[1].str()}}},
                        {"options", std::move(options)}};
                    const auto op = symbol ? Operation::Symbol : Operation::Footprint;
                    respond(response, services::graphics::execute(database, op, body, check), format == "svg");
                });
            });
    }
}

}
