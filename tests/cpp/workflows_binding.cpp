#include "core/filesystem/path.h"
#include "workflows_fixture.h"
#include <string_view>
#include <type_traits>

TEST_CASE_FIXTURE(LibraryFixture, "binding updates source DB reference and relationship together")
{
    auto sym = symbol();
    auto fp = footprint("New", "new.step");
    services::SymbolBindingManager manager(*db);
    auto assigned = manager.assign_footprint(sym.id(), fp.id());
    INFO((assigned ? "success" : assigned.error().format_message()));
    REQUIRE(assigned.has_value());
    auto parsed = parser::SymbolLibParser::parse(file);
    REQUIRE(parsed.has_value());
    REQUIRE(parsed->items.size() == 1);
    CHECK(parsed->items.front().footprint() == "Pkg:New");
    {
        auto session = db->session();
        auto updated = storage::SymbolRepository(session).find_by_id(sym.id());
        REQUIRE(updated.has_value());
        CHECK(updated->footprint() == "Pkg:New");
    }
    auto binding = manager.get(sym.id());
    REQUIRE(binding.has_value());
    CHECK(binding->footprint_id == fp.id());
    CHECK(binding->model_name == "new.step");
    auto no_model = footprint("Bare");
    REQUIRE(manager.assign_footprint(sym.id(), no_model.id()).has_value());
    CHECK(manager.get(sym.id())->model_id.empty());
}

TEST_CASE_FIXTURE(LibraryFixture, "footprint repository preserves source path on insert and update")
{
    auto fp = footprint("New");
    auto session = db->session();
    storage::FootprintRepository repo(session);
    auto saved = repo.find_by_id(fp.id());
    REQUIRE(saved.has_value());
    CHECK(saved->library_path() == fp.library_path());
    fp.set_library_path((temp.path() / "Other.pretty" / "New.kicad_mod").string());
    REQUIRE(repo.update(fp).has_value());
    saved = repo.find_by_id(fp.id());
    REQUIRE(saved.has_value());
    CHECK(saved->library_path() == fp.library_path());
}

TEST_CASE_FIXTURE(LibraryFixture, "footprint reimport preserves path and reloads changed model references")
{
    auto directory = temp.path() / "Import.pretty";
    auto path = directory / "Part.kicad_mod";
    write(directory / "first.step", "first");
    write(directory / "second.step", "second");
    write(path, R"((footprint "Part" (model "first.step")))");
    auto run = [&] {
        services::ImportPipeline pipe(*db, nullptr, false, &matching_store);
        return pipe | services::footprints_from{directory.string()} | services::execute;
    };
    run();
    std::string fp_id;
    {
        auto session = db->session();
        auto fp = storage::FootprintRepository(session).find_by_name("Part");
        REQUIRE(fp.has_value());
        CHECK(fp->library_path() == path.string());
        fp_id = fp->id();
    }
    auto old_time = fs::last_write_time(path);
    write(path, R"((footprint "Part" (model "second.step")))");
    fs::last_write_time(path, old_time + std::chrono::seconds(2));
    run();
    auto session = db->session();
    auto links = storage::RelationshipRepository(session).find_models_for_footprint(fp_id);
    REQUIRE(links.has_value());
    REQUIRE(links->size() == 1);
    auto model = storage::Model3DRepository(session).find_by_id(links->front());
    REQUIRE(model.has_value());
    CHECK(model->file_path().filename() == "second.step");
}

TEST_CASE_FIXTURE(LibraryFixture, "binding failure preserves old link and source")
{
#ifdef _WIN32
    const auto permission_path = file;
#else
    const auto permission_path = file.parent_path();
#endif
    struct RestorePermissions
    {
        fs::path path;
        fs::perms original;
        ~RestorePermissions()
        {
            std::error_code error;
            fs::permissions(path, original, fs::perm_options::replace, error);
        }
    } restore_permissions{permission_path, fs::status(permission_path).permissions()};
    auto sym = symbol();
    auto old = footprint("Old");
    auto next = footprint("New", "new.step");
    {
        auto session = db->session();
        storage::RelationshipRepository relations(session);
        REQUIRE(relations.link_symbol_to_footprint(sym.id(), old.id()).has_value());
    }
    bool missing = false;
    SUBCASE("unknown footprint") { next.set_id("missing"); }
    SUBCASE("missing source") { fs::remove(file); missing = true; }
    SUBCASE("write failure") {
        // Windows 的只读目标阻止替换；POSIX 要阻止父目录写入，
        // 单独把目标文件设为只读仍可能允许原子替换目录项。
#ifdef _WIN32
        fs::permissions(permission_path, fs::perms::owner_read, fs::perm_options::replace);
#else
        fs::permissions(permission_path, fs::perms::owner_read | fs::perms::owner_exec,
                        fs::perm_options::replace);
#endif
    }
    SUBCASE("DB failure") {
        REQUIRE(db->execute("CREATE TRIGGER reject_link BEFORE INSERT ON symbol_footprint_links BEGIN SELECT RAISE(ABORT,'test failure'); END").has_value());
    }
    SUBCASE("commit failure") {
        // 钩子挂在连接上，设置完即释放 session —— 之后每次 COMMIT 都会失败
        auto session = db->session();
        sqlite3_commit_hook(session.handle(), [](void*) { return 1; }, nullptr);
    }
    SUBCASE("missing footprint source") { fs::remove(next.library_path()); }
    SUBCASE("malformed footprint source") { write(next.library_path(), "("); }
    services::SymbolBindingManager manager(*db);
    CHECK_FALSE(manager.assign_footprint(sym.id(), next.id()).has_value());
    CHECK(manager.get(sym.id())->footprint_id == old.id());
    if (!missing) CHECK(read(file) == source);
    auto session = db->session();
    auto current = storage::SymbolRepository(session).find_by_id(sym.id());
    REQUIRE(current.has_value());
    CHECK(current->footprint() == "Pkg:Old");
    CHECK(storage::Model3DRepository(session).count() == 0);
}

TEST_CASE_FIXTURE(LibraryFixture, "binding service blocks source writes to locked libraries")
{
    auto sym = symbol(group(true));
    auto fp = footprint("New");
    services::SymbolBindingManager manager(*db);
    CHECK_FALSE(manager.assign_footprint(sym.id(), fp.id()).has_value());
    CHECK(read(file) == source);
}

TEST_CASE_FIXTURE(LibraryFixture, "incremental import reports skipped files and preserves symbol identity")
{
    import();
    std::string before_id;
    {
        auto session = db->session();
        auto before = storage::SymbolRepository(session).find_all();
        REQUIRE(before.has_value());
        REQUIRE(before->size() == 1);
        before_id = before->front().id();
    }
    auto result = import();
    CHECK(result.symbols == 0);
    CHECK(result.skipped == 1);
    auto session = db->session();
    auto after = storage::SymbolRepository(session).find_all();
    REQUIRE(after.has_value());
    REQUIRE(after->size() == 1);
    CHECK(after->front().id() == before_id);
    CHECK(read(file) == source);
}

TEST_CASE_FIXTURE(LibraryFixture, "manual force import reloads unchanged files after cancellation")
{
    group();
    util::ConfigStore config(temp.path() / "config.json");
    api::ImportManager manager(*db, &config, &matching_store);
    manager.import_all({});
    std::string changed_id;
    {
        auto session = db->session();
        auto syms = storage::SymbolRepository(session).find_all();
        REQUIRE(syms.has_value());
        REQUIRE(syms->size() == 1);
        auto changed = syms->front();
        changed.set_footprint("DB-only");
        changed_id = changed.id();
        REQUIRE(storage::SymbolRepository(session).update(changed).has_value());
    }
    manager.stop_async();
    manager.import_all({.force = true});
    auto session = db->session();
    auto refreshed = storage::SymbolRepository(session).find_by_id(changed_id);
    REQUIRE(refreshed.has_value());
    CHECK(refreshed->footprint() == "Pkg:Old");
}

TEST_CASE_FIXTURE(LibraryFixture, "KF ID opt-in writes user libraries but preserves locked and official sources")
{
    bool allowed = false;
    bool enabled = true;
    bool locked = false;
    bool official = false;
    bool official_path = false;
    SUBCASE("default off") { enabled = false; }
    SUBCASE("user enabled") { allowed = true; }
    SUBCASE("locked") { locked = true; }
    SUBCASE("protected") { official = true; }
    SUBCASE("official directory without owner") {
        official_path = true;
        file = temp.path() / "share" / "kicad" / "symbols" / "test.kicad_sym";
        write(file, source);
    }
    auto owner = !official_path ? group(locked, official) : std::string{};
    import(enabled, owner);
    auto session = db->session();
    auto rows = storage::SymbolRepository(session).find_all();
    REQUIRE(rows.has_value());
    REQUIRE(rows->size() == 1);
    CHECK_FALSE(rows->front().Kicad_Forge_ID().empty());
    if (allowed) {
        CHECK(read(file).find("Kicad_Forge_ID") != std::string::npos);
        auto parsed = parser::SymbolLibParser::parse(file);
        REQUIRE(parsed.has_value());
        CHECK(parsed->items.front().Kicad_Forge_ID() == rows->front().Kicad_Forge_ID());
    } else CHECK(read(file) == source);
}

TEST_CASE_FIXTURE(LibraryFixture, "classification updates locked-library metadata without changing its source")
{
    auto sym = symbol(group(true));
    // 夹具按名字 "R" 建行，reference_prefix 停在字段默认值 "U"。
    // 分类只认真实 Reference 属性：这里明确写入位号 R —— 产品不该为了迁就一个
    // 名字叫 R、位号却是 U 的夹具去按型号名猜类型（前缀列只作缓存，不是来源）。
    {
        auto session = db->session();
        auto stored = storage::SymbolRepository(session).find_by_id(sym.id());
        REQUIRE(stored.has_value());
        stored->set_reference_prefix("R");
        stored->set_property("reference", "R");
        REQUIRE(storage::SymbolRepository(session).update(*stored).has_value());
        INFO("stored reference_prefix=", stored->reference_prefix(),
             " reference=", stored->property("reference").value_or("<missing>"));
        CHECK(stored->reference_prefix() == "R");
        REQUIRE(stored->property("reference").has_value());
        CHECK(*stored->property("reference") == "R");
    }

    services::ClassificationService service(db.get(), &matching_store);
    auto result = service.classify_all();
    REQUIRE(result.has_value());
    CHECK(result->type_updated == 1);
    {
        auto session = db->session();
        auto after = storage::SymbolRepository(session).find_by_id(sym.id());
        REQUIRE(after.has_value());
        CHECK(after->component_type_id == "Resistor");   // 依据是 Reference R，不是名字
    }
    CHECK(read(file) == source);
}

TEST_CASE_FIXTURE(LibraryFixture, "U08PIPE footprint file root fails before writes or linking")
{
    const auto owner = group();
    std::vector<std::string> phases;
    services::ImportPipeline pipe(*db, nullptr, false, &matching_store);
    pipe | services::symbols_from{file.parent_path().string(), owner}
         | services::footprints_from{file.string()}
         | services::progress{[&](const std::string& phase, int, int) { phases.push_back(phase); }};
    const auto result = pipe | services::execute;
    CHECK_FALSE(result.ok());
    CHECK(result.error_count == 1);
    CHECK(audit_scalar_int(*db, "SELECT COUNT(*) FROM symbols") == 0);
    CHECK(audit_scalar_int(*db, "SELECT COUNT(*) FROM imported_files") == 0);
    CHECK(std::find(phases.begin(), phases.end(), "linking") == phases.end());
}

TEST_CASE_FIXTURE(LibraryFixture, "U08PIPE single symbol file imports only selected file")
{
    write(file.parent_path() / "Other.kicad_sym",
          "(kicad_symbol_lib (version 20231120) (symbol \"Other\" (property \"Reference\" \"U\")))");
    services::ImportPipeline pipe(*db, nullptr, false, &matching_store);
    const auto result = pipe | services::symbols_from{file.string(), ""} | services::execute;
    CHECK(result.ok());
    CHECK(result.symbols == 1);
    CHECK(audit_scalar_int(*db, "SELECT COUNT(*) FROM symbols WHERE name = 'R'") == 1);
    CHECK(audit_scalar_int(*db, "SELECT COUNT(*) FROM symbols WHERE name = 'Other'") == 0);
}

TEST_CASE_FIXTURE(LibraryFixture, "U08PIPE linking reads only symbol identity and footprint reference")
{
    symbol();
    sqlite3* handle = nullptr;
    struct RemoveAuthorizer
    {
        sqlite3*& handle;
        ~RemoveAuthorizer() { if (handle) sqlite3_set_authorizer(handle, nullptr, nullptr); }
    } cleanup{handle};
    {
        auto session = db->session();
        handle = session.handle();
        REQUIRE(sqlite3_set_authorizer(handle,
            [](void*, int action, const char* table, const char* column, const char*, const char*)
            {
                return action == SQLITE_READ && table && column
                           && std::string_view(table) == "symbols"
                           && std::string_view(column) == "properties_json" ? SQLITE_DENY : SQLITE_OK;
            }, nullptr) == SQLITE_OK);
    }
    services::ImportPipeline pipe(*db, nullptr, false, &matching_store);
    const auto result = pipe | services::execute;
    sqlite3_set_authorizer(handle, nullptr, nullptr);
    CHECK(result.ok());
    CHECK(result.error_count == 0);
}

TEST_CASE_FIXTURE(LibraryFixture, "U08PIPE unchanged correct imported relationship is not rewritten")
{
    const auto sym = symbol();
    const auto fp = footprint_in("Pkg.pretty", "Old", true, true);
    {
        auto session = db->session();
        REQUIRE(storage::RelationshipRepository(session)
                    .link_symbol_to_footprint(sym.id(), fp.id(), "imported", 1.0).has_value());
    }
    REQUIRE(db->execute("CREATE TRIGGER u08_no_link_delete BEFORE DELETE ON symbol_footprint_links "
                        "BEGIN SELECT RAISE(ABORT, 'correct link must stay'); END").has_value());
    REQUIRE(db->execute("CREATE TRIGGER u08_no_link_insert BEFORE INSERT ON symbol_footprint_links "
                        "BEGIN SELECT RAISE(ABORT, 'correct link must stay'); END").has_value());
    services::ImportPipeline pipe(*db, nullptr, false, &matching_store);
    const auto result = pipe | services::execute;
    CHECK(result.ok());
    CHECK(result.error_count == 0);
    CHECK(audit_scalar_int(*db, "SELECT COUNT(*) FROM symbol_footprint_links") == 1);
}

TEST_CASE_FIXTURE(LibraryFixture, "clean link reconciliation skips relationship reads and retries after direct changes")
{
    const auto sym = symbol();
    const auto fp = footprint_in("Pkg.pretty", "Old", true, true);
    auto run = [&](bool force = false) {
        services::ImportPipeline pipe(*db, nullptr, false, &matching_store, force);
        return pipe | services::execute;
    };
    REQUIRE(run().ok());
    REQUIRE(audit_scalar_int(*db, "SELECT COUNT(*) FROM symbol_footprint_links") == 1);
    auto deny_link_reads = [&] {
        auto session = db->session();
        sqlite3_set_authorizer(session.handle(),
            [](void*, int action, const char* table, const char*, const char*, const char*) {
                return action == SQLITE_READ && table && std::string_view(table) == "symbol_footprint_links"
                           ? SQLITE_DENY : SQLITE_OK;
            }, nullptr);
    };
    auto allow_reads = [&] {
        auto session = db->session();
        sqlite3_set_authorizer(session.handle(), nullptr, nullptr);
    };
    deny_link_reads();
    auto clean = run();
    allow_reads();
    CHECK(clean.ok());

    deny_link_reads();
    auto forced = run(true);
    allow_reads();
    REQUIRE_FALSE(forced.ok());
    CHECK(audit_scalar_int(*db, "SELECT dirty FROM import_link_state") == 1);
    REQUIRE(run().ok());
    CHECK(audit_scalar_int(*db, "SELECT dirty FROM import_link_state") == 0);

    REQUIRE(db->execute("DELETE FROM symbol_footprint_links").has_value());
    deny_link_reads();
    auto failed = run();
    allow_reads();
    CHECK_FALSE(failed.ok());
    db.reset();
    auto reopened = storage::Database::open(temp.path() / "test.db");
    REQUIRE(reopened.has_value());
    db = std::move(*reopened);
    REQUIRE(run().ok());
    CHECK(audit_scalar_int(*db, "SELECT COUNT(*) FROM symbol_footprint_links") == 1);
}

TEST_CASE_FIXTURE(LibraryFixture, "reconciliation notices a returning legacy file and late candidate writes")
{
    symbol();
    auto candidate = footprint_in("Pkg.pretty", "Old", true, false);
    auto run = [&] {
        services::ImportPipeline pipe(*db, nullptr, false, &matching_store);
        return pipe | services::execute;
    };
    REQUIRE(run().ok());
    const auto path = fs::path(candidate.library_path());
    const auto bytes = read(path);
    fs::remove(path);
    REQUIRE(run().ok());
    REQUIRE(audit_scalar_int(*db, "SELECT COUNT(*) FROM symbol_footprint_links") == 0);
    write(path, bytes);
    REQUIRE(run().ok());
    CHECK(audit_scalar_int(*db, "SELECT COUNT(*) FROM symbol_footprint_links") == 1);

    auto writer = storage::Database::open(temp.path() / "test.db");
    REQUIRE(writer.has_value());
    services::ImportPipeline pipe(*db, nullptr, false, &matching_store);
    bool changed = false;
    pipe | services::progress{[&](const std::string& phase, int, int) {
        if (phase == "linking")
            changed = (*writer)->execute("UPDATE footprints SET name='Renamed'").has_value();
    }};
    auto result = pipe | services::execute;
    REQUIRE(changed);
    REQUIRE(result.ok());
    CHECK(audit_scalar_int(*db, "SELECT COUNT(*) FROM symbol_footprint_links") == 0);
    CHECK(audit_scalar_int(*db, "SELECT dirty FROM import_link_state") == 0);
}

TEST_CASE_FIXTURE(LibraryFixture, "U08PIPE cancelled footprint parse does not start every source")
{
    const auto directory = temp.path() / "Bounded.pretty";
    constexpr int file_count = 64;
    for (int i = 0; i < file_count; ++i)
        write(directory / ("Part" + std::to_string(i) + ".kicad_mod"),
              "(footprint \"Part" + std::to_string(i) + "\" (layer \"F.Cu\"))");
    std::atomic<bool> cancel{false};
    int parsed = 0;
    services::ImportPipeline pipe(*db, &cancel, false, &matching_store);
    pipe | services::footprints_from{directory.string()}
         | services::progress{[&](const std::string& phase, int completed, int total)
           {
               if (phase != "footprints_parse") return;
               CHECK(total == file_count);
               CHECK(completed >= parsed);
               parsed = completed;
               if (completed > 0) cancel.store(true);
           }};
    const auto result = pipe | services::execute;
    CHECK(parsed >= 1);
    CHECK(parsed <= 16);
    CHECK(result.skipped == 0);
    CHECK(result.footprints == 0);
    CHECK(audit_scalar_int(*db, "SELECT COUNT(*) FROM footprints") == 0);
    CHECK(audit_scalar_int(*db, "SELECT COUNT(*) FROM imported_files") == 0);
}

