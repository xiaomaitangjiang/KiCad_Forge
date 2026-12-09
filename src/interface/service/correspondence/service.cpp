#include "interface/service/correspondence/service.h"

#include <optional>
#include <unordered_set>

#include "core/db/database.h"
#include "core/repo/repositories.h"
#include "correspondence/checker.h"
#include "interface/service/library/footprint_resolver.h"
#include "interface/service/library/symbol_issues.h"

namespace kforge::services {

CorrespondenceService::CorrespondenceService(storage::Database* db) : db_(db) {}

util::Result<std::vector<correspondence::Issue>> CorrespondenceService::check_all(
    const CheckOptions& options) {
    std::vector<storage::CheckSymbolRow> rows;
    Snapshot snapshot;

    {
        auto session = db_->session();  // 同一快照内取符号与关联，不被同进程写入穿插
        const storage::SymbolScope scope{
            .component_library_id = options.component_library_id,
            .library_id = options.library_id,
        };
        if (auto valid = scope.validate(session); !valid)
            return std::unexpected(valid.error());

        storage::SymbolRepository sr(session);
        auto loaded_rows = sr.find_for_check(scope);
        if (!loaded_rows) return std::unexpected(loaded_rows.error());
        auto loaded_snapshot = load_snapshot_light(session);
        if (!loaded_snapshot) return std::unexpected(loaded_snapshot.error());

        rows = std::move(*loaded_rows);
        snapshot = std::move(*loaded_snapshot);
    }  // 检查与文件 stat 在 DB 会话外执行，不阻塞写入与导入

    FileCheckContext files;
    std::vector<correspondence::Issue> issues;
    std::unordered_set<core::Uuid> referenced_footprints;

    for (const auto& row : rows) {
        const auto& sym = row.symbol;
        const auto resolution = resolve_symbol(sym, snapshot, files);
        if (!resolution.footprint_id.empty()) {
            referenced_footprints.insert(resolution.footprint_id);
        }
        const auto classified = classify_symbol_issues(sym, resolution);
        for (const auto& item : classified) {
            correspondence::Issue issue;
            issue.severity = item.severity;
            issue.type = item.legacy_type;
            issue.entity_kind = "symbol";
            issue.entity_id = sym.id();
            issue.entity_name = sym.name();
            issue.library_id = sym.library_id();
            issue.library_name = row.library_name;
            issue.component_library_id = row.component_library_id;
            issue.issue_code = item.code;
            issue.message = item.message;
            issue.suggested_fix = item.suggested_fix;
            issues.push_back(std::move(issue));
        }
    }

    if (options.include_orphans) {
        for (const auto& link : snapshot.symbol_links) {
            if (!link.footprint_id.empty()) referenced_footprints.insert(link.footprint_id);
        }
        for (const auto& fp : snapshot.footprints) {
            if (!referenced_footprints.contains(fp.id())) {
                correspondence::Issue issue;
                issue.severity = correspondence::Issue::Severity::Info;
                issue.type = correspondence::Issue::Type::OrphanFootprint;
                issue.entity_kind = "footprint";
                issue.entity_id = fp.id();
                issue.entity_name = fp.name();
                issue.library_name = snapshot.library_of(fp);
                issue.issue_code = issue_code::kOrphanFootprint;
                issue.message = "Footprint '" + fp.name() + "' is not referenced by any symbol";
                issue.suggested_fix = "Link to a symbol or remove if unused";
                issues.push_back(std::move(issue));
            }
        }

        std::unordered_set<core::Uuid> linked_models;
        for (const auto& [fp_id, model_ids] : snapshot.model_links) {
            for (const auto& mid : model_ids) linked_models.insert(mid);
        }
        for (const auto& model : snapshot.models) {
            if (!linked_models.contains(model.id())) {
                const auto path_str = path_to_utf8(model.file_path());
                correspondence::Issue issue;
                issue.severity = correspondence::Issue::Severity::Info;
                issue.type = correspondence::Issue::Type::OrphanModel;
                issue.entity_kind = "model";
                issue.entity_id = model.id();
                issue.entity_name = path_str;
                issue.issue_code = issue_code::kOrphanModel;
                issue.message = "3D model '" + path_str + "' is not referenced by any footprint";
                issue.suggested_fix = "Link to a footprint or remove if unused";
                issues.push_back(std::move(issue));
            }
        }
    }

    return issues;
}

util::Result<std::vector<correspondence::MatchSuggestion>>
CorrespondenceService::suggest_matches() {
    // Cap to avoid O(n*m) explosion. 截断放在 SQL 里：旧实现先 find_all()
    // 把 22K 符号 + 15K 封装（含属性 JSON / 焊盘）全部解析，再取前 2000/1000，
    // 既慢又长时间占着 DB 会话。判分只需要身份、名字、封装引用、引脚/焊盘数。
    constexpr size_t MAX_SYMS = 2000;
    constexpr size_t MAX_FPS = 1000;

    std::vector<core::Symbol> syms;
    std::vector<core::Footprint> fps;
    {
        auto session = db_->session();
        storage::SymbolRepository sr(session);
        storage::FootprintRepository fr(session);

        auto loaded_syms = sr.find_for_matching(MAX_SYMS);
        if (!loaded_syms) return std::unexpected(loaded_syms.error());
        auto loaded_fps = fr.find_for_matching(MAX_FPS);
        if (!loaded_fps) return std::unexpected(loaded_fps.error());
        syms = std::move(*loaded_syms);
        fps = std::move(*loaded_fps);
    }  // 判分是纯 CPU，先放掉 DB 会话

    return correspondence::CorrespondenceChecker::suggest_matches(syms, fps);
}

util::Result<std::vector<correspondence::MatchSuggestion>>
CorrespondenceService::suggest_matches_for(const core::Uuid& symbol_id, size_t top_n) {
    std::optional<core::Symbol> sym;
    std::vector<core::Footprint> fps;
    {
        auto session = db_->session();
        storage::SymbolRepository sr(session);
        storage::FootprintRepository fr(session);

        auto loaded_sym = sr.find_by_id(symbol_id);
        if (!loaded_sym) return std::unexpected(loaded_sym.error());
        // Single symbol × all footprints is O(F) — no cap, so footprints beyond
        // the batch cap can still be suggested. 判分仍只需要轻量字段。
        auto loaded_fps = fr.find_for_matching(0);
        if (!loaded_fps) return std::unexpected(loaded_fps.error());

        sym = std::move(*loaded_sym);
        fps = std::move(*loaded_fps);
    }  // 纯 CPU 之前放掉 DB 会话

    return correspondence::CorrespondenceChecker::suggest_for_symbol(*sym, fps, top_n);
}

}  // namespace kforge::services
