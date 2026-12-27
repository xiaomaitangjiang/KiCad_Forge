#include "interface/service/graphics/service.h"

#include "core/db/database.h"
#include "core/db/source_key.h"
#include "core/graphics/footprint_scene_parser.h"
#include "core/graphics/symbol_lib_merge.h"
#include "interface/service/library/footprint_resolver.h"

#include <array>
#include <fstream>
#include <memory>

namespace kforge::services::graphics {
using namespace kforge::graphics;
using nlohmann::json;

namespace {
[[noreturn]] void bad_request(std::string message) {
    throw Error(400, "invalid_request", std::move(message));
}

std::string optional_string(const json& input, std::string_view key) {
    const auto it = input.find(key);
    if (it == input.end()) return {};
    if (!it->is_string()) bad_request("Expected a string for " + std::string(key));
    auto value = it->get<std::string>();
    if (value.empty() || value.size() > 4096 || value.find('\0') != std::string::npos)
        bad_request("Invalid value for " + std::string(key));
    return value;
}

std::string_view content(const json& input, size_t limit) {
    if (!input.is_string()) bad_request("Expected a string containing KiCad source");
    const auto& text = input.get_ref<const std::string&>();
    if (text.size() > limit) over_budget("KiCad source exceeds its size limit");
    return text;
}

std::string read_file(const std::filesystem::path& path, size_t limit, const Checkpoint& check) {
    std::error_code error;
    if (!std::filesystem::is_regular_file(path, error) || error)
        throw Error(404, "missing_file", "The registered KiCad source is unavailable");
    std::ifstream file(path, std::ios::binary);
    if (!file) throw Error(404, "missing_file", "The registered KiCad source cannot be opened");
    std::string source;
    std::array<char, 64 * 1024> buffer{};
    while (file) {
        if (check) check();
        file.read(buffer.data(), static_cast<std::streamsize>(buffer.size()));
        const auto count = static_cast<size_t>(file.gcount());
        if (count > limit - source.size()) over_budget("KiCad file exceeds its size limit");
        source.append(buffer.data(), count);
    }
    if (file.bad()) throw Error(500, "internal_error", "Reading the registered source failed");
    return source;
}

struct Locator {
    std::string id, name, lib_id, library, package, path;
    json description() const {
        return {{"mode", "lookup"}, {"id", id}, {"name", name},
                {"library_id", lib_id}, {"library", library}, {"component_library_id", package}};
    }
};

std::string column(sqlite3_stmt* statement, int index) {
    auto* text = reinterpret_cast<const char*>(sqlite3_column_text(statement, index));
    return text ? text : "";
}

std::unique_ptr<sqlite3_stmt, decltype(&sqlite3_finalize)> query(
    sqlite3* database, const char* sql, std::initializer_list<std::string_view> values) {
    sqlite3_stmt* statement{};
    const auto status = sqlite3_prepare_v2(database, sql, -1, &statement, nullptr);
    std::unique_ptr<sqlite3_stmt, decltype(&sqlite3_finalize)> handle(statement, sqlite3_finalize);
    if (status != SQLITE_OK) throw Error(500, "internal_error", "Preparing library lookup failed");
    int parameter = 0;
    for (auto value : values) {
        if (sqlite3_bind_text(statement, ++parameter, value.empty() ? "" : value.data(),
                              static_cast<int>(value.size()), SQLITE_TRANSIENT) != SQLITE_OK)
            throw Error(500, "internal_error", "Binding library lookup failed");
    }
    return handle;
}

struct Ambiguous : Error {
    json candidates = json::array();
    bool truncated{};
    Ambiguous() : Error(409, "ambiguous", "More than one registered object matches the lookup") {}
};

Locator locate(storage::Database& database, const json& source, bool symbol) {
    auto id = optional_string(source, symbol ? "symbol_id" : "footprint_id");
    auto name = optional_string(source, "name");
    const auto lib_id = optional_string(source, "library_id");
    auto library = optional_string(source, symbol ? "library_name" : "library");
    const auto package = optional_string(source, "component_library_id");
    if ((id.empty() == name.empty()) ||
        (!id.empty() && (!lib_id.empty() || !library.empty() || !package.empty())) ||
        (!symbol && !lib_id.empty()) || source.contains("path") || source.contains("content"))
        bad_request("Use an ID or a name with optional library filters");
    if (!symbol) {
        if (const auto pos = name.find(':'); pos != std::string::npos) {
            auto qualifier = name.substr(0, pos);
            name = name.substr(pos + 1);
            if (qualifier.empty() || name.empty() || (!library.empty() && library != qualifier))
                bad_request("Invalid footprint library reference");
            library = std::move(qualifier);
        }
    }

    struct QueryData {
        std::vector<Locator> found;
        std::vector<std::pair<std::string, std::string>> owners;
    };
    auto snapshot_res = database.try_with_read_snapshot(
        std::chrono::milliseconds(150),
        [&](const storage::ReadSnapshot& snap) -> util::Result<QueryData>
        {
            QueryData data;
            const auto* sql = symbol ? R"SQL(
                SELECT s.id,s.name,l.id,l.name,COALESCE(l.component_library_id,''),l.file_path
                FROM symbols s JOIN libraries l ON l.id=s.library_id
                WHERE ((?1<>'' AND s.id=?1) OR (?1='' AND s.name=?2))
                  AND (?3='' OR l.id=?3) AND (?4='' OR l.name=?4)
                  AND (?5='' OR l.component_library_id=?5) ORDER BY s.id LIMIT 51
            )SQL" : R"SQL(
                SELECT id,name,'',COALESCE(footprint_lib_name,''),'',library_path
                FROM footprints WHERE ((?1<>'' AND id=?1) OR (?1='' AND name=?2))
                ORDER BY id
            )SQL";
            auto statement = symbol ? query(snap.handle(), sql, {id, name, lib_id, library, package}) :
                                      query(snap.handle(), sql, {id, name});
            int status;
            while ((status = sqlite3_step(statement.get())) == SQLITE_ROW) {
                data.found.push_back({column(statement.get(), 0), column(statement.get(), 1),
                                      column(statement.get(), 2), column(statement.get(), 3),
                                      column(statement.get(), 4), column(statement.get(), 5)});
                if (data.found.size() > 10'000)
                    over_budget("Too many footprint matches; specify a UUID");
            }
            if (status != SQLITE_DONE)
            {
                const int ext = sqlite3_extended_errcode(snap.handle());
                return std::unexpected(util::Error::make_with_sqlite_code<util::Error::Kind::DbError>(
                    std::string("Reading registered objects failed: ") + sqlite3_errmsg(snap.handle()),
                    ext));
            }

            if (!symbol && !data.found.empty()) {
                auto packages = query(snap.handle(),
                    "SELECT id,footprint_path FROM component_libraries WHERE footprint_path<>'' ORDER BY id", {});
                while ((status = sqlite3_step(packages.get())) == SQLITE_ROW)
                    data.owners.emplace_back(column(packages.get(), 0), column(packages.get(), 1));
                if (status != SQLITE_DONE)
                {
                    const int ext = sqlite3_extended_errcode(snap.handle());
                    return std::unexpected(util::Error::make_with_sqlite_code<util::Error::Kind::DbError>(
                        std::string("Reading library packages failed: ") + sqlite3_errmsg(snap.handle()),
                        ext));
                }
            }
            return data;
        });
    if (!snapshot_res)
        throw Error(500, "internal_error", snapshot_res.error().format_message());
    if (!*snapshot_res)
        throw Error(429, "graphics_busy", "The library database is busy");

    auto found = std::move((*snapshot_res)->found);
    auto owners = std::move((*snapshot_res)->owners);

    if (!symbol) {
        std::erase_if(found, [&](Locator& row) {
            const auto path = path_from_utf8(row.path);
            if (row.library.empty()) row.library = path_to_utf8(path.parent_path().stem());
            if (!library.empty() && library != row.library) return true;
            // Prefer the most specific registered footprint root.
            size_t depth = 0;
            for (const auto& [owner, root_name] : owners) {
                const auto root = path_from_utf8(root_name);
                if (root_name.size() <= depth || !storage::path_belongs_to(path, root)) continue;
                row.package = owner;
                depth = root_name.size();
            }
            return !package.empty() && row.package != package;
        });
    }
    if (found.empty()) throw Error(404, "not_found", "No registered object matches the lookup");
    if (found.size() > 1) {
        Ambiguous error;
        error.truncated = found.size() > 50;
        for (size_t i = 0; i < std::min<size_t>(50, found.size()); ++i)
            error.candidates.push_back(found[i].description());
        throw error;
    }
    return std::move(found.front());
}

struct Resolved {
    Scene scene;
    json description;
};

Resolved resolve(storage::Database& database, const json& source, bool symbol,
                 bool show_hidden, const Checkpoint& check) {
    if (!source.is_object()) bad_request("Expected a source object");
    const auto mode = optional_string(source, "mode");
    std::string source_storage;
    std::string name;
    std::string_view bytes;
    json description;
    if (mode == "content") {
        if (source.contains("symbol_id") || source.contains("footprint_id") || source.contains("path"))
            bad_request("Content sources cannot include lookup fields");
        bytes = content(source.at("content"), object_bytes);
        if (symbol) name = optional_string(source, "symbol_name");
        description = {{"mode", mode}};
    } else if (mode == "lookup") {
        const auto located = locate(database, source, symbol);
        name = located.name;
        description = located.description();
        source_storage = read_file(path_from_utf8(located.path), symbol ? library_bytes : object_bytes, check);
        bytes = source_storage;
    } else {
        bad_request("Unknown source mode");
    }

    if (symbol && name.empty()) bad_request("symbol_name is required");
    auto scene = symbol && mode == "lookup" ? lookup_symbol_scene(bytes, name, show_hidden, check) :
                 symbol ? SymbolLibrary(bytes, check).scene(name, show_hidden, check) :
                          footprint_scene(bytes, check);
    if (!description.contains("name")) description["name"] = scene.name;
    return {std::move(scene), std::move(description)};
}

RenderOptions render_options(const json& input) {
    if (!input.is_object()) bad_request("Expected a render options object");
    RenderOptions options;
    auto index = [&](std::string_view field) -> std::optional<int> {
        auto value = input.find(field);
        if (value == input.end()) return {};
        if (!value->is_number_integer() || *value < 1 || *value > 512)
            bad_request("Invalid unit or body style");
        return value->get<int>();
    };
    options.unit = index("unit");
    options.body_style = index("body_style");
    options.show_pad_numbers = input.value("show_pad_numbers", true);
    if (auto v = input.find("layers"); v != input.end()) {
        if (!v->is_array() || v->size() > 128) bad_request("Invalid layer list");
        options.layers = v->get<std::vector<std::string>>();
    }
    if (auto v = input.find("view_box"); v != input.end()) {
        if (!v->is_array() || v->size() != 4) bad_request("Invalid view box");
        for (const auto& coord : *v)
            if (!coord.is_number() || !std::isfinite(coord.get<double>()) || std::abs(coord.get<double>()) > 1e8)
                bad_request("Invalid view box coordinate");
        const double x = (*v)[0], y = (*v)[1], width = (*v)[2], height = (*v)[3];
        if (width < 0.0001 || height < 0.0001) bad_request("View box dimensions must be positive");
        options.view_box = Box{x, y, x + width, y + height};
    }
    return options;
}
}

json execute(storage::Database& database, Operation operation, const json& request, const Checkpoint& check) {
    try {
        if (!request.is_object()) bad_request("Expected a JSON object");
        if (operation == Operation::LibraryDiff) {
            const auto& before = request.at("before_content");
            const auto& after = request.at("after_content");
            std::optional<SymbolLibrary> old, current;
            if (!before.is_null()) old.emplace(content(before, library_bytes), check);
            if (!after.is_null()) current.emplace(content(after, library_bytes), check);
            return compare_libraries(old ? &*old : nullptr, current ? &*current : nullptr,
                                     request.value("include_unchanged", false),
                                     request.value("ignore_kf_id", true), check);
        }
        if (operation == Operation::Extract) {
            const auto name = optional_string(request, "symbol_name");
            if (name.empty()) bad_request("symbol_name is required");
            const SymbolLibrary library(content(request.at("content"), library_bytes), check);
            json ancestors = json::array();
            for (auto parent = library.parent(name); !parent.empty(); parent = library.parent(parent))
                ancestors.push_back(parent);
            return {{"ok", true}, {"symbol_name", name}, {"ancestors", std::move(ancestors)},
                    {"content", library.extract(name)}};
        }
        if (operation == Operation::LibraryMerge) {
            auto opt_lib = [&](std::string_view key) -> std::optional<std::string_view> {
                const auto it = request.find(key);
                if (it == request.end() || it->is_null()) return std::nullopt;
                return content(*it, library_bytes);
            };
            std::map<std::string, std::string, std::less<>> resolutions;
            if (const auto it = request.find("resolutions"); it != request.end() && !it->is_null()) {
                if (!it->is_object()) bad_request("resolutions must be a JSON object");
                for (const auto& [sym_name, choice] : it->items()) {
                    if (!choice.is_string()) bad_request("Resolution choice must be a string");
                    resolutions.emplace(sym_name, choice.get<std::string>());
                }
            }
            auto merged = merge_symbol_libraries(
                opt_lib("base_content"), opt_lib("ours_content"), opt_lib("theirs_content"),
                resolutions, check);
            json conflicts = json::array();
            for (const auto& c : merged.conflicts) {
                conflicts.push_back({
                    {"name", c.name},
                    {"kind", c.kind},
                    {"ours_source", c.ours_source ? json(*c.ours_source) : json(nullptr)},
                    {"theirs_source", c.theirs_source ? json(*c.theirs_source) : json(nullptr)},
                });
            }
            json out = {
                {"ok", true},
                {"auto_merged_count", merged.auto_merged_count},
                {"conflicts", std::move(conflicts)},
            };
            if (merged.merged_content) out["merged_content"] = *merged.merged_content;
            return out;
        }

        const bool symbol = operation == Operation::Symbol || operation == Operation::SymbolDiff;
        const bool diff = operation == Operation::SymbolDiff || operation == Operation::FootprintDiff;
        const auto raw_options = request.value("options", json::object());
        const auto options = render_options(raw_options);
        if (!diff) {
            const auto source = resolve(database, request.at("source"), symbol,
                                        raw_options.value("show_hidden_props", false), check);
            auto result = render_scene(source.scene, options, check);
            result["resolved"] = source.description;
            return result;
        }
        const auto& before = request.at("before");
        const auto& after = request.at("after");
        auto b = before.is_null() ? std::nullopt : std::optional(resolve(database, before, symbol, false, check));
        auto a = after.is_null() ? std::nullopt : std::optional(resolve(database, after, symbol, false, check));
        auto result = render_diff(b ? &b->scene : nullptr, a ? &a->scene : nullptr, options, check);
        result["resolved_before"] = b ? b->description : json{};
        result["resolved_after"] = a ? a->description : json{};
        return result;
    } catch (const Ambiguous& error) {
        return {{"ok", false}, {"code", error.code}, {"error", error.what()},
                {"candidates", error.candidates}, {"candidates_truncated", error.truncated}};
    } catch (const json::type_error&) {
        bad_request("Invalid graphics request field type");
    } catch (const json::out_of_range&) {
        bad_request("Missing graphics request field");
    }
}
}