TEST_CASE_FIXTURE(LibraryFixture, "async import can restart after its previous thread finished")
{
    group();
    api::ImportManager manager(*db, nullptr, &matching_store);
    for (int run = 1; run <= 2; ++run)
    {
        manager.start_async();
        auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(3);
        while (manager.is_running() && std::chrono::steady_clock::now() < deadline)
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
        REQUIRE_FALSE(manager.is_running());
        CHECK(manager.orchestrator()->import_seq() == run);
    }
}

TEST_CASE_FIXTURE(LibraryFixture, "manual import honors KF ID setting")
{
    group();
    util::ConfigStore config(temp.path() / "config.json");
    config.set_bool("write_kf_id_to_file", true);
    api::ImportManager manager(*db, &config, &matching_store);
    manager.import_all({});
    CHECK(read(file).find("Kicad_Forge_ID") != std::string::npos);
}

TEST_CASE_FIXTURE(LibraryFixture, "cancelled pipeline does not write sources or consume import snapshots")
{
    std::atomic<bool> cancel = true;
    services::ImportPipeline cancelled(*db, &cancel, true, &matching_store);
    auto result = cancelled | services::symbols_from{file.parent_path().string(), ""} | services::execute;
    CHECK(result.symbols == 0);
    CHECK(read(file) == source);
    {
        auto session = db->session();
        auto snapshot = storage::ImportedFilesRepository(session).find_mtime(file.string());
        REQUIRE(snapshot.has_value());
        CHECK_FALSE(snapshot->has_value());
    }
    cancel = false;
    services::ImportPipeline resumed(*db, &cancel, false, &matching_store);
    result = resumed | services::symbols_from{file.parent_path().string(), ""} | services::execute;
    CHECK(result.symbols == 1);
}

TEST_CASE_FIXTURE(LibraryFixture, "source protection checks complete path components")
{
    group(true);
    auto session = db->session();
    auto locked = services::source_is_locked(session, file);
    REQUIRE(locked.has_value());
    CHECK(*locked);
    auto sibling = temp.path() / "symbols-extra" / "other.kicad_sym";
    auto unlocked = services::source_is_locked(session, sibling);
    REQUIRE(unlocked.has_value());
    CHECK_FALSE(*unlocked);
    CHECK_FALSE(services::source_belongs_to(temp.path() / "other", file.parent_path().string()));
}

TEST_CASE_FIXTURE(LibraryFixture, "same-name libraries from different sources stay separate")
{
    auto other = temp.path() / "symbols2" / "test.kicad_sym";
    write(other, source);

    auto session = db->session();
    storage::LibraryRepository lr(session);
    core::LibraryMeta first;
    first.name = "test";
    first.file_path = file;
    core::LibraryMeta second;
    second.name = "test";  // 显示名相同
    second.file_path = other;

    auto a = lr.upsert_by_source_key(first);
    auto b = lr.upsert_by_source_key(second);
    REQUIRE(a.has_value());
    REQUIRE(b.has_value());
    CHECK(a->id != b->id);                  // 不同来源 → 不同行
    CHECK(a->source_key != b->source_key);
    CHECK_FALSE(a->source_key.empty());

    // 同一来源重复导入 → 保留原 UUID
    auto again = lr.upsert_by_source_key(first);
    REQUIRE(again.has_value());
    CHECK(again->id == a->id);
}

TEST_CASE_FIXTURE(LibraryFixture, "same source under two component libraries reports ownership conflict")
{
    auto owner_a = group();
    auto owner_b = group();  // 另一个组件库，指向同一目录
    REQUIRE(owner_a != owner_b);

    auto session = db->session();
    storage::LibraryRepository lr(session);
    core::LibraryMeta meta;
    meta.name = "test";
    meta.file_path = file;
    meta.component_library_id = owner_a;
    auto first = lr.upsert_by_source_key(meta);
    REQUIRE(first.has_value());

    meta.component_library_id = owner_b;
    auto conflict = lr.upsert_by_source_key(meta);
    CHECK_FALSE(conflict.has_value());  // 不暗中改归属

    auto stored = lr.find_by_source_key(first->source_key);
    REQUIRE(stored.has_value());
    CHECK(stored->component_library_id == owner_a);
}

TEST_CASE_FIXTURE(LibraryFixture, "same-name footprints in different libraries stay separate")
{
    auto dir_a = temp.path() / "PkgA.pretty";
    auto dir_b = temp.path() / "PkgB.pretty";
    write(dir_a / "X.kicad_mod", "(footprint \"X\")");
    write(dir_b / "X.kicad_mod", "(footprint \"X\")");

    services::ImportPipeline pipe(*db, nullptr, false, &matching_store);
    pipe | services::footprints_from{dir_a.string()};
    pipe | services::footprints_from{dir_b.string()};
    auto result = pipe | services::execute;
    CHECK(result.footprints == 2);

    auto session = db->session();
    auto all = storage::FootprintRepository(session).find_all();
    REQUIRE(all.has_value());
    REQUIRE(all->size() == 2);
    CHECK((*all)[0].source_key() != (*all)[1].source_key());
    auto lib_names = {(*all)[0].footprint_lib_name(), (*all)[1].footprint_lib_name()};
    CHECK(std::set<std::string>(lib_names.begin(), lib_names.end()) ==
          std::set<std::string>{"PkgA", "PkgB"});
}

TEST_CASE_FIXTURE(LibraryFixture, "path ownership respects component boundaries")
{
    auto root = temp.path() / "libs";
    auto inside = root / "x.kicad_sym";
    auto sibling = temp.path() / "libs2" / "x.kicad_sym";
    write(inside, "x");
    write(sibling, "x");

    CHECK(storage::path_belongs_to(inside, root));
    CHECK(storage::path_belongs_to(root, root));
    CHECK_FALSE(storage::path_belongs_to(sibling, root));  // C:/libs2 不属于 C:/libs
    CHECK_FALSE(storage::path_belongs_to(root / ".." / "libs3", root));
}

TEST_CASE_FIXTURE(LibraryFixture, "source key backfill keys unique rows and leaves conflicts unbound")
{
    auto unique_file = temp.path() / "symbols3" / "unique.kicad_sym";
    write(unique_file, source);
    auto missing_file = temp.path() / "gone.kicad_sym";

    auto session = db->session();
    auto run = [&](const std::string& sql) {
        REQUIRE(sqlite3_exec(session.handle(), sql.c_str(), nullptr, nullptr, nullptr) == SQLITE_OK);
    };
    // 模拟旧库：没有来源键的同名两行 + 唯一行 + 文件已丢失的行
    // （component_library_id 显式 NULL：空串会撞外键，仓储走的是同一个约定）
    run("INSERT INTO libraries(id,name,file_path,component_library_id,source_key) "
        "VALUES('old1','dup','" + file.string() + "',NULL,NULL)");
    run("INSERT INTO libraries(id,name,file_path,component_library_id,source_key) "
        "VALUES('old2','dup','" + file.string() + "',NULL,NULL)");
    run("INSERT INTO libraries(id,name,file_path,component_library_id,source_key) "
        "VALUES('old3','unique','" + unique_file.string() + "',NULL,NULL)");
    run("INSERT INTO libraries(id,name,file_path,component_library_id,source_key) "
        "VALUES('old4','missing','" + missing_file.string() + "',NULL,NULL)");

    auto report_res = storage::backfill_source_keys(session.handle());
    REQUIRE(report_res.has_value());
    auto& report = *report_res;
    CHECK(report.libraries_keyed == 1);       // 只有唯一的 old3 落键
    CHECK(report.libraries_unresolved == 1);  // 文件缺失的 old4
    REQUIRE(report.conflicts.size() == 1);    // 同一来源两行

    storage::LibraryRepository lr(session);
    auto keyed = lr.find_by_source_key(storage::existing_source_key(unique_file));
    REQUIRE(keyed.has_value());
    CHECK(keyed->id == "old3");
    // 冲突行保留 UUID 与旧路径，只把来源键留空
    auto all = lr.find_all();
    REQUIRE(all.has_value());
    int unbound = 0;
    for (auto& lib : *all)
    {
        if (lib.source_key.empty())
            unbound++;
    }
    CHECK(unbound == 3);  // dup ×2 + missing ×1
}

TEST_CASE_FIXTURE(LibraryFixture, "stored type ids survive registry reordering")
{
    RegistrySnapshot restore;
    auto sym = symbol();
    {
        auto session = db->session();
        storage::SymbolRepository repo(session);
        auto row = repo.find_by_id(sym.id());
        REQUIRE(row.has_value());
        row->component_type_id = "Capacitor";
        REQUIRE(repo.update(*row).has_value());
    }

    // 换一份顺序不同的注册表：ID 才是身份，顺序变了值不能跟着变
    core::TypeRegistry::instance().load_component_types_json(
        R"({"types":[{"name":"Inductor"},{"name":"Capacitor"},{"name":"Resistor"},{"name":"Unknown"}]})");

    auto session = db->session();
    auto after = storage::SymbolRepository(session).find_by_id(sym.id());
    REQUIRE(after.has_value());
    CHECK(after->component_type_id == "Capacitor");
    CHECK(core::TypeRegistry::instance().component_display("Capacitor") == "Capacitor");
}

TEST_CASE_FIXTURE(LibraryFixture, "unrecognized type ids survive update and reimport")
{
    RegistrySnapshot restore;
    auto sym = symbol();
    {
        auto session = db->session();
        storage::SymbolRepository repo(session);
        auto row = repo.find_by_id(sym.id());
        REQUIRE(row.has_value());
        row->component_type_id = "custom:not-registered";
        row->package_type_id = "custom:pkg";
        REQUIRE(repo.update(*row).has_value());
    }
    // 展示层不认识这个 ID，就原样显示，不悄悄改成 Unknown
    CHECK(core::TypeRegistry::instance().component_display("custom:not-registered") ==
          "custom:not-registered");

    // 让文件"变过"再导入：普通更新必须保留认不出的原始 ID
    auto old_time = fs::last_write_time(file);
    write(file, std::string(source) + "\n");
    fs::last_write_time(file, old_time + std::chrono::seconds(2));
    import();

    auto session = db->session();
    auto after = storage::SymbolRepository(session).find_by_id(sym.id());
    REQUIRE(after.has_value());
    CHECK(after->component_type_id == "custom:not-registered");
    CHECK(after->package_type_id == "custom:pkg");
}

TEST_CASE_FIXTURE(LibraryFixture, "type deletion refuses built-ins and referenced custom types")
{
    RegistrySnapshot restore;
    auto& reg = core::TypeRegistry::instance();
    CHECK_FALSE(reg.remove_component_type("Capacitor"));  // 内置不可删

    core::TypeEntry entry;
    entry.name = "MyCustomType";
    auto added = reg.add_component_type(entry);
    REQUIRE(added.has_value());
    CHECK(added->starts_with("custom:"));

    auto sym = symbol();
    {
        auto session = db->session();
        storage::SymbolRepository repo(session);
        auto row = repo.find_by_id(sym.id());
        REQUIRE(row.has_value());
        row->component_type_id = *added;
        REQUIRE(repo.update(*row).has_value());
        auto references = repo.count_by_component_type(*added);
        REQUIRE(references.has_value());
        CHECK(*references == 1);
    }
    CHECK(reg.remove_component_type(*added));  // 未被引用时可以删
}

TEST_CASE_FIXTURE(LibraryFixture, "legacy type files get ids on first save")
{
    RegistrySnapshot restore;
    auto path = temp.path() / "component_types.json";
    write(path, R"({"types":[{"name":"Resistor"},{"name":"MyLegacy","icon":"x"}]})");

    auto& reg = core::TypeRegistry::instance();
    REQUIRE(reg.load_component_types(path.string()));
    auto loaded = reg.find_component("MyLegacy");  // 旧文件的 name 原样作为 legacy ID
    REQUIRE(loaded.has_value());
    CHECK(loaded->name == "MyLegacy");

    REQUIRE(reg.save_component_types());
    auto saved = read(path);
    CHECK(saved.find("\"id\"") != std::string::npos);
    CHECK(saved.find("\"MyLegacy\"") != std::string::npos);
}


TEST_CASE_FIXTURE(LibraryFixture, "source mutation rolls the file back when the business step fails")
{
    auto target = temp.path() / "symbols" / "mutable.kicad_sym";
    write(target, "original");
    {
        auto session = db->session();
        core::LibraryMeta meta;
        meta.name = "mutable";
        meta.file_path = target;
        REQUIRE(storage::LibraryRepository(session).insert(meta).has_value());
    }

    io::SourceMutationService mutations(*db);
    auto failing = [](storage::DbSession&) -> util::Result<void>
    {
        return std::unexpected(util::Error::make<util::Error::Kind::DbError>("boom"));
    };
    auto result = mutations.apply(
        {io::FileChange{.path = target,
                        .content = "changed",
                        .expected_digest = io::content_digest("original")}},
        failing);
    CHECK_FALSE(result.has_value());
    CHECK(read(target) == "original");           // 文件回到原状
    CHECK(count_rows(*db, "file_mutations") == 0);  // 日志不留残渣

}

TEST_CASE_FIXTURE(LibraryFixture, "committed source mutations finalize or leave a retryable applied record")
{
    const auto target = temp.path() / "symbols" / "finalize.kicad_sym";
    write(target, "original");
    {
        auto session = db->session();
        core::LibraryMeta meta;
        meta.name = "finalize";
        meta.file_path = target;
        REQUIRE(storage::LibraryRepository(session).insert(meta).has_value());
    }

    io::SourceMutationService mutations(*db);
    bool deferred = false;
    bool block_artifact_cleanup = false;
    SUBCASE("clean success cannot conflict with later edits") {}
    SUBCASE("failed log deletion can be retried after artifacts are gone")
    {
        REQUIRE(db->execute("CREATE TRIGGER block_finalize BEFORE DELETE ON file_mutations "
            "WHEN OLD.state='applied' BEGIN SELECT RAISE(ABORT, 'blocked finalize'); END;").has_value());
        deferred = true;
    }
    SUBCASE("artifact cleanup failure leaves a committed change and journal")
    {
        deferred = true;
        block_artifact_cleanup = true;
    }
    SUBCASE("failure to mark the journal applied rolls back business data and the file")
    {
        REQUIRE(db->execute("CREATE TRIGGER block_applied BEFORE UPDATE OF state ON file_mutations "
            "WHEN NEW.state='applied' BEGIN SELECT RAISE(ABORT, 'blocked applied transition'); END;").has_value());
        auto failed = mutations.apply({io::FileChange{.path = target, .content = "changed",
            .expected_digest = io::content_digest("original")}}, [&](storage::DbSession& session) -> util::Result<void> {
            core::LibraryMeta written;
            written.name = "rolled-back-business-library";
            written.file_path = target.parent_path() / "rolled-back.kicad_sym";
            auto result = storage::LibraryRepository(session).insert(written);
            if (!result) return std::unexpected(result.error());
            return {};
        });
        CHECK_FALSE(failed.has_value());
        CHECK(read(target) == "original");
        CHECK(count_rows(*db, "libraries") == 1);
        CHECK(count_rows(*db, "file_mutations") == 0);
        return;
    }
    fs::path blocked;
    REQUIRE(mutations.apply({io::FileChange{.path = target, .content = "changed",
        .expected_digest = io::content_digest("original")}},
        [&](storage::DbSession&) -> util::Result<void> {
            if (block_artifact_cleanup)
            {
                for (const auto& entry : fs::directory_iterator(target.parent_path()))
                {
                    if (entry.path().extension() == ".bak")
                    {
                        blocked = entry.path();
                        break;
                    }
                }
                REQUIRE_FALSE(blocked.empty());
                REQUIRE(fs::remove(blocked));
                REQUIRE(fs::create_directory(blocked));
            }
            return {};
        }).has_value());
    CHECK(read(target) == "changed");
    CHECK(count_rows(*db, "file_mutations") == (deferred ? 1 : 0));
    for (const auto& entry : fs::directory_iterator(target.parent_path()))
    {
        CHECK((entry.path().extension() != ".bak" || entry.path() == blocked));
        CHECK(entry.path().extension() != ".tmp");
    }
    if (deferred)
    {
        // 残留未清时已暂停后续业务写入（R2/R3/R11）
        CHECK(db->writer_halted());
        CHECK_FALSE(db->execute("UPDATE libraries SET name='blocked'").has_value());
        if (block_artifact_cleanup)
        {
            CHECK(mutations.recover().conflicts == 1);
            CHECK(count_rows(*db, "file_mutations") == 1);
            REQUIRE(fs::remove(blocked));
        }
        else
        {
            auto session = db->session();
            REQUIRE(sqlite3_exec(session.handle(), "DROP TRIGGER block_finalize", nullptr, nullptr,
                                 nullptr) == SQLITE_OK);
        }
        CHECK(mutations.recover().finalized == 1);
    }
    write(target, "later user edit");
    for (int restart = 0; restart < 2; ++restart)
    {
        CHECK(mutations.recover().conflicts == 0);
        CHECK(count_rows(*db, "file_mutations") == 0);
        CHECK(read(target) == "later user edit");
    }
}

TEST_CASE_FIXTURE(LibraryFixture, "source mutation refuses to overwrite an externally edited file")
{
    auto target = temp.path() / "symbols" / "edited.kicad_sym";
    write(target, "original");
    {
        auto session = db->session();
        core::LibraryMeta meta;
        meta.name = "edited";
        meta.file_path = target;
        REQUIRE(storage::LibraryRepository(session).insert(meta).has_value());
    }
    write(target, "external edit");  // 读完之后被外部改过

    io::SourceMutationService mutations(*db);
    auto ok = [](storage::DbSession&) -> util::Result<void> { return {}; };
    auto result = mutations.apply({io::FileChange{.path = target,
                                                  .content = "mine",
                                                  .expected_digest = io::content_digest("original")}},
                                  ok);
    CHECK_FALSE(result.has_value());
    CHECK(read(target) == "external edit");  // 外部修改不被覆盖
}

TEST_CASE_FIXTURE(LibraryFixture, "startup recovery restores prepared mutations and clears applied ones")
{
    auto restored = temp.path() / "symbols" / "restored.kicad_sym";
    auto finalized = temp.path() / "symbols" / "finalized.kicad_sym";
    auto conflicted = temp.path() / "symbols" / "conflicted.kicad_sym";
    write(restored, "half-written");
    write(fs::path(restored.string() + ".bak"), "original");
    write(finalized, "final");
    write(fs::path(finalized.string() + ".bak"), "before");
    write(conflicted, "someone else wrote this");
    write(fs::path(conflicted.string() + ".bak"), "before");

    // old_digest 必须是真实旧内容的摘要 —— 空摘要不是合法计划，
    // 恢复器无从判断备份是否可信
    auto plan = [](const std::string& path, const std::string& old_content,
                   const std::string& new_content)
    {
        nlohmann::json file;
        file["path"] = path;
        file["temp"] = path + ".tmp";
        file["backup"] = path + ".bak";
        file["existed"] = true;
        file["remove"] = false;
        file["old_digest"] = io::content_digest(old_content);
        file["new_digest"] = io::content_digest(new_content);
        nlohmann::json root;
        root["operation"] = "test";
        root["files"] = nlohmann::json::array({file});
        return root.dump();
    };
    insert_mutation_log(*db, "m-prepared", "prepared",
                        plan(restored.string(), "original", "half-written"));
    insert_mutation_log(*db, "m-applied", "applied",
                        plan(finalized.string(), "before", "final"));
    insert_mutation_log(*db, "m-conflict", "applied",
                        plan(conflicted.string(), "before", "our-result"));

    io::SourceMutationService mutations(*db);
    auto report = mutations.recover();
    CHECK(report.restored == 1);
    CHECK(report.finalized == 1);
    CHECK(report.conflicts == 1);
    CHECK(read(restored) == "original");        // prepared 还原
    CHECK(read(finalized) == "final");          // applied 保持结果
    CHECK(read(conflicted) == "someone else wrote this");  // 冲突不覆盖
    CHECK(fs::exists(fs::path(conflicted.string() + ".bak")));  // 证据保留
    CHECK_FALSE(fs::exists(fs::path(restored.string() + ".bak")));
    // 冲突的那条必须保留未决记录与证据，只有处理干净的两条被清掉
    CHECK(count_rows(*db, "file_mutations") == 1);
}

