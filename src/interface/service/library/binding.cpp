#include "interface/service/library/binding.h"

#include "core/db/database.h"
#include "core/db/source_key.h"
#include "core/io/parser/footprint_parser.h"
#include "core/io/sexpr/path_util.h"
#include "core/io/sexpr/text_util.h"
#include "core/model/footprint.h"
#include "core/model/model_3d.h"
#include "core/repo/repositories.h"
#include "correspondence/checker.h"
#include "core/io/source_mutation.h"
#include "util/logger.h"
#include "interface/service/library/source_policy.h"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <filesystem>
#include <fstream>
#include <set>

namespace kforge::services
{

namespace
{
// Split into lowercase alpha tokens of length >= 3:
// "TQFP-44_10x10mm_P0.8mm" → {"tqfp"}
std::vector<std::string> extract_tokens(const std::string& s)
{
    std::vector<std::string> tokens;
    std::string cur;
    for (char c : s)
    {
        if (std::isalpha(static_cast<unsigned char>(c)))
        {
            cur += static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
        }
        else
        {
            if (cur.size() >= 3)
            {
                tokens.push_back(cur);
            }
            cur.clear();
        }
    }
    if (cur.size() >= 3)
    {
        tokens.push_back(cur);
    }
    return tokens;
}

std::string to_lower(std::string s)
{
    std::ranges::transform(s, s.begin(),
                           [](unsigned char c)
                           {
                               return std::tolower(c);
                           });
    return s;
}
}  // namespace

struct SymbolBindingManager::FootprintProjection
{
    std::uint64_t open_epoch{0};
    std::int64_t revision{-1};
    std::vector<core::Footprint> footprints;
    std::vector<storage::ComponentLibraryRepository::ComponentLibrary> packages;

    // 锁外构建的不可变索引
    std::unordered_map<std::string, std::size_t> footprint_by_id;
    std::unordered_map<std::string, std::filesystem::path> pkg_footprint_root;
    std::unordered_map<std::string, std::string> pkg_footprint_prefix;
};

struct SymbolBindingManager::ModelProjection
{
    std::uint64_t open_epoch{0};
    std::int64_t revision{-1};
    std::vector<core::Model3D> models;
    std::vector<storage::ComponentLibraryRepository::ComponentLibrary> packages;

