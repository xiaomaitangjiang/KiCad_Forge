#pragma once

#include <string>
#include <string_view>
#include <vector>

#include "core/model/symbol.h"
#include "correspondence/checker.h"
#include "interface/service/library/footprint_resolver.h"

namespace kforge::services
{

/// 符号级稳定问题分类（/api/check 与 /api/symbols?format=page 唯一共享口径）。
namespace issue_code
{
inline constexpr const char* kFootprintUnassigned = "footprint_unassigned";
inline constexpr const char* kFootprintNotFound = "footprint_not_found";
inline constexpr const char* kFootprintAmbiguous = "footprint_ambiguous";
inline constexpr const char* kFootprintStale = "footprint_stale";
inline constexpr const char* kFootprintCheckFailed = "footprint_check_failed";
inline constexpr const char* kModelUnassigned = "model_unassigned";
inline constexpr const char* kModelStale = "model_stale";
inline constexpr const char* kModelCheckFailed = "model_check_failed";
inline constexpr const char* kOrphanFootprint = "orphan_footprint";
inline constexpr const char* kOrphanModel = "orphan_model";
}  // namespace issue_code

struct SymbolIssueSummary
{
    std::string code;
    correspondence::Issue::Severity severity{correspondence::Issue::Severity::Warning};
    correspondence::Issue::Type legacy_type{correspondence::Issue::Type::MissingFootprint};
    std::string message;
    std::string suggested_fix;
};

inline bool is_valid_symbol_issue_filter(std::string_view value)
{
    return value.empty() || value == "any" || value == "ok" || value == "footprint_any" ||
           value == "model_any" || value == issue_code::kFootprintUnassigned ||
           value == issue_code::kFootprintNotFound || value == issue_code::kFootprintAmbiguous ||
           value == issue_code::kFootprintStale || value == issue_code::kFootprintCheckFailed ||
           value == issue_code::kModelUnassigned || value == issue_code::kModelStale ||
           value == issue_code::kModelCheckFailed;
}

inline std::vector<SymbolIssueSummary> classify_symbol_issues(const core::Symbol& sym,
                                                              const Resolution& resolution)
{
    if (core::is_exempt_from_footprint_check(sym))
        return {};

    std::vector<SymbolIssueSummary> out;
    const auto& name = sym.name();
    const auto& ref = resolution.reference;

    switch (resolution.status)
    {
        case FootprintStatus::Unassigned:
            out.push_back({
                issue_code::kFootprintUnassigned,
                correspondence::Issue::Severity::Warning,
                correspondence::Issue::Type::EmptyFootprintField,
                "Symbol '" + name + "' has no footprint assigned",
                "Assign a footprint or run auto footprint matching",
            });
            return out;
        case FootprintStatus::NotFound:
            out.push_back({
                issue_code::kFootprintNotFound,
                correspondence::Issue::Severity::Error,
                correspondence::Issue::Type::MissingFootprint,
                "Symbol '" + name + "' references footprint '" + ref + "' which was not found",
                "Import the footprint library or update the symbol footprint",
            });
            return out;
        case FootprintStatus::Ambiguous:
            out.push_back({
                issue_code::kFootprintAmbiguous,
                correspondence::Issue::Severity::Error,
                correspondence::Issue::Type::NameMismatch,
                "Symbol '" + name + "' references ambiguous footprint '" + ref + "'",
                "Specify a library-qualified footprint reference (Lib:Name)",
            });
            return out;
        case FootprintStatus::Stale:
            out.push_back({
                issue_code::kFootprintStale,
                correspondence::Issue::Severity::Error,
                correspondence::Issue::Type::MissingFootprint,
                "Symbol '" + name + "' footprint file is missing or stale ('" + ref + "')",
                "Restore the footprint file or re-import the library",
            });
            return out;
        case FootprintStatus::CheckFailed:
            out.push_back({
                issue_code::kFootprintCheckFailed,
                correspondence::Issue::Severity::Error,
                correspondence::Issue::Type::MissingFootprint,
                "Symbol '" + name + "' footprint file check failed ('" + ref + "')",
                "Check file permissions and storage availability",
            });
            return out;
        case FootprintStatus::Available:
            break;
    }

    switch (resolution.model_status)
    {
        case ModelStatus::Unassigned:
            out.push_back({
                issue_code::kModelUnassigned,
                correspondence::Issue::Severity::Warning,
                correspondence::Issue::Type::MissingModel3D,
                "Symbol '" + name + "' has no 3D model linked",
                "Assign a 3D model to its footprint",
            });
            break;
        case ModelStatus::Stale:
            out.push_back({
                issue_code::kModelStale,
                correspondence::Issue::Severity::Warning,
                correspondence::Issue::Type::MissingModel3D,
                "Symbol '" + name + "' 3D model file is missing or stale",
                "Restore the 3D model file or re-link a valid model",
            });
            break;
        case ModelStatus::CheckFailed:
            out.push_back({
                issue_code::kModelCheckFailed,
                correspondence::Issue::Severity::Warning,
                correspondence::Issue::Type::MissingModel3D,
                "Symbol '" + name + "' 3D model file check failed",
                "Check file permissions and storage availability",
            });
            break;
        case ModelStatus::Available:
            break;
    }

    return out;
}

inline bool matches_symbol_issue_filter(const core::Symbol& sym, const Resolution& resolution,
                                        std::string_view filter)
{
    if (filter.empty())
        return true;
    const auto issues = classify_symbol_issues(sym, resolution);
    if (filter == "ok")
        return issues.empty();
    if (filter == "any")
        return !issues.empty();
    if (filter == "footprint_any")
    {
        for (const auto& issue : issues)
            if (issue.code.starts_with("footprint_"))
                return true;
        return false;
    }
    if (filter == "model_any")
    {
        for (const auto& issue : issues)
            if (issue.code.starts_with("model_"))
                return true;
        return false;
    }
    for (const auto& issue : issues)
        if (issue.code == filter)
            return true;
    return false;
}

inline int symbol_issue_severity_rank(const core::Symbol& sym, const Resolution& resolution)
{
    const auto issues = classify_symbol_issues(sym, resolution);
    if (issues.empty())
        return 2;  // ok
    for (const auto& issue : issues)
        if (issue.severity == correspondence::Issue::Severity::Error)
            return 0;  // error
    return 1;          // warning
}

}  // namespace kforge::services