TEST_CASE_FIXTURE(LibraryFixture, "library delete removes source file and rows in one mutation")
{
    auto target = temp.path() / "symbols" / "gone.kicad_sym";
    write(target, source);
    std::string lib_id;
    {
        auto session = db->session();
        core::LibraryMeta meta;
        meta.name = "gone";
        meta.file_path = target;
        auto inserted = storage::LibraryRepository(session).insert(meta);
        REQUIRE(inserted.has_value());
        lib_id = inserted->id;
        core::Symbol sym;
        sym.set_name("R");
        sym.set_library_id(lib_id);
        REQUIRE(storage::SymbolRepository(session).insert(sym).has_value());
    }

    services::LibraryService libraries(db.get(), &matching_store);
    auto removed = libraries.delete_library(lib_id);
    REQUIRE(removed.has_value());
    CHECK(removed->symbols_removed == 1);
    CHECK_FALSE(fs::exists(target));  // 文件与行一起消失
    {
        auto session = db->session();
        CHECK_FALSE(storage::LibraryRepository(session).find_by_source_key(
                        storage::existing_source_key(target))
                        .has_value());
    }
}

TEST_CASE_FIXTURE(LibraryFixture, "malformed candidate content never reaches the source file")
{
    auto target = temp.path() / "symbols" / "guard.kicad_sym";
    write(target, "(kicad_symbol_lib (version 20231120))");
    {
        auto session = db->session();
        core::LibraryMeta meta;
        meta.name = "guard";
        meta.file_path = target;
        REQUIRE(storage::LibraryRepository(session).insert(meta).has_value());
    }

    io::SourceMutationService mutations(*db);
    auto ok = [](storage::DbSession&) -> util::Result<void> { return {}; };
    auto result = mutations.apply({io::FileChange{.path = target,
                                                  .content = "(kicad_symbol_lib (broken",
                                                  .expected_digest =
                                                      io::content_digest(
                                                          "(kicad_symbol_lib (version 20231120))")}},
                                  ok);
    CHECK_FALSE(result.has_value());
    CHECK(read(target) == "(kicad_symbol_lib (version 20231120))");
    CHECK(count_rows(*db, "file_mutations") == 0);
}

TEST_CASE_FIXTURE(LibraryFixture, "data version advances only on committed mutations")
{
    auto target = temp.path() / "symbols" / "versioned.kicad_sym";
    write(target, "(kicad_symbol_lib (version 20231120))");
    {
        auto session = db->session();
        core::LibraryMeta meta;
        meta.name = "versioned";
        meta.file_path = target;
        REQUIRE(storage::LibraryRepository(session).insert(meta).has_value());
    }

    auto before = db->data_version();
    io::SourceMutationService mutations(*db);
    auto failing = [](storage::DbSession&) -> util::Result<void>
    {
        return std::unexpected(util::Error::make<util::Error::Kind::DbError>("boom"));
    };
    CHECK_FALSE(mutations.apply({io::FileChange{.path = target,
                                                .content = "(kicad_symbol_lib (version 20231120) )",
                                                .expected_digest =
                                                    io::content_digest(
                                                        "(kicad_symbol_lib (version 20231120))")}},
                                failing)
                    .has_value());
    CHECK(db->data_version() == before);  // 失败不算数据变化

    auto ok = [](storage::DbSession&) -> util::Result<void> { return {}; };
    REQUIRE(mutations.apply({io::FileChange{.path = target,
                                            .content = "(kicad_symbol_lib (version 20231120) )",
                                            .expected_digest =
                                                io::content_digest(
                                                    "(kicad_symbol_lib (version 20231120))")}},
                            ok)
                .has_value());
    CHECK(db->data_version() == before + 1);
}


TEST_CASE_FIXTURE(LibraryFixture, "staged import commits host-validated files and is idempotent")
{
    if (std::system("python -c \"\" >NUL 2>&1") != 0)
    {
        WARN("python not available — staged import test skipped");
        return;
    }

    auto root = temp.path() / "userlib";
    auto sym_dir = root / "symbols";
    auto fp_dir = root / "footprints";
    auto target = sym_dir / "MyLib.kicad_sym";
    write(target, "(kicad_symbol_lib (version 20231120) (generator KiCad_Forge)\n"
                  "  (symbol \"EXISTING\" (property \"Reference\" \"U\"))\n)\n");

    std::string library_id;
    {
        auto session = db->session();
        storage::ComponentLibraryRepository::ComponentLibrary group;
        group.name = "User";
        group.symbol_path = sym_dir.string();
        group.footprint_path = fp_dir.string();
        auto inserted_group = storage::ComponentLibraryRepository(session).insert(group);
        REQUIRE(inserted_group.has_value());

        core::LibraryMeta meta;
        meta.name = "MyLib";
        meta.file_path = target;
        meta.component_library_id = inserted_group->id;
        auto inserted = storage::LibraryRepository(session).insert(meta);
        REQUIRE(inserted.has_value());
        library_id = inserted->id;
    }

    auto scan = temp.path() / "plugins";
    write(scan / "stub" / "manifest.json", STUB_PLUGIN_MANIFEST);
    write(scan / "stub" / "plugin.py", STUB_PLUGIN_PY);
    plugin::PluginManager manager({scan});
    manager.discover();

    api::StagedImporter importer(*db, manager, &matching_store);
    api::StagedImporter::Request request;
    request.plugin_id = "stub.lcsc";
    request.external_id = "C123";
    request.target_library_id = library_id;
    request.footprint_mode = "new";
    request.operation_id = "op-1";

    auto result = importer.run(request);
    if (!result)
        MESSAGE("staged import failed: ", result.error().format_message());
    REQUIRE(result.has_value());
    CHECK(result->value("ok", false));
    CHECK(result->value("footprint_reference", "") == "MyLib:STUBFP");

    // 目标库保留原有符号，新符号原样并入，Footprint 引用由宿主决定
    auto merged = read(target);
    CHECK(merged.find("EXISTING") != std::string::npos);
    CHECK(merged.find("STUB_C123") != std::string::npos);
    CHECK(merged.find("\"MyLib:STUBFP\"") != std::string::npos);
    CHECK(merged.find("old:fp") == std::string::npos);

    // 同源更新（内容变了、操作 ID 不同）：符号节点必须被替换而不是追加
    api::StagedImporter::Request update = request;
    update.operation_id = "op-update";
    auto updated_run = importer.run(update);
    REQUIRE(updated_run.has_value());
    auto after_update = read(target);
    CHECK(count_occurrences(after_update, "(symbol \"STUB_C123\"") == 1);
    CHECK(after_update.find("EXISTING") != std::string::npos);

    // 封装落在宿主决定的路径上
    CHECK(fs::exists(fp_dir / "MyLib.pretty" / "STUBFP.kicad_mod"));

    // 数据库：符号行 + 关联 + 来源映射
    {
        auto session = db->session();
        auto found = storage::SymbolRepository(session).find_by_name("STUB_C123");
        REQUIRE(found.has_value());
        CHECK(found->footprint() == "MyLib:STUBFP");
        storage::RelationshipRepository links(session);
        auto linked = links.find_footprint_for_symbol(found->id());
        REQUIRE(linked.has_value());
        CHECK(linked->has_value());
    }

    // 同一操作 ID + 同一请求 → 回放原结果，不重复写入
    auto replay = importer.run(request);
    REQUIRE(replay.has_value());
    CHECK(replay->value("replayed", false));
    CHECK(replay->value("symbol_id", std::string("")) == result->value("symbol_id", std::string("")));

    // 同一操作 ID 换了内容 → 拒绝
    request.external_id = "C999";
    CHECK_FALSE(importer.run(request).has_value());

    // 同名符号来自另一个来源（C123X 转换出的名字与 C123 相同）→ 冲突，不悄悄改写
    request.external_id = "C123X";
    request.operation_id = "op-2";
    auto conflict = importer.run(request);
    CHECK_FALSE(conflict.has_value());
    if (!conflict)
        CHECK(conflict.error().message().find("different source") != std::string::npos);

    // 来源映射记在库里：同一 (目标库, 来源, 编号) 只认一个符号
    {
        auto session = db->session();
        int mappings = -1;
        sqlite3_stmt* stmt = nullptr;
        if (sqlite3_prepare_v2(session.handle(), "SELECT COUNT(*) FROM import_sources", -1, &stmt,
                               nullptr) == SQLITE_OK && sqlite3_step(stmt) == SQLITE_ROW)
        {
            mappings = sqlite3_column_int(stmt, 0);
        }
        sqlite3_finalize(stmt);
        CHECK(mappings == 1);
    }
}

TEST_CASE_FIXTURE(LibraryFixture, "staged import rejects plugin output that escapes the staging dir")
{
    if (std::system("python -c \"\" >NUL 2>&1") != 0)
    {
        WARN("python not available — staged import test skipped");
        return;
    }
    auto root = temp.path() / "userlib2";
    auto sym_dir = root / "symbols";
    auto fp_dir = root / "footprints";
    auto target = sym_dir / "Evil.kicad_sym";
    write(target, "(kicad_symbol_lib (version 20231120) (symbol \"KEEP\"))\n");
    std::string library_id;
    {
        auto session = db->session();
        storage::ComponentLibraryRepository::ComponentLibrary group;
        group.name = "User2";
        group.symbol_path = sym_dir.string();
        group.footprint_path = fp_dir.string();
        auto inserted_group = storage::ComponentLibraryRepository(session).insert(group);
        REQUIRE(inserted_group.has_value());
        core::LibraryMeta meta;
        meta.name = "Evil";
        meta.file_path = target;
        meta.component_library_id = inserted_group->id;
        auto inserted = storage::LibraryRepository(session).insert(meta);
        REQUIRE(inserted.has_value());
        library_id = inserted->id;
    }

    auto scan = temp.path() / "plugins2";
    write(scan / "evil" / "manifest.json",
          R"({"id":"evil","name":"Evil","version":"1.0.0","actions":[{"id":"import","name":"I","protocol":"staged-import-v1"}]})");
    write(scan / "evil" / "plugin.py", R"PY(
import json, os, sys
args = json.loads(sys.argv[2]) if len(sys.argv) > 2 else {}
staging = args.get("staging_dir", "")
os.makedirs(staging, exist_ok=True)
manifest = {"protocol": "staged-import-v1",
            "symbols": [{"name": "ESCAPE", "file": "../../escaped.kicad_sym"}]}
with open(os.path.join(staging, "manifest.json"), "w", encoding="utf-8") as f:
    json.dump(manifest, f)
print(json.dumps({"ok": True}))
)PY");
    plugin::PluginManager manager({scan});
    manager.discover();

    api::StagedImporter importer(*db, manager, &matching_store);
    api::StagedImporter::Request request;
    request.plugin_id = "evil";
    request.external_id = "C1";
    request.target_library_id = library_id;
    request.footprint_mode = "new";

    auto result = importer.run(request);
    CHECK_FALSE(result.has_value());
    CHECK(read(target) == "(kicad_symbol_lib (version 20231120) (symbol \"KEEP\"))\n");
    CHECK(count_rows(*db, "file_mutations") == 0);
}

TEST_CASE_FIXTURE(LibraryFixture, "KF ID patch is idempotent and does not replace an existing ID")
{
    CHECK(sexpr::patch_kf_id_to_file(file, {{"R", "KF123"}}) == 1);
    auto first = read(file);
    CHECK(sexpr::patch_kf_id_to_file(file, {{"R", "OTHER"}}) == 0);
    CHECK(read(file) == first);
    auto parsed = parser::SymbolLibParser::parse(file);
    REQUIRE(parsed.has_value());
    REQUIRE(parsed->items.size() == 1);
    CHECK(parsed->items.front().Kicad_Forge_ID() == "KF123");
}

// ============================================================
// LOCAL_AUDIT —— 本地行为边界审查（只追加，不改动既有用例）
//
// 约束：
//   * 所有读写路径都在 fixture 的 TempDirectory 内，不使用绝对路径，
//     不触碰用户库、安装目录或其它工作区；不访问公网。
//   * 断言的是「应有的正确行为」。当前实现满足不了时用例失败 ——
//     失败本身就是审查产出，不为了变绿去改断言或改产品代码。
// ============================================================
// 本段追加需要复核宿主落盘的 .kicad_mod，用仓库既有的 FootprintParser（头文件自带 include guard）
#include "core/io/parser/footprint_parser.h"


// ------------------------------------------------------------
// 1. 暂存目录必须被限制在专用暂存根内
// 操作 ID 是外部输入，直接拼进文件系统路径再 remove_all，
// 就能借「..」把专用暂存根之外的兄弟目录整棵删掉。
// 受害者目录建在 fixture 自己的临时根里，只验证边界，不碰任何真实路径。
// ------------------------------------------------------------
TEST_CASE_FIXTURE(LibraryFixture, "LOCAL_AUDIT staged import keeps the operation id inside its staging root")
{
    auto root = temp.path() / "userlib_audit1";
    auto sym_dir = root / "symbols";
    auto fp_dir = root / "footprints";
    auto target = sym_dir / "Audit.kicad_sym";
    write(target, "(kicad_symbol_lib (version 20231120) (generator KiCad_Forge)\n"
                  "  (symbol \"KEEP\" (property \"Reference\" \"U\"))\n)\n");
    auto library_id = audit_register_user_library(*db, target, sym_dir, fp_dir);

    auto scan = temp.path() / "plugins_audit1";
    write(scan / "stub" / "manifest.json", STUB_PLUGIN_MANIFEST);
    write(scan / "stub" / "plugin.py", STUB_PLUGIN_PY);
    plugin::PluginManager manager({scan});
    manager.discover();

    // 位于临时根内、但与 staging 平级的目录：正确的实现绝不会碰它
    auto victim = temp.path() / "victim";
    auto sentinel = victim / "sentinel.txt";
    write(sentinel, "keep me");
    write(victim / "nested" / "also.txt", "keep me too");

    api::StagedImporter importer(*db, manager, &matching_store);
    api::StagedImporter::Request request;
    request.plugin_id = "stub.lcsc";
    request.external_id = "C700";
    request.target_library_id = library_id;
    request.footprint_mode = "new";
    request.operation_id = "../victim";  // 借此逃出 <db目录>/staging

    auto result = importer.run(request);
    if (result)
        MESSAGE("operation id was accepted and executed: ", result->dump());
    CHECK_FALSE(result.has_value());  // 带父路径分量的操作 ID 必须被拒绝
    CHECK(fs::exists(victim));        // 暂存根之外的目录不能被 remove_all 掉
    CHECK(read(sentinel) == "keep me");
    CHECK(fs::exists(victim / "nested" / "also.txt"));
}

// ------------------------------------------------------------
// 2. 暂存导入保留解析出来的元数据
// 产物里写明了 Value/Description/MPN、2 个 pin 和 2 个 pad；
// 主机必须按产物落库，而不是建一个只有名字的空壳。
// ------------------------------------------------------------
TEST_CASE_FIXTURE(LibraryFixture, "LOCAL_AUDIT staged import keeps parsed symbol and footprint metadata")
{
    if (!audit_python_available())
    {
        WARN("python not available — staged import test skipped");
        return;
    }

    auto root = temp.path() / "userlib_audit2";
    auto sym_dir = root / "symbols";
    auto fp_dir = root / "footprints";
    auto target = sym_dir / "Audit.kicad_sym";
    write(target, "(kicad_symbol_lib (version 20231120) (generator KiCad_Forge)\n"
                  "  (symbol \"EXISTING\" (property \"Reference\" \"U\"))\n)\n");
    auto library_id = audit_register_user_library(*db, target, sym_dir, fp_dir);

    auto scan = temp.path() / "plugins_audit2";
    write(scan / "meta" / "manifest.json", AUDIT_META_MANIFEST);
    write(scan / "meta" / "plugin.py", AUDIT_META_PLUGIN_PY);
    plugin::PluginManager manager({scan});
    manager.discover();

    api::StagedImporter importer(*db, manager, &matching_store);
    api::StagedImporter::Request request;
    request.plugin_id = "audit.meta";
    request.external_id = "C701";
    request.target_library_id = library_id;
    request.footprint_mode = "new";
    request.operation_id = "audit-meta-1";

    auto result = importer.run(request);
    if (!result)
        MESSAGE("staged import failed: ", result.error().format_message());
    REQUIRE(result.has_value());
    CHECK(result->value("ok", false));

    {
        auto session = db->session();
        auto sym = storage::SymbolRepository(session).find_by_name("U_LM358");
        REQUIRE(sym.has_value());
        INFO("pin_count=", sym->pin_count(), " value=", sym->default_value(),
             " description=", sym->description(), " mpn=", sym->mpn(),
             " footprint=", sym->footprint());
        CHECK(sym->pin_count() == 2);                       // 产物里 2 个 pin
        CHECK(sym->default_value() == "LM358-DR");           // property Value
        CHECK(sym->description() == "Dual op-amp, SOIC-8");  // property Description
        CHECK(sym->mpn() == "LM358DR");                      // property MPN
        CHECK(sym->reference_prefix() == "U");               // property Reference
        CHECK(sym->footprint() == "Audit:AUDITFP2");         // 宿主改写的封装引用
    }
    // row_to_footprint 不还原 pads，直接查列：产物里 2 个 pad
    CHECK(audit_scalar_int(*db, "SELECT pad_count FROM footprints WHERE name = 'AUDITFP2'") == 2);
    // 符号文件与封装文件都真的落盘了
    CHECK(fs::exists(fp_dir / "Audit.pretty" / "AUDITFP2.kicad_mod"));
    CHECK(read(target).find("U_LM358") != std::string::npos);

    // 再读宿主已落盘的文件复核：产物必须是 parser 认得的真实 KiCad 格式。
    // 上面「入库丢字段」的失败因此只能归因于主机，不能拿夹具格式当借口。
    {
        auto written = parser::SymbolLibParser::parse(target);
        if (!written)
            MESSAGE("reparse of written library failed: ", written.error().format_message());
        REQUIRE(written.has_value());
        const core::Symbol* node = nullptr;
        for (const auto& item : written->items)
            if (item.name() == "U_LM358")
                node = &item;
        REQUIRE(node != nullptr);
        INFO("written file: value=", node->default_value(), " mpn=", node->mpn(),
             " description=", node->description(), " pins=", node->pin_count());
        CHECK(node->default_value() == "LM358-DR");           // property Value
        CHECK(node->mpn() == "LM358DR");                      // property MPN
        CHECK(node->description() == "Dual op-amp, SOIC-8");  // property Description
        CHECK(node->pin_count() == 2);
    }
    {
        auto written_fp =
            parser::FootprintParser::parse(fp_dir / "Audit.pretty" / "AUDITFP2.kicad_mod");
        if (!written_fp)
            MESSAGE("reparse of written footprint failed: ",
                    written_fp.error().format_message());
        REQUIRE(written_fp.has_value());
        CHECK(written_fp->pad_count() == 2);
    }
}

