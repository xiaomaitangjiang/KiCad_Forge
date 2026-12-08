#include "cli.h"

#include <algorithm>
#include <array>
#include <charconv>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <limits>
#include <map>

namespace kforge::cli
{
namespace
{
struct Input
{
    std::vector<std::string> words;
    std::map<std::string, std::string, std::less<>> options;

    std::optional<std::string> take(std::string_view name)
    {
        const auto found = options.find(name);
        if (found == options.end()) return std::nullopt;
        auto value = std::move(found->second);
        options.erase(found);
        return value;
    }

    std::string require(std::string_view name)
    {
        const auto value = take(name);
        if (!value || value->empty()) invalid("Required option: " + std::string(name));
        return *value;
    }

    void count(std::size_t expected) const
    {
        if (words.size() != expected) invalid("Wrong number of arguments. See --help.");
    }
};

Input read_arguments(const std::vector<std::string>& argv)
{
    constexpr std::string_view flags[] = {
        "--json", "--help", "--version", "--issue-only", "--include-facets", "--ids",
    };
    Input input;
    bool positional = false;
    for (std::size_t i = 0; i < argv.size(); ++i)
    {
        const std::string& word = argv[i];
        if (!positional && word == "--")
        {
            positional = true;
            continue;
        }
        if (positional || !word.starts_with("--"))
        {
            input.words.push_back(word);
            continue;
        }
        const auto equal = word.find('=');
        const auto name = word.substr(0, equal);
        const bool flag = std::ranges::find(flags, name) != std::end(flags);
        std::string value;
        if (!flag)
        {
            if (equal != std::string::npos)
                value = word.substr(equal + 1);
            else
            {
                if (i + 1 == argv.size() || argv[i + 1].starts_with("--"))
                    invalid("Missing value for " + name);
                value = argv[++i];
            }
        }
        else if (equal != std::string::npos)
            invalid("Unexpected value for " + name);
        if (!input.options.emplace(name, std::move(value)).second)
            invalid("Duplicate option: " + name);
    }
    return input;
}

int64_t number(std::string_view value, int64_t min, int64_t max, std::string_view name)
{
    int64_t parsed{};
    const auto [end, error] = std::from_chars(value.data(), value.data() + value.size(), parsed);
    if (error != std::errc{} || end != value.data() + value.size() || parsed < min || parsed > max)
        invalid(std::string(name) + " must be an integer in " + std::to_string(min) +
                ".." + std::to_string(max));
    return parsed;
}

bool hex(char ch)
{
    return (ch >= '0' && ch <= '9') || (ch >= 'a' && ch <= 'f') || (ch >= 'A' && ch <= 'F');
}

const std::string& uuid(const std::string& value, bool package = false)
{
    if (package && value == "default") return value;
    // Existing libraries and packages can have legacy 16-digit hex IDs.
    if (value.size() == 16 && std::ranges::all_of(value, hex)) return value;
    if (value.size() != 36) invalid("Expected a UUID");
    for (std::size_t i = 0; i < value.size(); ++i)
    {
        const bool separator = i == 8 || i == 13 || i == 18 || i == 23;
        if (separator ? value[i] != '-' : !hex(value[i])) invalid("Expected a UUID");
    }
    return value;
}

const std::string& identifier(const std::string& value)
{
    const auto safe = [](char ch) {
        return (ch >= 'a' && ch <= 'z') || (ch >= 'A' && ch <= 'Z') ||
               (ch >= '0' && ch <= '9') || ch == '-' || ch == '_' || ch == '.' || ch == ':';
    };
    if (value.empty() || value.size() > 128 || value == "." || value == ".." ||
        !std::ranges::all_of(value, safe))
        invalid("Invalid identifier");
    return value;
}

std::string read_stream(std::istream& stream, std::size_t limit)
{
    std::array<char, 16384> buffer{};
    std::string contents;
    while (stream.read(buffer.data(), buffer.size()) || stream.gcount() > 0)
    {
        const auto bytes = static_cast<std::size_t>(stream.gcount());
        if (bytes > limit - contents.size()) invalid("Input exceeds its size limit");
        contents.append(buffer.data(), bytes);
    }
    if (!stream.eof() || stream.bad()) invalid("Could not read input");
    return contents;
}

std::string read_file(const std::string& path, std::size_t limit)
{
    if (path == "-") return read_stream(std::cin, limit);
    const std::filesystem::path native(std::u8string(path.begin(), path.end()));
    std::error_code error;
    if (!std::filesystem::is_regular_file(native, error)) invalid("Expected a regular input file: " + path);
    std::ifstream file(native, std::ios::binary);
    if (!file) invalid("Cannot open input: " + path);
    return read_stream(file, limit);
}

Json read_json(const std::string& path)
{
    auto value = Json::parse(read_file(path, 4 * 1024 * 1024), nullptr, false);
    if (!value.is_object()) invalid("Input must contain a JSON object");
    return value;
}

Command object(std::string path, std::initializer_list<std::string_view> fields = {},
               std::string_view wrapper = {})
{
    return {.path = std::move(path), .output_key = wrapper, .fields = fields};
}

Command items(std::string path, std::initializer_list<std::string_view> fields = {})
{
    auto command = object(std::move(path), fields, "items");
    command.array = true;
    return command;
}

Command post(Command command, Json body = Json::object())
{
    command.body = std::move(body);
    return command;
}

void parameter(Input& input, Command& command, std::string_view option, const char* key)
{
    if (const auto value = input.take(option)) command.query.emplace_back(key, *value);
}

void numeric_parameter(Input& input, Command& command, std::string_view option, const char* key,
                       int64_t minimum, int64_t maximum)
{
    if (const auto value = input.take(option))
        command.query.emplace_back(key, std::to_string(number(*value, minimum, maximum, option)));
}

void scope(Input& input, Json& body)
{
    if (const auto id = input.take("--package")) body["component_library_id"] = uuid(*id, true);
    if (const auto id = input.take("--library")) body["library_id"] = uuid(*id);
}

Command search(Input& input, std::string_view group)
{
    input.count(3);
    auto command = items("/api/" + std::string(group) + "s/search", {"id", "name", "score"});
    if (group == "footprint")
        command.fields.insert(command.fields.end(), {"library", "pad_count"});
    if (group == "model")
        command.fields.push_back("format");
    command.query.emplace_back("q", input.words[2]);
    numeric_parameter(input, command, "--limit", "limit", 1, 500);
    parameter(input, command, "--near", "near");
    return command;
}

Command symbol_page(Input& input)
{
    input.count(2);
    auto command = object("/api/symbols", {"total", "offset", "limit", "instance_id", "data_revision"});
    command.query.emplace_back("format", "page");
    parameter(input, command, "--query", "q");
    parameter(input, command, "--library", "library");
    parameter(input, command, "--type", "type_id");
    if (const auto id = input.take("--package"))
        command.query.emplace_back("component_library_id", uuid(*id, true));
    if (const auto id = input.take("--locate"))
        command.query.emplace_back("locate_id", uuid(*id));
    numeric_parameter(input, command, "--limit", "limit", 1, 500);
    numeric_parameter(input, command, "--offset", "offset", 0, std::numeric_limits<int64_t>::max());
    if (input.take("--issue-only")) command.query.emplace_back("issue_only", "1");
    if (input.take("--include-facets")) command.query.emplace_back("include_facets", "1");
    if (input.take("--ids"))
    {
        command.query.emplace_back("fields", "ids");
        command.fields.push_back("ids");
    }
    else
        command.fields.push_back("items");
    return command;
}

Command duplicate_scan(Input& input)
{
    if (input.words.size() < 3) invalid("Use symbol duplicates scan or page");
    if (input.words[2] == "scan")
    {
        input.count(3);
        auto body = Json::object();
        scope(input, body);
        return post(object("/api/duplicate-symbols/scan", {"scan_id", "groups", "data_revision"}),
                    std::move(body));
    }
    if (input.words[2] != "page") invalid("Use symbol duplicates scan or page");
    input.count(4);
    constexpr auto max = std::numeric_limits<int64_t>::max();
    auto command = object("/api/duplicate-symbols");
    command.query.emplace_back("scan_id", std::to_string(number(input.words[3], 1, max, "scan-id")));
    numeric_parameter(input, command, "--offset", "offset", 0, max);
    numeric_parameter(input, command, "--group", "group", 0, max);
    command.fields = {command.query.back().first == "group" ? "group" : "groups"};
    return command;
}

Command graphics_diff(Input& input)
{
    input.count(5);
    const auto& kind = input.words[2];
    const auto& before_path = input.words[3];
    const auto& after_path = input.words[4];
    if (before_path == "-" && after_path == "-") invalid("Only one side may read stdin");
    if (kind == "symbol-lib")
    {
        return post(object("/api/graphics/diff/symbol-lib", {"items"}),
                    {{"before_content", read_file(before_path, 16 * 1024 * 1024)},
                     {"after_content", read_file(after_path, 16 * 1024 * 1024)}});
    }
    if (kind != "symbol" && kind != "footprint") invalid("Unknown graphics diff kind");
    const auto source = [&](const std::string& path, std::string_view name) {
        Json result = {{"mode", "content"}, {"content", read_file(path, 2 * 1024 * 1024)}};
        if (kind == "symbol")
            if (const auto symbol = input.take(name)) result["symbol_name"] = *symbol;
        return result;
    };
    return post(object("/api/graphics/diff/" + kind, {"overlay_svg", "change_kind"}),
                {{"before", source(before_path, "--before-symbol")},
                 {"after", source(after_path, "--after-symbol")}});
}

Command task(std::string_view plugin, std::string_view action, Json args)
{
    auto command = post(object("/api/tasks", {"task_id"}),
                        {{"plugin_id", plugin}, {"action", action}, {"args", std::move(args)}});
    command.task = true;
    return command;
}

Command git_query(Input& input, std::string_view name)
{
    constexpr std::string_view plugin = "com.kicad_forge.git_version";
    if (name != "status" && name != "history" && name != "show" && name != "diff")
        invalid("Unknown Git command");
    input.count(name == "show" ? 3 : 2);
    Json args = {{"target_library", input.require("--target-library")}};
    if (name == "show")
    {
        args["oid"] = input.words[2];
        return task(plugin, "commit_detail", std::move(args));
    }
    if (name == "history")
    {
        args["format"] = "graph_v1";
        if (const auto limit = input.take("--limit")) args["limit"] = number(*limit, 1, 500, "--limit");
        if (const auto cursor = input.take("--cursor")) args["cursor"] = *cursor;
    }
    return task(plugin, name, std::move(args));
}

Command read_command(Input& input)
{
    const auto& words = input.words;
    if (words.empty()) invalid("A command is required. See --help.");
    const auto& group = words[0];
    const std::string_view name = words.size() > 1 ? words[1] : std::string_view{};
    if (group == "status")
    {
        input.count(1);
        return object("/api/status", {"instance_id"});
    }
    if (name == "search" && (group == "symbol" || group == "footprint" || group == "model"))
        return search(input, group);
    if (group == "symbol" && name == "list") return symbol_page(input);
    if (group == "symbol" && name == "duplicates") return duplicate_scan(input);
    if (group == "graphics" && name == "diff") return graphics_diff(input);
    if (group == "git") return git_query(input, name);
    if (group == "lcsc" && name == "analyze")
    {
        input.count(3);
        return task("com.kicad_forge.lcsc_import", "analyze", {{"lcsc_id", words[2]}});
    }
    if (group == "library" && name == "manifest")
    {
        input.count(2);
        return post(object("/api/library-manifest", {"manifest_version", "libraries", "symbols", "footprints"}),
                    {{"root", input.require("--root")}, {"target", input.require("--target")}});
    }
    if (group == "symbol" && name == "verify-selection")
    {
        input.count(2);
        return post(object("/api/symbols/verify-selection", {"matched_ids", "data_revision"}),
                    read_json(input.require("--input")));
    }
    if (group == "symbol" && name == "export")
    {
        if (words.size() < 3 || words.size() > 202) invalid("Specify between 1 and 200 UUIDs");
        auto ids = Json::array();
        for (std::size_t i = 2; i < words.size(); ++i) ids.push_back(uuid(words[i]));
        auto request = post(object("/api/editing/export", {"items", "version"}), {{"ids", std::move(ids)}});
        request.missing_code = "symbol_not_found";
        return request;
    }
    if (group == "type" && name == "preview")
    {
        input.count(2);
        const auto path = input.take("--input");
        auto body = path ? read_json(*path) : Json::object();
        scope(input, body);
        return post(object("/api/component-type-matching/preview", {"mode"}), std::move(body));
    }
    if (group == "task" && name == "list")
    {
        input.count(2);
        return object("/api/plugins/" + identifier(input.require("--plugin")) + "/tasks", {"tasks"});
    }

    // These routes take one identifier. Each suffix and method is fixed here.
    if (group == "symbol" && (name == "show" || name == "binding" || name == "suggest-matches"))
    {
        input.count(3);
        const auto base = "/api/symbols/" + uuid(words[2]);
        auto command = name == "show" ? object(base, {"id", "name", "library_id"}, "symbol") :
                       name == "binding" ? object(base + "/binding", {"footprint_id", "model_id"}) :
                           post(items(base + "/matches", {"footprint_id", "score"}));
        command.missing_code = "symbol_not_found";
        return command;
    }
    if (name == "graphics" && (group == "symbol" || group == "footprint"))
    {
        input.count(3);
        auto command = object("/api/" + group + "s/" + uuid(words[2]) + "/graphics", {"svg"});
        command.query.emplace_back("format", "json");
        if (group == "symbol")
        {
            numeric_parameter(input, command, "--unit", "unit", 0, 10000);
            numeric_parameter(input, command, "--body-style", "body_style", 0, 10000);
        }
        return command;
    }
    if (group == "library" && name == "sublibraries")
    {
        input.count(3);
        return object("/api/component-libraries/" + uuid(words[2], true) + "/symbol-libraries",
                      {"libraries"});
    }
    if (group == "plugin" && name == "state")
    {
        input.count(3);
        return object("/api/plugins/" + identifier(words[2]) + "/state", {"enabled", "revision"});
    }
    if (group == "task" && name == "show")
    {
        input.count(3);
        return object("/api/tasks/" + identifier(words[2]), {"task_id", "state"});
    }
    if (group == "import" && name == "operation")
    {
        input.count(3);
        return object("/api/imports/operations/" + identifier(words[2]));
    }

    static constexpr struct
    {
        std::string_view group;
        std::string_view name;
        const char* path;
        bool array;
        bool is_post;
    } simple[] = {
        {"app", "info", "/api/app-info", false, false},
        {"import", "status", "/api/import-status", false, false},
        {"library", "list", "/api/libraries", true, false},
        {"library", "packages", "/api/component-libraries", true, false},
        {"library", "check", "/api/check", true, true},
        {"library", "suggest-matches", "/api/automatch", true, true},
        {"footprint", "list", "/api/footprints", true, false},
        {"type", "list", "/api/component-types", true, false},
        {"type", "rules", "/api/component-type-matching", false, false},
        {"plugin", "list", "/api/plugins", true, false},
        {"plugin", "diagnostics", "/api/plugin-diagnostics", true, false},
    };
    const auto selected = std::ranges::find_if(simple, [&](const auto& spec) {
        return spec.group == group && spec.name == name;
    });
    if (selected == std::end(simple)) invalid("Unknown command. See --help.");
    input.count(2);
    auto command = selected->array ? items(selected->path) : object(selected->path);
    return selected->is_post ? post(std::move(command)) : std::move(command);
}
}

Invocation parse(const std::vector<std::string>& argv)
{
    auto input = read_arguments(argv);
    Invocation invocation;
    if (input.take("--help")) { invocation.mode = Invocation::Help; return invocation; }
    if (input.take("--version")) { invocation.mode = Invocation::Version; return invocation; }
    input.take("--json");
    if (const auto endpoint = input.take("--endpoint"))
    {
        constexpr std::string_view prefix = "http://127.0.0.1:";
        if (!endpoint->starts_with(prefix)) invalid("--endpoint must be http://127.0.0.1:<port>");
        invocation.port = static_cast<int>(number(std::string_view(*endpoint).substr(prefix.size()),
                                                  1, 65535, "--endpoint port"));
    }
    if (const auto timeout = input.take("--timeout-ms"))
        invocation.timeout = std::chrono::milliseconds(number(*timeout, 1, 300000, "--timeout-ms"));
    invocation.command = read_command(input);
    if (!input.options.empty()) invalid("Unsupported option: " + input.options.begin()->first);
    return invocation;
}

std::string_view help()
{
    return R"(Usage: kiforge-cli [--endpoint http://127.0.0.1:<port>] [--timeout-ms <ms>] <command>
With no --endpoint, locate a running KiForge instance in its data directory.
Data commands emit one UTF-8 JSON object. --json explicitly selects the default.

  status | app info | import status | import operation <id>
  library list | library packages | library sublibraries <package-uuid>
  library manifest --root <dir> --target <dir>
  library check | library suggest-matches
  symbol list [--query <text>] [--package <uuid>] [--library <uuid>] [--type <id>]
              [--limit <n>] [--offset <n>] [--locate <uuid>] [--issue-only]
              [--include-facets] [--ids]
  symbol search <query> | footprint search <query> | model search <query>
      Search options: --limit <n> --near <anchor>
  symbol show <uuid> | symbol binding <uuid> | symbol suggest-matches <uuid>
  symbol verify-selection --input <file-or-stdin> | symbol export <uuid>...
  symbol duplicates scan [--package <uuid>] [--library <uuid>]
  symbol duplicates page <scan-id> [--offset <n>] [--group <n>]
  symbol graphics <uuid> [--unit <n>] [--body-style <n>] | footprint graphics <uuid>
  graphics diff <symbol|footprint|symbol-lib> <before> <after>
      For symbol inputs: --before-symbol <name> --after-symbol <name>
  footprint list | type list | type rules
  type preview [--input <file-or-stdin>] [--package <uuid>] [--library <uuid>]
  plugin list | plugin state <id> | plugin diagnostics
  task show <id> | task list --plugin <id>
  git status | git history [--limit <n>] [--cursor <cursor>] | git show <oid> | git diff
      Git options: --target-library <path> is required
  lcsc analyze <number>

  --help | --version
)";
}
}
