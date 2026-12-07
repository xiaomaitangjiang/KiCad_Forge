#include "cli.h"

#include "third_party/httplib.h"
#include "util/platform.h"

#include <algorithm>
#include <filesystem>
#include <fstream>
#include <thread>

namespace kforge::cli
{
namespace
{
using Clock = std::chrono::steady_clock;
using namespace std::chrono_literals;
constexpr std::size_t max_response_bytes = 32 * 1024 * 1024;

struct Response
{
    int status;
    Json body;
};

Response request(int port, const Command& command, Clock::time_point deadline)
{
    const auto remaining = std::chrono::ceil<std::chrono::milliseconds>(deadline - Clock::now());
    if (remaining <= 0ms) throw Error(4, "timeout", "Request deadline exceeded");

    httplib::Client client("127.0.0.1", port);
    client.set_connection_timeout(std::min(remaining, 1000ms));
    client.set_read_timeout(remaining);
    client.set_write_timeout(remaining);
    client.set_url_encode(false);
    httplib::Request req;
    req.method = command.body ? "POST" : "GET";
    req.path = command.path;
    req.params.insert(command.query.begin(), command.query.end());
    req.headers.emplace("Accept", "application/json");
    if (command.body)
    {
        try
        {
            req.body = command.body->dump();
        }
        catch (const Json::type_error&)
        {
            invalid("Request input must be UTF-8");
        }
        req.headers.emplace("Content-Type", "application/json");
    }

    std::string data;
    bool too_large = false;
    req.content_receiver = [&](const char* bytes, std::size_t size, uint64_t, uint64_t) {
        if (size > max_response_bytes - data.size())
        {
            too_large = true;
            return false;
        }
        if (Clock::now() >= deadline) return false;
        data.append(bytes, size);
        return true;
    };
    const auto reply = client.send(req);
    if (too_large) throw Error(5, "response_too_large", "Response exceeds 32 MiB");
    if (Clock::now() >= deadline)
        throw Error(4, "timeout", "Request deadline exceeded");
    if (!reply)
        throw Error(4, "host_unavailable", "Could not communicate with KiForge: " +
                    httplib::to_string(reply.error()));
    return {reply->status, Json::parse(data, nullptr, false)};
}

std::string field_string(const Json& object, const char* field)
{
    const auto value = object.find(field);
    return value != object.end() && value->is_string() ? value->get<std::string>() : std::string{};
}

bool has_fields(const Json& value, const std::vector<std::string_view>& fields)
{
    if (!value.is_object()) return false;
    return std::ranges::all_of(fields, [&](const auto key) { return value.contains(key); });
}

Json successful(Response response, const Command& command)
{
    const auto& body = response.body;
    auto code = field_string(body, "error_code");
    if (code.empty()) code = field_string(body, "code");
    auto message = field_string(body, "error");
    if (message.empty()) message = "Host request failed (HTTP " + std::to_string(response.status) + ")";
    if (code == "plugin_unknown" || code == "action_unknown" || code == "plugin_disabled")
        throw Error(5, std::move(code), message);
    if (response.status == 404)
    {
        if (command.path.starts_with("/api/graphics/") ||
            command.path.ends_with("/graphics"))
        {
            if (code.empty()) throw Error(5, "capability_unavailable", "Graphics service unavailable");
        }
        throw Error(3, code.empty() ? std::string(command.missing_code) : std::move(code), message);
    }
    if (response.status == 400) invalid(message);
    if (command.path == "/api/duplicate-symbols" && response.status == 409)
        throw Error(5, "scan_expired", message);
    const auto ok = body.find("ok");
    if (response.status < 200 || response.status >= 300 || (ok != body.end() && *ok == false))
        throw Error(5, "request_failed", message);
    const bool shape_ok = command.array
        ? body.is_array() && std::ranges::all_of(body, [&](const auto& row) {
              return has_fields(row, command.fields);
          })
        : has_fields(body, command.fields);
    if (!shape_ok || (ok != body.end() && !ok->is_boolean()))
        throw Error(5, "invalid_response", "KiForge returned an unexpected response");
    return std::move(response.body);
}

std::optional<int> verify_instance(const std::filesystem::path& record, Clock::time_point deadline)
{
    const auto stem = record.stem().u8string();
    if (stem.size() != 32 ||
        stem.find_first_not_of(u8"0123456789abcdef") != std::u8string::npos)
        return std::nullopt;
    const std::string id(stem.begin(), stem.end());
    std::error_code error;
    if (!std::filesystem::is_regular_file(std::filesystem::symlink_status(record, error)) ||
        std::filesystem::file_size(record, error) > 512 || error)
        return std::nullopt;
    std::ifstream file(record, std::ios::binary);
    char buffer[513];
    file.read(buffer, sizeof(buffer));
    if (file.bad() || file.gcount() >= static_cast<std::streamsize>(sizeof(buffer))) return std::nullopt;
    const auto descriptor = Json::parse(buffer, buffer + file.gcount(), nullptr, false);
    if (field_string(descriptor, "instance_id") != id || !descriptor.contains("port") ||
        !descriptor["port"].is_number_integer())
        return std::nullopt;
    const auto port = descriptor["port"].get<int64_t>();
    if (port < 1 || port > 65535) return std::nullopt;
    try
    {
        Command identity{.path = "/api/status"};
        const auto reply = request(static_cast<int>(port), identity, std::min(deadline, Clock::now() + 300ms));
        if (reply.status == 200 && field_string(reply.body, "instance_id") == id)
            return static_cast<int>(port);
    }
    catch (const Error&)
    {
        // A stale endpoint can refuse a connection or have been reassigned.
    }
    return std::nullopt;
}

int discover(Clock::time_point deadline)
{
    const auto directory = std::filesystem::path(util::get_data_dir()) / "run";
    std::error_code error;
    std::filesystem::directory_iterator entry(directory, error);
    std::optional<int> selected;
    std::size_t records = 0;
    for (; !error && entry != std::filesystem::directory_iterator(); entry.increment(error))
    {
        if (Clock::now() >= deadline || ++records > 128)
            throw Error(4, "host_unavailable", "Instance lookup exceeded its budget. Use --endpoint.");
        if (entry->path().extension() != ".json") continue;
        const auto port = verify_instance(entry->path(), deadline);
        if (!port) continue;
        if (selected)
            throw Error(4, "ambiguous_instance", "Multiple KiForge instances found. Use --endpoint.");
        selected = port;
    }
    if (error && error != std::errc::no_such_file_or_directory)
        throw Error(4, "host_unavailable", "Could not read KiForge instance directory. Use --endpoint.");
    if (!selected)
        throw Error(4, "host_unavailable", "No running KiForge instance found. Use --endpoint if it is running.");
    return *selected;
}

Json wait_for_task(int port, const std::string& id, Clock::time_point deadline)
{
    const Command command{.path = "/api/tasks/" + id, .missing_code = "task_not_found",
                          .fields = {"task_id", "state"}};
    for (;;)
    {
        const auto record = successful(request(port, command, deadline), command);
        const auto state = field_string(record, "state");
        if (field_string(record, "task_id") != id)
            throw Error(5, "invalid_response", "KiForge returned the wrong task");
        if (state == "succeeded")
        {
            const auto result = record.find("result");
            if (result == record.end() || !result->is_object())
                throw Error(5, "task_result_unavailable", "The completed task has no result");
            if (result->contains("ok") && (*result)["ok"] == false)
                throw Error(5, "request_failed", field_string(*result, "error"));
            return {{"task_id", id}, {"result", *result}};
        }
        if (state == "failed" || state == "cancelled")
        {
            auto message = field_string(record, "error");
            if (message.empty()) message = "KiForge task " + state;
            throw Error(5, "task_" + state, message);
        }
        if (state != "queued" && state != "running")
            throw Error(5, "invalid_response", "KiForge returned an unknown task state");
        std::this_thread::sleep_until(std::min(deadline, Clock::now() + 250ms));
    }
}
}

Json execute(const Invocation& invocation)
{
    const auto deadline = Clock::now() + invocation.timeout;
    const int port = invocation.port ? *invocation.port : discover(std::min(deadline, Clock::now() + 3s));
    const auto& command = invocation.command;
    auto data = successful(request(port, command, deadline), command);
    if (command.task)
    {
        const auto id = field_string(data, "task_id");
        if (id.empty() || id.size() > 128 ||
            id.find_first_not_of("abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789-_") !=
                std::string::npos)
            throw Error(5, "invalid_response", "KiForge returned an invalid task ID");
        return wait_for_task(port, id, deadline);
    }
    if (command.output_key.empty()) return data;
    return {{std::string(command.output_key), std::move(data)}};
}
}