// ------------------------------------------------------------
// 3. 同一零件重新选择复用封装必须生效
// 两次调用只有 footprint_id 不同、插件产物逐字节相同：
// 第二次是新的用户意图，不能被「同源同内容」当成 no-op 丢掉。
// ------------------------------------------------------------
TEST_CASE_FIXTURE(LibraryFixture, "LOCAL_AUDIT reusing a different footprint is not a silent no-op")
{
    if (!audit_python_available())
    {
        WARN("python not available — staged import test skipped");
        return;
    }

    auto root = temp.path() / "userlib_audit3";
    auto sym_dir = root / "symbols";
    auto fp_dir = root / "footprints";
    auto target = sym_dir / "Reuse.kicad_sym";
    write(target, "(kicad_symbol_lib (version 20231120) (generator KiCad_Forge)\n"
                  "  (symbol \"EXISTING\" (property \"Reference\" \"U\"))\n)\n");
    auto library_id = audit_register_user_library(*db, target, sym_dir, fp_dir);

    // 临时根里登记两个可复用封装：Pkg:A 与 Pkg:B
    auto fp_a = footprint("A");
    auto fp_b = footprint("B");
    REQUIRE(fp_a.id() != fp_b.id());

    auto scan = temp.path() / "plugins_audit3";
    write(scan / "reuse" / "manifest.json", AUDIT_REUSE_MANIFEST);
    write(scan / "reuse" / "plugin.py", AUDIT_REUSE_PLUGIN_PY);
    plugin::PluginManager manager({scan});
    manager.discover();

    api::StagedImporter importer(*db, manager, &matching_store);
    api::StagedImporter::Request first;
    first.plugin_id = "audit.reuse";
    first.external_id = "C702";
    first.target_library_id = library_id;
    first.footprint_mode = "reuse";
    first.footprint_id = fp_a.id();
    first.operation_id = "audit-reuse-1";

    auto run1 = importer.run(first);
    if (!run1)
        MESSAGE("first reuse import failed: ", run1.error().format_message());
    REQUIRE(run1.has_value());
    CHECK(run1->value("footprint_reference", std::string("")) == "Pkg:A");
    std::string symbol_id = run1->value("symbol_id", std::string(""));
    REQUIRE_FALSE(symbol_id.empty());

    auto second = first;
    second.footprint_id = fp_b.id();
    second.operation_id = "audit-reuse-2";  // 新操作 ID：不是幂等回放
    auto run2 = importer.run(second);
    if (!run2)
        MESSAGE("second reuse import failed: ", run2.error().format_message());
    REQUIRE(run2.has_value());
    if (run2->value("noop", false))
        MESSAGE("second run was treated as a no-op: ", run2->dump());
    CHECK_FALSE(run2->value("noop", false));  // 换了复用封装就不是重复导入

    {
        auto session = db->session();
        auto row = storage::SymbolRepository(session).find_by_id(symbol_id);
        REQUIRE(row.has_value());
        CHECK(row->footprint() == "Pkg:B");
        auto linked = storage::RelationshipRepository(session).find_footprint_for_symbol(symbol_id);
        REQUIRE(linked.has_value());
        REQUIRE(linked->has_value());
        CHECK(**linked == fp_b.id());
    }
    CHECK(read(target).find("\"Pkg:B\"") != std::string::npos);
}

// ------------------------------------------------------------
// 4. 自动分类保留已确定的有效类型
// LM358、Reference=U、8 脚，库里已经是 OpAmp；
// 名字首字母 L 只是猜类型的兜底，不能覆盖已确定的分类结果。
// ------------------------------------------------------------
TEST_CASE_FIXTURE(LibraryFixture, "LOCAL_AUDIT classification keeps an already determined component type")
{
    // symbols.library_id 有外键约束：先按正常路径登记一个真实库，再挂符号上去
    auto root = temp.path() / "userlib_audit4";
    auto sym_dir = root / "symbols";
    auto target = sym_dir / "AuditClassify.kicad_sym";
    write(target, "(kicad_symbol_lib (version 20231120) (generator KiCad_Forge)\n)\n");
    auto library_id = audit_register_user_library(*db, target, sym_dir, root / "footprints");

    std::string symbol_id;
    {
        auto session = db->session();
        core::Symbol part;
        part.set_name("LM358");
        part.set_reference_prefix("U");
        part.set_library_id(library_id);
        part.component_type_id = "OpAmp";
        for (int i = 1; i <= 8; ++i)
        {
            core::PinDefinition pin;
            pin.number = std::to_string(i);
            pin.name = "P" + std::to_string(i);
            part.add_pin(std::move(pin));
        }
        auto inserted = storage::SymbolRepository(session).insert(part);
        if (!inserted)
            MESSAGE("symbol insert failed: ", inserted.error().format_message());
        REQUIRE(inserted.has_value());
        symbol_id = inserted->id();
    }

    // 前提核验：落库读回的 Reference / 已定类型 / 引脚数就是用例描述的那一只
    {
        auto session = db->session();
        auto stored = storage::SymbolRepository(session).find_by_id(symbol_id);
        REQUIRE(stored.has_value());
        INFO("stored: reference_prefix=", stored->reference_prefix(),
             " component_type_id=", stored->component_type_id,
             " pin_count=", stored->pin_count());
        CHECK(stored->reference_prefix() == "U");
        CHECK(stored->component_type_id == "OpAmp");
        CHECK(stored->pin_count() == 8);
    }

    services::ClassificationService service(db.get(), &matching_store);
    auto summary = service.classify_all();
    REQUIRE(summary.has_value());
    MESSAGE("classification: total=", summary->total, " matched=", summary->matched,
            " type_updated=", summary->type_updated);

    {
        auto session = db->session();
        auto after = storage::SymbolRepository(session).find_by_id(symbol_id);
        REQUIRE(after.has_value());
        INFO("component_type_id=", after->component_type_id);
        CHECK(after->component_type_id != "Inductor");  // 不能只因首字母 L 就改判
        CHECK(after->component_type_id == "OpAmp");     // 已确定的有效类型原样保留
    }
}

// ------------------------------------------------------------
// 5. 单条写入失败后不能把源文件记成「已导入」
// Good 与 Blocked 同在一个库文件里，Blocked 的 INSERT 被触发器拒绝；
// 第一次导入没写全，就不能留下 mtime 快照挡住重试。
// ------------------------------------------------------------
TEST_CASE_FIXTURE(LibraryFixture, "LOCAL_AUDIT partial insert failure does not consume the file snapshot")
{
    auto dir = temp.path() / "sym_audit5";
    auto target = dir / "Retry.kicad_sym";
    write(target, "(kicad_symbol_lib (version 20231120)\n"
                  "  (symbol \"AuditGood\" (property \"Reference\" \"R\") "
                  "(property \"Footprint\" \"Pkg:Old\"))\n"
                  "  (symbol \"AuditBlocked\" (property \"Reference\" \"R\") "
                  "(property \"Footprint\" \"Pkg:Old\"))\n)\n");

    // 只拒绝 AuditBlocked 落库：模拟单条写入失败（触发器只建在临时数据库上）
    REQUIRE(db->execute("CREATE TRIGGER local_audit_reject_blocked BEFORE INSERT ON symbols "
                        "WHEN NEW.name = 'AuditBlocked' "
                        "BEGIN SELECT RAISE(ABORT, 'local audit: rejected'); END")
                .has_value());

    auto run = [&]
    {
        services::ImportPipeline pipe(*db, nullptr, false, &matching_store);
        return pipe | services::symbols_from{dir.string(), ""} | services::execute;
    };
    auto first = run();
    MESSAGE("first run: symbols=", first.symbols, " skipped=", first.skipped);

    int good = audit_scalar_int(*db, "SELECT COUNT(*) FROM symbols WHERE name = 'AuditGood'");
    int blocked = audit_scalar_int(*db, "SELECT COUNT(*) FROM symbols WHERE name = 'AuditBlocked'");
    MESSAGE("rows after first run: AuditGood=", good, " AuditBlocked=", blocked);
    // good 只作诊断：整库失败就不该留下半截 Good（未来做对事务回滚时 Good 理应为 0），
    // 把 good==1 写成期望等于固化「允许部分提交」
    CHECK(blocked == 0);  // 前提：这条确实没写进去（触发器对两次导入都拒绝它）

    {
        auto session = db->session();
        auto snapshot = storage::ImportedFilesRepository(session).find_mtime(target.string());
        REQUIRE(snapshot.has_value());
        CHECK_FALSE(snapshot->has_value());  // 没写全的文件不能被记成已导入
    }

    // 撤销触发器后原样重导（源文件一个字节都不改）
    REQUIRE(db->execute("DROP TRIGGER local_audit_reject_blocked").has_value());
    auto second = run();
    MESSAGE("second run: symbols=", second.symbols, " skipped=", second.skipped);
    // 源文件一个字节没改，这次必须把两条都补齐 —— 半途而废不能把文件挡在门外
    CHECK(audit_scalar_int(*db, "SELECT COUNT(*) FROM symbols WHERE name = 'AuditBlocked'") == 1);
    CHECK(audit_scalar_int(*db, "SELECT COUNT(*) FROM symbols WHERE name = 'AuditGood'") == 1);
}

// ------------------------------------------------------------
// 6. 外部改过 Footprint 引用后重导，属性与实际关联必须一致
// 文件从 Pkg:A 改成 Pkg:B，mtime 前进两秒再导入；
// 初始关联是导入自动生成的（link_type='imported'），必须跟着引用走。
// ------------------------------------------------------------
TEST_CASE_FIXTURE(LibraryFixture, "LOCAL_AUDIT reimport follows an externally changed footprint reference")
{
    auto sym_dir = temp.path() / "sym_audit6";
    auto sym_file = sym_dir / "Relink.kicad_sym";
    write(sym_file, "(kicad_symbol_lib (version 20231120)\n"
                    "  (symbol \"AuditRelink\" (property \"Reference\" \"R\") "
                    "(property \"Footprint\" \"Pkg:A\"))\n)\n");
    auto pretty = temp.path() / "Pkg.pretty";
    write(pretty / "A.kicad_mod", "(footprint \"A\" (layer \"F.Cu\"))");
    write(pretty / "B.kicad_mod", "(footprint \"B\" (layer \"F.Cu\"))");

    auto run = [&]
    {
        services::ImportPipeline pipe(*db, nullptr, false, &matching_store);
        pipe | services::symbols_from{sym_dir.string(), ""} |
            services::footprints_from{pretty.string()};
        return pipe | services::execute;
    };
    run();

    std::string symbol_id;
    std::string fp_a;
    std::string fp_b;
    {
        auto session = db->session();
        auto sym = storage::SymbolRepository(session).find_by_name("AuditRelink");
        REQUIRE(sym.has_value());
        CHECK(sym->footprint() == "Pkg:A");
        symbol_id = sym->id();
        auto a = storage::FootprintRepository(session).find_by_name("A");
        REQUIRE(a.has_value());
        fp_a = a->id();
        auto b = storage::FootprintRepository(session).find_by_name("B");
        REQUIRE(b.has_value());
        fp_b = b->id();
    }
    REQUIRE(fp_a != fp_b);

    auto before = audit_symbol_links(*db, symbol_id);
    REQUIRE(before.size() == 1);
    CHECK(before[0].footprint_id == fp_a);
    CHECK(before[0].link_type == "imported");  // 前提：自动关联，而不是人工绑定

    // 外部把引用改成 Pkg:B，并让文件看起来变过
    auto old_time = fs::last_write_time(sym_file);
    write(sym_file, "(kicad_symbol_lib (version 20231120)\n"
                    "  (symbol \"AuditRelink\" (property \"Reference\" \"R\") "
                    "(property \"Footprint\" \"Pkg:B\"))\n)\n");
    fs::last_write_time(sym_file, old_time + std::chrono::seconds(2));

    auto second = run();
    MESSAGE("reimport: symbols=", second.symbols, " footprints=", second.footprints);

    {
        auto session = db->session();
        auto sym = storage::SymbolRepository(session).find_by_id(symbol_id);
        REQUIRE(sym.has_value());
        INFO("footprint_ref=", sym->footprint());
        CHECK(sym->footprint() == "Pkg:B");  // 属性跟着文件走
    }
    auto after = audit_symbol_links(*db, symbol_id);
    for (const auto& link : after)
        MESSAGE("link after reimport: ", link.footprint_id, " (", link.link_type, ")");
    REQUIRE(after.size() == 1);              // 旧关联必须被替换，不能新旧并存
    CHECK(after[0].footprint_id == fp_b);    // 实际关联也必须是 B
}

// ------------------------------------------------------------
// 7. prepared 状态的删除恢复不能覆盖外部重建的内容
// 日志格式沿用既有的 file_mutations 恢复用例；目标文件已被外部重建，
// 恢复时必须报冲突并保留外部内容、备份与未决日志，而不是拿旧备份盖回去。
// ------------------------------------------------------------
TEST_CASE_FIXTURE(LibraryFixture, "LOCAL_AUDIT prepared delete recovery keeps externally rebuilt content")
{
    io::SourceMutationService mutations(*db);
    auto target = temp.path() / "symbols" / "rebuilt.kicad_sym";
    auto backup = fs::path(target.string() + ".bak");

    // remove=true 的计划项没有 temp/new_digest —— 与 apply() 落盘的格式一致
    auto plan = [](const std::string& path)
    {
        nlohmann::json file;
        file["path"] = path;
        file["temp"] = path + ".tmp";
        file["backup"] = path + ".bak";
        file["existed"] = true;
        file["remove"] = true;
        file["old_digest"] = io::content_digest("original");
        file["new_digest"] = "";
        nlohmann::json root;
        root["operation"] = "test";
        root["files"] = nlohmann::json::array({file});
        return root.dump();
    };

    SUBCASE("file was rebuilt externally while the delete was pending")
    {
        write(target, "external rebuild");
        write(backup, "original");
        insert_mutation_log(*db, "m-audit-delete", "prepared", plan(target.string()));

        auto report = mutations.recover();
        for (const auto& message : report.messages)
            MESSAGE("recover: ", message);
        MESSAGE("recover: restored=", report.restored, " finalized=", report.finalized,
                " conflicts=", report.conflicts);
        CHECK(report.conflicts == 1);                    // 摘要对不上 → 报冲突
        CHECK(read(target) == "external rebuild");       // 外部重建的内容不被备份覆盖
        CHECK(fs::exists(backup));                       // 备份作为证据保留
        CHECK(read(backup) == "original");
        CHECK(count_rows(*db, "file_mutations") == 1);   // 未决变更的日志不能被悄悄清掉
    }

    SUBCASE("file is still missing — restore it from the backup")
    {
        write(backup, "original");
        insert_mutation_log(*db, "m-audit-delete", "prepared", plan(target.string()));
        REQUIRE_FALSE(fs::exists(target));

        auto report = mutations.recover();
        MESSAGE("recover: restored=", report.restored, " conflicts=", report.conflicts);
        CHECK(report.conflicts == 0);
        CHECK(report.restored == 1);                     // 该还原的仍然要还原
        CHECK(read(target) == "original");
        CHECK_FALSE(fs::exists(backup));
        CHECK(count_rows(*db, "file_mutations") == 0);
    }
}

// ------------------------------------------------------------
// 8. 标准 KiCad 引脚与 Reference 的解析
// 夹具是 KiCad 8 编辑器实际写出的结构：顶层 symbol + 单元 symbol，引脚形如
//   (pin input line (at ...) (length ...)
//     (name "IN+" (effects (font (size ...)))) (number "1" (effects (font (size ...)))))
// 正确行为：编号取自 (number ...)，名字取自 (name ...)，电气类型取自 pin 的
// 第二个位置，reference_prefix 来自 property Reference "U"。
// 当前实现把电气类型当成编号、(number ...) 整个丢掉，又用型号首字母覆盖 Reference，
// 所以这些断言现在会失败 —— 失败即审查产出，不改成迁就现状的期望。
// 只用夹具临时根里的文件，不碰插件缓存与用户元件库。
// ------------------------------------------------------------
TEST_CASE_FIXTURE(LibraryFixture, "LOCAL_AUDIT parses a standard KiCad pin and Reference")
{
    auto dir = temp.path() / "sym_audit8";
    auto path = dir / "LM358.kicad_sym";
    write(path, R"KICAD((kicad_symbol_lib
  (version 20231120)
  (generator "kicad_symbol_editor")
  (generator_version "8.0")
  (symbol "LM358"
    (pin_names (offset 0.127))
    (exclude_from_sim no)
    (in_bom yes)
    (on_board yes)
    (property "Reference" "U"
      (at -5.08 5.08 0)
      (effects (font (size 1.27 1.27)))
    )
    (property "Value" "LM358"
      (at 5.08 5.08 0)
      (effects (font (size 1.27 1.27)))
    )
    (property "Footprint" ""
      (at 0 0 0)
      (effects (font (size 1.27 1.27)) (hide yes))
    )
    (property "Datasheet" "https://www.ti.com/lit/ds/symlink/lm358.pdf"
      (at 0 0 0)
      (effects (font (size 1.27 1.27)) (hide yes))
    )
    (symbol "LM358_1_1"
      (pin input line
        (at -7.62 2.54 0)
        (length 2.54)
        (name "IN+" (effects (font (size 1.27 1.27))))
        (number "1" (effects (font (size 1.27 1.27))))
      )
      (pin output line
        (at 7.62 0 180)
        (length 2.54)
        (name "OUT" (effects (font (size 1.27 1.27))))
        (number "2" (effects (font (size 1.27 1.27))))
      )
    )
  )
)
)KICAD");

    auto parsed = parser::SymbolLibParser::parse(path);
    if (!parsed)
        MESSAGE("standard symbol parse failed: ", parsed.error().format_message());
    REQUIRE(parsed.has_value());
    REQUIRE(parsed->items.size() == 1);

    const core::Symbol& sym = parsed->items.front();
    INFO("name=", sym.name(), " reference_prefix=", sym.reference_prefix(),
         " pins=", sym.pin_count());
    CHECK(sym.name() == "LM358");
    CHECK(sym.reference_prefix() == "U");  // 由 property Reference 决定，不是型号首字母 "LM"
    CHECK(sym.pin_count() == 2);
    REQUIRE(sym.pins().size() == 2);
    CHECK(sym.pins()[0].number == "1");                // (number "1" ...)
    CHECK(sym.pins()[1].number == "2");
    CHECK(sym.pins()[0].name == "IN+");                // (name "IN+" ...)
    CHECK(sym.pins()[1].name == "OUT");
    CHECK(sym.pins()[0].electrical_type == "input");   // (pin input line ...)
    CHECK(sym.pins()[1].electrical_type == "output");
}


