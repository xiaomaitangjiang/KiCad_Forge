#pragma once

#include <chrono>
#include <initializer_list>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <nlohmann/json.hpp>

namespace kforge::cli
{
using Json = nlohmann::json;
using Parameters = std::vector<std::pair<std::string, std::string>>;

class Error : public std::runtime_error
{
public:
    Error(int exit_code, std::string code, const std::string& message)
        : std::runtime_error(message), exit_code(exit_code), code(std::move(code)) {}

    int exit_code;
    std::string code;
};

[[noreturn]] inline void invalid(const std::string& message)
{
    throw Error(2, "invalid_arguments", message);
}

struct Command
{
    std::string path;
    Parameters query;
    std::optional<Json> body;
    std::string_view output_key;
    std::string_view missing_code = "not_found";
    std::vector<std::string_view> fields;
    bool array = false;
    bool task = false;
};

struct Invocation
{
    std::optional<int> port;
    std::chrono::milliseconds timeout{60000};
    Command command;
    enum { Run, Help, Version } mode = Run;
};

Invocation parse(const std::vector<std::string>& argv);
Json execute(const Invocation& invocation);
std::string_view help();
}