    std::unordered_map<std::string, std::filesystem::path> pkg_model_root;
    std::unordered_map<std::string, std::string> pkg_model_prefix;
};

struct SymbolBindingManager::SymbolProjection
{
    std::uint64_t open_epoch{0};
    std::int64_t revision{-1};
    std::vector<core::Symbol> symbols;
};

void SymbolBindingManager::build_footprint_indices(FootprintProjection& proj)
{
    proj.footprint_by_id.reserve(proj.footprints.size());
    for (std::size_t i = 0; i < proj.footprints.size(); ++i)
        proj.footprint_by_id.emplace(proj.footprints[i].id(), i);

    for (const auto& pkg : proj.packages)
    {
        if (!pkg.footprint_path.empty())
        {
            auto root = path_from_utf8(pkg.footprint_path);
            auto prefix = storage::source_key(root);
            if (!prefix.empty() && prefix.back() != '/')
                prefix.push_back('/');
            proj.pkg_footprint_root.emplace(pkg.id, std::move(root));
            proj.pkg_footprint_prefix.emplace(pkg.id, std::move(prefix));
        }
    }
}

void SymbolBindingManager::build_model_indices(ModelProjection& proj)
{
    for (const auto& pkg : proj.packages)
    {
        if (!pkg.model_3d_path.empty())
        {
            auto root = path_from_utf8(pkg.model_3d_path);
            auto prefix = storage::source_key(root);
            if (!prefix.empty() && prefix.back() != '/')
                prefix.push_back('/');
            proj.pkg_model_root.emplace(pkg.id, std::move(root));
            proj.pkg_model_prefix.emplace(pkg.id, std::move(prefix));
        }
    }
}

namespace
{

bool path_in_package_root(const std::string& raw_path, const std::string& stored_key,
                          const std::filesystem::path& pkg_root, const std::string& pkg_prefix)
{
    if (pkg_prefix.empty())
        return false;
    if (!raw_path.empty())
    {
        const auto fp_path = path_from_utf8(raw_path);
        if (storage::path_belongs_to(fp_path, pkg_root))
            return true;
    }
    const auto key = !stored_key.empty()
                         ? stored_key
                         : (!raw_path.empty() ? storage::source_key(path_from_utf8(raw_path))
                                              : std::string());
    if (key.empty())
        return false;
    // 严格根路径边界：pkg_prefix 以 '/' 结尾，libs2 不会匹配 libs/
    return key.starts_with(pkg_prefix);
}

std::string footprint_library_of(const core::Footprint& fp)
{
    auto library = fp.footprint_lib_name();
    if (!library.empty())
        return library;
    return path_to_utf8(path_from_utf8(fp.library_path()).parent_path().stem());
}
}  // namespace

SymbolBindingManager::SymbolBindingManager(storage::Database& db) : db_(&db)
{
    // 延迟构建：构造、详情与指派不加载搜索索引，首次搜索才建索引。
}

std::int64_t SymbolBindingManager::cached_revision() const noexcept
{
    std::lock_guard lock(catalog_mutex_);
    return footprint_catalog_ ? footprint_catalog_->revision : -1;
}

util::Result<std::shared_ptr<const SymbolBindingManager::FootprintProjection>>
SymbolBindingManager::acquire_footprints() const
{
    std::shared_ptr<const FootprintProjection> hit;
    std::unique_ptr<FootprintProjection> raw;

    auto read_res = db_->with_read_snapshot(
        [&](const storage::ReadSnapshot& snap) -> util::Result<void>
        {
            const auto epoch = snap.open_epoch();
            const auto rev = snap.revision();
            {
                std::lock_guard lock(catalog_mutex_);
                if (footprint_catalog_ && footprint_catalog_->open_epoch == epoch &&
                    footprint_catalog_->revision == rev)
                {
                    hit = footprint_catalog_;
                    cache_hits_.fetch_add(1, std::memory_order_relaxed);
                    return {};
                }
            }

            // 仅加载封装索引列与包配置（跳过无关 symbols / models_3d 表）
            auto fps = storage::FootprintRepository(snap).find_all_for_index();
            if (!fps)
                return std::unexpected(fps.error());
            auto pkgs = storage::ComponentLibraryRepository(snap).find_all();
            if (!pkgs)
                return std::unexpected(pkgs.error());

            raw = std::make_unique<FootprintProjection>();
            raw->open_epoch = epoch;
            raw->revision = rev;
            raw->footprints = std::move(*fps);
            raw->packages = std::move(*pkgs);
            return {};
        });
    if (!read_res)
        return std::unexpected(read_res.error());
    if (hit)
        return hit;

    if (before_index_build_hook_)
        before_index_build_hook_(raw->revision);
    build_footprint_indices(*raw);
    const std::uint64_t built_epoch = raw->open_epoch;
    const std::int64_t built_rev = raw->revision;
    std::shared_ptr<const FootprintProjection> built(std::move(raw));
    catalog_builds_.fetch_add(1, std::memory_order_relaxed);

    std::shared_ptr<const FootprintProjection> dropped;
    {
        std::lock_guard lock(catalog_mutex_);
        if (built_epoch == db_->open_epoch())
        {
            const bool same_epoch =
                footprint_catalog_ && footprint_catalog_->open_epoch == built_epoch;
            if (!footprint_catalog_ || !same_epoch || footprint_catalog_->revision < built_rev)
            {
                dropped = std::exchange(footprint_catalog_, built);
            }
            else if (same_epoch && footprint_catalog_->revision == built_rev)
            {
                redundant_builds_.fetch_add(1, std::memory_order_relaxed);
            }
        }
    }
    dropped.reset();
    return built;
}

util::Result<std::shared_ptr<const SymbolBindingManager::ModelProjection>>
SymbolBindingManager::acquire_models() const
{
    std::shared_ptr<const ModelProjection> hit;
    std::unique_ptr<ModelProjection> raw;

    auto read_res = db_->with_read_snapshot(
        [&](const storage::ReadSnapshot& snap) -> util::Result<void>
        {
            const auto epoch = snap.open_epoch();
            const auto rev = snap.revision();
            {
                std::lock_guard lock(catalog_mutex_);
                if (model_catalog_ && model_catalog_->open_epoch == epoch &&
                    model_catalog_->revision == rev)
                {
                    hit = model_catalog_;
                    cache_hits_.fetch_add(1, std::memory_order_relaxed);
                    return {};
                }
            }

            auto models = storage::Model3DRepository(snap).find_all();
            if (!models)
                return std::unexpected(models.error());
            auto pkgs = storage::ComponentLibraryRepository(snap).find_all();
            if (!pkgs)
                return std::unexpected(pkgs.error());

            raw = std::make_unique<ModelProjection>();
            raw->open_epoch = epoch;
            raw->revision = rev;
            raw->models = std::move(*models);
            raw->packages = std::move(*pkgs);
            return {};
        });
    if (!read_res)
        return std::unexpected(read_res.error());
    if (hit)
        return hit;

    build_model_indices(*raw);
    const std::uint64_t built_epoch = raw->open_epoch;
    const std::int64_t built_rev = raw->revision;
    std::shared_ptr<const ModelProjection> built(std::move(raw));
    catalog_builds_.fetch_add(1, std::memory_order_relaxed);

    std::shared_ptr<const ModelProjection> dropped;
    {
        std::lock_guard lock(catalog_mutex_);
        if (built_epoch == db_->open_epoch())
        {
            const bool same_epoch = model_catalog_ && model_catalog_->open_epoch == built_epoch;
            if (!model_catalog_ || !same_epoch || model_catalog_->revision < built_rev)
            {
                dropped = std::exchange(model_catalog_, built);
            }
            else if (same_epoch && model_catalog_->revision == built_rev)
            {
                redundant_builds_.fetch_add(1, std::memory_order_relaxed);
            }
        }
    }
    dropped.reset();
    return built;
}

util::Result<std::shared_ptr<const SymbolBindingManager::SymbolProjection>>
SymbolBindingManager::acquire_symbols() const
{
    std::shared_ptr<const SymbolProjection> hit;
    std::unique_ptr<SymbolProjection> raw;

    auto read_res = db_->with_read_snapshot(
        [&](const storage::ReadSnapshot& snap) -> util::Result<void>
        {
            const auto epoch = snap.open_epoch();
            const auto rev = snap.revision();
            {
                std::lock_guard lock(catalog_mutex_);
                if (symbol_catalog_ && symbol_catalog_->open_epoch == epoch &&
                    symbol_catalog_->revision == rev)
                {
                    hit = symbol_catalog_;
                    cache_hits_.fetch_add(1, std::memory_order_relaxed);
                    return {};
                }
            }

            auto syms = storage::SymbolRepository(snap).find_all();
            if (!syms)
                return std::unexpected(syms.error());

            raw = std::make_unique<SymbolProjection>();
            raw->open_epoch = epoch;
            raw->revision = rev;
            raw->symbols = std::move(*syms);
            return {};
        });
    if (!read_res)
        return std::unexpected(read_res.error());
    if (hit)
        return hit;

    const std::uint64_t built_epoch = raw->open_epoch;
    const std::int64_t built_rev = raw->revision;
    std::shared_ptr<const SymbolProjection> built(std::move(raw));
    catalog_builds_.fetch_add(1, std::memory_order_relaxed);

    std::shared_ptr<const SymbolProjection> dropped;
    {
        std::lock_guard lock(catalog_mutex_);
        if (built_epoch == db_->open_epoch())
        {
            const bool same_epoch = symbol_catalog_ && symbol_catalog_->open_epoch == built_epoch;
            if (!symbol_catalog_ || !same_epoch || symbol_catalog_->revision < built_rev)
            {
                dropped = std::exchange(symbol_catalog_, built);
            }
            else if (same_epoch && symbol_catalog_->revision == built_rev)
            {
                redundant_builds_.fetch_add(1, std::memory_order_relaxed);
            }
        }
    }
    dropped.reset();
    return built;
}

util::Result<SymbolBindingManager::Binding> SymbolBindingManager::get(
    const std::string& symbol_id) const
{
    core::Symbol symbol;
    Snapshot snapshot;
    auto read_res = db_->with_read_snapshot(
        [&](const storage::ReadSnapshot& snap) -> util::Result<void>
        {
            auto found = storage::SymbolRepository(snap).find_by_id(symbol_id);
            if (!found)
            {
                // 符号不存在 / 读失败都是错误：空绑定会被前端当成「没绑封装」
                return std::unexpected(found.error());
            }
            symbol = std::move(*found);
            auto loaded = load_snapshot_data(snap);
            if (!loaded)
            {
                return std::unexpected(loaded.error());
            }
            snapshot = std::move(*loaded);
            return {};
        });
    if (!read_res)
        return std::unexpected(read_res.error());

    // 释放 reader 后在锁外建索引并做磁盘检查，且不触发搜索索引构建
    build_snapshot_indices(snapshot);
    FileCheckContext files;
    return resolve_symbol(symbol, snapshot, files);
}

util::Result<void> SymbolBindingManager::assign_footprint(const std::string& symbol_id,
                                                          const std::string& footprint_id)
{
    // 读与计算在文件锁之外；文件替换 + DB 变更交给 SourceMutationService 一起做。
    // 它负责：锁内复核来源/锁状态/摘要 → 备份 → prepared 日志 → 替换 → 业务事务。
    std::filesystem::path source;
    std::string original;
    std::string symbol_name;
    std::string reference;
    std::filesystem::path fp_path;
    std::string footprint_digest;
    std::vector<core::Model3DRef> model_refs;
    std::vector<std::string> roots;
    FootprintIdentity expected_identity;
    {
        auto session = db_->session();
        storage::SymbolRepository symbols(session);
        storage::FootprintRepository footprints(session);
        // 读失败原样传播（DbError 必须可检测）；只有真正的「没有这一行」才是 NotFound
        auto sym = symbols.find_by_id(symbol_id);
        if (!sym) return std::unexpected(sym.error());
        auto fp = footprints.find_by_id(footprint_id);
        if (!fp) return std::unexpected(fp.error());
        auto libs = storage::LibraryRepository(session).find_all();
        if (!libs) return std::unexpected(libs.error());
        std::string owner;
        for (const auto& lib : *libs)
            if (lib.id == sym->library_id()) { source = lib.file_path; owner = lib.component_library_id; break; }
        if (source.empty() || !std::filesystem::is_regular_file(source))
            return std::unexpected(util::Error::make<util::Error::Kind::ServiceError>(
                "Symbol source file is missing"));
        auto locked = source_is_locked(session, source, owner);
        if (!locked) return std::unexpected(locked.error());
        if (*locked)
            return std::unexpected(util::Error::make<util::Error::Kind::ServiceError>(
                "Symbol belongs to a locked library"));
        std::ifstream in(source, std::ios::binary);
        if (!in)
            return std::unexpected(util::Error::make<util::Error::Kind::ServiceError>(
                "Cannot read symbol source"));
        original.assign(std::istreambuf_iterator<char>(in), {});
        if (in.bad())
            return std::unexpected(util::Error::make<util::Error::Kind::ServiceError>(
                "Cannot read symbol source"));
        in.close();

        symbol_name = sym->name();
        // 路径文本是 UTF-8 契约：中文路径必须经 char8_t 转换才能查盘/解析
        fp_path = path_from_utf8(fp->library_path());
        reference = fp->name();
        if (reference.find(':') == std::string::npos)
        {
            // 规范引用：footprint_lib_name 优先，旧行为空时回退 .pretty 父目录名
            auto library = fp->footprint_lib_name();
            if (library.empty() && fp_path.parent_path().extension() == ".pretty")
                library = path_to_utf8(fp_path.parent_path().stem());
            if (!library.empty())
                reference = library + ":" + reference;
        }
        // 选中 UUID 的 fresh 复核：行还在不等于文件还在（缺文件/目录替代/来源身份变了
        // 都不能绑），拒绝时源文件、旧关联、模型都保持原样
        {
            FileCheckContext files;
            auto inspected = inspect_footprint_files(*fp, files);
            if (inspected.status != FootprintStatus::Available)
                return std::unexpected(util::Error::make<util::Error::Kind::ServiceError>(
                    "Selected footprint is unavailable: " +
                    std::string(to_string(inspected.status)) + " (" + inspected.reason + ")"));
        }
        // 内容摘要 + 身份快照：加锁后的 fresh 复核要确认「还是同一行、同一份内容」，
        // 否则写下的引用与模型关联都来自已经过期的那一次解析
        std::string footprint_content;
        {
            std::ifstream fp_in(fp_path, std::ios::binary);
            if (!fp_in)
                return std::unexpected(util::Error::make<util::Error::Kind::ServiceError>(
                    "Cannot read the selected footprint"));
            footprint_content.assign(std::istreambuf_iterator<char>(fp_in), {});
            if (fp_in.bad())
                return std::unexpected(util::Error::make<util::Error::Kind::ServiceError>(
                    "Cannot read the selected footprint"));
        }
        footprint_digest = io::content_digest(footprint_content);
        expected_identity = capture_footprint_identity(*fp);
        // 解析宿主自己读到的文本：parse(path) 内部走窄串打开，中文路径打不开
        auto parsed = parser::FootprintParser::parse_buffer(footprint_content);
        if (!parsed) return std::unexpected(parsed.error());
        model_refs = parsed->models_3d();
        auto groups = storage::ComponentLibraryRepository(session).find_all();
        if (!groups) return std::unexpected(groups.error());
        for (const auto& group : *groups)
            if (!group.model_3d_path.empty()) roots.push_back(group.model_3d_path);
    }

    std::string updated = original;
    if (!sexpr::replace_property_value(updated, "symbol", symbol_name, "Footprint", reference))
    {
        return std::unexpected(util::Error::make<util::Error::Kind::ServiceError>(
            "Footprint property not found in library file"));
    }

    io::SourceMutationService mutations(*db_);
    return mutations.apply(
        {io::FileChange{.path = source,
                        .content = std::move(updated),
                        .expected_digest = io::content_digest(original)}},
        [&](storage::DbSession& session) -> util::Result<void>
        {
            storage::SymbolRepository symbols(session);
            storage::RelationshipRepository links(session);
            storage::Model3DRepository models(session);
            auto sym = symbols.find_by_id(symbol_id);
            if (!sym) return std::unexpected(sym.error());
            // 拿锁之后、写库之前再 fresh 复核一次：从上面读到内容到现在，
            // 复用/选中的封装文件可能已经被删除、替换，或者整行被改名/换源。
            // 身份必须还是当初选中的那一行（同 UUID 不够）：写进源文件的引用必须
            // 对应真实落库的内容，不能拿旧行的解析结果去绑一个已经变了身份的行。
            {
                auto fresh_fp = storage::FootprintRepository(session).find_by_id(footprint_id);
                if (!fresh_fp) return std::unexpected(fresh_fp.error());
                if (!same_footprint_identity(
                        expected_identity, capture_footprint_identity(*fresh_fp)))
                    return std::unexpected(util::Error::make<util::Error::Kind::ValidationError>(
                        "Selected footprint changed before commit: " + footprint_id));
                FileCheckContext files;
                auto inspected = inspect_footprint_files(*fresh_fp, files);
                if (inspected.status != FootprintStatus::Available)
                    return std::unexpected(util::Error::make<util::Error::Kind::ValidationError>(
                        "Footprint is no longer available: " +
                        std::string(to_string(inspected.status)) + " (" + inspected.reason + ")"));
                // 内容也必须还是当初解析的那一份：model_refs 来自上面那次 parse，
                // 文件被换掉之后不能再用旧解析结果写模型关联
                std::string content;
                bool read_ok = false;
                {
                    std::ifstream fresh_in(fp_path, std::ios::binary);
                    if (fresh_in)
                    {
                        content.assign(std::istreambuf_iterator<char>(fresh_in), {});
                        read_ok = !fresh_in.bad();
                    }
                }
                if (!read_ok || io::content_digest(content) != footprint_digest)
                    return std::unexpected(util::Error::make<util::Error::Kind::ValidationError>(
                        "Selected footprint content changed before commit: " + footprint_id));
            }
            sym->set_footprint(reference);
            sym->set_property("Footprint", reference);
            // The footprint reference participates in the identity fingerprint;
            // rebinding is a real version change and must keep the old ID in Pre.
            sym->refresh_Kicad_Forge_ID();
            if (auto updated_row = symbols.update(*sym); !updated_row) return updated_row;
            // 旧关联可能不止一条（历史数据/多次导入）：全部删掉，只留新的那一条
            if (auto unlinked = links.unlink_all_symbol_footprints(symbol_id); !unlinked)
                return unlinked;
            if (auto linked = links.link_symbol_to_footprint(symbol_id, footprint_id, "manual");
                !linked)
                return linked;
            auto old_models = links.find_models_for_footprint(footprint_id);
            if (!old_models) return std::unexpected(old_models.error());
            for (const auto& id : *old_models)
            {
                if (auto unlinked = links.unlink_footprint_model(footprint_id, id); !unlinked)
                    return unlinked;
            }
            for (const auto& model : model_refs)
            {
                auto path = sexpr::resolve_model_path(model.path, fp_path.parent_path(), roots);
                if (path.empty()) continue;
                // 路径文本按 UTF-8 落库：中文目录下的模型才能和后面的读取对上
                auto existing_model = models.find_by_path(path_to_utf8(path));
                std::string id;
                if (existing_model)
                {
                    id = existing_model->id();
                }
                else
                {
                    if (existing_model.error().kind() != util::Error::Kind::NotFound)
                        return std::unexpected(existing_model.error());
                    core::Model3D created;
                    created.set_file_path(path);
                    created.set_format(sexpr::model_format_of(path.extension().string()));
                    created.set_source("footprint_ref");
                    auto inserted = models.insert(created);
                    if (!inserted) return std::unexpected(inserted.error());
                    id = inserted->id();
                }
                if (auto linked = links.link_footprint_to_model(footprint_id, id, "explicit");
                    !linked)
                    return linked;
            }
            return {};
        });
}

util::Result<void> SymbolBindingManager::assign_model(const std::string& footprint_id,
                                                      const std::string& model_id)
{
    auto session = db_->session();

    // 先进入 BEGIN IMMEDIATE 写事务，再在事务内重读封装、组件库锁/保护状态与模型，
    // 防止第二连接在检查后、BEGIN IMMEDIATE 前提交 locked=1 绕过权限门禁。
    if (auto begun = session.begin(); !begun)
    {
        return std::unexpected(begun.error());
    }

    auto rollback = [&](const util::Error& error) -> util::Result<void>
    {
        (void) session.rollback();
        return std::unexpected(error);
    };

    // Validate BOTH objects before touching any link — an unknown model id
    // must not destroy the footprint's existing model relationships.
    storage::FootprintRepository fr(session);
    auto footprint = fr.find_by_id(footprint_id);
    if (!footprint)
    {
        // 读失败保留 DbError：不能换成「Footprint not found」把故障说成不存在
        return rollback(footprint.error());
    }
    if (!footprint->library_path().empty())
    {
        auto blocked = source_is_locked(session, path_from_utf8(footprint->library_path()));
        if (!blocked)
            return rollback(blocked.error());
        if (*blocked)
            return rollback(util::Error::make<util::Error::Kind::ValidationError>(
                "Footprint belongs to a locked library"));
    }
    // 失效封装上不允许挂新模型：文件没了/被目录替代/来源身份变了都拒绝，
    // 否则会写下一条指向死封装的模型关联
    {
        FileCheckContext files;
        auto inspected = inspect_footprint_files(*footprint, files);
        if (inspected.status != FootprintStatus::Available)
        {
            return rollback(util::Error::make<util::Error::Kind::ValidationError>(
                "Cannot bind a model to an unavailable footprint: " +
                std::string(to_string(inspected.status)) + " (" + inspected.reason + ")"));
        }
    }
    storage::Model3DRepository mr(session);
    if (auto model = mr.find_by_id(model_id); !model)
    {
        // 同上：NotFound 与 DbError 各自保真
        return rollback(model.error());
    }

    // Swap inside the same transaction: any failure rolls back to the previous links.
    storage::RelationshipRepository rr(session);

    if (auto existing = rr.find_models_for_footprint(footprint_id))
    {
        for (const auto& m_id : *existing)
        {
            if (auto unlink = rr.unlink_footprint_model(footprint_id, m_id); !unlink)
            {
                return rollback(unlink.error());
            }
        }
    }
    else
    {
        // find_models_for_footprint failed (rather than empty) — do not
        // proceed to link on top of unknown state
        return rollback(existing.error());
    }

    if (auto link = rr.link_footprint_to_model(footprint_id, model_id, "manual"); !link)
    {
        return rollback(link.error());
    }
    if (auto committed = session.commit(); !committed)
    {
        return rollback(committed.error());
    }

    kforge::util::log_info{}("Binding: footprint {} → model {}", footprint_id, model_id);
    return {};
}

std::vector<SymbolBindingManager::FootprintRef>
SymbolBindingManager::rank_footprints_from_projection(
    const std::shared_ptr<const FootprintProjection>& proj, const FootprintSearchFilter& filter)
{
    const auto& catalog = *proj;
    std::filesystem::path pkg_root;
    std::string pkg_prefix;
    if (!filter.component_library_id.empty())
    {
        auto it = catalog.pkg_footprint_prefix.find(filter.component_library_id);
        if (it == catalog.pkg_footprint_prefix.end() || it->second.empty())
            return {};
        pkg_prefix = it->second;
        if (auto rit = catalog.pkg_footprint_root.find(filter.component_library_id);
            rit != catalog.pkg_footprint_root.end())
            pkg_root = rit->second;
    }

    std::vector<SymbolBindingManager::FootprintRef> result;
    const size_t cap = static_cast<size_t>(std::max(1, filter.limit));
    const int pad_tol = std::max(0, filter.pad_tolerance);

    auto make_ref = [&](const core::Footprint& fp, std::string lib_name, double score)
    {
        return FootprintRef{.id = fp.id(),
                            .name = fp.name(),
                            .library = std::move(lib_name),
                            .score = score,
                            .pad_count = fp.pad_count(),
                            .source = std::shared_ptr<const core::Footprint>(proj, &fp)};
    };

    auto passes_filters = [&](const core::Footprint& fp, const std::string& lib_name) -> bool
    {
        if (!filter.library.empty() && lib_name != filter.library)
            return false;
        if (filter.pad_count.has_value() && *filter.pad_count > 0)
        {
            const int pads = fp.pad_count();
            if (pads <= 0 || std::abs(pads - *filter.pad_count) > pad_tol)
                return false;
        }
        if (!pkg_prefix.empty())
        {
            if (!path_in_package_root(fp.library_path(), fp.source_key(), pkg_root, pkg_prefix))
                return false;
        }
        return true;
    };

    if (!filter.query.empty())
    {
        auto q = to_lower(filter.query);
        for (const auto& fp : catalog.footprints)
        {
            if (result.size() >= cap)
                break;
            auto lib_name = footprint_library_of(fp);
            if (!passes_filters(fp, lib_name))
                continue;
            const auto full_ref = lib_name.empty() ? fp.name() : (lib_name + ":" + fp.name());
            if (to_lower(fp.name()).contains(q) || to_lower(full_ref).contains(q))
            {
                result.push_back(make_ref(fp, std::move(lib_name), 1.0));
            }
        }
        return result;
    }

    if (filter.anchor.empty())
    {
        for (const auto& fp : catalog.footprints)
        {
            if (result.size() >= cap)
                break;
            auto lib_name = footprint_library_of(fp);
            if (!passes_filters(fp, lib_name))
                continue;
            result.push_back(make_ref(fp, std::move(lib_name), 1.0));
        }
        return result;
    }

    // Relevance: prefilter by token containment, then rank by name similarity
    auto tokens = extract_tokens(filter.anchor);
    struct Scored
    {
        double score;
        const core::Footprint* fp;
        std::string library;
    };
    std::vector<Scored> scored;
    for (const auto& fp : catalog.footprints)
    {
        auto lib_name = footprint_library_of(fp);
        if (!passes_filters(fp, lib_name))
            continue;
        auto lower = to_lower(fp.name());
        bool hit = tokens.empty();
        for (const auto& t : tokens)
        {
            if (lower.contains(t))
            {
                hit = true;
                break;
            }
        }
        if (!hit && !filter.library.empty())
            hit = true;
        if (!hit)
            continue;
        double s = correspondence::CorrespondenceChecker::name_similarity(filter.anchor, fp.name());
        if (s >= 0.3 || !filter.library.empty() || filter.pad_count.has_value())
            scored.push_back({s, &fp, std::move(lib_name)});
    }
    std::sort(scored.begin(), scored.end(),
              [](const Scored& a, const Scored& b)
              {
                  if (a.score != b.score)
                      return a.score > b.score;
                  if (a.fp->name() != b.fp->name())
                      return a.fp->name() < b.fp->name();
                  return a.fp->id() < b.fp->id();
              });
    for (auto& s : scored)
    {
        if (result.size() >= cap)
            break;
        result.push_back(make_ref(*s.fp, std::move(s.library), s.score));
    }
    return result;
}

util::Result<std::vector<SymbolBindingManager::FootprintRef>>
SymbolBindingManager::search_footprints(const std::string& query, int limit,
                                        const std::string& anchor) const
{
    return search_footprints(FootprintSearchFilter{
        .query = query,
        .anchor = anchor,
        .limit = limit,
    });
}

util::Result<std::vector<SymbolBindingManager::FootprintRef>>
SymbolBindingManager::search_footprints(const FootprintSearchFilter& filter) const
{
    auto catalog = acquire_footprints();
    if (!catalog)
        return std::unexpected(catalog.error());
    return rank_footprints_from_projection(*catalog, filter);
}

util::Result<std::vector<SymbolBindingManager::FootprintCandidate>>
SymbolBindingManager::search_footprints_with_status(const FootprintSearchFilter& filter,
                                                    bool available_only, int final_limit) const
{
    auto catalog = acquire_footprints();
    if (!catalog)
        return std::unexpected(catalog.error());

    FootprintSearchFilter effective = filter;
    const int capped_limit = std::max(1, final_limit);
    effective.limit = available_only ? std::max(capped_limit * 4, 200) : capped_limit;
    auto ranked = rank_footprints_from_projection(*catalog, effective);

    // 复用本次同版快照（via ref.source）按 UUID 核对文件状态，删除二次全库加载
    FileCheckContext files;
    std::vector<FootprintCandidate> out;
    out.reserve(static_cast<size_t>(std::min<int>(capped_limit, static_cast<int>(ranked.size()))));
    for (auto& ref : ranked)
    {
        if (static_cast<int>(out.size()) >= capped_limit)
            break;
        Resolution resolved;
        if (ref.source)
        {
            resolved = inspect_footprint_files(*ref.source, files);
        }
        else
        {
            resolved.reference = ref.name;
            resolved.footprint_id = ref.id;
            resolved.footprint_name = ref.name;
            resolved.status = FootprintStatus::Stale;
            resolved.reason = fp_reason::kMissingFile;
        }
        if (available_only && resolved.status != FootprintStatus::Available)
            continue;
        out.push_back(FootprintCandidate{std::move(ref), std::move(resolved)});
    }
    return out;
}

util::Result<std::vector<std::string>> SymbolBindingManager::list_footprint_libraries(
    const std::string& component_library_id) const
{
    auto catalog = acquire_footprints();
    if (!catalog)
        return std::unexpected(catalog.error());

    std::filesystem::path pkg_root;
    std::string pkg_prefix;
    if (!component_library_id.empty())
    {
        auto it = (*catalog)->pkg_footprint_prefix.find(component_library_id);
        if (it == (*catalog)->pkg_footprint_prefix.end() || it->second.empty())
            return std::vector<std::string>{};
        pkg_prefix = it->second;
        if (auto rit = (*catalog)->pkg_footprint_root.find(component_library_id);
            rit != (*catalog)->pkg_footprint_root.end())
            pkg_root = rit->second;
    }

    std::set<std::string> unique_libs;
    for (const auto& fp : (*catalog)->footprints)
    {
        if (!pkg_prefix.empty() &&
            !path_in_package_root(fp.library_path(), fp.source_key(), pkg_root, pkg_prefix))
            continue;
        auto lib_name = footprint_library_of(fp);
        if (!lib_name.empty())
            unique_libs.insert(std::move(lib_name));
    }
    return std::vector<std::string>(unique_libs.begin(), unique_libs.end());
}

util::Result<std::vector<SymbolBindingManager::ModelRef>> SymbolBindingManager::search_models(
    const std::string& query, int limit, const std::string& anchor) const
{
    return search_models(ModelSearchFilter{
        .query = query,
        .anchor = anchor,
        .limit = limit,
    });
}

util::Result<std::vector<SymbolBindingManager::ModelRef>> SymbolBindingManager::search_models(
    const ModelSearchFilter& filter) const
{
    auto catalog = acquire_models();
    if (!catalog)
        return std::unexpected(catalog.error());

    std::filesystem::path pkg_root;
    std::string pkg_prefix;
    if (!filter.component_library_id.empty())
    {
        auto it = (*catalog)->pkg_model_prefix.find(filter.component_library_id);
        if (it == (*catalog)->pkg_model_prefix.end() || it->second.empty())
            return std::vector<ModelRef>{};
        pkg_prefix = it->second;
        if (auto rit = (*catalog)->pkg_model_root.find(filter.component_library_id);
            rit != (*catalog)->pkg_model_root.end())
            pkg_root = rit->second;
    }

    std::vector<ModelRef> result;
    const size_t cap = static_cast<size_t>(std::max(1, filter.limit));
    const std::string want_fmt = to_lower(filter.format);

    auto matches_format = [&](const core::Model3D& m) -> bool
    {
        if (want_fmt.empty()) return true;
        const std::string fmt = to_lower(m.format());
        std::string ext = to_lower(path_to_utf8(m.file_path().extension()));
        if (!ext.empty() && ext.front() == '.') ext.erase(ext.begin());
        if (want_fmt == "step" || want_fmt == "stp")
            return fmt == "step" || fmt == "stp" || ext == "step" || ext == "stp";
        if (want_fmt == "wrl" || want_fmt == "vrml")
            return fmt == "wrl" || fmt == "vrml" || ext == "wrl" || ext == "vrml";
        return fmt == want_fmt || ext == want_fmt;
    };

    auto passes_filters = [&](const core::Model3D& m) -> bool
    {
        if (!matches_format(m)) return false;
        if (!pkg_prefix.empty())
        {
            if (m.file_path().empty()) return false;
            if (!path_in_package_root(path_to_utf8(m.file_path()), std::string(), pkg_root, pkg_prefix))
                return false;
        }
        return true;
    };

    if (!filter.query.empty())
    {
        auto q = to_lower(filter.query);
        for (const auto& m : (*catalog)->models)
        {
            if (result.size() >= cap)
                break;
            if (!passes_filters(m))
                continue;
            auto stem = path_to_utf8(m.file_path().stem());
            if (to_lower(stem).contains(q))
            {
                result.push_back({.id = m.id(), .name = std::move(stem), .format = m.format(),
                                  .file_path = path_to_utf8(m.file_path()), .score = 1.0});
            }
        }
        return result;
    }

    if (filter.anchor.empty())
    {
        for (const auto& m : (*catalog)->models)
        {
            if (result.size() >= cap)
                break;
            if (!passes_filters(m))
                continue;
            result.push_back({.id = m.id(), .name = path_to_utf8(m.file_path().stem()),
                              .format = m.format(), .file_path = path_to_utf8(m.file_path()),
                              .score = 1.0});
        }
        return result;
    }

    auto tokens = extract_tokens(filter.anchor);
    struct Scored
    {
        double score;
        const core::Model3D* m;
    };
    std::vector<Scored> scored;
    for (const auto& m : (*catalog)->models)
    {
        if (!passes_filters(m))
            continue;
        auto stem = path_to_utf8(m.file_path().stem());
        auto lower = to_lower(stem);
        bool hit = tokens.empty();
        for (const auto& t : tokens)
        {
            if (lower.contains(t))
            {
                hit = true;
                break;
            }
        }
        if (!hit && !want_fmt.empty())
            hit = true;
        if (!hit)
            continue;
        double s = correspondence::CorrespondenceChecker::name_similarity(filter.anchor, stem);
        if (s >= 0.3 || !want_fmt.empty())
            scored.push_back({s, &m});
    }
    std::sort(scored.begin(), scored.end(),
              [](const Scored& a, const Scored& b)
              {
                  if (a.score != b.score)
                      return a.score > b.score;
                  return path_to_utf8(a.m->file_path().stem()) <
                         path_to_utf8(b.m->file_path().stem());
              });
    for (auto& s : scored)
    {
        if (result.size() >= cap)
            break;
        result.push_back({.id = s.m->id(), .name = path_to_utf8(s.m->file_path().stem()),
                          .format = s.m->format(), .file_path = path_to_utf8(s.m->file_path()),
                          .score = s.score});
    }
    return result;
}

util::Result<std::vector<SymbolBindingManager::SymbolRef>> SymbolBindingManager::search_symbols(
    const std::string& query, int limit, const std::string& anchor) const
{
    auto catalog = acquire_symbols();
    if (!catalog)
        return std::unexpected(catalog.error());
    std::vector<SymbolRef> result;
    const size_t cap = static_cast<size_t>(std::max(1, limit));

    if (!query.empty())
    {
        auto q = to_lower(query);
        for (const auto& sym : (*catalog)->symbols)
        {
            if (result.size() >= cap)
                break;
            if (to_lower(sym.name()).contains(q))
                result.push_back({.id = sym.id(), .name = sym.name(), .score = 1.0});
        }
        return result;
    }

    if (anchor.empty())
    {
        for (const auto& sym : (*catalog)->symbols)
        {
            if (result.size() >= cap)
                break;
            result.push_back({.id = sym.id(), .name = sym.name(), .score = 1.0});
        }
        return result;
    }

    // Relevance: prefilter by token containment, then rank by name similarity
    auto tokens = extract_tokens(anchor);
    struct Scored
    {
        double score;
        const core::Symbol* sym;
    };
    std::vector<Scored> scored;
    for (const auto& sym : (*catalog)->symbols)
    {
        auto lower = to_lower(sym.name());
        bool hit = tokens.empty();
        for (const auto& t : tokens)
        {
            if (lower.contains(t))
            {
                hit = true;
                break;
            }
        }
        if (!hit)
            continue;
        double s = correspondence::CorrespondenceChecker::name_similarity(anchor, sym.name());
        if (s >= 0.3)
            scored.push_back({s, &sym});
    }
    std::sort(scored.begin(), scored.end(),
              [](const Scored& a, const Scored& b)
              {
                  if (a.score != b.score)
                      return a.score > b.score;
                  return a.sym->name() < b.sym->name();
              });
    for (auto& s : scored)
    {
        if (result.size() >= cap)
            break;
        result.push_back({.id = s.sym->id(), .name = s.sym->name(), .score = s.score});
    }
    return result;
}

}  // namespace kforge::services