// ============================================================
// Phase 1 Acceptance: R7, R9, R12 — 打开、备份、热日志恢复、原子升级与历史外键补齐
// ============================================================
namespace
{
void phase1_check_db_healthy(storage::Database& db)
{
    auto session = db.session();
    sqlite3_stmt* stmt = nullptr;
    REQUIRE(sqlite3_prepare_v2(session.handle(), "PRAGMA integrity_check", -1, &stmt, nullptr) ==
            SQLITE_OK);
    REQUIRE(sqlite3_step(stmt) == SQLITE_ROW);
    const auto* ok = reinterpret_cast<const char*>(sqlite3_column_text(stmt, 0));
    CHECK(std::string(ok ? ok : "") == "ok");
    CHECK(sqlite3_step(stmt) == SQLITE_DONE);
    sqlite3_finalize(stmt);

    stmt = nullptr;
    REQUIRE(sqlite3_prepare_v2(session.handle(), "PRAGMA foreign_key_check", -1, &stmt, nullptr) ==
            SQLITE_OK);
    CHECK(sqlite3_step(stmt) == SQLITE_DONE);
    sqlite3_finalize(stmt);
}

int phase1_pragma_int(storage::Database& db, const char* pragma)
{
    auto session = db.session();
    sqlite3_stmt* stmt = nullptr;
    REQUIRE(sqlite3_prepare_v2(session.handle(), pragma, -1, &stmt, nullptr) == SQLITE_OK);
    REQUIRE(sqlite3_step(stmt) == SQLITE_ROW);
    const int val = sqlite3_column_int(stmt, 0);
    sqlite3_finalize(stmt);
    return val;
}

std::string phase1_pragma_text(storage::Database& db, const char* pragma)
{
    auto session = db.session();
    sqlite3_stmt* stmt = nullptr;
    REQUIRE(sqlite3_prepare_v2(session.handle(), pragma, -1, &stmt, nullptr) == SQLITE_OK);
    REQUIRE(sqlite3_step(stmt) == SQLITE_ROW);
    const auto* txt = reinterpret_cast<const char*>(sqlite3_column_text(stmt, 0));
    std::string val = txt ? txt : "";
    sqlite3_finalize(stmt);
    return val;
}

int phase1_count_bak_files(const fs::path& dir)
{
    int count = 0;
    for (const auto& entry : fs::directory_iterator(dir))
    {
        if (entry.path().extension() == ".bak")
            ++count;
    }
    return count;
}

void phase1_create_legacy_v4_db(const fs::path& db_path, const std::string& extra_sql)
{
    sqlite3* raw = nullptr;
    const std::string utf8 = storage::path_to_utf8(db_path);
    REQUIRE(sqlite3_open_v2(utf8.c_str(), &raw, SQLITE_OPEN_READWRITE | SQLITE_OPEN_CREATE,
                            nullptr) == SQLITE_OK);
    const char* ddl = R"SQL(
        PRAGMA journal_mode=DELETE;
        CREATE TABLE component_libraries (
            id TEXT PRIMARY KEY, name TEXT NOT NULL,
            symbol_path TEXT DEFAULT '', footprint_path TEXT DEFAULT '',
            model_3d_path TEXT DEFAULT '', enabled INTEGER DEFAULT 1,
            sort_order INTEGER DEFAULT 0, created_at TEXT DEFAULT (datetime('now'))
        );
        CREATE TABLE libraries (
            id TEXT PRIMARY KEY, name TEXT NOT NULL, file_path TEXT NOT NULL,
            component_library_id TEXT DEFAULT '',
            description TEXT DEFAULT '', created_at TEXT DEFAULT (datetime('now')),
            updated_at TEXT DEFAULT (datetime('now'))
        );
        CREATE TABLE symbols (
            id TEXT PRIMARY KEY, library_id TEXT NOT NULL REFERENCES libraries(id) ON DELETE CASCADE,
            name TEXT NOT NULL, lib_id TEXT NOT NULL, default_value TEXT DEFAULT '',
            footprint_ref TEXT DEFAULT '', datasheet TEXT DEFAULT '',
            description TEXT DEFAULT '', mpn TEXT DEFAULT '',
            reference_prefix TEXT DEFAULT 'U', is_power INTEGER DEFAULT 0,
            pin_count INTEGER DEFAULT 0, component_type TEXT DEFAULT 'Unknown',
            package_type TEXT DEFAULT 'Unknown', properties_json TEXT DEFAULT '{}',
            created_at TEXT DEFAULT (datetime('now')),
            UNIQUE(library_id, name)
        );
        CREATE TABLE footprints (
            id TEXT PRIMARY KEY, name TEXT NOT NULL, library_path TEXT DEFAULT '',
            description TEXT DEFAULT '', tags TEXT DEFAULT '',
            pad_count INTEGER DEFAULT 0, courtyard_w REAL DEFAULT 0,
            courtyard_h REAL DEFAULT 0, package_type TEXT DEFAULT 'Unknown',
            properties_json TEXT DEFAULT '{}', created_at TEXT DEFAULT (datetime('now'))
        );
        CREATE TABLE models_3d (
            id TEXT PRIMARY KEY, file_path TEXT NOT NULL UNIQUE,
            format TEXT DEFAULT 'step', description TEXT DEFAULT '',
            width REAL DEFAULT 0, height REAL DEFAULT 0, depth REAL DEFAULT 0,
            source TEXT DEFAULT 'unknown', created_at TEXT DEFAULT (datetime('now'))
        );
        CREATE TABLE symbol_footprint_links (
            id TEXT PRIMARY KEY,
            symbol_id TEXT NOT NULL REFERENCES symbols(id) ON DELETE CASCADE,
            footprint_id TEXT NOT NULL REFERENCES footprints(id) ON DELETE CASCADE,
            link_type TEXT DEFAULT 'explicit', confidence REAL DEFAULT 1.0,
            created_at TEXT DEFAULT (datetime('now')),
            UNIQUE(symbol_id, footprint_id)
        );
        CREATE TABLE footprint_model_links (
            id TEXT PRIMARY KEY,
            footprint_id TEXT NOT NULL REFERENCES footprints(id) ON DELETE CASCADE,
            model_id TEXT NOT NULL REFERENCES models_3d(id) ON DELETE CASCADE,
            link_type TEXT DEFAULT 'explicit',
            created_at TEXT DEFAULT (datetime('now')),
            UNIQUE(footprint_id, model_id)
        );
        CREATE TABLE schema_migrations (
            version INTEGER PRIMARY KEY, name TEXT NOT NULL,
            applied_at TEXT DEFAULT (datetime('now'))
        );
        INSERT INTO schema_migrations(version,name) VALUES(1,'001_initial.sql');
        INSERT INTO schema_migrations(version,name) VALUES(4,'004_component_libraries.sql');
    )SQL";
    char* err = nullptr;
    REQUIRE(sqlite3_exec(raw, ddl, nullptr, nullptr, &err) == SQLITE_OK);
    if (!extra_sql.empty())
    {
        if (sqlite3_exec(raw, extra_sql.c_str(), nullptr, nullptr, &err) != SQLITE_OK)
        {
            std::string msg = err ? err : "unknown";
            sqlite3_free(err);
            sqlite3_close(raw);
            FAIL("legacy extra_sql failed: " << msg);
        }
    }
    REQUIRE(sqlite3_close(raw) == SQLITE_OK);
}
}  // namespace

TEST_CASE("PHASE1 R7/R9/R12 open handles new, empty, Chinese UTF-8, parentless relative, memory, and FULL pragma")
{
    test_support::TempDirectory temp;

    SUBCASE("new, Chinese UTF-8 path, commit and reopen keep synchronous=FULL and zero spurious backups")
    {
        const fs::path cn_dir = temp.path() / storage::path_from_utf8("中文库目录");
        const fs::path db_path = cn_dir / storage::path_from_utf8("主库_测试.db");
        {
            auto opened = storage::Database::open(db_path, std::string(""));
            REQUIRE(opened.has_value());
            CHECK((*opened)->is_wal());
            CHECK(phase1_pragma_text(**opened, "PRAGMA journal_mode") == "wal");
            CHECK(phase1_pragma_int(**opened, "PRAGMA foreign_keys") == 1);
            CHECK(phase1_pragma_int(**opened, "PRAGMA main.synchronous") == 2);
            CHECK((*opened)->synchronous_mode() == 2);
            CHECK((*opened)->data_version() == 0);
            CHECK(phase1_count_bak_files(cn_dir) == 0);

            {
                auto session = (*opened)->session();
                core::LibraryMeta lib;
                lib.id = "cn-lib-1";
                lib.name = "中文库";
                REQUIRE(storage::LibraryRepository(session).insert(lib).has_value());
            }
            CHECK(phase1_pragma_int(**opened, "PRAGMA main.synchronous") == 2);
            CHECK((*opened)->data_version() == 1);
            phase1_check_db_healthy(**opened);
        }
        {
            auto reopened = storage::Database::open(db_path, std::string(""));
            REQUIRE(reopened.has_value());
            CHECK(phase1_pragma_int(**reopened, "PRAGMA main.synchronous") == 2);
            CHECK(phase1_pragma_int(**reopened, "PRAGMA foreign_keys") == 1);
            CHECK((*reopened)->data_version() == 1);
            CHECK(phase1_count_bak_files(cn_dir) == 0);
            phase1_check_db_healthy(**reopened);
        }
    }

    SUBCASE("empty 0-byte file initializes cleanly without creating backup")
    {
        const fs::path empty_db = temp.path() / "empty.db";
        {
            std::ofstream out(empty_db, std::ios::binary);
            REQUIRE(out.good());
        }
        REQUIRE(fs::file_size(empty_db) == 0);
        auto opened = storage::Database::open(empty_db, std::string(""));
        REQUIRE(opened.has_value());
        CHECK((*opened)->data_version() == 0);
        CHECK(phase1_pragma_int(**opened, "PRAGMA main.synchronous") == 2);
        CHECK(phase1_count_bak_files(temp.path()) == 0);
        phase1_check_db_healthy(**opened);
    }

    SUBCASE("parentless relative path and :memory: open cleanly")
    {
        struct RestoreCwd
        {
            fs::path prev = fs::current_path();
            ~RestoreCwd() { std::error_code ec; fs::current_path(prev, ec); }
        } guard;
        fs::current_path(temp.path());
        auto rel = storage::Database::open(fs::path("rel_only.db"), std::string(""));
        REQUIRE(rel.has_value());
        CHECK((*rel)->path().is_absolute());
        CHECK(phase1_pragma_int(**rel, "PRAGMA main.synchronous") == 2);
        phase1_check_db_healthy(**rel);

        auto mem = storage::Database::open(fs::path(":memory:"), std::string(""));
        REQUIRE(mem.has_value());
        CHECK((*mem)->is_memory());
        CHECK_FALSE((*mem)->is_wal());
        CHECK(phase1_pragma_int(**mem, "PRAGMA foreign_keys") == 1);
        CHECK((*mem)->data_version() == 0);
        phase1_check_db_healthy(**mem);
    }
}

TEST_CASE("PHASE1 R7/R9/R12 unknown non-WAL DB is rejected without modifying page 1 or creating WAL")
{
    test_support::TempDirectory temp;

    SUBCASE("unknown table DB is rejected untouched")
    {
        const fs::path alien = temp.path() / "alien.db";
        {
            sqlite3* raw = nullptr;
            REQUIRE(sqlite3_open_v2(storage::path_to_utf8(alien).c_str(), &raw,
                                    SQLITE_OPEN_READWRITE | SQLITE_OPEN_CREATE, nullptr) == SQLITE_OK);
            REQUIRE(sqlite3_exec(raw,
                                 "PRAGMA journal_mode=DELETE;"
                                 "CREATE TABLE foreign_records(id INTEGER PRIMARY KEY, payload TEXT);"
                                 "INSERT INTO foreign_records VALUES(1, 'keep-me');",
                                 nullptr, nullptr, nullptr) == SQLITE_OK);
            REQUIRE(sqlite3_close(raw) == SQLITE_OK);
        }

        const std::string before_bytes = read(alien);
        REQUIRE(before_bytes.size() >= 4096);

        auto rejected = storage::Database::open(alien, std::string(""));
        CHECK_FALSE(rejected.has_value());
        CHECK(read(alien) == before_bytes);  // 首页与整库字节一字未改
        CHECK_FALSE(fs::exists(fs::path(alien.string() + "-wal")));
        CHECK_FALSE(fs::exists(fs::path(alien.string() + "-shm")));
        CHECK(phase1_count_bak_files(temp.path()) == 0);
    }

    SUBCASE("view-only unknown non-WAL DB is not misclassified as empty and stays untouched")
    {
        const fs::path view_only = temp.path() / "view_only.db";
        {
            sqlite3* raw = nullptr;
            REQUIRE(sqlite3_open_v2(storage::path_to_utf8(view_only).c_str(), &raw,
                                    SQLITE_OPEN_READWRITE | SQLITE_OPEN_CREATE, nullptr) == SQLITE_OK);
            REQUIRE(sqlite3_exec(raw,
                                 "PRAGMA journal_mode=DELETE;"
                                 "CREATE VIEW foreign_view AS SELECT 1 AS x;",
                                 nullptr, nullptr, nullptr) == SQLITE_OK);
            REQUIRE(sqlite3_close(raw) == SQLITE_OK);
        }

        const std::string before_bytes = read(view_only);
        REQUIRE(before_bytes.size() >= 4096);

        auto rejected = storage::Database::open(view_only, std::string(""));
        CHECK_FALSE(rejected.has_value());
        CHECK(read(view_only) == before_bytes);
        CHECK_FALSE(fs::exists(fs::path(view_only.string() + "-wal")));
        CHECK_FALSE(fs::exists(fs::path(view_only.string() + "-shm")));
        CHECK(phase1_count_bak_files(temp.path()) == 0);
    }

    SUBCASE("P0 #1 view named sqliteX is not misclassified as internal or empty and stays untouched")
    {
        const fs::path sqlite_x = temp.path() / "sqliteX_view.db";
        {
            sqlite3* raw = nullptr;
            REQUIRE(sqlite3_open_v2(storage::path_to_utf8(sqlite_x).c_str(), &raw,
                                    SQLITE_OPEN_READWRITE | SQLITE_OPEN_CREATE, nullptr) == SQLITE_OK);
            REQUIRE(sqlite3_exec(raw,
                                 "PRAGMA journal_mode=DELETE;"
                                 "CREATE VIEW sqliteX AS SELECT 1;",
                                 nullptr, nullptr, nullptr) == SQLITE_OK);
            REQUIRE(sqlite3_close(raw) == SQLITE_OK);
        }

        const std::string before_bytes = read(sqlite_x);
        REQUIRE(before_bytes.size() >= 4096);

        auto rejected = storage::Database::open(sqlite_x, std::string(""));
        CHECK_FALSE(rejected.has_value());
        CHECK(read(sqlite_x) == before_bytes);
        CHECK_FALSE(fs::exists(fs::path(sqlite_x.string() + "-wal")));
        CHECK_FALSE(fs::exists(fs::path(sqlite_x.string() + "-shm")));
        CHECK(phase1_count_bak_files(temp.path()) == 0);
    }
}

TEST_CASE("PHASE1 R7/R9/R12 independent process interrupted non-WAL write recovers known DB and rejects unknown DB")
{
    // 禁止静默跳过：环境缺 Python 时显式失败以防止假绿
    REQUIRE(audit_python_available());
    test_support::TempDirectory temp;

    auto spawn_hot_journal = [&](const fs::path& db_path, const std::string& update_sql) -> bool
    {
        const fs::path script = temp.path() / "make_hot_journal.py";
        write(script,
              "import os, sqlite3, sys\n"
              "conn = sqlite3.connect(sys.argv[1], isolation_level=None)\n"
              "conn.execute('PRAGMA journal_mode=DELETE')\n"
              "conn.execute('PRAGMA synchronous=FULL')\n"
              "conn.execute('PRAGMA cache_size=1')\n"
              "conn.execute('BEGIN EXCLUSIVE')\n"
              "conn.execute(sys.argv[2], ('uncommitted-crash-' + 'X' * 65536,))\n"
              "os._exit(42)\n");
        std::string cmd = "python -B \"" + storage::path_to_utf8(script) + "\" \"" +
                          storage::path_to_utf8(db_path) + "\" \"" + update_sql + "\"";
        const int rc = std::system(cmd.c_str());
        (void) rc;
        return fs::exists(fs::path(db_path.string() + "-journal"));
    };

    SUBCASE("known legacy KiForge DB recovers old committed value via native rollback and upgrades")
    {
        const fs::path known = temp.path() / "known_hot.db";
        phase1_create_legacy_v4_db(
            known,
            "INSERT INTO component_libraries(id,name) VALUES('pkg1','Pkg1');"
            "INSERT INTO libraries(id,name,file_path,component_library_id) VALUES('lib1','Lib1','','pkg1');"
            "INSERT INTO symbols(id,library_id,name,lib_id,description) "
            "VALUES('sym1','lib1','R1','Lib1:R1','committed-old');");

        REQUIRE(spawn_hot_journal(
            known,
            "UPDATE symbols SET description=? WHERE id='sym1'"));

        // 确认独立只读预检确实遇到 SQLITE_READONLY_ROLLBACK (776)
        {
            sqlite3* ro = nullptr;
            REQUIRE(sqlite3_open_v2(storage::path_to_utf8(known).c_str(), &ro, SQLITE_OPEN_READONLY,
                                    nullptr) == SQLITE_OK);
            sqlite3_stmt* st = nullptr;
            const int prep = sqlite3_prepare_v2(ro, "SELECT name FROM sqlite_master", -1, &st, nullptr);
            const int ext = sqlite3_extended_errcode(ro);
            sqlite3_finalize(st);
            sqlite3_close(ro);
            CHECK(prep != SQLITE_OK);
            CHECK(ext == SQLITE_READONLY_ROLLBACK);
        }

        auto opened = storage::Database::open(known, std::string(""));
        REQUIRE(opened.has_value());
        {
            auto session = (*opened)->session();
            auto sym = storage::SymbolRepository(session).find_by_id("sym1");
            REQUIRE(sym.has_value());
            CHECK(sym->description() == "committed-old");
        }
        phase1_check_db_healthy(**opened);
    }

    SUBCASE("unknown DB with hot journal is rejected without modifying DB or journal")
    {
        const fs::path unknown = temp.path() / "unknown_hot.db";
        {
            sqlite3* raw = nullptr;
            REQUIRE(sqlite3_open_v2(storage::path_to_utf8(unknown).c_str(), &raw,
                                    SQLITE_OPEN_READWRITE | SQLITE_OPEN_CREATE, nullptr) == SQLITE_OK);
            REQUIRE(sqlite3_exec(raw,
                                 "PRAGMA journal_mode=DELETE;"
                                 "CREATE TABLE unrelated_items(id INTEGER PRIMARY KEY, val TEXT);"
                                 "INSERT INTO unrelated_items VALUES(1, 'v1');",
                                 nullptr, nullptr, nullptr) == SQLITE_OK);
            REQUIRE(sqlite3_close(raw) == SQLITE_OK);
        }
        REQUIRE(spawn_hot_journal(unknown, "UPDATE unrelated_items SET val=? WHERE id=1"));
        {
            sqlite3* ro = nullptr;
            REQUIRE(sqlite3_open_v2(storage::path_to_utf8(unknown).c_str(), &ro, SQLITE_OPEN_READONLY,
                                    nullptr) == SQLITE_OK);
            sqlite3_stmt* st = nullptr;
            const int prep = sqlite3_prepare_v2(ro, "SELECT name FROM sqlite_master", -1, &st, nullptr);
            const int ext = sqlite3_extended_errcode(ro);
            sqlite3_finalize(st);
            sqlite3_close(ro);
            CHECK(prep != SQLITE_OK);
            CHECK(ext == SQLITE_READONLY_ROLLBACK);
        }
        const fs::path journal = fs::path(unknown.string() + "-journal");
        const std::string db_before = read(unknown);
        const std::string j_before = read(journal);

        auto rejected = storage::Database::open(unknown, std::string(""));
        CHECK_FALSE(rejected.has_value());
        CHECK(read(unknown) == db_before);
        CHECK(read(journal) == j_before);
        CHECK_FALSE(fs::exists(fs::path(unknown.string() + "-wal")));
        CHECK_FALSE(fs::exists(fs::path(unknown.string() + "-shm")));
    }

    SUBCASE("spoofed schema_migrations(001_initial.sql) hot-journal DB is rejected without touching DB or journal")
    {
        const fs::path spoofed = temp.path() / "spoofed_migrations_hot.db";
        {
            sqlite3* raw = nullptr;
            REQUIRE(sqlite3_open_v2(storage::path_to_utf8(spoofed).c_str(), &raw,
                                    SQLITE_OPEN_READWRITE | SQLITE_OPEN_CREATE, nullptr) == SQLITE_OK);
            REQUIRE(sqlite3_exec(raw,
                                 "PRAGMA journal_mode=DELETE;"
                                 "CREATE TABLE schema_migrations(version INTEGER PRIMARY KEY, name TEXT NOT NULL);"
                                 "INSERT INTO schema_migrations VALUES(1, '001_initial.sql');"
                                 "CREATE TABLE alien_payload(id INTEGER PRIMARY KEY, body TEXT);"
                                 "INSERT INTO alien_payload VALUES(1, 'orig');",
                                 nullptr, nullptr, nullptr) == SQLITE_OK);
            REQUIRE(sqlite3_close(raw) == SQLITE_OK);
        }
        REQUIRE(spawn_hot_journal(spoofed, "UPDATE alien_payload SET body=? WHERE id=1"));
        {
            sqlite3* ro = nullptr;
            REQUIRE(sqlite3_open_v2(storage::path_to_utf8(spoofed).c_str(), &ro, SQLITE_OPEN_READONLY,
                                    nullptr) == SQLITE_OK);
            sqlite3_stmt* st = nullptr;
            const int prep = sqlite3_prepare_v2(ro, "SELECT name FROM sqlite_master", -1, &st, nullptr);
            const int ext = sqlite3_extended_errcode(ro);
            sqlite3_finalize(st);
            sqlite3_close(ro);
            CHECK(prep != SQLITE_OK);
            CHECK(ext == SQLITE_READONLY_ROLLBACK);
        }
        const fs::path journal = fs::path(spoofed.string() + "-journal");
        const std::string db_before = read(spoofed);
        const std::string j_before = read(journal);

        auto rejected = storage::Database::open(spoofed, std::string(""));
        CHECK_FALSE(rejected.has_value());
        CHECK(read(spoofed) == db_before);
        CHECK(read(journal) == j_before);
        CHECK_FALSE(fs::exists(fs::path(spoofed.string() + "-wal")));
        CHECK_FALSE(fs::exists(fs::path(spoofed.string() + "-shm")));
    }
}

TEST_CASE("PHASE1 R7/R9/R12 backup exits within deadline when target or source is locked and succeeds after unlock")
{
    test_support::TempDirectory temp;
    auto opened = storage::Database::open(temp.path() / "src.db", std::string(""));
    REQUIRE(opened.has_value());
    {
        auto session = (*opened)->session();
        core::LibraryMeta lib;
        lib.id = "bak-lib";
        lib.name = "BakLib";
        REQUIRE(storage::LibraryRepository(session).insert(lib).has_value());
    }

    const fs::path dest = temp.path() / "locked_backup.db";
    sqlite3* locker = nullptr;
    REQUIRE(sqlite3_open_v2(storage::path_to_utf8(dest).c_str(), &locker,
                            SQLITE_OPEN_READWRITE | SQLITE_OPEN_CREATE, nullptr) == SQLITE_OK);
    REQUIRE(sqlite3_exec(locker, "CREATE TABLE hold(x); BEGIN EXCLUSIVE; INSERT INTO hold VALUES(1);",
                         nullptr, nullptr, nullptr) == SQLITE_OK);

    const auto t0 = std::chrono::steady_clock::now();
    auto failed = (*opened)->backup_to(dest, std::chrono::milliseconds(200));
    const auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::steady_clock::now() - t0);
    CHECK_FALSE(failed.has_value());
    CHECK(elapsed.count() < 2500);

    REQUIRE(sqlite3_exec(locker, "ROLLBACK;", nullptr, nullptr, nullptr) == SQLITE_OK);
    REQUIRE(sqlite3_close(locker) == SQLITE_OK);

    // 源库锁被另一线程长期占用时，backup_to 同样在总截止时间内有界退出（不无限阻塞在互斥锁上）
    {
        std::mutex hold_mtx;
        std::condition_variable hold_cv;
        bool holding = false;
        bool release = false;
        std::thread holder([&]
        {
            auto s = (*opened)->session();
            {
                std::lock_guard lk(hold_mtx);
                holding = true;
            }
            hold_cv.notify_all();
            std::unique_lock lk(hold_mtx);
            hold_cv.wait_for(lk, std::chrono::seconds(5), [&] { return release; });
        });
        {
            std::unique_lock lk(hold_mtx);
            REQUIRE(hold_cv.wait_for(lk, std::chrono::seconds(5), [&] { return holding; }));
        }
        const fs::path src_locked_dest = temp.path() / "src_locked_backup.db";
        const auto s0 = std::chrono::steady_clock::now();
        auto src_timed_out = (*opened)->backup_to(src_locked_dest, std::chrono::milliseconds(150));
        const auto src_elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::steady_clock::now() - s0);
        CHECK_FALSE(src_timed_out.has_value());
        CHECK(src_elapsed.count() < 1500);
        CHECK_FALSE(fs::exists(src_locked_dest));
        {
            std::lock_guard lk(hold_mtx);
            release = true;
        }
        hold_cv.notify_all();
        holder.join();
    }

    // 取消标志同样能及时退出
    std::atomic<bool> cancelled{true};
    CHECK_FALSE((*opened)->backup_to(temp.path() / "cancelled.db", std::chrono::seconds(5),
                                     &cancelled).has_value());
    CHECK_FALSE(fs::exists(temp.path() / "cancelled.db"));

    // 解锁后备份成功且可独立重开验证
    auto ok = (*opened)->backup_to(dest, std::chrono::seconds(5));
    REQUIRE(ok.has_value());
    auto reopened = storage::Database::open(dest, std::string(""));
    REQUIRE(reopened.has_value());
    phase1_check_db_healthy(**reopened);
    CHECK(audit_scalar_int(**reopened, "SELECT COUNT(*) FROM libraries WHERE id='bak-lib'") == 1);
}

TEST_CASE("PHASE3 v6-to-v7 upgrade preserves business revision, rejects missing registrations, rolls back revision overflow and keeps custom indexes")
{
    test_support::TempDirectory temp;
    const fs::path path = temp.path() / "v6-upgrade.db";
    const fs::path share = temp.path() / "kicad-share";
    fs::create_directories(share / "symbols");

    {
        auto opened = storage::Database::open(path, std::string(""));
        REQUIRE(opened.has_value());
        auto session = (*opened)->session();
        REQUIRE(sqlite3_exec(session.handle(),
                             "DELETE FROM schema_migrations WHERE version=7;"
                             "UPDATE kforge_data_revision SET revision=5 WHERE id=1;"
                             "CREATE INDEX idx_models_3d_path ON models_3d(file_path);",
                             nullptr, nullptr, nullptr) == SQLITE_OK);
    }

    auto alter_fixture = [&](const char* sql)
    {
        sqlite3* raw = nullptr;
        REQUIRE(sqlite3_open_v2(storage::path_to_utf8(path).c_str(), &raw, SQLITE_OPEN_READWRITE,
                                nullptr) == SQLITE_OK);
        const int rc = sqlite3_exec(raw, sql, nullptr, nullptr, nullptr);
        REQUIRE(sqlite3_close(raw) == SQLITE_OK);
        REQUIRE(rc == SQLITE_OK);
    };

    SUBCASE("default library change during v6-to-v7 upgrade advances revision exactly once")
    {
        for (int attempt = 0; attempt < 2; ++attempt)
        {
            auto db = storage::Database::open(path, storage::path_to_utf8(share));
            REQUIRE(db.has_value());
            CHECK((*db)->schema_version() == 7);
            CHECK((*db)->data_version() == 6);
            CHECK(audit_scalar_int(**db, "SELECT revision FROM kforge_data_revision") == 6);
            CHECK(audit_scalar_int(**db, "SELECT COUNT(*) FROM component_libraries "
                                         "WHERE id='default' AND locked=1 AND protected=1 "
                                         "AND symbol_path LIKE '%/symbols'") == 1);
            CHECK(audit_scalar_int(**db, "SELECT COUNT(*) FROM pragma_index_list('models_3d') "
                                         "WHERE name='idx_models_3d_path'") == 0);
            phase1_check_db_healthy(**db);
        }
        CHECK(phase1_count_bak_files(temp.path()) == 1);
    }

    SUBCASE("missing historical migration registration is rejected before taking backup")
    {
        alter_fixture("DELETE FROM schema_migrations WHERE version=2");
        CHECK_FALSE(storage::Database::open(path, std::string("")).has_value());
        CHECK(phase1_count_bak_files(temp.path()) == 0);
    }

    SUBCASE("revision overflow rolls back index drop, default library edit and v7 registration")
    {
        alter_fixture("UPDATE kforge_data_revision SET revision=9223372036854775807");
        CHECK_FALSE(storage::Database::open(path, storage::path_to_utf8(share)).has_value());
        sqlite3* raw = nullptr;
        REQUIRE(sqlite3_open_v2(storage::path_to_utf8(path).c_str(), &raw, SQLITE_OPEN_READONLY,
                                nullptr) == SQLITE_OK);
        sqlite3_stmt* st = nullptr;
        REQUIRE(sqlite3_prepare_v2(
                    raw, "SELECT (SELECT MAX(version) FROM schema_migrations),"
                         "(SELECT COUNT(*) FROM sqlite_master WHERE name='idx_models_3d_path'),"
                         "(SELECT COUNT(*) FROM component_libraries WHERE id='default' "
                         "AND symbol_path='' AND protected=0 AND locked=0)",
                    -1, &st, nullptr) == SQLITE_OK);
        REQUIRE(sqlite3_step(st) == SQLITE_ROW);
        CHECK(sqlite3_column_int(st, 0) == 6);
        CHECK(sqlite3_column_int(st, 1) == 1);
        CHECK(sqlite3_column_int(st, 2) == 1);
        CHECK(sqlite3_step(st) == SQLITE_DONE);
        sqlite3_finalize(st);
        REQUIRE(sqlite3_close(raw) == SQLITE_OK);
        CHECK(phase1_count_bak_files(temp.path()) == 1);
    }

    SUBCASE("custom user indexes reusing legacy names are preserved across upgrade and reopen")
    {
        alter_fixture("CREATE UNIQUE INDEX idx_symbols_name ON symbols(name);"
                      "CREATE INDEX idx_symbols_library ON symbols(library_id DESC);"
                      "CREATE INDEX idx_sfl_symbol ON symbol_footprint_links(symbol_id) "
                      "WHERE link_type='manual';"
                      "CREATE INDEX idx_fml_footprint ON footprints(name COLLATE NOCASE);");
        for (int attempt = 0; attempt < 2; ++attempt)
        {
            auto db = storage::Database::open(path, std::string(""));
            REQUIRE(db.has_value());
            CHECK((*db)->schema_version() == 7);
            CHECK((*db)->data_version() == 5);
            CHECK(audit_scalar_int(**db, "SELECT COUNT(*) FROM sqlite_master WHERE type='index' "
                                         "AND name IN ('idx_symbols_name','idx_symbols_library',"
                                         "'idx_sfl_symbol','idx_fml_footprint')") == 4);
            CHECK(audit_scalar_int(**db, "SELECT COUNT(*) FROM pragma_index_list('symbols') "
                                         "WHERE name='idx_symbols_name' AND \"unique\"=1") == 1);
            CHECK(audit_scalar_int(**db, "SELECT COUNT(*) FROM pragma_index_list('models_3d') "
                                         "WHERE name='idx_models_3d_path'") == 0);
            phase1_check_db_healthy(**db);
        }
    }
}

TEST_CASE("PHASE1 R7/R9/R12 legacy upgrade repairs FKs, converts empty owner to NULL, rejects dangling refs and fake upgrades")
{
    test_support::TempDirectory temp;
    const fs::path sym_unique = temp.path() / storage::path_from_utf8("中文符号库") / "Unique.kicad_sym";
    const fs::path sym_dup = temp.path() / storage::path_from_utf8("中文符号库") / "Dup.kicad_sym";
    write(sym_unique, source);
    write(sym_dup, source);

    SUBCASE("clean legacy v4 DB upgrades atomically, preserves UUIDs/children, repairs SET DEFAULT NULL, writes single backup")
    {
        const fs::path legacy = temp.path() / "legacy_ok.db";
        phase1_create_legacy_v4_db(
            legacy,
            "INSERT INTO component_libraries(id,name) VALUES('pkg-keep','UserPkg');"
            "INSERT INTO libraries(id,name,file_path,component_library_id) VALUES('lib-owned','Owned','" +
                storage::path_to_utf8(sym_unique) + "','pkg-keep');"
            "INSERT INTO libraries(id,name,file_path,component_library_id) VALUES('lib-empty','EmptyOwner','" +
                storage::path_to_utf8(sym_dup) + "','');"
            "INSERT INTO libraries(id,name,file_path,component_library_id) VALUES('lib-dup2','Dup2','" +
                storage::path_to_utf8(sym_dup) + "','');"
            "INSERT INTO symbols(id,library_id,name,lib_id) VALUES('sym-keep','lib-owned','R1','Owned:R1');");

        auto upgraded = storage::Database::open(legacy, std::string(""));
        REQUIRE(upgraded.has_value());
        CHECK((*upgraded)->schema_version() == storage::Database::kLatestSchemaVersion);
        CHECK((*upgraded)->data_version() == 0);
        CHECK(phase1_pragma_int(**upgraded, "PRAGMA main.synchronous") == 2);
        CHECK(phase1_count_bak_files(temp.path()) == 1);  // A03 与 v6 共用一次升级前备份
        CHECK(fs::exists(fs::path(legacy.string() + ".source-key-report.txt")));
        phase1_check_db_healthy(**upgraded);

        // UUID 与子表完全保留，空串 owner 转 NULL
        CHECK(audit_scalar_int(**upgraded, "SELECT COUNT(*) FROM symbols WHERE id='sym-keep' AND library_id='lib-owned'") == 1);
        CHECK(audit_scalar_int(**upgraded, "SELECT COUNT(*) FROM libraries WHERE id='lib-empty' AND component_library_id IS NULL") == 1);
        CHECK(audit_scalar_int(**upgraded, "SELECT COUNT(*) FROM libraries WHERE id='lib-owned' AND source_key IS NOT NULL") == 1);
        CHECK(audit_scalar_int(**upgraded, "SELECT COUNT(*) FROM libraries WHERE id IN ('lib-empty','lib-dup2') AND source_key IS NULL") == 2);

        // 对照新旧库的外键约束与默认 NULL（component_library_id -> component_libraries(id) ON DELETE SET DEFAULT）
        {
            auto fresh = storage::Database::open(fs::path(":memory:"), std::string(""));
            REQUIRE(fresh.has_value());
            auto inspect_lib_fk = [](storage::Database& d) -> std::tuple<std::string, std::string, std::string, std::string>
            {
                auto s = d.session();
                sqlite3_stmt* st = nullptr;
                REQUIRE(sqlite3_prepare_v2(s.handle(), "PRAGMA foreign_key_list(libraries)", -1, &st, nullptr) == SQLITE_OK);
                std::tuple<std::string, std::string, std::string, std::string> fk;
                if (sqlite3_step(st) == SQLITE_ROW)
                {
                    auto col = [&](int idx) -> std::string
                    {
                        const auto* p = reinterpret_cast<const char*>(sqlite3_column_text(st, idx));
                        return p ? p : "";
                    };
                    fk = {col(2), col(3), col(4), col(6)};
                }
                sqlite3_finalize(st);
                return fk;
            };
            auto fk_fresh = inspect_lib_fk(**fresh);
            auto fk_upgraded = inspect_lib_fk(**upgraded);
            CHECK(fk_upgraded == fk_fresh);
            CHECK(std::get<0>(fk_upgraded) == "component_libraries");
            CHECK(std::get<1>(fk_upgraded) == "component_library_id");
            CHECK(std::get<2>(fk_upgraded) == "id");
            CHECK(std::get<3>(fk_upgraded) == "SET DEFAULT");
        }

        // 删除父记录 component_libraries 后，子记录 component_library_id 置 NULL，不产生空串孤儿
        REQUIRE((*upgraded)->execute("DELETE FROM component_libraries WHERE id='pkg-keep'").has_value());
        CHECK(audit_scalar_int(**upgraded, "SELECT COUNT(*) FROM libraries WHERE id='lib-owned' AND component_library_id IS NULL") == 1);
        phase1_check_db_healthy(**upgraded);
    }

    SUBCASE("injected registration failure aborts upgrade atomically without fake upgrade")
    {
        const fs::path reg_fail = temp.path() / "legacy_reg_fail.db";
        phase1_create_legacy_v4_db(
            reg_fail,
            "INSERT INTO component_libraries(id,name) VALUES('pkg-1','Pkg1');"
            "INSERT INTO libraries(id,name,file_path,component_library_id) VALUES('lib-1','Lib1','','pkg-1');"
            "CREATE TRIGGER block_v6_reg BEFORE INSERT ON schema_migrations "
            "WHEN NEW.version = 6 BEGIN SELECT RAISE(ABORT, 'injected reg fail'); END;");

        auto failed = storage::Database::open(reg_fail, std::string(""));
        CHECK_FALSE(failed.has_value());
        CHECK(phase1_count_bak_files(temp.path()) == 1);

        sqlite3* check = nullptr;
        REQUIRE(sqlite3_open_v2(storage::path_to_utf8(reg_fail).c_str(), &check, SQLITE_OPEN_READONLY,
                                nullptr) == SQLITE_OK);
        sqlite3_stmt* st = nullptr;
        REQUIRE(sqlite3_prepare_v2(check, "SELECT MAX(version) FROM schema_migrations", -1, &st,
                                   nullptr) == SQLITE_OK);
        REQUIRE(sqlite3_step(st) == SQLITE_ROW);
        CHECK(sqlite3_column_int(st, 0) == 4);
        sqlite3_finalize(st);
        sqlite3_close(check);
    }

    SUBCASE("falsely registered v6 DB lacking required columns or FK is rejected without silent skip")
    {
        const fs::path fake_v6 = temp.path() / "fake_v6.db";
        phase1_create_legacy_v4_db(
            fake_v6,
            "INSERT INTO schema_migrations(version,name) VALUES(6,'006_data_revision_and_fk.sql');");
        CHECK_FALSE(storage::Database::open(fake_v6, std::string("")).has_value());
    }

    SUBCASE("unexplained dangling component_library_id aborts upgrade without fake upgrade")
    {
        const fs::path bad = temp.path() / "legacy_dangling.db";
        phase1_create_legacy_v4_db(
            bad,
            "INSERT INTO libraries(id,name,file_path,component_library_id) "
            "VALUES('lib-orphan','Orphan','','nonexistent-pkg');");

        auto failed = storage::Database::open(bad, std::string(""));
        CHECK_FALSE(failed.has_value());
        CHECK(phase1_count_bak_files(temp.path()) == 1);  // 原库备份留证

        // 确认未假登记 v6
        sqlite3* check = nullptr;
        REQUIRE(sqlite3_open_v2(storage::path_to_utf8(bad).c_str(), &check, SQLITE_OPEN_READONLY,
                                nullptr) == SQLITE_OK);
        sqlite3_stmt* st = nullptr;
        REQUIRE(sqlite3_prepare_v2(check, "SELECT COUNT(*) FROM schema_migrations WHERE version=6",
                                   -1, &st, nullptr) == SQLITE_OK);
        REQUIRE(sqlite3_step(st) == SQLITE_ROW);
        CHECK(sqlite3_column_int(st, 0) == 0);
        sqlite3_finalize(st);
        sqlite3_close(check);
    }

    SUBCASE("registered v6 DB with missing/corrupt kforge_data_revision or missing column fails open")
    {
        const fs::path corrupt = temp.path() / "corrupt_v6.db";
        {
            auto opened = storage::Database::open(corrupt, std::string(""));
            REQUIRE(opened.has_value());
            auto session = (*opened)->session();
            REQUIRE(sqlite3_exec(session.handle(), "DELETE FROM kforge_data_revision", nullptr,
                                 nullptr, nullptr) == SQLITE_OK);
        }
        CHECK_FALSE(storage::Database::open(corrupt, std::string("")).has_value());
    }

    SUBCASE("A03 backfill propagates SQL failure both directly and across full Database::open upgrade")
    {
        auto mem = storage::Database::open(fs::path(":memory:"), std::string(""));
        REQUIRE(mem.has_value());
        auto session = (*mem)->session();
        REQUIRE(sqlite3_exec(session.handle(),
                             ("INSERT INTO libraries(id,name,file_path,component_library_id,source_key) "
                              "VALUES('bf-1','Unique','" + storage::path_to_utf8(sym_unique) + "',NULL,NULL);"
                              "CREATE TRIGGER block_bf_update BEFORE UPDATE OF source_key ON libraries "
                              "BEGIN SELECT RAISE(ABORT, 'injected backfill sql error'); END;").c_str(),
                             nullptr, nullptr, nullptr) == SQLITE_OK);
        auto res = storage::backfill_source_keys(session.handle());
        CHECK_FALSE(res.has_value());

        // 经完整 Database::open 迁移入口：A03 回填中途触发 SQL 失败必须整笔原子回滚且保留备份
        const fs::path mid_fail = temp.path() / "legacy_mid_a03_fail.db";
        phase1_create_legacy_v4_db(
            mid_fail,
            "INSERT INTO component_libraries(id,name) VALUES('pkg-mid','PkgMid');"
            "INSERT INTO libraries(id,name,file_path,component_library_id) VALUES('lib-mid','Mid','" +
                storage::path_to_utf8(sym_unique) + "','pkg-mid');"
            "CREATE TRIGGER block_a03_mid BEFORE UPDATE ON libraries "
            "WHEN NEW.source_key IS NOT NULL BEGIN SELECT RAISE(ABORT, 'mid-migration a03 fail'); END;");
        auto failed = storage::Database::open(mid_fail, std::string(""));
        CHECK_FALSE(failed.has_value());
        CHECK(phase1_count_bak_files(temp.path()) >= 1);

        sqlite3* check = nullptr;
        REQUIRE(sqlite3_open_v2(storage::path_to_utf8(mid_fail).c_str(), &check, SQLITE_OPEN_READONLY,
                                nullptr) == SQLITE_OK);
        sqlite3_stmt* st = nullptr;
        REQUIRE(sqlite3_prepare_v2(check, "SELECT MAX(version) FROM schema_migrations", -1, &st,
                                   nullptr) == SQLITE_OK);
        REQUIRE(sqlite3_step(st) == SQLITE_ROW);
        CHECK(sqlite3_column_int(st, 0) == 4);  // 整笔升级已原子回滚，未假升 v6
        sqlite3_finalize(st);
        sqlite3_close(check);
    }

    SUBCASE("P1 #2 table rebuild preserves extra indexes/triggers (including sqliteX*), rejects tampered WHERE predicate, extra columns, and RAISE(IGNORE) migration registration")
    {
        // 1. 表重建保留自定义索引与触发器（包含易被 LIKE 'sqlite_%' 误过滤的 sqliteX 前缀对象）
        const fs::path custom_obj_db = temp.path() / "legacy_extra_objs.db";
        phase1_create_legacy_v4_db(
            custom_obj_db,
            "INSERT INTO component_libraries(id,name) VALUES('pkg-x','PkgX');"
            "INSERT INTO libraries(id,name,file_path,component_library_id) VALUES('lib-x','LibX','','pkg-x');"
            "CREATE INDEX idx_custom_lib_name ON libraries(name);"
            "CREATE INDEX sqliteX_lib_idx ON libraries(file_path);"
            "CREATE TABLE custom_lib_audit(lib_id TEXT);"
            "CREATE TRIGGER trg_custom_lib_audit AFTER INSERT ON libraries "
            "BEGIN INSERT INTO custom_lib_audit(lib_id) VALUES(NEW.id); END;"
            "CREATE TRIGGER sqliteX_lib_trg AFTER INSERT ON libraries "
            "BEGIN INSERT INTO custom_lib_audit(lib_id) VALUES('sx:' || NEW.id); END;");
        auto upgraded = storage::Database::open(custom_obj_db, std::string(""));
        REQUIRE(upgraded.has_value());
        CHECK(audit_scalar_int(**upgraded,
                               "SELECT COUNT(*) FROM sqlite_master WHERE type='index' AND name='idx_custom_lib_name'") == 1);
        CHECK(audit_scalar_int(**upgraded,
                               "SELECT COUNT(*) FROM sqlite_master WHERE type='index' AND name='sqliteX_lib_idx'") == 1);
        CHECK(audit_scalar_int(**upgraded,
                               "SELECT COUNT(*) FROM sqlite_master WHERE type='trigger' AND name='trg_custom_lib_audit'") == 1);
        CHECK(audit_scalar_int(**upgraded,
                               "SELECT COUNT(*) FROM sqlite_master WHERE type='trigger' AND name='sqliteX_lib_trg'") == 1);
        REQUIRE((*upgraded)->execute("INSERT INTO libraries(id,name,file_path) VALUES('lib-x2','LibX2','')").has_value());
        CHECK(audit_scalar_int(**upgraded, "SELECT COUNT(*) FROM custom_lib_audit WHERE lib_id='lib-x2'") == 1);
        CHECK(audit_scalar_int(**upgraded, "SELECT COUNT(*) FROM custom_lib_audit WHERE lib_id='sx:lib-x2'") == 1);
        phase1_check_db_healthy(**upgraded);

        // 2. 同名但定义错误的索引（非 UNIQUE / 非 partial）在重开校验时必须被拒绝
        const fs::path bad_idx_db = temp.path() / "bad_index_def.db";
        {
            auto opened = storage::Database::open(bad_idx_db, std::string(""));
            REQUIRE(opened.has_value());
            auto s = (*opened)->session();
            REQUIRE(sqlite3_exec(s.handle(),
                                 "DROP INDEX uq_libraries_source_key;"
                                 "CREATE INDEX uq_libraries_source_key ON libraries(name);",
                                 nullptr, nullptr, nullptr) == SQLITE_OK);
        }
        CHECK_FALSE(storage::Database::open(bad_idx_db, std::string("")).has_value());

        // 2b. P1 #1：WHERE 谓词被弱化为 `WHERE source_key IS NOT NULL AND 0` 时重开必须明确拒绝
        const fs::path weakened_idx_db = temp.path() / "weakened_where_idx.db";
        {
            auto opened = storage::Database::open(weakened_idx_db, std::string(""));
            REQUIRE(opened.has_value());
            auto s = (*opened)->session();
            REQUIRE(sqlite3_exec(s.handle(),
                                 "DROP INDEX uq_libraries_source_key;"
                                 "CREATE UNIQUE INDEX uq_libraries_source_key "
                                 "ON libraries(source_key) WHERE source_key IS NOT NULL AND 0;",
                                 nullptr, nullptr, nullptr) == SQLITE_OK);
        }
        CHECK_FALSE(storage::Database::open(weakened_idx_db, std::string("")).has_value());

        // 2c. 反例：引用标识符 `[null]` 绝不可误当成关键字 NULL（WHERE source_key IS NOT [null] 必须拒开）
        const fs::path quoted_null_idx_db = temp.path() / "quoted_null_where_idx.db";
        {
            auto opened = storage::Database::open(quoted_null_idx_db, std::string(""));
            REQUIRE(opened.has_value());
            auto s = (*opened)->session();
            REQUIRE(sqlite3_exec(s.handle(),
                                 "ALTER TABLE libraries ADD COLUMN [null] TEXT;"
                                 "DROP INDEX uq_libraries_source_key;"
                                 "CREATE UNIQUE INDEX uq_libraries_source_key "
                                 "ON libraries(source_key) WHERE source_key IS NOT [null];",
                                 nullptr, nullptr, nullptr) == SQLITE_OK);
        }
        CHECK_FALSE(storage::Database::open(quoted_null_idx_db, std::string("")).has_value());

        // 2d. 正例：仅左侧列名合法引用（"source_key" / [source_key]）且右侧为未引用 IS NOT NULL 正常放行
        const fs::path quoted_col_idx_db = temp.path() / "quoted_col_where_idx.db";
        {
            auto opened = storage::Database::open(quoted_col_idx_db, std::string(""));
            REQUIRE(opened.has_value());
            auto s = (*opened)->session();
            REQUIRE(sqlite3_exec(s.handle(),
                                 "DROP INDEX uq_libraries_source_key;"
                                 "CREATE UNIQUE INDEX uq_libraries_source_key "
                                 "ON libraries(source_key) WHERE \"source_key\" IS NOT NULL;"
                                 "DROP INDEX uq_footprints_source_key;"
                                 "CREATE UNIQUE INDEX uq_footprints_source_key "
                                 "ON footprints(source_key) WHERE [source_key] IS NOT NULL;",
                                 nullptr, nullptr, nullptr) == SQLITE_OK);
        }
        {
            auto reopened = storage::Database::open(quoted_col_idx_db, std::string(""));
            REQUIRE(reopened.has_value());
            phase1_check_db_healthy(**reopened);
        }

        // 3. P1 #2：旧表含白名单外额外有值列时，表重建前通过 table_xinfo 拒升并完整保留原表与列值
        const fs::path extra_col_db = temp.path() / "legacy_extra_col.db";
        phase1_create_legacy_v4_db(
            extra_col_db,
            "ALTER TABLE libraries ADD COLUMN custom_note TEXT DEFAULT '';"
            "INSERT INTO component_libraries(id,name) VALUES('pkg-ec','PkgEC');"
            "INSERT INTO libraries(id,name,file_path,component_library_id,custom_note) "
            "VALUES('lib-ec','LibEC','','pkg-ec','preserve-my-value');");
        CHECK_FALSE(storage::Database::open(extra_col_db, std::string("")).has_value());
        {
            sqlite3* check = nullptr;
            REQUIRE(sqlite3_open_v2(storage::path_to_utf8(extra_col_db).c_str(), &check,
                                    SQLITE_OPEN_READONLY, nullptr) == SQLITE_OK);
            sqlite3_stmt* st = nullptr;
            REQUIRE(sqlite3_prepare_v2(check,
                                       "SELECT custom_note FROM libraries WHERE id='lib-ec'",
                                       -1, &st, nullptr) == SQLITE_OK);
            REQUIRE(sqlite3_step(st) == SQLITE_ROW);
            const auto* val = reinterpret_cast<const char*>(sqlite3_column_text(st, 0));
            CHECK(std::string(val ? val : "") == "preserve-my-value");
            sqlite3_finalize(st);
            st = nullptr;
            REQUIRE(sqlite3_prepare_v2(check, "SELECT MAX(version) FROM schema_migrations",
                                       -1, &st, nullptr) == SQLITE_OK);
            REQUIRE(sqlite3_step(st) == SQLITE_ROW);
            CHECK(sqlite3_column_int(st, 0) == 4);
            sqlite3_finalize(st);
            sqlite3_close(check);
        }

        // 4. RAISE(IGNORE) 静默吞掉 schema_migrations v6 登记必须中止升级
        const fs::path ignore_reg_db = temp.path() / "ignore_reg.db";
        phase1_create_legacy_v4_db(
            ignore_reg_db,
            "CREATE TRIGGER silent_skip_v6 BEFORE INSERT ON schema_migrations "
            "WHEN NEW.version = 6 BEGIN SELECT RAISE(IGNORE); END;");
        CHECK_FALSE(storage::Database::open(ignore_reg_db, std::string("")).has_value());
    }
}

namespace kforge::services
{
struct BindingManagerTestAccess
{
    static void set_before_index_build_hook(SymbolBindingManager& mgr,
                                            std::function<void(std::int64_t)> hook)
    {
        mgr.before_index_build_hook_ = std::move(hook);
    }

    static bool has_live_catalog(const SymbolBindingManager& mgr)
    {
        std::lock_guard lock(mgr.catalog_mutex_);
        return mgr.footprint_catalog_ != nullptr;
    }

    static std::weak_ptr<const void> weak_catalog(const SymbolBindingManager& mgr)
    {
        std::lock_guard lock(mgr.catalog_mutex_);
        return mgr.footprint_catalog_;
    }
};
}  // namespace kforge::services

TEST_CASE_FIXTURE(LibraryFixture, "PHASE2 R6 SymbolBindingManager lazy catalog, single-load status search, stale rejection, root boundary, and isolation")
{
    // 1. 准备严格根路径边界（libs vs libs2）、同名歧义（不同 .pretty 同名封装）与缺失文件候选
    const fs::path root_a = temp.path() / "libs";
    const fs::path root_b = temp.path() / "libs2";
    const fs::path fp_a1_path = root_a / "PkgDup.pretty" / "DupPart.kicad_mod";
    const fs::path fp_a2_path = root_a / "sub" / "PkgDup.pretty" / "DupPart.kicad_mod";
    const fs::path fp_a_missing = root_a / "PkgDup.pretty" / "MissingPart.kicad_mod";
    const fs::path fp_b_path = root_b / "PkgDup.pretty" / "DupPart.kicad_mod";
    write(fp_a1_path, "(footprint \"DupPart\" (layer \"F.Cu\") (pad \"1\" smd rect))");
    write(fp_a2_path, "(footprint \"DupPart\" (layer \"F.Cu\") (pad \"1\" smd rect))");
    write(fp_b_path, "(footprint \"DupPart\" (layer \"F.Cu\") (pad \"1\" smd rect))");
    // fp_a_missing 故意不落盘

    std::string pkg_a_id;
    std::string pkg_b_id;
    std::string fp_a1_id;
    std::string fp_a2_id;
    std::string fp_a_missing_id;
    std::string fp_b_id;
    auto sym = symbol();
    auto mdl = model_file("r6_model.step", true);

    {
        auto session = db->session();
        REQUIRE(session.begin().has_value());
        storage::ComponentLibraryRepository::ComponentLibrary pkg_a;
        pkg_a.id = "pkg-root-a";
        pkg_a.name = "RootA";
        pkg_a.footprint_path = storage::path_to_utf8(root_a);
        REQUIRE(storage::ComponentLibraryRepository(session).insert(pkg_a).has_value());
        pkg_a_id = pkg_a.id;

        storage::ComponentLibraryRepository::ComponentLibrary pkg_b;
        pkg_b.id = "pkg-root-b";
        pkg_b.name = "RootB";
        pkg_b.footprint_path = storage::path_to_utf8(root_b);
        REQUIRE(storage::ComponentLibraryRepository(session).insert(pkg_b).has_value());
        pkg_b_id = pkg_b.id;

        auto insert_fp = [&](const fs::path& p, const std::string& name) {
            core::Footprint fp;
            fp.set_name(name);
            fp.set_library_path(storage::path_to_utf8(p));
            auto inserted = storage::FootprintRepository(session).insert(fp);
            REQUIRE(inserted.has_value());
            return inserted->id();
        };
        fp_a1_id = insert_fp(fp_a1_path, "DupPart");
        fp_a2_id = insert_fp(fp_a2_path, "DupPart");
        fp_a_missing_id = insert_fp(fp_a_missing, "MissingPart");
        fp_b_id = insert_fp(fp_b_path, "DupPart");
        REQUIRE(session.commit().has_value());
    }

    // 2. 懒加载校验：构造、get()、assign_footprint()、assign_model() 绝不构建搜索索引
    services::SymbolBindingManager mgr(*db);
    CHECK(mgr.catalog_builds() == 0);
    CHECK_FALSE(services::BindingManagerTestAccess::has_live_catalog(mgr));

    auto detail = mgr.get(sym.id());
    REQUIRE(detail.has_value());
    CHECK(mgr.catalog_builds() == 0);

    REQUIRE(mgr.assign_footprint(sym.id(), fp_a1_id).has_value());
    CHECK(mgr.catalog_builds() == 0);

    REQUIRE(mgr.assign_model(fp_a1_id, mdl.id()).has_value());
    CHECK(mgr.catalog_builds() == 0);

    // 3. 首次 search_footprints_with_status：只构建一次封装投影（跳过无关 symbols / models_3d 表），
    //    保留严格根路径边界（libs2 不命中 libs）、同名双 UUID 歧义候选、available_only 与 limit
    services::SymbolBindingManager::FootprintSearchFilter filter_a;
    filter_a.component_library_id = pkg_a_id;
    filter_a.query = "Part";
    int unrelated_table_hits = 0;
    auto all_a = [&] {
        storage::DatabaseTestAccess::ScopedReadAuthorizer block_unrelated(
            *db,
            [](void* ctx, int action, const char* table, const char*, const char*,
               const char*) -> int
            {
                if (action == SQLITE_READ && table &&
                    (std::string_view(table) == "symbols" ||
                     std::string_view(table) == "models_3d"))
                {
                    ++*static_cast<int*>(ctx);
                    return SQLITE_DENY;
                }
                return SQLITE_OK;
            },
            &unrelated_table_hits);
        REQUIRE(block_unrelated.installed());
        return mgr.search_footprints_with_status(filter_a, /*available_only=*/false,
                                                 /*final_limit=*/10);
    }();
    CHECK(unrelated_table_hits == 0);
    REQUIRE(all_a.has_value());
    CHECK(mgr.catalog_builds() == 1);
    CHECK(all_a->size() == 3);  // fp_a1, fp_a2, fp_a_missing — 绝不含 libs2 下的 fp_b
    for (const auto& cand : *all_a)
        CHECK(cand.ref.source != nullptr);

    bool saw_a1 = false, saw_a2 = false, saw_missing = false, saw_b = false;
    for (const auto& cand : *all_a)
    {
        if (cand.ref.id == fp_a1_id)
        {
            saw_a1 = true;
            CHECK(cand.status.status == services::FootprintStatus::Available);
        }
        else if (cand.ref.id == fp_a2_id)
        {
            saw_a2 = true;
            CHECK(cand.status.status == services::FootprintStatus::Available);
        }
        else if (cand.ref.id == fp_a_missing_id)
        {
            saw_missing = true;
            CHECK(cand.status.status == services::FootprintStatus::Stale);
        }
        else if (cand.ref.id == fp_b_id)
        {
            saw_b = true;
        }
    }
    CHECK(saw_a1);
    CHECK(saw_a2);
    CHECK(saw_missing);
    CHECK_FALSE(saw_b);

    // 4. 命中缓存的二次 search_footprints_with_status：仅检查持久化版本，不再全表扫描 footprints
    int select_footprints_count = 0;
    {
        storage::DatabaseTestAccess::ScopedReadTrace trace(
            *db, SQLITE_TRACE_STMT,
            [](unsigned mask, void* ctx, void*, void* sql_ptr) -> int
            {
                if ((mask & SQLITE_TRACE_STMT) && sql_ptr)
                {
                    std::string_view sql(static_cast<const char*>(sql_ptr));
                    if (sql.find("FROM footprints") != std::string_view::npos)
                        ++*static_cast<int*>(ctx);
                }
                return 0;
            },
            &select_footprints_count);
        REQUIRE(trace.installed());
        auto avail_a = mgr.search_footprints_with_status(filter_a, /*available_only=*/true, /*final_limit=*/1);
        REQUIRE(avail_a.has_value());
        CHECK(avail_a->size() == 1);  // 遵守 final_limit=1 且过滤掉 missing
        CHECK((*avail_a)[0].status.status == services::FootprintStatus::Available);
    }
    CHECK(select_footprints_count == 0);
    CHECK(mgr.catalog_builds() == 1);
    CHECK(mgr.cache_hits() >= 1);

    auto weak_v_old = services::BindingManagerTestAccess::weak_catalog(mgr);
    CHECK_FALSE(weak_v_old.expired());

    // 5. 暂停 V7 旧构建 + 提交 V8 新封装 → 晚到 V7 绝不覆盖 V8，且旧引用在锁外释放回收
    const fs::path fp_v7_path = root_a / "PkgDup.pretty" / "Ver7Part.kicad_mod";
    const fs::path fp_v8_path = root_a / "PkgDup.pretty" / "Ver8Part.kicad_mod";
    write(fp_v7_path, "(footprint \"Ver7Part\" (layer \"F.Cu\"))");
    write(fp_v8_path, "(footprint \"Ver8Part\" (layer \"F.Cu\"))");
    {
        auto session = db->session();
        REQUIRE(session.begin().has_value());
        core::Footprint fp;
        fp.set_name("Ver7Part");
        fp.set_library_path(storage::path_to_utf8(fp_v7_path));
        REQUIRE(storage::FootprintRepository(session).insert(fp).has_value());
        REQUIRE(session.commit().has_value());
    }
    const std::int64_t v7 = db->data_version();

    std::mutex mu;
    std::condition_variable cv;
    bool paused = false;
    bool released = false;
    services::BindingManagerTestAccess::set_before_index_build_hook(
        mgr,
        [&](std::int64_t rev)
        {
            if (rev != v7)
                return;
            std::unique_lock lk(mu);
            paused = true;
            cv.notify_all();
            cv.wait(lk, [&] { return released; });
        });

    util::Result<std::vector<services::SymbolBindingManager::FootprintRef>> v7_res =
        std::vector<services::SymbolBindingManager::FootprintRef>{};
    std::thread t_v7([&] { v7_res = mgr.search_footprints("Ver", 20); });
    {
        std::unique_lock lk(mu);
        REQUIRE(cv.wait_for(lk, std::chrono::seconds(5), [&] { return paused; }));
    }

    // 提交 V8
    {
        auto session = db->session();
        REQUIRE(session.begin().has_value());
        core::Footprint fp;
        fp.set_name("Ver8Part");
        fp.set_library_path(storage::path_to_utf8(fp_v8_path));
        REQUIRE(storage::FootprintRepository(session).insert(fp).has_value());
        REQUIRE(session.commit().has_value());
    }
    const std::int64_t v8 = db->data_version();
    REQUIRE(v8 > v7);

    auto v8_res = mgr.search_footprints("Ver", 20);
    REQUIRE(v8_res.has_value());
    CHECK(v8_res->size() == 2);
    CHECK(mgr.cached_revision() == v8);
    // 仍持有旧 ref.source（all_a）时旧投影保持存活；调用方释放后立即回收
    CHECK_FALSE(weak_v_old.expired());
    all_a->clear();
    CHECK(weak_v_old.expired());

    {
        std::lock_guard lk(mu);
        released = true;
    }
    cv.notify_all();
    t_v7.join();
    services::BindingManagerTestAccess::set_before_index_build_hook(mgr, {});

    REQUIRE(v7_res.has_value());
    CHECK(v7_res->size() == 1);  // V7 快照只含 Ver7Part，不含 Ver8Part
    CHECK((*v7_res)[0].name == "Ver7Part");
    CHECK(mgr.cached_revision() == v8);  // 晚到 V7 不覆盖 V8

    // 6. 构建失败保留已有好缓存（V8），解除故障后同版 V9 恢复
    {
        auto session = db->session();
        REQUIRE(session.begin().has_value());
        core::Footprint fp;
        fp.set_name("Ver9Part");
        fp.set_library_path(storage::path_to_utf8(fp_v8_path));
        REQUIRE(storage::FootprintRepository(session).insert(fp).has_value());
        REQUIRE(session.commit().has_value());
    }
    const std::int64_t v9 = db->data_version();
    {
        int deny_hits = 0;
        storage::DatabaseTestAccess::ScopedReadAuthorizer deny(
            *db,
            [](void* data, int action, const char* table, const char*, const char*,
               const char*) -> int
            {
                if (action == SQLITE_READ && table && std::string_view(table) == "footprints")
                {
                    ++*static_cast<int*>(data);
                    return SQLITE_DENY;
                }
                return SQLITE_OK;
            },
            &deny_hits);
        REQUIRE(deny.installed());
        auto failed = mgr.search_footprints("Ver", 20);
        CHECK_FALSE(failed.has_value());
        CHECK(deny_hits > 0);
        CHECK(mgr.cached_revision() == v8);
    }
    auto recovered = mgr.search_footprints("Ver", 20);
    REQUIRE(recovered.has_value());
    CHECK(recovered->size() == 3);
    CHECK(mgr.cached_revision() == v9);

    // 7. 独立实例无全局状态串用：第二个同版本数据库上的 manager 完全隔离
    auto other_opened = storage::Database::open(temp.path() / "other_r6.db", std::string(""));
    REQUIRE(other_opened.has_value());
    services::SymbolBindingManager other_mgr(**other_opened);
    auto other_res = other_mgr.search_footprints("Ver", 20);
    REQUIRE(other_res.has_value());
    CHECK(other_res->empty());

    phase1_check_db_healthy(*db);
}

TEST_CASE("FILES-STL P0 services path adapters and FileCheckContext cache keep their signatures and behavior")
{
    static_assert(std::is_same_v<decltype(&services::path_from_utf8),
                                 fs::path (*)(const std::string&)>);
    static_assert(std::is_same_v<decltype(&services::path_to_utf8),
                                 std::string (*)(const fs::path&)>);
    fs::path (*from_utf8)(const std::string&) = &services::path_from_utf8;
    std::string (*to_utf8)(const fs::path&) = &services::path_to_utf8;
    CHECK(from_utf8("").empty());
    CHECK(to_utf8(fs::path{}).empty());
    const std::string utf8_text = "中文 路径/器件.kicad_sym";
    CHECK(to_utf8(from_utf8(utf8_text)) == utf8_text);

    test_support::TempDirectory temp;
    const auto dir = temp.path() / fs::path(u8"封装库.pretty");
    const auto fp = dir / fs::path(u8"我的封装.kicad_mod");
    write(fp, "(footprint \"我的封装\" (layer \"F.Cu\"))");

    services::FileCheckContext files;
    auto first = files.check(fp);
    CHECK(first.exists);
    CHECK(first.regular_file);
    CHECK_FALSE(first.directory);
    CHECK_FALSE(first.failed);
    CHECK_FALSE(first.canonical.empty());
    CHECK_EQ(files.stat_calls(), 1u);

    auto second = files.check(fp);
    CHECK(second.exists);
    CHECK(second.regular_file);
    CHECK(second.canonical == first.canonical);
    CHECK_EQ(files.stat_calls(), 1u);

    // Alternate spelling of the same file hits the canonical cache without another stat.
    auto alias = dir / "." / fp.filename();
    auto via_alias = files.check(alias);
    CHECK(via_alias.regular_file);
    CHECK(via_alias.canonical == first.canonical);
    CHECK_EQ(files.stat_calls(), 1u);

    auto refreshed = files.check(fp, true);
    CHECK(refreshed.regular_file);
    CHECK_EQ(files.stat_calls(), 2u);

    auto missing = files.check(dir / fs::path(u8"不存在.kicad_mod"));
    CHECK_FALSE(missing.exists);
    CHECK_FALSE(missing.regular_file);
    CHECK_FALSE(missing.directory);
    CHECK_FALSE(missing.failed);
    CHECK_EQ(files.stat_calls(), 3u);
    auto missing_again = files.check(dir / fs::path(u8"不存在.kicad_mod"));
    CHECK_FALSE(missing_again.exists);
    CHECK_EQ(files.stat_calls(), 3u);

    auto directory = files.check(dir);
    CHECK(directory.exists);
    CHECK(directory.directory);
    CHECK_FALSE(directory.regular_file);
    CHECK_FALSE(directory.failed);
    CHECK_EQ(files.stat_calls(), 4u);

    auto empty = files.check(fs::path{});
    CHECK_FALSE(empty.exists);
    CHECK_EQ(files.stat_calls(), 4u);
}

TEST_CASE_FIXTURE(LibraryFixture,
                  "FILES-STL P0 binding uses Chinese source paths and rolls back on missing footprint or source")
{
    const auto root = temp.path() / fs::path(u8"绑定库");
    const auto sym_dir = root / fs::path(u8"符号");
    const auto fp_dir = root / fs::path(u8"封装");
    const auto sym_file = sym_dir / fs::path(u8"器件.kicad_sym");
    const auto fp_file = fp_dir / fs::path(u8"我的封装.kicad_mod");
    write(sym_file,
          R"((kicad_symbol_lib (version 20231120)
  (symbol "R" (property "Reference" "R") (property "Footprint" "Pkg:Old"))))");
    write(fp_file, R"((footprint "我的封装" (layer "F.Cu")))");

    std::string sym_id;
    std::string fp_id;
    {
        auto session = db->session();
        storage::ComponentLibraryRepository::ComponentLibrary group;
        group.name = "中文组";
        group.symbol_path = storage::path_to_utf8(sym_dir);
        group.footprint_path = storage::path_to_utf8(fp_dir);
        auto inserted_group = storage::ComponentLibraryRepository(session).insert(group);
        REQUIRE(inserted_group.has_value());

        core::LibraryMeta meta;
        meta.name = storage::path_to_utf8(sym_file.stem());
        meta.file_path = sym_file;
        meta.component_library_id = inserted_group->id;
        auto library = storage::LibraryRepository(session).insert(meta);
        REQUIRE(library.has_value());

        core::Symbol sym;
        sym.set_name("R");
        sym.set_library_id(library->id);
        sym.set_footprint("Pkg:Old");
        auto inserted_sym = storage::SymbolRepository(session).insert(sym);
        REQUIRE(inserted_sym.has_value());
        sym_id = inserted_sym->id();

        core::Footprint fp;
        fp.set_name("我的封装");
        fp.set_library_path(storage::path_to_utf8(fp_file));
        fp.set_footprint_lib_name("我的封装");
        auto inserted_fp = storage::FootprintRepository(session).insert(fp);
        REQUIRE(inserted_fp.has_value());
        fp_id = inserted_fp->id();
    }

    services::SymbolBindingManager manager(*db);
    auto assigned = manager.assign_footprint(sym_id, fp_id);
    if (!assigned)
        MESSAGE("assign failed: ", assigned.error().format_message());
    REQUIRE(assigned.has_value());

    const std::string updated = read(sym_file);
    CHECK(updated.find("我的封装:我的封装") != std::string::npos);
    {
        auto parsed = parser::SymbolLibParser::parse(sym_file);
        REQUIRE(parsed.has_value());
        REQUIRE(parsed->items.size() == 1);
        CHECK(parsed->items.front().footprint() == "我的封装:我的封装");
        auto session = db->session();
        auto row = storage::SymbolRepository(session).find_by_id(sym_id);
        REQUIRE(row.has_value());
        CHECK(row->footprint() == "我的封装:我的封装");
    }
    auto binding = manager.get(sym_id);
    REQUIRE(binding.has_value());
    CHECK(binding->footprint_id == fp_id);

    // Unknown footprint id leaves source bytes and previous binding untouched.
    auto unknown = manager.assign_footprint(sym_id, "missing-footprint-id");
    CHECK_FALSE(unknown.has_value());
    CHECK(read(sym_file) == updated);
    CHECK(manager.get(sym_id)->footprint_id == fp_id);

    // Registered footprint whose source file is missing fails and preserves everything.
    std::string missing_fp_id;
    {
        auto session = db->session();
        core::Footprint fp;
        fp.set_name("缺失封装");
        fp.set_library_path(storage::path_to_utf8(fp_dir / fs::path(u8"缺失.kicad_mod")));
        fp.set_footprint_lib_name("缺失封装");
        auto inserted = storage::FootprintRepository(session).insert(fp);
        REQUIRE(inserted.has_value());
        missing_fp_id = inserted->id();
    }
    auto missing_source = manager.assign_footprint(sym_id, missing_fp_id);
    CHECK_FALSE(missing_source.has_value());
    CHECK(read(sym_file) == updated);
    CHECK(manager.get(sym_id)->footprint_id == fp_id);
}

TEST_CASE("FILES-STL P1 services path adapters agree with files path helpers byte for byte")
{
    namespace files = kforge::files;
    static_assert(std::is_same_v<decltype(&files::path_from_utf8),
                                 fs::path (*)(std::string_view)>);
    static_assert(std::is_same_v<decltype(&files::path_to_utf8),
                                 std::string (*)(const fs::path&)>);

    const std::vector<std::string> samples{
        "",
        "ascii/path.kicad_sym",
        "中文 路径/器件.KiCad_Sym",
    };
    for (const auto& sample : samples)
    {
        CAPTURE(sample);
        const auto from_services = services::path_from_utf8(sample);
        const auto from_files = files::path_from_utf8(sample);
        CHECK_EQ(files::path_to_utf8(from_services), services::path_to_utf8(from_services));
        CHECK_EQ(files::path_to_utf8(from_services), services::path_to_utf8(from_files));
        CHECK_EQ(files::path_to_utf8(from_files), services::path_to_utf8(from_files));
        CHECK_EQ(services::path_to_utf8(from_files), files::path_to_utf8(from_services));
    }

    CHECK(files::is_valid_utf8("中文 路径/器件.KiCad_Sym"));
    CHECK_FALSE(files::is_valid_utf8("\xC3\x28"));
    CHECK_FALSE(files::try_path_from_utf8("\xC3\x28").has_value());
    CHECK_FALSE(files::try_path_from_utf8(std::string("a\0b", 3)).has_value());
}

TEST_CASE_FIXTURE(LibraryFixture,
                  "FILES-STL P1 binding path parity and Chinese rollback stay unchanged with files path helpers")
{
    namespace files = kforge::files;

    const auto root = temp.path() / fs::path(u8"适配库");
    const auto sym_dir = root / fs::path(u8"符号");
    const auto fp_dir = root / fs::path(u8"封装");
    const auto sym_file = sym_dir / fs::path(u8"器件.kicad_sym");
    const auto fp_file = fp_dir / fs::path(u8"我的封装.kicad_mod");
    write(sym_file,
          R"((kicad_symbol_lib (version 20231120)
  (symbol "R" (property "Reference" "R") (property "Footprint" "Pkg:Old"))))");
    write(fp_file, R"((footprint "我的封装" (layer "F.Cu")))");

    // Adapters agree on the real Chinese path and its source key/containment.
    const std::string path_utf8 = storage::path_to_utf8(sym_file);
    CHECK_EQ(files::path_to_utf8(services::path_from_utf8(path_utf8)),
             services::path_to_utf8(files::path_from_utf8(path_utf8)));
    CHECK_EQ(files::source_key(sym_file), storage::source_key(sym_file));
    CHECK_EQ(files::existing_source_key(sym_file), storage::existing_source_key(sym_file));
    CHECK(files::path_belongs_to(sym_file, sym_dir));
    CHECK_FALSE(files::path_belongs_to(root / fs::path(u8"适配库2") / "x.kicad_sym", sym_dir));

    std::string sym_id;
    std::string fp_id;
    {
        auto session = db->session();
        storage::ComponentLibraryRepository::ComponentLibrary group;
        group.name = "适配组";
        group.symbol_path = storage::path_to_utf8(sym_dir);
        group.footprint_path = storage::path_to_utf8(fp_dir);
        auto inserted_group = storage::ComponentLibraryRepository(session).insert(group);
        REQUIRE(inserted_group.has_value());

        core::LibraryMeta meta;
        meta.name = storage::path_to_utf8(sym_file.stem());
        meta.file_path = sym_file;
        meta.component_library_id = inserted_group->id;
        auto library = storage::LibraryRepository(session).insert(meta);
        REQUIRE(library.has_value());

        core::Symbol sym;
        sym.set_name("R");
        sym.set_library_id(library->id);
        sym.set_footprint("Pkg:Old");
        auto inserted_sym = storage::SymbolRepository(session).insert(sym);
        REQUIRE(inserted_sym.has_value());
        sym_id = inserted_sym->id();

        core::Footprint fp;
        fp.set_name("我的封装");
        fp.set_library_path(storage::path_to_utf8(fp_file));
        fp.set_footprint_lib_name("我的封装");
        auto inserted_fp = storage::FootprintRepository(session).insert(fp);
        REQUIRE(inserted_fp.has_value());
        fp_id = inserted_fp->id();
    }

    services::SymbolBindingManager manager(*db);
    auto assigned = manager.assign_footprint(sym_id, fp_id);
    if (!assigned)
        MESSAGE("assign failed: ", assigned.error().format_message());
    REQUIRE(assigned.has_value());
    const std::string updated = read(sym_file);
    CHECK(updated.find("我的封装:我的封装") != std::string::npos);
    CHECK_EQ(manager.get(sym_id)->footprint_id, fp_id);

    auto failed = manager.assign_footprint(sym_id, "missing-footprint-id");
    CHECK_FALSE(failed.has_value());
    CHECK(read(sym_file) == updated);
    CHECK_EQ(manager.get(sym_id)->footprint_id, fp_id);
}
