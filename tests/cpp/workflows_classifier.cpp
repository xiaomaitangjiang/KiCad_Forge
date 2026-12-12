#include "workflows_fixture.h"

// ------------------------------------------------------------
// U04-B2-S0：真实 StagedImporter 的匹配仓储显式注入 + 三字段真路径。
// 本轮头文件只增加第三个可选构造参数，run 尚不消费注入的 store，
// 所以三条用例的 DB 类型断言是真红；前提断言（配置保存、真实样本评估
// 命中 custom、来源字段原文落库）必须全绿，红才指向「尚未消费」这一事实。
// Reference 保持 U：本用例保存的配置不含任何 reference 规则/默认 R 规则，
// 命中只能来自各 subcase 选定字段的规则或特例，不按名字前缀猜。
// ------------------------------------------------------------
TEST_CASE_FIXTURE(LibraryFixture,
                  "U04-B2 staged: new imports use the final name value or model field")
{
    if (!audit_python_available())
    {
        WARN("python not available — staged import test skipped");
        return;
    }

    // 临时类型注册表文件 bind + persistent 添加 custom ID（RegistrySnapshot 负责还原）
    auto& registry = core::TypeRegistry::instance();
    registry.bind_component_types_path((temp.path() / "component_types.json").string());
    auto added = registry.add_component_type_persistent(
        core::TypeEntry{"", "U04B2Field", "", ""});
    REQUIRE(added.has_value());
    const std::string custom = *added;

    // 局部复制 LCSC01 桩：唯一 Footprint clause 后插静态 Value/MPN。
    // 固定字面量，不新增 %s、不改 (name, base) 格式 tuple；共享常量原样不动。
    std::string script = LCSC01_STUB_PLUGIN_PY;
    const std::string fp_needle = "(property \"Footprint\" \"old:fp\")";
    REQUIRE(count_occurrences(script, fp_needle) == 1);
    const std::string fp_props =
        "(property \"Footprint\" \"old:fp\") (property \"Value\" \"U04S_VALUE_v1\")"
        " (property \"MPN\" \"U04S_MPN_v1\")";
    script.replace(script.find(fp_needle), fp_needle.size(), fp_props);

    auto root = temp.path() / "u04b2";
    auto sym_dir = root / "symbols";
    auto fp_dir = root / "footprints";
    fs::create_directories(sym_dir);
    fs::create_directories(fp_dir);
    auto package_id = lcsc01_register_package(*db, "U04B2PKG", sym_dir.string(), fp_dir.string());

    auto scan = temp.path() / "plugins_u04b2";
    write(scan / "stub" / "manifest.json", STUB_PLUGIN_MANIFEST);
    write(scan / "stub" / "plugin.py", script);
    plugin::PluginManager manager({scan});
    manager.discover();

    api::StagedImporter importer(*db, manager, &matching_store);

    // run 之前：用真实核心在「最终符号字段」样本上评估刚保存的配置，
    // 证明命中 custom 是配置本身的合法结论，不是测试复制匹配逻辑或按前缀猜。
    auto require_config_hits_custom = [&](const std::string& final_name)
    {
        core::Symbol expected;
        expected.set_name(final_name);
        expected.set_default_value("U04S_VALUE_v1");
        expected.set_mpn("U04S_MPN_v1");
        expected.set_property("reference", "U");
        const auto sample = MatchSample::from_symbol(expected);
        REQUIRE(sample.name.has_value());
        REQUIRE(sample.value.has_value());
        REQUIRE(sample.model.has_value());
        REQUIRE(sample.reference.has_value());
        const auto decision = matching_store.current()->evaluate(sample);
        REQUIRE(decision.status == MatchStatus::Matched);
        REQUIRE(decision.type_id == custom);
        return decision;
    };

    auto check_imported_row = [&](const std::string& symbol_id, const std::string& final_name,
                                  const std::string& footprint_uuid,
                                  const std::string& footprint_reference)
    {
        const fs::path symbol_file = sym_dir / "LCSC.kicad_sym";
        REQUIRE(fs::exists(symbol_file));
        auto session = db->session();
        auto library = storage::LibraryRepository(session).find_by_source_key(
            storage::existing_source_key(symbol_file));
        REQUIRE(library.has_value());
        CHECK(library->component_library_id == package_id);
        auto row = storage::SymbolRepository(session).find_by_id(symbol_id);
        REQUIRE(row.has_value());
        CHECK(row->library_id() == library->id);
        // 三个最终来源字段都是输入原文；Reference 保持 U
        CHECK(row->name() == final_name);
        CHECK(row->default_value() == "U04S_VALUE_v1");
        CHECK(row->mpn() == "U04S_MPN_v1");
        auto reference = row->property("reference");
        REQUIRE(reference.has_value());
        CHECK(*reference == "U");
        CHECK(row->footprint() == footprint_reference);
        auto link = storage::RelationshipRepository(session).find_footprint_for_symbol(symbol_id);
        REQUIRE(link.has_value());
        REQUIRE(link->has_value());
        CHECK(**link == footprint_uuid);
        // 红：暂存导入尚未消费注入的匹配仓储，类型仍是 Unknown
        CHECK(row->component_type_id == custom);
    };

    SUBCASE("name")
    {
        // Name 用实际桩行为：name = "STUB_" + external 去尾 X 的 base
        REQUIRE(matching_store
                    .save(u04a_config(nlohmann::json::array(
                        {u04a_rule("u04b2-name", "name", "^STUB_C904$", custom)})),
                          0)
                    .has_value());
        require_config_hits_custom("STUB_C904");

        auto request = lcsc01_request(package_id, "C904", "u04b2-name");
        auto result = importer.run(request);
        if (!result)
            MESSAGE("staged import failed: ", result.error().format_message());
        REQUIRE(result.has_value());
        CHECK(result->value("ok", false));

        const std::string footprint_uuid = result->value("footprint_id", std::string(""));
        REQUIRE_FALSE(footprint_uuid.empty());
        REQUIRE(fs::exists(fp_dir / "LCSC.pretty" / "STUBFP.kicad_mod"));
        check_imported_row(result->value("symbol_id", std::string("")), "STUB_C904",
                           footprint_uuid, "LCSC:STUBFP");
    }

    SUBCASE("value")
    {
        REQUIRE(matching_store
                    .save(u04a_config(
                        nlohmann::json::array(),
                        nlohmann::json::array(
                            {u04a_exception("u04b2-value", "value", "U04S_VALUE_v1", custom)})),
                          0)
                    .has_value());
        const auto decision = require_config_hits_custom("STUB_C905");
        REQUIRE(decision.evidence.size() == 1);
        CHECK(decision.evidence.front().source == MatchEvidenceSource::Exception);

        auto request = lcsc01_request(package_id, "C905", "u04b2-value");
        auto result = importer.run(request);
        if (!result)
            MESSAGE("staged import failed: ", result.error().format_message());
        REQUIRE(result.has_value());
        CHECK(result->value("ok", false));

        const std::string footprint_uuid = result->value("footprint_id", std::string(""));
        REQUIRE_FALSE(footprint_uuid.empty());
        REQUIRE(fs::exists(fp_dir / "LCSC.pretty" / "STUBFP.kicad_mod"));
        check_imported_row(result->value("symbol_id", std::string("")), "STUB_C905",
                           footprint_uuid, "LCSC:STUBFP");
    }

    SUBCASE("model")
    {
        // model 字段来自 MPN（Symbol::mpn()），不是 3D 模型；本 subcase 走 reuse
        REQUIRE(matching_store
                    .save(u04a_config(nlohmann::json::array(
                        {u04a_rule("u04b2-model", "model", "^U04S_MPN_v1$", custom)})),
                          0)
                    .has_value());
        require_config_hits_custom("STUB_C906");

        const auto existing = footprint("CHOSEN");
        const std::string chosen_before = read(temp.path() / "Pkg.pretty" / "CHOSEN.kicad_mod");
        auto request = lcsc01_request(package_id, "C906", "u04b2-model");
        request.footprint_mode = "reuse";
        request.footprint_id = existing.id();

        auto result = importer.run(request);
        if (!result)
            MESSAGE("staged import failed: ", result.error().format_message());
        REQUIRE(result.has_value());
        CHECK(result->value("ok", false));

        // reuse：不新建封装、不改源封装文件
        CHECK(result->value("footprint_id", std::string("")) == existing.id());
        CHECK_FALSE(fs::exists(fp_dir / "LCSC.pretty"));
        CHECK(read(temp.path() / "Pkg.pretty" / "CHOSEN.kicad_mod") == chosen_before);
        check_imported_row(result->value("symbol_id", std::string("")), "STUB_C906",
                           existing.id(), "Pkg:CHOSEN");
    }
}

// ------------------------------------------------------------
// U04-B2：同源真实更新后的 Unknown 行按「最终来源字段」重新归类。
// 前提须全绿：首轮空配置真实导入落 Unknown 且 v1 字段原文入库；规则安装
// （CAS：candidate revision 1 == 已发布 revision，保存后发布 revision 2）后，
// 用真实 MatchSample/快照在「最终字段」上评估命中 custom；产物真变（非 noop）。
// 红：更新分支尚未消费注入的匹配仓储，Unknown 原样保留。
// ------------------------------------------------------------
TEST_CASE_FIXTURE(LibraryFixture,
                  "U04-B2 staged: genuine Unknown updates use the final name value or model field")
{
    if (!audit_python_available())
    {
        WARN("python not available — staged import test skipped");
        return;
    }

    // 临时类型注册表文件 bind + persistent 添加 custom ID（RegistrySnapshot 负责还原）
    auto& registry = core::TypeRegistry::instance();
    registry.bind_component_types_path((temp.path() / "component_types.json").string());
    auto added = registry.add_component_type_persistent(
        core::TypeEntry{"", "U04B2Update", "", ""});
    REQUIRE(added.has_value());
    const std::string custom = *added;

    // 局部复制 LCSC01 桩：唯一 Footprint clause 后插静态 Value/MPN（v1）。
    // Reference 保持桩自带的 U；固定字面量，不新增 %s、不改 (name, base) tuple。
    std::string script = LCSC01_STUB_PLUGIN_PY;
    const std::string fp_needle = "(property \"Footprint\" \"old:fp\")";
    REQUIRE(count_occurrences(script, fp_needle) == 1);
    script.replace(script.find(fp_needle), fp_needle.size(),
                   "(property \"Footprint\" \"old:fp\") (property \"Value\" \"U04S_VALUE_v1\")"
                   " (property \"MPN\" \"U04S_MPN_v1\")");

    auto root = temp.path() / "u04b2u";
    auto sym_dir = root / "symbols";
    auto fp_dir = root / "footprints";
    fs::create_directories(sym_dir);
    fs::create_directories(fp_dir);
    auto package_id = lcsc01_register_package(*db, "U04B2UPKG", sym_dir.string(), fp_dir.string());

    auto scan = temp.path() / "plugins_u04b2u";
    write(scan / "stub" / "manifest.json", STUB_PLUGIN_MANIFEST);
    write(scan / "stub" / "plugin.py", script);
    plugin::PluginManager manager({scan});
    manager.discover();

    api::StagedImporter importer(*db, manager, &matching_store);

    // 初始空规则：真正已加载健康的配置（发布 revision 1）。
    REQUIRE(matching_store.save(u04a_config(nlohmann::json::array()), 0).has_value());

    auto exercise = [&](const std::string& external_id, const std::string& config_json,
                        bool empty_before_update = false)
    {
        const std::string final_name = "STUB_" + external_id;
        const fs::path symbol_file = sym_dir / "LCSC.kicad_sym";

        // 首轮：空配置真实导入，DB 落 Unknown，v1 字段原文入库
        auto first = importer.run(lcsc01_request(package_id, external_id, "u04b2u-first"));
        if (!first)
            MESSAGE("first staged import failed: ", first.error().format_message());
        REQUIRE(first.has_value());
        CHECK(first->value("ok", false));
        const std::string symbol_id = first->value("symbol_id", std::string(""));
        const std::string footprint_uuid = first->value("footprint_id", std::string(""));
        REQUIRE_FALSE(symbol_id.empty());
        REQUIRE_FALSE(footprint_uuid.empty());
        REQUIRE(fs::exists(symbol_file));
        const std::string file_v1 = read(symbol_file);
        {
            auto session = db->session();
            auto row = storage::SymbolRepository(session).find_by_id(symbol_id);
            REQUIRE(row.has_value());
            CHECK(row->name() == final_name);
            CHECK(row->default_value() == "U04S_VALUE_v1");
            CHECK(row->mpn() == "U04S_MPN_v1");
            auto reference = row->property("reference");
            REQUIRE(reference.has_value());
            CHECK(*reference == "U");
            REQUIRE(row->component_type_id == "Unknown");   // 前提：首轮落 Unknown
        }

        if (empty_before_update)
        {
            auto session = db->session();
            storage::SymbolRepository repo(session);
            auto row = repo.find_by_id(symbol_id);
            REQUIRE(row.has_value());
            row->component_type_id.clear();
            REQUIRE(repo.update(*row).has_value());
            auto persisted = repo.find_by_id(symbol_id);
            REQUIRE(persisted.has_value());
            REQUIRE(persisted->component_type_id.empty());
        }

        // 安装对应字段的 custom 规则（candidate revision 1 == 当前已发布 revision）
        auto installed = matching_store.save(config_json, 1);
        if (!installed)
            MESSAGE("rule install failed: ", installed.error().format_message());
        REQUIRE(installed.has_value());
        CHECK(*installed == 2);

        // 绿前提：真实核心在「最终来源字段」样本上命中 custom
        core::Symbol expected;
        expected.set_name(final_name);
        expected.set_default_value("U04S_VALUE_v2");
        expected.set_mpn("U04S_MPN_v2");
        expected.set_property("reference", "U");
        const auto sample = MatchSample::from_symbol(expected);
        REQUIRE(sample.name.has_value());
        REQUIRE(sample.value.has_value());
        REQUIRE(sample.model.has_value());
        REQUIRE(sample.reference.has_value());
        const auto decision = matching_store.current()->evaluate(sample);
        REQUIRE(decision.status == MatchStatus::Matched);
        REQUIRE(decision.type_id == custom);

        // 脚本产物换成 v2（各唯一验证），写回同一 plugin.py，下一 run 即新输出
        REQUIRE(count_occurrences(script, "U04S_VALUE_v1") == 1);
        REQUIRE(count_occurrences(script, "U04S_MPN_v1") == 1);
        const std::string v1_value = "U04S_VALUE_v1";
        const std::string v1_mpn = "U04S_MPN_v1";
        script.replace(script.find(v1_value), v1_value.size(), "U04S_VALUE_v2");
        script.replace(script.find(v1_mpn), v1_mpn.size(), "U04S_MPN_v2");
        write(scan / "stub" / "plugin.py", script);

        // 同 provider/external/target、新 operation_id：同源真实更新
        auto second = importer.run(lcsc01_request(package_id, external_id, "u04b2u-second"));
        if (!second)
            MESSAGE("second staged import failed: ", second.error().format_message());
        REQUIRE(second.has_value());
        CHECK(second->value("ok", false));
        CHECK_FALSE(second->value("noop", false));   // 产物真变了，不是 no-op
        CHECK(second->value("symbol_id", std::string("")) == symbol_id);   // UUID 不变

        {
            auto session = db->session();
            // 用真实库 source_key 定位符号文件所在的库行
            auto library = storage::LibraryRepository(session).find_by_source_key(
                storage::existing_source_key(symbol_file));
            REQUIRE(library.has_value());
            CHECK(library->component_library_id == package_id);
            auto row = storage::SymbolRepository(session).find_by_id(symbol_id);
            REQUIRE(row.has_value());
            CHECK(row->library_id() == library->id);
            CHECK(row->name() == final_name);   // 同名：不 rename
            CHECK(row->default_value() == "U04S_VALUE_v2");
            CHECK(row->mpn() == "U04S_MPN_v2");
            auto reference = row->property("reference");
            REQUIRE(reference.has_value());
            CHECK(*reference == "U");
            auto link = storage::RelationshipRepository(session).find_footprint_for_symbol(symbol_id);
            REQUIRE(link.has_value());
            REQUIRE(link->has_value());
            CHECK(**link == footprint_uuid);   // link 仍匹配首轮封装
        }
        CHECK(count_rows(*db, "symbol_footprint_links") == 1);   // 单一 link
        REQUIRE(fs::exists(fp_dir / "LCSC.pretty" / "STUBFP.kicad_mod"));

        // 符号文件确实换成了 v2 产物
        const std::string file_v2 = read(symbol_file);
        CHECK(file_v2 != file_v1);
        CHECK(file_v2.find("U04S_VALUE_v2") != std::string::npos);
        CHECK(file_v2.find("U04S_MPN_v2") != std::string::npos);
        CHECK(file_v2.find("U04S_VALUE_v1") == std::string::npos);
        CHECK(file_v2.find("U04S_MPN_v1") == std::string::npos);

        CHECK(count_rows(*db, "import_sources") == 1);
        CHECK(count_rows(*db, "import_operations") == 2);

        // 红：同源更新后的 Unknown 行要按最终来源字段归类为 custom
        {
            auto session = db->session();
            auto row = storage::SymbolRepository(session).find_by_id(symbol_id);
            REQUIRE(row.has_value());
            CHECK(row->component_type_id == custom);
        }
    };

    SUBCASE("name")
    {
        // name 不变；Value/MPN 变化产生新 digest，更新真实发生
        exercise("C914", u04a_config(nlohmann::json::array(
                                     {u04a_rule("u04b2u-name", "name", "^STUB_C914$", custom)}),
                                     nlohmann::json::array(), 1));
    }

    SUBCASE("value")
    {
        exercise("C915", u04a_config(
                             nlohmann::json::array(),
                             nlohmann::json::array({u04a_exception("u04b2u-value", "value",
                                                                   "U04S_VALUE_v2", custom)}),
                             1));
    }

    SUBCASE("model")
    {
        exercise("C916", u04a_config(nlohmann::json::array(
                                     {u04a_rule("u04b2u-model", "model", "^U04S_MPN_v2$", custom)}),
                                     nlohmann::json::array(), 1));
    }

    SUBCASE("empty existing type")
    {
        exercise("C917", u04a_config(nlohmann::json::array(
                                     {u04a_rule("u04b2u-empty", "name", "^STUB_C917$", custom)}),
                                     nlohmann::json::array(), 1), true);
    }
}

// ------------------------------------------------------------
// U04-B2：同源真实更新必须逐字保留已知类型（builtin / custom / legacy raw）。
// 前提全绿：首轮空配置真实导入后通过真实仓储标记类型；按「最终 v2 value」
// 精确特例安装 matched_target（与受保护类型不同），真实核心评估确命中
// matched_target；脚本换成 v2、新 operation_id，产物真变（非 noop）。
// 绿：更新分支保留行上已有类型，不被改写。
// ------------------------------------------------------------
TEST_CASE_FIXTURE(LibraryFixture,
                  "U04-B2 staged: genuine updates preserve known builtin custom and legacy types")
{
    if (!audit_python_available())
    {
        WARN("python not available — staged import test skipped");
        return;
    }

    auto& registry = core::TypeRegistry::instance();
    registry.bind_component_types_path((temp.path() / "component_types.json").string());
    // 两个不同的 custom：一个作为受保护类型，一个作为规则命中的 matched_target
    auto kept = registry.add_component_type_persistent(
        core::TypeEntry{"", "U04B2Keep", "", ""});
    REQUIRE(kept.has_value());
    auto aim = registry.add_component_type_persistent(
        core::TypeEntry{"", "U04B2Aim", "", ""});
    REQUIRE(aim.has_value());

    std::string script = LCSC01_STUB_PLUGIN_PY;
    const std::string fp_needle = "(property \"Footprint\" \"old:fp\")";
    REQUIRE(count_occurrences(script, fp_needle) == 1);
    script.replace(script.find(fp_needle), fp_needle.size(),
                   "(property \"Footprint\" \"old:fp\") (property \"Value\" \"U04S_VALUE_v1\")"
                   " (property \"MPN\" \"U04S_MPN_v1\")");

    auto root = temp.path() / "u04b2k";
    auto sym_dir = root / "symbols";
    auto fp_dir = root / "footprints";
    fs::create_directories(sym_dir);
    fs::create_directories(fp_dir);
    auto package_id = lcsc01_register_package(*db, "U04B2KPKG", sym_dir.string(), fp_dir.string());

    auto scan = temp.path() / "plugins_u04b2k";
    write(scan / "stub" / "manifest.json", STUB_PLUGIN_MANIFEST);
    write(scan / "stub" / "plugin.py", script);
    plugin::PluginManager manager({scan});
    manager.discover();

    api::StagedImporter importer(*db, manager, &matching_store);
    REQUIRE(matching_store.save(u04a_config(nlohmann::json::array()), 0).has_value());

    auto exercise = [&](const std::string& external_id, const std::string& protected_id,
                        const std::string& matched_target)
    {
        REQUIRE(protected_id != matched_target);
        const std::string final_name = "STUB_" + external_id;
        const fs::path symbol_file = sym_dir / "LCSC.kicad_sym";

        // 首轮：空配置真实导入（落 Unknown），产物文件留下 v1 快照
        auto first = importer.run(lcsc01_request(package_id, external_id, "u04b2k-first"));
        if (!first)
            MESSAGE("first staged import failed: ", first.error().format_message());
        REQUIRE(first.has_value());
        CHECK(first->value("ok", false));
        const std::string symbol_id = first->value("symbol_id", std::string(""));
        const std::string footprint_uuid = first->value("footprint_id", std::string(""));
        REQUIRE_FALSE(symbol_id.empty());
        REQUIRE_FALSE(footprint_uuid.empty());
        REQUIRE(fs::exists(symbol_file));
        const std::string file_v1 = read(symbol_file);
        {
            auto session = db->session();
            storage::SymbolRepository repo(session);
            auto row = repo.find_by_id(symbol_id);
            REQUIRE(row.has_value());
            REQUIRE(row->component_type_id == "Unknown");   // 前提：首轮落 Unknown
            // 通过真实仓储标记受保护类型，其它字段原样保留
            row->component_type_id = protected_id;
            REQUIRE(repo.update(*row).has_value());
        }

        // 按「最终 v2 value」精确特例安装规则：matched_target 与受保护类型不同
        auto installed = matching_store.save(
            u04a_config(nlohmann::json::array(),
                        nlohmann::json::array({u04a_exception("u04b2k-keep", "value",
                                                              "U04S_VALUE_v2", matched_target)}),
                        1),
            1);
        if (!installed)
            MESSAGE("rule install failed: ", installed.error().format_message());
        REQUIRE(installed.has_value());
        CHECK(*installed == 2);

        // 绿前提：最终字段样本确实命中 matched_target，而不是受保护类型
        core::Symbol expected;
        expected.set_name(final_name);
        expected.set_default_value("U04S_VALUE_v2");
        expected.set_mpn("U04S_MPN_v2");
        expected.set_property("reference", "U");
        const auto decision =
            matching_store.current()->evaluate(MatchSample::from_symbol(expected));
        REQUIRE(decision.status == MatchStatus::Matched);
        REQUIRE(decision.type_id == matched_target);
        REQUIRE(decision.type_id != protected_id);

        // 脚本换成 v2 + 新 operation_id：同源真实更新，产物真变
        REQUIRE(count_occurrences(script, "U04S_VALUE_v1") == 1);
        REQUIRE(count_occurrences(script, "U04S_MPN_v1") == 1);
        const std::string v1_value = "U04S_VALUE_v1";
        const std::string v1_mpn = "U04S_MPN_v1";
        script.replace(script.find(v1_value), v1_value.size(), "U04S_VALUE_v2");
        script.replace(script.find(v1_mpn), v1_mpn.size(), "U04S_MPN_v2");
        write(scan / "stub" / "plugin.py", script);

        auto second = importer.run(lcsc01_request(package_id, external_id, "u04b2k-second"));
        if (!second)
            MESSAGE("second staged import failed: ", second.error().format_message());
        REQUIRE(second.has_value());
        CHECK(second->value("ok", false));
        CHECK_FALSE(second->value("noop", false));
        CHECK(second->value("symbol_id", std::string("")) == symbol_id);   // UUID 不变
        REQUIRE(second->contains("warnings"));
        REQUIRE((*second)["warnings"].is_array());
        CHECK((*second)["warnings"].empty());

        const std::string returned_fp = second->value("footprint_id", std::string(""));
        REQUIRE_FALSE(returned_fp.empty());

        {
            auto session = db->session();
            auto library = storage::LibraryRepository(session).find_by_source_key(
                storage::existing_source_key(symbol_file));
            REQUIRE(library.has_value());
            CHECK(library->component_library_id == package_id);
            auto row = storage::SymbolRepository(session).find_by_id(symbol_id);
            REQUIRE(row.has_value());
            CHECK(row->library_id() == library->id);
            CHECK(row->name() == final_name);
            CHECK(row->default_value() == "U04S_VALUE_v2");   // 来源确为 v2
            CHECK(row->mpn() == "U04S_MPN_v2");
            auto link = storage::RelationshipRepository(session).find_footprint_for_symbol(symbol_id);
            REQUIRE(link.has_value());
            REQUIRE(link->has_value());
            CHECK(**link == footprint_uuid);   // link 仍匹配首轮封装
            auto returned = storage::FootprintRepository(session).find_by_id(returned_fp);
            REQUIRE(returned.has_value());     // 返回的封装真实存在
            // 绿：已知类型逐字保留，不被改写
            CHECK(row->component_type_id == protected_id);
        }
        CHECK(count_rows(*db, "symbol_footprint_links") == 1);   // 单一 link

        // 符号文件确实变化且为 v2 产物
        const std::string file_v2 = read(symbol_file);
        CHECK(file_v2 != file_v1);
        CHECK(file_v2.find("U04S_VALUE_v2") != std::string::npos);
        CHECK(file_v2.find("U04S_MPN_v1") == std::string::npos);

        CHECK(count_rows(*db, "import_sources") == 1);
        CHECK(count_rows(*db, "import_operations") == 2);
    };

    SUBCASE("builtin")
    {
        exercise("C924", "Resistor", "Capacitor");
    }

    SUBCASE("custom")
    {
        exercise("C925", *kept, *aim);
    }

    SUBCASE("legacy")
    {
        // 原始 ID 不在注册表：注册表查不到，但 DB 行上必须逐字保留
        exercise("C926", "LegacyFromOlderConfig", "Capacitor");
    }
}

// ------------------------------------------------------------
// U04-B2：坏匹配配置挡住全新操作、历史成功回放不受插件与健康状态影响。
// 前提全绿：fixture 已装健康默认种子，req1 真实导入成功（来源/操作日志各一条，
// content_digest/request_digest/result_json 均为真记录）；坏 JSON load 被拒后
// load_error 非空、current 仍持有最后有效快照、业务租约领取失败。
// 脚本临时换成必抛 Python 后，同 req1 只走历史回放并逐字复用原结果 ——
// 证明回放判定发生在插件运行与配置健康之前。
// 红（本轮不修产品）：恢复有效脚本后，坏配置下的全新 run 仍照常提交；
// 恢复配置后重试同 op 只能回放旧提交，CHECK_FALSE(replayed) 为红。
// ------------------------------------------------------------
TEST_CASE_FIXTURE(LibraryFixture,
                  "U04-B2 staged: bad matching config blocks fresh operations but preserves "
                  "successful replay")
{
    if (!audit_python_available())
    {
        WARN("python not available — staged import test skipped");
        return;
    }

    auto root = temp.path() / "u04b2h";
    auto sym_dir = root / "symbols";
    auto fp_dir = root / "footprints";
    fs::create_directories(sym_dir);
    fs::create_directories(fp_dir);
    auto package_id = lcsc01_register_package(*db, "U04B2HPKG", sym_dir.string(), fp_dir.string());

    auto scan = temp.path() / "plugins_u04b2h";
    write(scan / "stub" / "manifest.json", STUB_PLUGIN_MANIFEST);
    write(scan / "stub" / "plugin.py", LCSC01_STUB_PLUGIN_PY);
    plugin::PluginManager manager({scan});
    manager.discover();

    api::StagedImporter importer(*db, manager, &matching_store);

    // ---- 1. 健康默认种子：req1 真实导入成功，来源/操作日志落真记录 ----
    const fs::path symbol_file = sym_dir / "LCSC.kicad_sym";
    const fs::path footprint_file = fp_dir / "LCSC.pretty" / "STUBFP.kicad_mod";
    const auto req1 = lcsc01_request(package_id, "C924", "u04-b2-health-first");
    auto first = importer.run(req1);
    if (!first)
        MESSAGE("first staged import failed: ", first.error().format_message());
    REQUIRE(first.has_value());
    CHECK(first->value("ok", false));

    const std::string first_symbol_id = first->value("symbol_id", std::string(""));
    const std::string first_footprint_id = first->value("footprint_id", std::string(""));
    REQUIRE_FALSE(first_symbol_id.empty());
    REQUIRE_FALSE(first_footprint_id.empty());
    REQUIRE(fs::exists(symbol_file));
    REQUIRE(fs::exists(footprint_file));
    const std::string symbol_bytes_first = read(symbol_file);
    const std::string footprint_bytes_first = read(footprint_file);
    CHECK_FALSE(symbol_bytes_first.empty());
    CHECK_FALSE(footprint_bytes_first.empty());
    CHECK(audit_symbol_links(*db, first_symbol_id).size() == 1);

    {
        auto session = db->session();
        auto link =
            storage::RelationshipRepository(session).find_footprint_for_symbol(first_symbol_id);
        REQUIRE(link.has_value());
        REQUIRE(link->has_value());
        CHECK(**link == first_footprint_id);   // 真实单条关联指向返回的封装
    }

    // 真实 6 表计数（count_rows 查询失败返回 -1，>=0 同时排除假查询）；两日志表各一条
    REQUIRE(count_rows(*db, "libraries") >= 0);
    REQUIRE(count_rows(*db, "symbols") >= 0);
    REQUIRE(count_rows(*db, "footprints") >= 0);
    REQUIRE(count_rows(*db, "symbol_footprint_links") >= 0);
    REQUIRE(count_rows(*db, "import_sources") >= 0);
    REQUIRE(count_rows(*db, "import_operations") >= 0);
    REQUIRE(count_rows(*db, "import_sources") == 1);
    REQUIRE(count_rows(*db, "import_operations") == 1);
    const int libraries_before = count_rows(*db, "libraries");
    const int symbols_before = count_rows(*db, "symbols");
    const int footprints_before = count_rows(*db, "footprints");
    const int links_before = count_rows(*db, "symbol_footprint_links");

    // 会话已释放才能调用自取会话的 helper：逐字记录来源摘要与操作日志
    const std::string source_digest =
        audit_scalar_text(*db, "SELECT content_digest FROM import_sources LIMIT 1");
    REQUIRE_FALSE(source_digest.empty());
    const std::string op1_digest =
        audit_scalar_text(*db, "SELECT request_digest FROM import_operations "
                               "WHERE id = 'u04-b2-health-first'");
    REQUIRE_FALSE(op1_digest.empty());
    const std::string op1_json =
        audit_scalar_text(*db, "SELECT result_json FROM import_operations "
                               "WHERE id = 'u04-b2-health-first'");
    REQUIRE_FALSE(op1_json.empty());
    CHECK(nlohmann::json::parse(op1_json) == *first);

    // ---- 2. 坏 JSON：load 被拒，current 仍是最后有效快照，业务租约领不到 ----
    const std::string bad_config = "{ this is not json";
    write(matching_config, bad_config);
    auto bad_load = matching_store.load(matching_config.string());
    if (!bad_load)
        MESSAGE("bad config load failed as expected: ", bad_load.error().format_message());
    REQUIRE_FALSE(bad_load.has_value());
    CHECK_FALSE(matching_store.load_error().empty());
    REQUIRE(matching_store.current() != nullptr);
    CHECK_FALSE(matching_store.acquire_business_snapshot().has_value());

    // ---- 3. 历史回放先于插件与健康判定：必抛脚本下同 req1 仍回放原结果 ----
    const std::string throwing_script =
        "raise RuntimeError(\"u04-b2 replay must not run the plugin\")\n";
    write(scan / "stub" / "plugin.py", throwing_script);
    auto replay = importer.run(req1);
    if (!replay)
        MESSAGE("replay failed: ", replay.error().format_message());
    REQUIRE(replay.has_value());
    CHECK(replay->value("replayed", false));
    {
        nlohmann::json replay_core = *replay;
        replay_core.erase("replayed");
        CHECK(replay_core == *first);
    }
    CHECK(read(symbol_file) == symbol_bytes_first);
    CHECK(read(footprint_file) == footprint_bytes_first);
    CHECK(count_rows(*db, "libraries") == libraries_before);
    CHECK(count_rows(*db, "symbols") == symbols_before);
    CHECK(count_rows(*db, "footprints") == footprints_before);
    CHECK(count_rows(*db, "symbol_footprint_links") == links_before);
    CHECK(count_rows(*db, "import_sources") == 1);
    CHECK(count_rows(*db, "import_operations") == 1);
    CHECK(audit_scalar_text(*db, "SELECT content_digest FROM import_sources LIMIT 1") ==
          source_digest);
    CHECK(audit_scalar_text(*db, "SELECT request_digest FROM import_operations "
                                 "WHERE id = 'u04-b2-health-first'") == op1_digest);
    CHECK(audit_scalar_text(*db, "SELECT result_json FROM import_operations "
                                 "WHERE id = 'u04-b2-health-first'") == op1_json);
    CHECK(read(matching_config) == bad_config);   // 坏配置原文不动

    // ---- 4. 恢复有效脚本：坏配置下的全新 run 不得提交（红：当前 run 忽略仓储健康） ----
    write(scan / "stub" / "plugin.py", LCSC01_STUB_PLUGIN_PY);
    REQUIRE(read(scan / "stub" / "plugin.py") == LCSC01_STUB_PLUGIN_PY);
    const auto req2 = lcsc01_request(package_id, "C925", "u04-b2-health-fresh");
    auto fresh = importer.run(req2);
    CHECK_FALSE(fresh.has_value());   // 红：当前 run 忽略匹配仓储，坏配置下照常提交
    if (!fresh)
    {
        CHECK(fresh.error().kind() == util::Error::Kind::ServiceError);
        CHECK(fresh.error().format_message().find("matching config") != std::string::npos);
    }
    CHECK(read(symbol_file) == symbol_bytes_first);
    CHECK(read(footprint_file) == footprint_bytes_first);
    CHECK(count_rows(*db, "libraries") == libraries_before);
    CHECK(count_rows(*db, "symbols") == symbols_before);            // 红：全新 run 已提交
    CHECK(count_rows(*db, "footprints") == footprints_before);
    CHECK(count_rows(*db, "symbol_footprint_links") == links_before);
    CHECK(count_rows(*db, "import_sources") == 1);
    CHECK(count_rows(*db, "import_operations") == 1);   // 新操作记录数为 0
    CHECK(read(matching_config) == bad_config);
    CHECK(audit_scalar_text(*db, "SELECT content_digest FROM import_sources LIMIT 1") ==
          source_digest);
    CHECK(audit_scalar_text(*db, "SELECT request_digest FROM import_operations "
                                 "WHERE id = 'u04-b2-health-first'") == op1_digest);
    CHECK(audit_scalar_text(*db, "SELECT result_json FROM import_operations "
                                 "WHERE id = 'u04-b2-health-first'") == op1_json);

    // ---- 5. 恢复配置：重试同 op（红：旧错误提交只能被回放，replayed=true） ----
    write(matching_config, read(fs::path(KFORGE_TEST_PROJECT_ROOT) / "config/component_type_matching.json"));
    auto healed = matching_store.load(matching_config.string());
    if (!healed)
        MESSAGE("config restore load failed: ", healed.error().format_message());
    REQUIRE(healed.has_value());
    CHECK(matching_store.load_error().empty());
    REQUIRE(matching_store.acquire_business_snapshot().has_value());

    auto retry = importer.run(req2);
    if (!retry)
        MESSAGE("retry failed: ", retry.error().format_message());
    REQUIRE(retry.has_value());
    CHECK_FALSE(retry->value("replayed", false));   // 红：step 4 已提交，这里只能回放
    CHECK_FALSE(retry->value("noop", false));
    CHECK(retry->value("symbol_id", std::string("")) != first_symbol_id);
    CHECK(retry->value("footprint_reference", std::string("")) == "LCSC:STUBFP");
    CHECK(count_rows(*db, "import_sources") == 2);
    CHECK(count_rows(*db, "import_operations") == 2);

    const std::string retry_symbol_id = retry->value("symbol_id", std::string(""));
    REQUIRE_FALSE(retry_symbol_id.empty());
    const std::string retry_footprint_id = retry->value("footprint_id", std::string(""));
    REQUIRE_FALSE(retry_footprint_id.empty());

    // op2 日志真实记录；回放返回值去掉 replayed 后与日志逐字一致
    const std::string op2_json =
        audit_scalar_text(*db, "SELECT result_json FROM import_operations "
                               "WHERE id = 'u04-b2-health-fresh'");
    REQUIRE_FALSE(op2_json.empty());
    {
        nlohmann::json retry_core = *retry;
        retry_core.erase("replayed");
        CHECK(nlohmann::json::parse(op2_json) == retry_core);
    }

    // 新符号/来源/关联真实匹配；FP 同名复用不新增行，不断言封装数量
    CHECK(audit_scalar_text(*db,
                            "SELECT symbol_id FROM import_sources WHERE external_id = 'C925'") ==
          retry_symbol_id);
    CHECK(audit_symbol_links(*db, retry_symbol_id).size() == 1);
    std::string retry_library_id;
    {
        auto session = db->session();
        auto row = storage::SymbolRepository(session).find_by_id(retry_symbol_id);
        REQUIRE(row.has_value());
        CHECK(row->name() == "STUB_C925");
        auto link = storage::RelationshipRepository(session).find_footprint_for_symbol(retry_symbol_id);
        REQUIRE(link.has_value());
        REQUIRE(link->has_value());
        CHECK(**link == retry_footprint_id);

        // 来源身份是符号库 libraries UUID，不是包 component_libraries UUID：
        // 经既有 source_key 方式查真实库行核对，会话结束后再与
        // import_sources.target_library_id 对账
        auto library = storage::LibraryRepository(session).find_by_source_key(
            storage::existing_source_key(symbol_file));
        REQUIRE(library.has_value());
        retry_library_id = row->library_id();
        CHECK(retry_library_id == library->id);
        CHECK(library->component_library_id == package_id);
        CHECK(storage::source_key(library->file_path) ==
              storage::existing_source_key(symbol_file));

        // 首轮 symbol/UUID/link 逐字保留
        auto first_row = storage::SymbolRepository(session).find_by_id(first_symbol_id);
        REQUIRE(first_row.has_value());
        CHECK(first_row->name() == "STUB_C924");
        auto first_link =
            storage::RelationshipRepository(session).find_footprint_for_symbol(first_symbol_id);
        REQUIRE(first_link.has_value());
        REQUIRE(first_link->has_value());
        CHECK(**first_link == first_footprint_id);
    }
    REQUIRE_FALSE(retry_library_id.empty());
    CHECK(audit_scalar_text(*db, "SELECT target_library_id FROM import_sources "
                                 "WHERE external_id = 'C925'") == retry_library_id);
    CHECK(audit_symbol_links(*db, first_symbol_id).size() == 1);
}

TEST_CASE_FIXTURE(U04AFixture, "U04-A matching reads the four real source fields and never invents a reference")
{
    const std::string json = u04a_config(nlohmann::json::array({
        u04a_rule("by-name", "name", "^BYNAME$", "Resistor"),
        u04a_rule("by-value", "value", "^10k$", "Capacitor"),
        u04a_rule("by-model", "model", "^LM358$", "OpAmp"),
        u04a_rule("by-reference", "reference", "^R[0-9?]*$", "Resistor"),
    }));
    const auto snapshot = u04a_snapshot(json);

    // 符号 → 样本：四个字段来自真实来源（name / default_value / mpn / 实际 reference 属性）
    core::Symbol symbol;
    symbol.set_name("BYNAME");
    symbol.set_default_value("10k");
    symbol.set_mpn("LM358");
    symbol.set_property("reference", "R?");
    const MatchSample sample = MatchSample::from_symbol(symbol);
    REQUIRE(sample.name.has_value());
    CHECK(*sample.name == "BYNAME");
    REQUIRE(sample.value.has_value());
    CHECK(*sample.value == "10k");
    REQUIRE(sample.model.has_value());
    CHECK(*sample.model == "LM358");
    REQUIRE(sample.reference.has_value());
    CHECK(*sample.reference == "R?");

    // 四个字段同时命中、类型各不相同 = conflict，依据一条不少（不按顺序挑一条）
    auto decision = snapshot->evaluate(sample);
    REQUIRE(decision.status == MatchStatus::Conflict);
    CHECK(decision.type_id.empty());
    CHECK(decision.evidence.size() == 4);
    CHECK(decision.reason.find("conflicting") != std::string::npos);

    // 每个字段单独都能命中自己的规则
    MatchSample one;
    one.name = "BYNAME";
    decision = snapshot->evaluate(one);
    REQUIRE(decision.status == MatchStatus::Matched);
    CHECK(decision.type_id == "Resistor");
    REQUIRE(decision.evidence.size() == 1);
    CHECK(decision.evidence.front().source == MatchEvidenceSource::Rule);
    CHECK(decision.evidence.front().id == "by-name");
    CHECK(decision.evidence.front().field == MatchField::Name);
    CHECK(decision.evidence.front().text == "BYNAME");

    one = MatchSample{};
    one.value = "10k";
    CHECK(snapshot->evaluate(one).type_id == "Capacitor");
    one = MatchSample{};
    one.model = "LM358";
    CHECK(snapshot->evaluate(one).type_id == "OpAmp");
    one = MatchSample{};
    one.reference = "R12";
    decision = snapshot->evaluate(one);
    CHECK(decision.type_id == "Resistor");
    REQUIRE(decision.evidence.size() == 1);
    CHECK(decision.evidence.front().id == "by-reference");
    CHECK(decision.evidence.front().field == MatchField::Reference);
    CHECK(decision.evidence.front().text == "R12");

    // reference 只看实际属性：只有 name/reference_prefix 的符号没有这个字段
    core::Symbol without_reference;
    without_reference.set_name("R123");
    without_reference.set_reference_prefix("R");
    without_reference.component_type_id = "Unknown";
    const MatchSample missing = MatchSample::from_symbol(without_reference);
    CHECK_FALSE(missing.reference.has_value());
    decision = snapshot->evaluate(missing);
    CHECK(decision.status == MatchStatus::Unmatched);  // 名字不是位号来源，不许兜底
    CHECK(decision.type_id.empty());

    // 「字段缺失」和「字段是空串」是两回事：^$ 只对后者成立，.* 也不匹配缺失字段
    const auto empty_snapshot = u04a_snapshot(
        u04a_config(nlohmann::json::array({u04a_rule("empty", "reference", "^$", "TestPoint")})));
    MatchSample explicit_empty;
    explicit_empty.reference = std::string();
    CHECK(empty_snapshot->evaluate(explicit_empty).type_id == "TestPoint");
    MatchSample absent;
    CHECK(empty_snapshot->evaluate(absent).status == MatchStatus::Unmatched);

    const auto any_snapshot = u04a_snapshot(
        u04a_config(nlohmann::json::array({u04a_rule("any", "reference", ".*", "TestPoint")})));
    CHECK(any_snapshot->evaluate(absent).status == MatchStatus::Unmatched);
    CHECK(any_snapshot->evaluate(explicit_empty).type_id == "TestPoint");
}

TEST_CASE_FIXTURE(U04AFixture, "U04-A exact exceptions beat every regex and stay case sensitive")
{
    const std::string json = u04a_config(
        // 两条规则都区分大小写：这样下面「小写没命中特例」只能由特例本身的大小写语义解释
        nlohmann::json::array({
            u04a_rule("regex-name", "name", "SPECIAL_[0-9]+", "Resistor", 10, true, true),
            u04a_rule("fallback", "name", ".*", "Capacitor", 0, true, true),
        }),
        nlohmann::json::array({u04a_exception("exact-name", "name", "SPECIAL_7", "Switch")}));
    const auto snapshot = u04a_snapshot(json);

    // 特例命中后不再评估正则：否则这里会走到正则，按最高 priority 得到 Resistor
    // （regex-name 是 priority 10，fallback 是 0）—— 断言看到的是 Switch 才说明特例优先
    MatchSample sample;
    sample.name = "SPECIAL_7";
    auto decision = snapshot->evaluate(sample);
    REQUIRE(decision.status == MatchStatus::Matched);
    CHECK(decision.type_id == "Switch");
    REQUIRE(decision.evidence.size() == 1);
    CHECK(decision.evidence.front().source == MatchEvidenceSource::Exception);
    CHECK(decision.evidence.front().id == "exact-name");
    CHECK(decision.evidence.front().text == "SPECIAL_7");

    // 特例区分大小写：小写走正则
    sample.name = "special_7";
    decision = snapshot->evaluate(sample);
    REQUIRE(decision.status == MatchStatus::Matched);
    CHECK(decision.type_id == "Capacitor");  // 只有兜底规则命中

    // 特例不 trim：前后加空格就不再是同一个键，由正则接管（依据不再是特例）
    sample.name = " SPECIAL_7 ";
    decision = snapshot->evaluate(sample);
    REQUIRE(decision.status == MatchStatus::Matched);
    CHECK(decision.evidence.front().source == MatchEvidenceSource::Rule);
    CHECK(decision.evidence.front().id == "regex-name");

    // 没有特例时按最高数值 priority 走正则（10 胜过 0）
    sample.name = "SPECIAL_7X";
    decision = snapshot->evaluate(sample);
    REQUIRE(decision.status == MatchStatus::Matched);
    CHECK(decision.type_id == "Resistor");
    CHECK(decision.evidence.front().id == "regex-name");

    // 精确键里的特殊字符按原文比较，不做正则解释
    const auto literal = u04a_snapshot(u04a_config(
        nlohmann::json::array({u04a_rule("regex-literal", "value", "a+b[c]", "Capacitor")}),
        nlohmann::json::array({u04a_exception("exact-literal", "value", "a+b[c]|d", "Fuse")})));
    MatchSample special;
    special.value = "a+b[c]|d";
    decision = literal->evaluate(special);
    REQUIRE(decision.status == MatchStatus::Matched);
    CHECK(decision.type_id == "Fuse");
    special.value = "aaabc";  // 正则 a+b[c] 的形状：说明两边用的是不同语义
    CHECK(literal->evaluate(special).type_id == "Capacitor");

    // 跨字段的特例同时命中不同类型 = conflict
    const auto cross = u04a_snapshot(u04a_config(
        nlohmann::json::array(),
        nlohmann::json::array({u04a_exception("ex-name", "name", "X1", "Resistor"),
                               u04a_exception("ex-value", "value", "X1", "Capacitor")})));
    MatchSample both;
    both.name = "X1";
    both.value = "X1";
    decision = cross->evaluate(both);
    REQUIRE(decision.status == MatchStatus::Conflict);
    CHECK(decision.type_id.empty());
    CHECK(decision.evidence.size() == 2);

    // 跨字段命中同一类型 = 成功，并带回全部依据
    const auto same = u04a_snapshot(u04a_config(
        nlohmann::json::array(),
        nlohmann::json::array({u04a_exception("ex-name", "name", "X1", "Resistor"),
                               u04a_exception("ex-value", "value", "X1", "Resistor")})));
    decision = same->evaluate(both);
    REQUIRE(decision.status == MatchStatus::Matched);
    CHECK(decision.type_id == "Resistor");
    CHECK(decision.evidence.size() == 2);

    // disabled 特例不参与匹配
    const auto disabled = u04a_snapshot(u04a_config(
        nlohmann::json::array(),
        nlohmann::json::array({u04a_exception("off", "name", "X1", "Resistor", false)})));
    CHECK(disabled->evaluate(both).status == MatchStatus::Unmatched);
}

TEST_CASE_FIXTURE(U04AFixture, "U04-A regex search casing and numeric priority decide the winner")
{
    // regex_search：不写锚就是子串匹配，写 ^$ 才要求全文
    const auto search = u04a_snapshot(
        u04a_config(nlohmann::json::array({u04a_rule("sub", "name", "R[0-9]+", "Resistor")})));
    MatchSample sample;
    sample.name = "MYR12X";
    CHECK(search->evaluate(sample).type_id == "Resistor");
    const auto anchored = u04a_snapshot(
        u04a_config(nlohmann::json::array({u04a_rule("full", "name", "^R[0-9]+$", "Resistor")})));
    CHECK(anchored->evaluate(sample).status == MatchStatus::Unmatched);
    sample.name = "R12";
    CHECK(anchored->evaluate(sample).type_id == "Resistor");

    // case_sensitive=false 才加 icase
    MatchSample lower;
    lower.reference = "r?";
    const auto insensitive = u04a_snapshot(u04a_config(
        nlohmann::json::array({u04a_rule("i", "reference", "^R[0-9?]*$", "Resistor", 0, true, false)})));
    CHECK(insensitive->evaluate(lower).type_id == "Resistor");
    const auto sensitive = u04a_snapshot(u04a_config(
        nlohmann::json::array({u04a_rule("s", "reference", "^R[0-9?]*$", "Resistor", 0, true, true)})));
    CHECK(sensitive->evaluate(lower).status == MatchStatus::Unmatched);
    lower.reference = "R?";
    CHECK(sensitive->evaluate(lower).type_id == "Resistor");

    // 最高数值 priority 胜出：比的是大小（含 int32 最小值），不是绝对值也不是列表顺序
    const auto priority = u04a_snapshot(u04a_config(nlohmann::json::array({
        u04a_rule("low", "reference", "^R", "Capacitor", -10),
        u04a_rule("high", "reference", "^R", "Resistor", -5),
        u04a_rule("lowest", "reference", "^R", "Fuse", -2147483647 - 1),
    })));
    MatchSample reference;
    reference.reference = "R1";
    auto decision = priority->evaluate(reference);
    REQUIRE(decision.status == MatchStatus::Matched);
    CHECK(decision.type_id == "Resistor");
    REQUIRE(decision.evidence.size() == 1);
    CHECK(decision.evidence.front().id == "high");
    CHECK(decision.evidence.front().priority == -5);

    // 同级同型：成功并返回全部依据
    const auto same = u04a_snapshot(u04a_config(nlohmann::json::array({
        u04a_rule("a", "reference", "^R", "Resistor", 3),
        u04a_rule("b", "reference", "^R", "Resistor", 3),
    })));
    decision = same->evaluate(reference);
    REQUIRE(decision.status == MatchStatus::Matched);
    CHECK(decision.type_id == "Resistor");
    CHECK(decision.evidence.size() == 2);

    // 同级异型：显式冲突，不按列表顺序取第一条
    const auto conflict = u04a_snapshot(u04a_config(nlohmann::json::array({
        u04a_rule("first", "reference", "^R", "Capacitor", 3),
        u04a_rule("second", "reference", "^R", "Resistor", 3),
    })));
    decision = conflict->evaluate(reference);
    REQUIRE(decision.status == MatchStatus::Conflict);
    CHECK(decision.type_id.empty());
    CHECK(decision.evidence.size() == 2);

    // 低优先级的命中不参与：最高一级只有一个类型就是成功
    const auto mixed = u04a_snapshot(u04a_config(nlohmann::json::array({
        u04a_rule("top", "reference", "^R", "Resistor", 9),
        u04a_rule("below", "reference", "^R", "Capacitor", 8),
    })));
    decision = mixed->evaluate(reference);
    REQUIRE(decision.status == MatchStatus::Matched);
    CHECK(decision.type_id == "Resistor");

    // disabled 规则不参与匹配
    const auto disabled = u04a_snapshot(
        u04a_config(nlohmann::json::array({u04a_rule("off", "reference", "^R", "Resistor", 0, false)})));
    CHECK(disabled->evaluate(reference).status == MatchStatus::Unmatched);
}

TEST_CASE_FIXTURE(U04AFixture, "U04-A an empty rule set matches nothing at all")
{
    const auto snapshot = u04a_snapshot(u04a_config(nlohmann::json::array(), nlohmann::json::array()));
    CHECK(snapshot->referenced_type_ids().empty());
    MatchSample sample;
    sample.reference = "R?";
    const auto decision = snapshot->evaluate(sample);
    CHECK(decision.status == MatchStatus::Unmatched);
    CHECK(decision.type_id.empty());
    CHECK(decision.evidence.empty());
    CHECK(std::string(classifier::match_status_name(decision.status)) == "unmatched");
    CHECK(std::string(classifier::match_status_name(MatchStatus::Conflict)) == "conflict");
}

TEST_CASE_FIXTURE(U04AFixture, "U04-A the config parser rejects malformed definitions whole")
{
    auto rejects = [](const std::string& json, const std::string& needle)
    {
        auto compiled = classifier::compile_matching_config(json);
        if (compiled.has_value())
            MESSAGE("expected a rejection but the config compiled");
        REQUIRE_FALSE(compiled.has_value());
        MESSAGE("rejected with: ", compiled.error().format_message());
        if (!needle.empty())
            CHECK(compiled.error().message().find(needle) != std::string::npos);
    };

    const nlohmann::json rule = u04a_rule("r", "reference", "^R", "Resistor");
    const nlohmann::json exception = u04a_exception("e", "name", "X", "Resistor");
    const nlohmann::json good =
        nlohmann::json::parse(u04a_config(nlohmann::json::array({rule}), nlohmann::json::array({exception})));
    REQUIRE(classifier::compile_matching_config(good.dump()).has_value());

    auto patched = [](nlohmann::json entry, const std::string& key, const nlohmann::json& value)
    {
        entry[key] = value;
        return entry;
    };
    auto without = [](nlohmann::json entry, const std::string& key)
    {
        entry.erase(key);
        return entry;
    };
    auto with_rule = [&](const nlohmann::json& entry)
    {
        auto copy = good;
        copy["rules"] = nlohmann::json::array({entry});
        return copy.dump();
    };
    auto with_exception = [&](const nlohmann::json& entry)
    {
        auto copy = good;
        copy["exceptions"] = nlohmann::json::array({entry});
        return copy.dump();
    };

    // 整体形状
    rejects("not json at all", "invalid JSON");
    rejects("[1, 2, 3]", "JSON object");
    rejects(R"({"revision":0,"rules":[],"exceptions":[]})", "schema_version is missing");
    rejects(R"({"schema_version":2,"revision":0,"rules":[],"exceptions":[]})", "unsupported schema_version");
    rejects(R"({"schema_version":"1","revision":0,"rules":[],"exceptions":[]})",
            "schema_version must be an integer");
    rejects(R"({"schema_version":true,"revision":0,"rules":[],"exceptions":[]})",
            "schema_version must be an integer");
    rejects(R"({"schema_version":1.0,"revision":0,"rules":[],"exceptions":[]})",
            "schema_version must be an integer");
    rejects(R"({"schema_version":1,"rules":[],"exceptions":[]})", "revision is missing");
    rejects(R"({"schema_version":1,"revision":-1,"rules":[],"exceptions":[]})", "negative");
    rejects(R"({"schema_version":1,"revision":1.5,"rules":[],"exceptions":[]})", "revision must be an integer");
    rejects(R"({"schema_version":1,"revision":true,"rules":[],"exceptions":[]})", "revision must be an integer");
    rejects(R"({"schema_version":1,"revision":9007199254740992,"rules":[],"exceptions":[]})", "safe integer");
    rejects(R"({"schema_version":1,"revision":0,"exceptions":[]})", "rules must be an array");
    rejects(R"({"schema_version":1,"revision":0,"rules":[]})", "exceptions must be an array");
    rejects(u04a_config(rule), "rules must be an array");

    // 规则条目：缺字段、错类型、越界都拒绝整份配置
    rejects(with_rule(without(rule, "id")), "rules[0].id is missing");
    rejects(with_rule(patched(rule, "id", 7)), "rules[0].id must be a string");
    rejects(with_rule(patched(rule, "id", "")), "rules[0].id must not be empty");
    rejects(with_rule(without(rule, "enabled")), "rules[0].enabled is missing");
    rejects(with_rule(patched(rule, "enabled", "true")), "rules[0].enabled must be a boolean");
    rejects(with_rule(patched(rule, "field", "footprint")), "name/value/model/reference");
    rejects(with_rule(without(rule, "pattern")), "rules[0].pattern is missing");
    rejects(with_rule(without(rule, "case_sensitive")), "rules[0].case_sensitive is missing");
    rejects(with_rule(patched(rule, "case_sensitive", 1)), "rules[0].case_sensitive must be a boolean");
    rejects(with_rule(without(rule, "priority")), "rules[0].priority is missing");
    rejects(with_rule(patched(rule, "priority", 1.5)), "rules[0].priority must be an integer");
    rejects(with_rule(patched(rule, "priority", true)), "rules[0].priority must be an integer");
    rejects(with_rule(patched(rule, "priority", 2147483648LL)), "outside the int32 range");
    rejects(with_rule(patched(rule, "priority", -2147483649LL)), "outside the int32 range");
    rejects(with_rule(without(rule, "type_id")), "rules[0].type_id is missing");
    rejects(with_rule(patched(rule, "type_id", "")), "rules[0].type_id must not be empty");
    rejects(with_rule(patched(rule, "type_id", "custom:not-registered")), "not a loaded component type");
    rejects(with_rule(nlohmann::json("not an object")), "rules[0] must be an object");

    // 正则：坏表达式拒绝（引擎是 PCRE2，不是 ECMAScript）；disabled 条目一样编译，
    // 免得打开后才变坏
    rejects(with_rule(patched(rule, "pattern", "(")), "not a valid PCRE2 pattern");
    rejects(with_rule(patched(patched(rule, "enabled", false), "pattern", "(")),
            "not a valid PCRE2 pattern");

    // 特例条目
    rejects(with_exception(without(exception, "key")), "exceptions[0].key is missing");
    rejects(with_exception(patched(exception, "key", "")), "exceptions[0].key must not be empty");
    rejects(with_exception(without(exception, "enabled")), "exceptions[0].enabled is missing");
    rejects(with_exception(patched(exception, "field", "footprint")), "name/value/model/reference");
    rejects(with_exception(patched(exception, "type_id", "custom:not-registered")),
            "not a loaded component type");
    rejects(with_exception(nlohmann::json::array()), "exceptions[0] must be an object");

    // 重复 id：同一张表内、跨两张表、以及两条都 disabled 的重复都拒绝
    {
        auto copy = good;
        copy["rules"] = nlohmann::json::array({rule, u04a_rule("r", "value", "^X", "Capacitor")});
        rejects(copy.dump(), "duplicate id");
    }
    {
        auto copy = good;
        copy["exceptions"] = nlohmann::json::array({u04a_exception("r", "name", "X", "Capacitor")});
        rejects(copy.dump(), "duplicate id");
    }
    {
        auto copy = good;
        copy["rules"] = nlohmann::json::array(
            {patched(rule, "enabled", false),
             patched(u04a_rule("r", "value", "^X", "Capacitor"), "enabled", false)});
        rejects(copy.dump(), "duplicate id");
    }

    // 同 field + key 的重复特例拒绝（disabled 也一样）；不同 field 或不同大小写是合法的
    {
        auto copy = good;
        copy["exceptions"] = nlohmann::json::array(
            {u04a_exception("e1", "name", "X", "Resistor"), u04a_exception("e2", "name", "X", "Capacitor")});
        rejects(copy.dump(), "duplicates an existing exception");
    }
    {
        auto copy = good;
        copy["exceptions"] = nlohmann::json::array({u04a_exception("e1", "name", "X", "Resistor"),
                                                    u04a_exception("e2", "name", "X", "Capacitor", false)});
        rejects(copy.dump(), "duplicates an existing exception");
    }
    {
        auto copy = good;
        copy["exceptions"] = nlohmann::json::array(
            {u04a_exception("e1", "name", "X", "Resistor"), u04a_exception("e2", "value", "X", "Capacitor")});
        CHECK(classifier::compile_matching_config(copy.dump()).has_value());
    }
    {
        auto copy = good;
        copy["exceptions"] = nlohmann::json::array(
            {u04a_exception("e1", "name", "X", "Resistor"), u04a_exception("e2", "name", "x", "Capacitor")});
        CHECK(classifier::compile_matching_config(copy.dump()).has_value());
    }

    // 坏条目不能被丢掉后接受残缺数组：一条合法 + 一条坏 = 整份拒绝
    {
        auto copy = good;
        copy["rules"] = nlohmann::json::array({rule, patched(rule, "priority", 1.5)});
        rejects(copy.dump(), "rules[1].priority must be an integer");
    }

    // 未知的多余键被忽略（必需字段缺失仍会拒绝，键名打错不会静默变成另一条规则）
    {
        auto copy = good;
        copy["rules"][0]["note"] = "extra";
        CHECK(classifier::compile_matching_config(copy.dump()).has_value());
    }

    // priority 两端在 int32 全范围都合法
    CHECK(classifier::compile_matching_config(with_rule(patched(rule, "priority", 2147483647LL))).has_value());
    CHECK(classifier::compile_matching_config(with_rule(patched(rule, "priority", -2147483648LL))).has_value());

    // 容量：两张表各自 500 条，各自第 501 条拒绝
    {
        nlohmann::json many = nlohmann::json::array();
        for (int index = 0; index < 500; ++index)
            many.push_back(u04a_rule("rule-" + std::to_string(index), "reference", "^R", "Resistor"));
        CHECK(classifier::compile_matching_config(u04a_config(many)).has_value());
        many.push_back(u04a_rule("rule-500", "reference", "^R", "Resistor"));
        rejects(u04a_config(many), "too many rules");
    }
    {
        nlohmann::json many = nlohmann::json::array();
        for (int index = 0; index < 500; ++index)
            many.push_back(u04a_exception("exception-" + std::to_string(index), "name",
                                          "KEY-" + std::to_string(index), "Resistor"));
        CHECK(classifier::compile_matching_config(u04a_config(nlohmann::json::array(), many)).has_value());
        many.push_back(u04a_exception("exception-500", "name", "KEY-500", "Resistor"));
        rejects(u04a_config(nlohmann::json::array(), many), "too many exceptions");
    }

    // 模式 512 字节、特例键 4096 字节：刚好合法，多一字节拒绝
    CHECK(classifier::compile_matching_config(
              u04a_config(nlohmann::json::array({u04a_rule("long", "name", std::string(512, 'a'), "Resistor")})))
              .has_value());
    rejects(u04a_config(nlohmann::json::array(
                {u04a_rule("long", "name", std::string(513, 'a'), "Resistor")})),
            "pattern is 513 bytes");
    CHECK(classifier::compile_matching_config(u04a_config(
              nlohmann::json::array(),
              nlohmann::json::array({u04a_exception("long", "name", std::string(4096, 'k'), "Resistor")})))
              .has_value());
    rejects(u04a_config(nlohmann::json::array(),
                        nlohmann::json::array(
                            {u04a_exception("long", "name", std::string(4097, 'k'), "Resistor")})),
            "key is 4097 bytes");
}

TEST_CASE_FIXTURE(U04AFixture, "U04-A oversized source fields are refused instead of truncated")
{
    const auto snapshot =
        u04a_snapshot(u04a_config(nlohmann::json::array({u04a_rule("r", "reference", "^R", "Resistor")})));

    MatchSample sample;
    sample.reference = std::string(4096, 'R');  // 上限之内：正常评估
    auto decision = snapshot->evaluate(sample);
    REQUIRE(decision.status == MatchStatus::Matched);
    CHECK(decision.type_id == "Resistor");
    REQUIRE(decision.evidence.size() == 1);
    CHECK(decision.evidence.front().text.size() == 4096);  // 依据是原文，没有截断

    sample.reference = std::string(4097, 'R');
    decision = snapshot->evaluate(sample);
    CHECK(decision.status == MatchStatus::InputTooLong);
    CHECK(decision.type_id.empty());
    CHECK(std::string(classifier::match_status_name(decision.status)) == "input_too_long");
    CHECK(decision.reason.find("reference") != std::string::npos);

    // 四个字段都算待匹配字段：任何一个超长就整体拒绝，不做局部匹配
    MatchSample other;
    other.reference = "R1";
    other.name = std::string(4097, 'x');
    CHECK(snapshot->evaluate(other).status == MatchStatus::InputTooLong);
}

TEST_CASE_FIXTURE(U04AFixture, "Matching seed is read only when the user config is missing")
{
    const auto seed = temp.path() / "seed.json";
    const auto good = u04a_config(nlohmann::json::array(), nlohmann::json::array(), 3);
    TypeMatchingStore store;
    CHECK_FALSE(store.load(config.string(), seed.string()).has_value());
    CHECK(store.load_error().find(seed.string()) != std::string::npos);
    CHECK_FALSE(store.current());

    write(seed, "{broken");
    CHECK_FALSE(store.load(config.string(), seed.string()).has_value());
    CHECK(store.load_error().find(seed.string()) != std::string::npos);
    write(seed, good);
    REQUIRE(store.load(config.string(), seed.string()).has_value());
    CHECK_FALSE(fs::exists(config));

    write(config, "{broken user config");
    CHECK_FALSE(store.load(config.string(), seed.string()).has_value());
    CHECK(store.load_error().find(config.string()) != std::string::npos);
    REQUIRE(store.current());
    CHECK(store.current()->revision() == 3);
    CHECK_FALSE(store.acquire_business_snapshot().has_value());

    fs::remove(config);
    REQUIRE(store.load(config.string(), seed.string()).has_value());
    REQUIRE(store.save(store.current()->config(), 3).has_value());
    CHECK(read(seed) == good);
    fs::remove(seed);
    TypeMatchingStore reopened;
    REQUIRE(reopened.load(config.string(), seed.string()).has_value());
    CHECK(reopened.current()->revision() == 4);
}

TEST_CASE_FIXTURE(U04AFixture, "U04-A a missing config installs the editable seed and binds the save target")
{
    TypeMatchingStore store;
    CHECK_FALSE(store.has_snapshot());
    CHECK(store.load_error().empty());
    CHECK_FALSE(fs::exists(config));  // 缺文件：加载不写盘

    REQUIRE(store.load(config.string(), u04a_project_seed_path().string()).has_value());
    CHECK(store.load_error().empty());
    CHECK(store.has_snapshot());
    CHECK(store.path() == config.string());
    CHECK_FALSE(fs::exists(config));

    const auto snapshot = store.current();
    REQUIRE(snapshot != nullptr);
    CHECK(snapshot->revision() == 0);

    // 种子就是分发的那份可编辑分类规则：没有任何私有隐藏映射
    const std::vector<std::string> expected_types = {
        "ADC",             "AnalogIC",       "AnalogSwitch",   "AudioVideo",
        "BOOST",           "BUCK",           "BUCKBOOST",      "Battery",
        "Capacitor",       "Comparator",     "Connector",      "Crystal",
        "DAC",             "Diode",          "Display",
        "Driver",          "ESD",            "FPGA",           "FerriteBead",
        "Filter",          "Fuse",           "Graphic",       "Inductor",
        "Interface",       "Isolator",       "JFET",           "Jumper",
        "LDO",             "LED",            "LINREG",        "LogicGate",
        "MOSFET",          "Mechanical",     "Memory",        "Microcontroller",
        "Motor",           "MountingHole",   "OPTO",          "OpAmp",
        "Oscillator",      "POT",            "PWRMOD",        "Photodiode",
        "Phototransistor", "PowerManagement","PowerSymbol",    "Processor",
        "RF",              "Relay",          "Resistor",      "SCR",
        "Sensor",          "Simulation",     "Switch",        "TRIAC",
        "TestPoint",       "Thermistor",     "Timer",         "Transformer",
        "Transistor",      "VREF",           "Varistor"};
    CHECK(snapshot->referenced_type_ids() == expected_types);

    auto classify = [&](const std::string& reference)
    {
        MatchSample sample;
        sample.reference = reference;
        return snapshot->evaluate(sample);
    };
    CHECK(classify("R?").type_id == "Resistor");
    CHECK(classify("R12").type_id == "Resistor");
    CHECK(classify("C1").type_id == "Capacitor");
    CHECK(classify("L4").type_id == "Inductor");
    CHECK(classify("D3").type_id == "Diode");
    CHECK(classify("LED1").type_id == "LED");
    CHECK(classify("LE2").type_id == "LED");
    CHECK(classify("SW1").type_id == "Switch");
    CHECK(classify("FB1").type_id == "FerriteBead");
    CHECK(classify("JP1").type_id == "Jumper");
    CHECK(classify("TP1").type_id == "TestPoint");
    CHECK(classify("VR3").type_id == "PowerManagement");
    CHECK(classify("Q1").type_id == "Transistor");
    CHECK(classify("J1").type_id == "Connector");
    CHECK(classify("X1").type_id == "Crystal");
    CHECK(classify("Y2").type_id == "Crystal");
    CHECK(classify("F1").type_id == "Fuse");
    CHECK(classify("K1").type_id == "Relay");
    CHECK(classify("T1").type_id == "Transformer");
    CHECK(classify("H1").type_id == "MountingHole");
    CHECK(classify("r5").type_id == "Resistor");  // 默认是 icase 的可编辑规则

    // 位号规则只认「整个文本就是位号」：U 不猜具体类型，型号名不是位号
    CHECK(classify("U1").status == MatchStatus::Unmatched);
    CHECK(classify("LM358").status == MatchStatus::Unmatched);
    CHECK(classify("LEDdriver").status == MatchStatus::Unmatched);
    MatchSample empty;
    CHECK(snapshot->evaluate(empty).status == MatchStatus::Unmatched);

    // 第一次保存把种子换成新配置并真的落盘，revision +1
    const std::string next = u04a_config(
        nlohmann::json::array({u04a_rule("only-r", "reference", "^R[0-9?]*$", "Resistor")}),
        nlohmann::json::array(), 0);
    auto saved = store.save(next, 0);
    if (!saved)
        MESSAGE("save failed: ", saved.error().format_message());
    REQUIRE(saved.has_value());
    CHECK(*saved == 1);
    CHECK(store.current()->revision() == 1);
    CHECK(fs::exists(config));
    {
        const auto on_disk = nlohmann::json::parse(read(config));
        CHECK(on_disk["revision"] == 1);
        CHECK(on_disk["schema_version"] == 1);
        REQUIRE(on_disk["rules"].size() == 1);
        CHECK(on_disk["rules"][0]["id"] == "only-r");
        CHECK(on_disk["exceptions"].empty());
    }

    // 重启等价：新仓储从磁盘读回同一份内容
    TypeMatchingStore reopened;
    REQUIRE(reopened.load(config.string()).has_value());
    CHECK(reopened.current()->revision() == 1);
    REQUIRE(reopened.current()->config().rules.size() == 1);
    CHECK(reopened.current()->config().rules[0].id == "only-r");

    // 清空规则并保存后，真实 Reference=R? 也必须 unmatched —— 没有隐藏兜底
    const std::string cleared = u04a_config(nlohmann::json::array(), nlohmann::json::array(), 1);
    REQUIRE(store.save(cleared, 1).has_value());
    CHECK(store.current()->revision() == 2);
    MatchSample reference;
    reference.reference = "R?";
    CHECK(store.current()->evaluate(reference).status == MatchStatus::Unmatched);
    CHECK(store.current()->referenced_type_ids().empty());
}

TEST_CASE_FIXTURE(U04AFixture, "U04-A a failed save keeps the file bytes and the published snapshot")
{
    TypeMatchingStore store;
    REQUIRE(store.load(config.string(), u04a_project_seed_path().string()).has_value());
    const std::string good = u04a_config(
        nlohmann::json::array({u04a_rule("r", "reference", "^R", "Resistor")}), nlohmann::json::array(), 0);
    REQUIRE(store.save(good, 0).has_value());

    const std::string before = read(config);
    const auto published = store.current();
    REQUIRE(published != nullptr);
    CHECK(published->revision() == 1);

    // 过期 revision：拿旧的 expected 再存一次
    auto stale = store.save(good, 0);
    REQUIRE_FALSE(stale.has_value());
    MESSAGE("stale save: ", stale.error().format_message());
    CHECK(stale.error().message().find("revision mismatch") != std::string::npos);

    // 候选自带的 revision 与 expected 不一致
    const std::string mismatched = u04a_config(
        nlohmann::json::array({u04a_rule("r", "reference", "^C", "Capacitor")}), nlohmann::json::array(), 7);
    CHECK_FALSE(store.save(mismatched, 1).has_value());

    // 坏候选：未知类型 / 坏正则都不落盘
    CHECK_FALSE(store
                    .save(u04a_config(nlohmann::json::array(
                                          {u04a_rule("x", "reference", "^R", "custom:not-registered")}),
                                      nlohmann::json::array(), 1),
                          1)
                    .has_value());
    CHECK_FALSE(store
                    .save(u04a_config(nlohmann::json::array({u04a_rule("x", "reference", "(", "Resistor")}),
                                      nlohmann::json::array(), 1),
                          1)
                    .has_value());

    CHECK(read(config) == before);
    CHECK(store.current()->revision() == 1);
    CHECK(store.current().get() == published.get());  // 发布的还是同一份快照，没被替换

    // 写盘失败：目标 .tmp 被占住 —— 文件与快照都不动
    fs::create_directories(config.string() + ".tmp");
    const std::string rename = u04a_config(
        nlohmann::json::array({u04a_rule("r", "reference", "^C", "Capacitor")}), nlohmann::json::array(), 1);
    auto blocked = store.save(rename, 1);
    REQUIRE_FALSE(blocked.has_value());
    MESSAGE("blocked save: ", blocked.error().format_message());
    CHECK(read(config) == before);
    CHECK(store.current()->revision() == 1);
    CHECK(store.current().get() == published.get());

    // 解除故障后同一个保存必须成功并真的换掉文件
    fs::remove_all(config.string() + ".tmp");
    auto recovered = store.save(rename, 1);
    if (!recovered)
        MESSAGE("recovered save failed: ", recovered.error().format_message());
    REQUIRE(recovered.has_value());
    CHECK(*recovered == 2);
    CHECK(read(config) != before);
    CHECK(store.current()->revision() == 2);
    MatchSample sample;
    sample.reference = "R1";
    CHECK(store.current()->evaluate(sample).status == MatchStatus::Unmatched);  // 新配置只留了 ^C
    sample.reference = "C1";
    CHECK(store.current()->evaluate(sample).type_id == "Capacitor");
}

TEST_CASE_FIXTURE(U04AFixture, "U04-A a bound target that is no longer a regular file fails the save")
{
    TypeMatchingStore store;
    REQUIRE(store.load(config.string(), u04a_project_seed_path().string()).has_value());
    REQUIRE(store
                .save(u04a_config(nlohmann::json::array({u04a_rule("r", "reference", "^R", "Resistor")}),
                                  nlohmann::json::array(), 0),
                      0)
                .has_value());
    const auto published = store.current();
    REQUIRE(published != nullptr);

    // 绑定过的目标被换成一个目录：写盘必须失败，快照与绑定都不变
    REQUIRE(fs::remove(config));
    REQUIRE(fs::create_directories(config));
    auto blocked = store.save(
        u04a_config(nlohmann::json::array({u04a_rule("r", "reference", "^C", "Capacitor")}),
                    nlohmann::json::array(), 1),
        1);
    REQUIRE_FALSE(blocked.has_value());
    MESSAGE("blocked save: ", blocked.error().format_message());
    CHECK(store.current()->revision() == 1);
    CHECK(store.current().get() == published.get());
    CHECK(store.path() == config.string());
    CHECK_FALSE(fs::exists(config.string() + ".tmp"));  // 失败路径不留半截临时文件
}

TEST_CASE_FIXTURE(U04AFixture, "U04-A a bad file is never silently replaced by the seed")
{
    // 初始就是坏文件：没有快照、没有绑定目标、错误明确，普通保存被拒
    write(config, "{ not json");
    TypeMatchingStore store;
    auto first = store.load(config.string(), u04a_project_seed_path().string());
    REQUIRE_FALSE(first.has_value());
    MESSAGE("initial load error: ", first.error().format_message());
    CHECK(store.load_error().find("invalid JSON") != std::string::npos);
    CHECK_FALSE(store.has_snapshot());
    CHECK(store.path().empty());
    CHECK_FALSE(store.save(u04a_config(nlohmann::json::array(), nlohmann::json::array(), 0), 0).has_value());
    CHECK(read(config) == "{ not json");  // 原文件一个字节没动

    // 修好文件后重新加载即恢复
    const std::string good = u04a_config(
        nlohmann::json::array({u04a_rule("only-r", "reference", "^R", "Resistor")}), nlohmann::json::array(), 3);
    write(config, good);
    auto recovered = store.load(config.string(), u04a_project_seed_path().string());
    if (!recovered)
        MESSAGE("reload failed: ", recovered.error().format_message());
    REQUIRE(recovered.has_value());
    CHECK(store.load_error().empty());
    CHECK(store.has_snapshot());
    CHECK(store.path() == config.string());
    CHECK(store.current()->revision() == 3);

    // 已经有效之后再读到坏内容：保留最后有效快照与绑定，只记录错误
    const auto published = store.current();
    REQUIRE(published != nullptr);
    write(config,
          u04a_config(nlohmann::json::array({u04a_rule("x", "reference", "^R", "custom:not-registered")})));
    auto rejected = store.load(config.string(), u04a_project_seed_path().string());
    REQUIRE_FALSE(rejected.has_value());
    MESSAGE("reload rejection: ", rejected.error().format_message());
    CHECK(store.load_error().find("not a loaded component type") != std::string::npos);
    CHECK(store.has_snapshot());
    CHECK(store.current().get() == published.get());
    CHECK(store.current()->revision() == 3);
    CHECK(store.path() == config.string());
    // load_error 状态下普通保存/apply 一律拒绝，不能假装配置有效
    CHECK_FALSE(store.save(good, 3).has_value());
    CHECK_FALSE(store.acquire_reference_guard().has_value());

    // 再次修好并重载：错误清除，保存重新可用
    write(config, good);
    REQUIRE(store.load(config.string(), u04a_project_seed_path().string()).has_value());
    CHECK(store.load_error().empty());
    CHECK(store.acquire_reference_guard().has_value());
    auto saved = store.save(good, 3);
    if (!saved)
        MESSAGE("save after recovery failed: ", saved.error().format_message());
    REQUIRE(saved.has_value());
    CHECK(*saved == 4);
}

TEST_CASE_FIXTURE(U04AFixture, "U04-A a directory is a read failure and not a missing file")
{
    const auto directory = temp.path() / "u04a_directory_config";
    fs::create_directories(directory);

    TypeMatchingStore store;
    auto loaded = store.load(directory.string());
    REQUIRE_FALSE(loaded.has_value());
    MESSAGE("directory load error: ", loaded.error().format_message());
    CHECK_FALSE(store.has_snapshot());  // 目录不会被当成「文件缺失」装上种子
    CHECK(store.path().empty());
    CHECK_FALSE(store.load_error().empty());
}

TEST_CASE_FIXTURE(U04AFixture, "U04-A type references are checked against the loaded registry not the builtin list")
{
    // 用户的历史配置可能省略某些内置行：现在表里只有 Resistor
    core::TypeRegistry::instance().load_component_types_json(
        R"({"types":[{"id":"Resistor","name":"Resistor"}]})");
    CHECK(core::is_builtin_component_id("Capacitor"));  // builtin 静态表里当然有
    CHECK_FALSE(core::TypeRegistry::instance().find_component("Capacitor").has_value());  // 当前表里没有

    // 引用 Capacitor 的配置必须被拒：只查 builtin 静态集合就会放过一个表里根本没有的 ID
    auto rejected = classifier::compile_matching_config(
        u04a_config(nlohmann::json::array({u04a_rule("c", "reference", "^C", "Capacitor")})));
    REQUIRE_FALSE(rejected.has_value());
    MESSAGE("rejected: ", rejected.error().format_message());
    CHECK(rejected.error().message().find("Capacitor") != std::string::npos);

    // 表里确实有的类型照常可用
    CHECK(classifier::compile_matching_config(
              u04a_config(nlohmann::json::array({u04a_rule("r", "reference", "^R", "Resistor")})))
              .has_value());

    // 缺文件时的默认种子引用了一堆不在表里的类型：明确报缺失 ID，不静默过滤种子规则，
    // 也不把路径绑成保存目标 —— 普通保存不会把种子写到用户文件上
    TypeMatchingStore store;
    auto loaded = store.load(config.string(), u04a_project_seed_path().string());
    REQUIRE_FALSE(loaded.has_value());
    MESSAGE("seed rejection: ", loaded.error().format_message());
    CHECK(store.load_error().find("Simulation") != std::string::npos);
    CHECK_FALSE(store.has_snapshot());
    CHECK(store.path().empty());
    CHECK_FALSE(store.save(u04a_config(nlohmann::json::array(), nlohmann::json::array(), 0), 0).has_value());
    CHECK_FALSE(fs::exists(config));

    // 用户恢复/注册缺失类型之后再加载同一个路径就恢复：错误可见，但不是死局
    u04a_load_full_registry();
    auto recovered = store.load(config.string(), u04a_project_seed_path().string());
    if (!recovered)
        MESSAGE("reload after registry repair failed: ", recovered.error().format_message());
    REQUIRE(recovered.has_value());
    CHECK(store.load_error().empty());
    CHECK(store.has_snapshot());
    CHECK(store.path() == config.string());
    CHECK(store.current()->revision() == 0);
    CHECK_FALSE(fs::exists(config));  // 种子装在内存里，加载不写盘
}

TEST_CASE_FIXTURE(U04AFixture, "U04-A the revision limit refuses to wrap around")
{
    constexpr std::uint64_t maximum = 9007199254740991ULL;
    const std::string at_limit = u04a_config(
        nlohmann::json::array({u04a_rule("r", "reference", "^R", "Resistor")}), nlohmann::json::array(),
        maximum);
    write(config, at_limit);

    TypeMatchingStore store;
    REQUIRE(store.load(config.string(), u04a_project_seed_path().string()).has_value());
    CHECK(store.current()->revision() == maximum);

    const std::string before = read(config);
    const auto published = store.current();
    auto saved = store.save(at_limit, maximum);
    REQUIRE_FALSE(saved.has_value());
    MESSAGE("limit save: ", saved.error().format_message());
    CHECK(saved.error().message().find("increment") != std::string::npos);
    CHECK(read(config) == before);
    CHECK(store.current().get() == published.get());
    CHECK(store.current()->revision() == maximum);

    // 上限 +1 在解析阶段就被拒绝，不回绕也不饱和
    auto too_big = classifier::compile_matching_config(
        u04a_config(nlohmann::json::array(), nlohmann::json::array(), maximum + 1));
    REQUIRE_FALSE(too_big.has_value());
    CHECK(too_big.error().message().find("safe integer") != std::string::npos);
}

TEST_CASE_FIXTURE(U04AFixture, "U04-A a held snapshot keeps its type references protected until released")
{
    // 注册一个自定义类型：没有推荐库规则的类型也能被引用
    auto added =
        core::TypeRegistry::instance().add_component_type(core::TypeEntry{"", "U04Selector", "", ""});
    REQUIRE(added.has_value());
    const std::string selector = *added;
    CHECK(selector.starts_with("custom:"));

    TypeMatchingStore store;
    REQUIRE(store.load(config.string(), u04a_project_seed_path().string()).has_value());
    const std::string first = u04a_config(
        nlohmann::json::array({u04a_rule("selector", "name", "^SPECIAL_", selector),
                               u04a_rule("off", "reference", "^C", "Capacitor", 0, false)}),
        nlohmann::json::array(), 0);
    REQUIRE(store.save(first, 0).has_value());

    {
        auto guard = store.acquire_reference_guard();
        if (!guard)
            MESSAGE("guard failed: ", guard.error().format_message());
        REQUIRE(guard.has_value());
        CHECK(guard->references(selector));     // enabled 规则引用的自定义类型
        CHECK(guard->references("Capacitor"));  // disabled 规则也算引用
        CHECK_FALSE(guard->references("Resistor"));
        const auto& ids = guard->type_ids();
        bool sorted = true;
        for (std::size_t index = 1; index < ids.size(); ++index)
        {
            if (ids[index - 1] >= ids[index])
                sorted = false;
        }
        CHECK(sorted);
        CHECK(std::find(ids.begin(), ids.end(), selector) != ids.end());
    }

    // 领一份快照并一直持有：它引用的类型在此期间必须继续受保护
    auto lease = store.current();
    REQUIRE(lease != nullptr);
    const std::string second = u04a_config(
        nlohmann::json::array({u04a_rule("only-r", "reference", "^R", "Resistor")}),
        nlohmann::json::array(), 1);
    REQUIRE(store.save(second, 1).has_value());
    {
        const auto current_ids = store.current()->referenced_type_ids();
        CHECK(std::find(current_ids.begin(), current_ids.end(), selector) == current_ids.end());
    }
    {
        auto guard = store.acquire_reference_guard();
        REQUIRE(guard.has_value());
        CHECK(guard->references(selector));     // 旧 lease 还在 -> 仍然受保护
        CHECK(guard->references("Capacitor"));  // 旧 lease 里的 disabled 规则也算
        CHECK(guard->references("Resistor"));
    }

    // 释放旧快照后引用解除（弱引用自然过期，下一次查询就不再算数）
    lease.reset();
    {
        auto guard = store.acquire_reference_guard();
        REQUIRE(guard.has_value());
        CHECK_FALSE(guard->references(selector));
        CHECK_FALSE(guard->references("Capacitor"));
        CHECK(guard->references("Resistor"));
    }

    // 后来坏掉的加载：guard 必须报错，不能把未知配置当成 0 引用
    write(config, "{ broken");
    REQUIRE_FALSE(store.load(config.string(), u04a_project_seed_path().string()).has_value());
    CHECK_FALSE(store.acquire_reference_guard().has_value());

    // 一开始就是坏文件时同样拒绝
    const auto broken_path = temp.path() / "u04a_broken_config.json";
    write(broken_path, "[]");
    TypeMatchingStore fresh;
    REQUIRE_FALSE(fresh.load(broken_path.string()).has_value());
    CHECK_FALSE(fresh.has_snapshot());
    CHECK_FALSE(fresh.acquire_reference_guard().has_value());
}

TEST_CASE_FIXTURE(U04AFixture, "U04-A a DTO whose field is not one of the four known fields is rejected")
{
    // 真实 DTO（不走 JSON 文本）：先解析一份合法配置，再只把 field 改成越界枚举值，
    // 其余字段全部合法 —— 唯一缺陷就是 field 本身。JSON 里写未知 field 文本的既有用例
    // （"footprint" 被拒）继续保留，这里补的是直接构造 DTO 时同一份语义。
    const std::string good =
        u04a_config(nlohmann::json::array({u04a_rule("r", "reference", "^R[0-9?]*$", "Resistor")}),
                    nlohmann::json::array({u04a_exception("e", "name", "SPECIAL", "Resistor")}), 0);
    auto parsed = classifier::parse_matching_config_json(good);
    REQUIRE(parsed.has_value());

    auto bad_rule_field = [&](MatchField field, bool enabled)
    {
        classifier::MatchingConfig candidate = *parsed;
        candidate.rules[0].field = field;
        candidate.rules[0].enabled = enabled;
        return candidate;
    };
    auto bad_exception_field = [&](MatchField field, bool enabled)
    {
        classifier::MatchingConfig candidate = *parsed;
        candidate.exceptions[0].field = field;
        candidate.exceptions[0].enabled = enabled;
        return candidate;
    };
    auto rejects = [](const classifier::MatchingConfig& candidate, const std::string& what)
    {
        auto compiled =
            classifier::compile_matching_config(candidate, classifier::registry_has_component_type);
        if (compiled.has_value())
            MESSAGE("expected a rejection for ", what);
        return !compiled.has_value();
    };

    // 越界枚举必须被明确拒绝，disabled 条目不能漏（打开后不能变坏）：
    // 这个值既不可能匹配任何字段，又会在序列化时被写成另一条正常规则。
    CHECK(rejects(bad_rule_field(static_cast<MatchField>(99), true), "rules[0].field=99"));
    CHECK(rejects(bad_rule_field(static_cast<MatchField>(-1), true), "rules[0].field=-1"));
    CHECK(rejects(bad_rule_field(static_cast<MatchField>(99), false), "disabled rules[0].field=99"));
    CHECK(rejects(bad_exception_field(static_cast<MatchField>(99), true), "exceptions[0].field=99"));
    CHECK(rejects(bad_exception_field(static_cast<MatchField>(-1), false),
                  "disabled exceptions[0].field=-1"));

    // 对照：同一份 DTO 换成合法 field 就能编译 —— 拒绝针对越界值，不是「DTO 一概不放行」
    CHECK(classifier::compile_matching_config(bad_rule_field(MatchField::Reference, true),
                                              classifier::registry_has_component_type)
              .has_value());
    // 对照：JSON 文本里的未知 field 现在已经拒绝
    CHECK_FALSE(classifier::compile_matching_config(
                    u04a_config(nlohmann::json::array({u04a_rule("bad", "footprint", "^R", "Resistor")})))
                    .has_value());

    // 仓储层：坏 DTO 保存必须失败，磁盘原字节、内存 revision 与已发布快照都不动
    auto save_must_fail = [&](const fs::path& target, classifier::MatchingConfig candidate,
                              const std::string& what)
    {
        candidate.revision = 1;  // 与仓储当前 revision 一致：唯一缺陷就是 field
        TypeMatchingStore store;
        REQUIRE(store.load(target.string(), u04a_project_seed_path().string()).has_value());
        const std::string baseline =
            u04a_config(nlohmann::json::array({u04a_rule("only-r", "reference", "^R[0-9?]*$", "Resistor")}),
                        nlohmann::json::array(), 0);
        REQUIRE(store.save(baseline, 0).has_value());
        const std::string before = read(target);
        const auto published = store.current();
        REQUIRE(published != nullptr);

        auto saved = store.save(candidate, 1);
        if (saved.has_value())
            MESSAGE("expected the save to fail for ", what);
        CHECK_FALSE(saved.has_value());
        CHECK(read(target) == before);
        CHECK(store.current()->revision() == 1);
        CHECK(store.current().get() == published.get());
    };

    save_must_fail(config, bad_rule_field(static_cast<MatchField>(99), true), "rules[0].field=99");
    save_must_fail(temp.path() / "u04a_dto_field_exception.json",
                   bad_exception_field(static_cast<MatchField>(-1), true), "exceptions[0].field=-1");
}

TEST_CASE_FIXTURE(U04AFixture, "U04-A exception only type references are protected while the old snapshot is held")
{
    // 两个自定义类型只被 exceptions 引用：规则里一个都不出现，所以保护只能来自特例
    auto enabled_added =
        core::TypeRegistry::instance().add_component_type(core::TypeEntry{"", "U04ExceptionOnly", "", ""});
    REQUIRE(enabled_added.has_value());
    const std::string enabled_only = *enabled_added;
    auto disabled_added =
        core::TypeRegistry::instance().add_component_type(core::TypeEntry{"", "U04DisabledOnly", "", ""});
    REQUIRE(disabled_added.has_value());
    const std::string disabled_only = *disabled_added;
    CHECK(enabled_only != disabled_only);

    TypeMatchingStore store;
    REQUIRE(store.load(config.string(), u04a_project_seed_path().string()).has_value());
    REQUIRE(store
                .save(u04a_config(nlohmann::json::array({u04a_rule("r", "reference", "^R[0-9?]*$", "Resistor")}),
                                  nlohmann::json::array(
                                      {u04a_exception("ex-on", "name", "EX-ONLY", enabled_only, true),
                                       u04a_exception("ex-off", "name", "EX-OFF", disabled_only, false)}),
                                  0),
                      0)
                .has_value());
    {
        // 当前 guard 就包含它们：disabled 特例一样算引用
        auto guard = store.acquire_reference_guard();
        if (!guard)
            MESSAGE("guard failed: ", guard.error().format_message());
        REQUIRE(guard.has_value());
        CHECK(guard->references(enabled_only));
        CHECK(guard->references(disabled_only));
        CHECK(guard->references("Resistor"));
        const auto ids = guard->type_ids();
        CHECK(std::find(ids.begin(), ids.end(), enabled_only) != ids.end());
        CHECK(std::find(ids.begin(), ids.end(), disabled_only) != ids.end());
    }

    // 领一份快照并一直持有：它是唯一还引用这两个自定义类型的东西
    auto lease = store.current();
    REQUIRE(lease != nullptr);
    {
        REQUIRE(lease->config().rules.size() == 1);
        CHECK(lease->config().rules[0].type_id == "Resistor");  // 规则不引用任何自定义 ID
        const auto ids = lease->referenced_type_ids();
        CHECK(std::find(ids.begin(), ids.end(), enabled_only) != ids.end());
        CHECK(std::find(ids.begin(), ids.end(), disabled_only) != ids.end());
    }

    // 保存一份删掉全部 exceptions 的新配置：当前快照不再引用这两个 ID
    REQUIRE(store
                .save(u04a_config(
                          nlohmann::json::array({u04a_rule("only-c", "reference", "^C[0-9?]*$", "Capacitor")}),
                          nlohmann::json::array(), 1),
                      1)
                .has_value());
    {
        const auto ids = store.current()->referenced_type_ids();
        CHECK(std::find(ids.begin(), ids.end(), enabled_only) == ids.end());
        CHECK(std::find(ids.begin(), ids.end(), disabled_only) == ids.end());
        CHECK(std::find(ids.begin(), ids.end(), "Resistor") == ids.end());
    }
    {
        auto guard = store.acquire_reference_guard();
        REQUIRE(guard.has_value());
        CHECK(guard->references(enabled_only));   // 旧 lease 里的 enabled 特例
        CHECK(guard->references(disabled_only));  // 旧 lease 里的 disabled 特例
        CHECK(guard->references("Resistor"));     // 旧 lease 里的规则
        CHECK(guard->references("Capacitor"));    // 当前快照里的规则
    }

    // 释放旧快照后解除保护：只剩当前快照的引用
    lease.reset();
    {
        auto guard = store.acquire_reference_guard();
        REQUIRE(guard.has_value());
        CHECK_FALSE(guard->references(enabled_only));
        CHECK_FALSE(guard->references(disabled_only));
        CHECK_FALSE(guard->references("Resistor"));
        CHECK(guard->references("Capacitor"));
    }
}

TEST_CASE_FIXTURE(U04AFixture, "U04-A repeated snapshot leases expire on their own when dropped")
{
    auto added =
        core::TypeRegistry::instance().add_component_type(core::TypeEntry{"", "U04DroppedLease", "", ""});
    REQUIRE(added.has_value());
    const std::string custom = *added;

    TypeMatchingStore store;
    REQUIRE(store.load(config.string(), u04a_project_seed_path().string()).has_value());
    REQUIRE(store
                .save(u04a_config(nlohmann::json::array({u04a_rule("custom", "name", "^ONLY_", custom)}),
                                  nlohmann::json::array(), 0),
                      0)
                .has_value());

    auto held = store.current();
    REQUIRE(held != nullptr);
    // 重复领取再放弃：登记表里的 weak_ptr 自然过期，还持有的那一份不受影响
    for (int round = 0; round < 4; ++round)
    {
        auto dropped = store.current();
        REQUIRE(dropped != nullptr);
        CHECK(dropped.get() == held.get());
    }
    {
        auto guard = store.acquire_reference_guard();
        REQUIRE(guard.has_value());
        CHECK(guard->references(custom));
    }

    // 新配置不再引用 custom：held 还在，所以仍然受保护
    REQUIRE(store
                .save(u04a_config(nlohmann::json::array({u04a_rule("r", "reference", "^R[0-9?]*$", "Resistor")}),
                                  nlohmann::json::array(), 1),
                      1)
                .has_value());
    {
        auto guard = store.acquire_reference_guard();
        REQUIRE(guard.has_value());
        CHECK(guard->references(custom));
        CHECK(guard->references("Resistor"));
    }

    // 放弃最后一份旧快照：下一次查询就解除，过期登记不会撑住保护
    held.reset();
    for (int round = 0; round < 4; ++round)
    {
        auto dropped = store.current();
        REQUIRE(dropped != nullptr);
        const auto ids = dropped->referenced_type_ids();
        CHECK(std::find(ids.begin(), ids.end(), custom) == ids.end());
        CHECK(std::find(ids.begin(), ids.end(), "Resistor") != ids.end());
    }
    {
        auto guard = store.acquire_reference_guard();
        REQUIRE(guard.has_value());
        CHECK_FALSE(guard->references(custom));
        CHECK(guard->references("Resistor"));
    }

    // 反复领取同一份快照不会让登记表无限增长：登记按快照身份去重、过期即清。
    // 这里只用可观察行为验证 —— 再领 20 次之后，当前快照的引用照样在，旧快照一释放就解除。
    auto again = store.current();
    REQUIRE(again != nullptr);
    for (int round = 0; round < 20; ++round)
    {
        auto same = store.current();
        REQUIRE(same != nullptr);
        CHECK(same.get() == again.get());
    }
    again.reset();
    {
        auto guard = store.acquire_reference_guard();
        REQUIRE(guard.has_value());
        CHECK(guard->references("Resistor"));
        CHECK_FALSE(guard->references(custom));
    }
}

TEST_CASE_FIXTURE(U04AFixture, "U04-A business snapshot acquisition is atomic with the health check")
{
    // 还没 load：业务领取必须明确失败，不能靠 has_snapshot/load_error 两次调用拼健康检查
    TypeMatchingStore store;
    CHECK_FALSE(store.has_snapshot());
    auto before_load = store.acquire_business_snapshot();
    REQUIRE_FALSE(before_load.has_value());
    MESSAGE("not loaded: ", before_load.error().format_message());
    CHECK_FALSE(before_load.error().message().empty());

    // 正常临时 load：可以取得快照，并且这次领取登记了 lease
    auto added =
        core::TypeRegistry::instance().add_component_type(core::TypeEntry{"", "U04Business", "", ""});
    REQUIRE(added.has_value());
    const std::string business = *added;
    const std::string first = u04a_config(
        nlohmann::json::array({u04a_rule("selector", "name", "^SPECIAL_", business),
                               u04a_rule("off", "reference", "^C", "Capacitor", 0, false)}),
        nlohmann::json::array({u04a_exception("off-exception", "name", "KEY", "Capacitor", false)}), 0);
    write(config, first);
    REQUIRE(store.load(config.string(), u04a_project_seed_path().string()).has_value());
    auto lease = store.acquire_business_snapshot();
    if (!lease)
        MESSAGE("business acquisition failed: ", lease.error().format_message());
    REQUIRE(lease.has_value());
    CHECK((*lease)->revision() == 0);
    CHECK(store.load_error().empty());

    // 保存一份不再引用该类型的配置：旧 lease 还在，引用保护继续看得到它（disabled 条目也算）
    REQUIRE(store
                .save(u04a_config(nlohmann::json::array({u04a_rule("only-r", "reference", "^R", "Resistor")}),
                                  nlohmann::json::array(), 0),
                      0)
                .has_value());

    // 保存后发布的是新快照：current 身上已经没有这个类型，但旧 lease 还在
    CHECK(store.current()->revision() == 1);
    {
        auto guard = store.acquire_reference_guard();
        REQUIRE(guard.has_value());
        CHECK(guard->references(business));
        CHECK(guard->references("Capacitor"));  // disabled 规则与 disabled 特例都算
    }

    // 坏 reload：current 仍只读展示最后有效内容，但业务领取必须拒绝 ——
    // 坏/未知配置不能靠「还有旧快照」继续跑业务，也不能当成 0 引用放行
    write(config, "{ broken");
    REQUIRE_FALSE(store.load(config.string(), u04a_project_seed_path().string()).has_value());
    CHECK_FALSE(store.load_error().empty());
    REQUIRE(store.current() != nullptr);
    CHECK(store.current()->revision() == 1);
    auto blocked = store.acquire_business_snapshot();
    REQUIRE_FALSE(blocked.has_value());
    MESSAGE("bad load: ", blocked.error().format_message());
    CHECK(blocked.error().message().find("load error") != std::string::npos);
    CHECK_FALSE(store.acquire_reference_guard().has_value());

    // 修复文件再 reload：业务恢复；旧 lease 释放后引用保护随之解除
    write(config,
          u04a_config(nlohmann::json::array({u04a_rule("only-r", "reference", "^R", "Resistor")}),
                      nlohmann::json::array(), 1));
    REQUIRE(store.load(config.string(), u04a_project_seed_path().string()).has_value());
    CHECK(store.load_error().empty());
    auto recovered = store.acquire_business_snapshot();
    if (!recovered)
        MESSAGE("business acquisition after repair failed: ", recovered.error().format_message());
    REQUIRE(recovered.has_value());
    CHECK((*recovered)->revision() == 1);
    lease->reset();
    recovered->reset();
    for (int round = 0; round < 4; ++round)
    {
        auto dropped = store.current();
        REQUIRE(dropped != nullptr);
        const auto ids = dropped->referenced_type_ids();
        CHECK(std::find(ids.begin(), ids.end(), business) == ids.end());
    }
    {
        auto guard = store.acquire_reference_guard();
        REQUIRE(guard.has_value());
        CHECK_FALSE(guard->references(business));
        CHECK_FALSE(guard->references("Capacitor"));
        CHECK(guard->references("Resistor"));
    }

    // 一开始就是坏文件：业务失败，current 也不许凭空造一份
    const fs::path broken_path = temp.path() / "u04a_business_broken.json";
    write(broken_path, "{ not json");
    TypeMatchingStore fresh;
    CHECK_FALSE(fresh.acquire_business_snapshot().has_value());
    CHECK(fresh.current() == nullptr);
    REQUIRE_FALSE(fresh.load(broken_path.string()).has_value());
    CHECK_FALSE(fresh.load_error().empty());
    CHECK(fresh.current() == nullptr);  // 没有有效配置：只读口也不返回东西
    CHECK_FALSE(fresh.acquire_business_snapshot().has_value());
}

TEST_CASE_FIXTURE(U04AFixture, "U04-A an explicitly empty read function falls back to the production reader")
{
    // 显式传入空 std::function：必须退回生产默认读取器，与默认构造一致，不出现 bad_function_call
    TypeMatchingStore fallback(classifier::registry_has_component_type, classifier::ConfigFileReadFn{});
    TypeMatchingStore plain;

    // 缺文件：两边都安装同一份内存种子并绑定同一个保存目标
    REQUIRE(fallback.load(config.string(), u04a_project_seed_path().string()).has_value());
    REQUIRE(plain.load(config.string(), u04a_project_seed_path().string()).has_value());
    CHECK(fallback.load_error().empty());
    CHECK(fallback.path() == config.string());
    CHECK(plain.path() == config.string());
    REQUIRE(fallback.current() != nullptr);
    REQUIRE(plain.current() != nullptr);
    CHECK(fallback.current()->referenced_type_ids() == plain.current()->referenced_type_ids());
    CHECK_FALSE(fs::exists(config));  // 缺文件初始化不写盘

    // 有效文件：注入空读取器的仓储照常读到真实内容
    const std::string valid =
        u04a_config(nlohmann::json::array({u04a_rule("r", "reference", "^R[0-9?]*$", "Resistor")}),
                    nlohmann::json::array(), 0);
    write(config, valid);
    TypeMatchingStore from_file(classifier::registry_has_component_type, classifier::ConfigFileReadFn{});
    REQUIRE(from_file.load(config.string()).has_value());
    CHECK(from_file.load_error().empty());
    REQUIRE(from_file.current() != nullptr);
    CHECK(from_file.current()->revision() == 0);
    MatchSample sample;
    sample.reference = "R?";
    CHECK(from_file.current()->evaluate(sample).type_id == "Resistor");

    // 目录不是缺文件：空读取器同样要走生产读取器的错误区分，不能当成种子初始化
    const fs::path directory = temp.path() / "u04a_dir_config";
    fs::create_directories(directory);
    TypeMatchingStore on_directory(classifier::registry_has_component_type, classifier::ConfigFileReadFn{});
    CHECK_FALSE(on_directory.load(directory.string()).has_value());
    CHECK_FALSE(on_directory.load_error().empty());
    CHECK_FALSE(on_directory.has_snapshot());
}

// ============================================================
// U04-A：正则引擎换到 PCRE2 之后的方言、预算与并发语义
// 用例全部走真实 compile/evaluate，不复制匹配算法，也不暴露任何 test-only 计数接口。
// ============================================================

TEST_CASE_FIXTURE(U04AFixture, "U04-A PCRE2 dialect treats anchors newlines dots and casing by bytes")
{
    // ^$ 是整段文本边界（DOLLAR_ENDONLY）：结尾的换行不算「末尾」
    const auto anchored = u04a_snapshot(u04a_config(
        nlohmann::json::array({u04a_rule("full", "name", "^R12$", "Resistor")})));
    MatchSample sample;
    sample.name = "R12";
    CHECK(anchored->evaluate(sample).type_id == "Resistor");
    sample.name = "R12\n";
    CHECK(anchored->evaluate(sample).status == MatchStatus::Unmatched);
    sample.name = "XR12";
    CHECK(anchored->evaluate(sample).status == MatchStatus::Unmatched);

    // ^ 不是行首：不开 multiline，换行后面的内容不能靠 ^ 命中
    sample.name = "abc\nR12";
    CHECK(anchored->evaluate(sample).status == MatchStatus::Unmatched);
    // 子串搜索（不写锚）不受影响：regex_search 语义保持不变
    const auto search =
        u04a_snapshot(u04a_config(nlohmann::json::array({u04a_rule("sub", "name", "R12", "Resistor")})));
    CHECK(search->evaluate(sample).type_id == "Resistor");

    // 点号默认不匹配 CR/LF（换行约定 ANYCRLF）
    const auto dot =
        u04a_snapshot(u04a_config(nlohmann::json::array({u04a_rule("dot", "name", "^a.c$", "Resistor")})));
    sample.name = "abc";
    CHECK(dot->evaluate(sample).type_id == "Resistor");
    sample.name = "a\nc";
    CHECK(dot->evaluate(sample).status == MatchStatus::Unmatched);
    sample.name = "a\rc";
    CHECK(dot->evaluate(sample).status == MatchStatus::Unmatched);

    // case_sensitive 只影响 ASCII 大小写折叠：false 命中大小写混写，true 完全按字节
    const auto insensitive = u04a_snapshot(u04a_config(nlohmann::json::array(
        {u04a_rule("i", "reference", "^r[0-9?]*$", "Resistor", 0, true, false)})));
    const auto sensitive = u04a_snapshot(u04a_config(
        nlohmann::json::array({u04a_rule("s", "reference", "^r[0-9?]*$", "Resistor", 0, true, true)})));
    MatchSample reference;
    reference.reference = "R?";
    CHECK(insensitive->evaluate(reference).type_id == "Resistor");
    CHECK(sensitive->evaluate(reference).status == MatchStatus::Unmatched);
    reference.reference = "r?";
    CHECK(sensitive->evaluate(reference).type_id == "Resistor");
}

TEST_CASE_FIXTURE(U04AFixture, "U04-A PCRE2 matches bytes so utf8 text and embedded NULs stay explicit")
{
    // 中文是三个字节，不是三个「字符」：^.$ 只认一个字节，^...$ 才认这个字
    const auto one_byte =
        u04a_snapshot(u04a_config(nlohmann::json::array({u04a_rule("one", "value", "^.$", "Capacitor")})));
    const auto three_bytes = u04a_snapshot(
        u04a_config(nlohmann::json::array({u04a_rule("three", "value", "^...$", "Resistor")})));
    const auto han = u04a_snapshot(
        u04a_config(nlohmann::json::array({u04a_rule("han", "value", "^中$", "Resistor")})));
    MatchSample sample;
    sample.value = "中";
    REQUIRE(sample.value->size() == 3);
    CHECK(one_byte->evaluate(sample).status == MatchStatus::Unmatched);
    CHECK(three_bytes->evaluate(sample).type_id == "Resistor");
    const auto decision = han->evaluate(sample);
    REQUIRE(decision.status == MatchStatus::Matched);
    CHECK(decision.type_id == "Resistor");
    CHECK(decision.evidence.front().text == "中");  // 依据是原文，没有按「字符」截断
    sample.value = "x";
    CHECK(one_byte->evaluate(sample).type_id == "Capacitor");

    // 内嵌 NUL：显式长度，匹配不会在 NUL 处截断
    const auto nul =
        u04a_snapshot(u04a_config(nlohmann::json::array({u04a_rule("nul", "name", "^R.X$", "Resistor")})));
    sample = MatchSample{};
    sample.name = std::string("R\0X", 3);
    REQUIRE(sample.name->size() == 3);
    CHECK(nul->evaluate(sample).type_id == "Resistor");
    sample.name = "RX";
    CHECK(nul->evaluate(sample).status == MatchStatus::Unmatched);

    // lookaround 与反向引用是 PCRE2 自带能力：不自己造禁词表，也不假装它们非法
    const auto advanced = u04a_snapshot(u04a_config(nlohmann::json::array(
        {u04a_rule("look", "reference", "^R(?=[0-9])(?![0-9]*[A-Z])[0-9]+$", "Resistor"),
         u04a_rule("backref", "name", "^(R)(?:-\\1)+$", "Capacitor")})));
    sample = MatchSample{};
    sample.reference = "R12";
    CHECK(advanced->evaluate(sample).type_id == "Resistor");
    sample.reference = "R1A";
    CHECK(advanced->evaluate(sample).status == MatchStatus::Unmatched);
    sample = MatchSample{};
    sample.name = "R-R-R";
    CHECK(advanced->evaluate(sample).type_id == "Capacitor");
    sample.name = "R-C-R";
    CHECK(advanced->evaluate(sample).status == MatchStatus::Unmatched);
}

TEST_CASE_FIXTURE(U04AFixture, "U04-A a bad PCRE2 pattern is rejected with its rule id and offset")
{
    auto rejected = classifier::compile_matching_config(u04a_config(nlohmann::json::array(
        {u04a_rule("good", "reference", "^R[0-9?]*$", "Resistor"),
         u04a_rule("broken-paren", "reference", "^R(", "Resistor")})));
    REQUIRE_FALSE(rejected.has_value());
    MESSAGE("rejected: ", rejected.error().format_message());
    const std::string message = rejected.error().message();
    CHECK(message.find("rules[1]") != std::string::npos);
    CHECK(message.find("broken-paren") != std::string::npos);  // 能定位到是哪条规则
    CHECK(message.find("offset") != std::string::npos);        // 以及模式里的位置
    CHECK(message.find("PCRE2") != std::string::npos);         // 说清是哪个引擎拒的

    // disabled 条目一样编译：打开之后不能变成坏模式
    CHECK_FALSE(classifier::compile_matching_config(u04a_config(nlohmann::json::array(
                    {u04a_rule("off", "reference", "a{2,1}", "Resistor", 0, false)})))
                    .has_value());
    CHECK_FALSE(classifier::compile_matching_config(u04a_config(
                    nlohmann::json::array({u04a_rule("class", "reference", "[z-a]", "Resistor")})))
                    .has_value());

    // PCRE2 支持的语法必须能编译：lookaround、反向引用、模式开头的动词
    CHECK(classifier::compile_matching_config(u04a_config(nlohmann::json::array(
              {u04a_rule("look", "reference", "^(?=R)R(?<=R)[0-9]+$", "Resistor"),
               u04a_rule("backref", "reference", "^(R)\\1$", "Resistor"),
               u04a_rule("verb", "reference", "(*NO_START_OPT)^R$", "Resistor")})))
              .has_value());

    // 空模式仍然是合法模式（regex_search 语义下命中一切非缺失字段），这里只锁住它不被误拒
    CHECK(classifier::compile_matching_config(
              u04a_config(nlohmann::json::array({u04a_rule("empty", "reference", "", "Resistor")})))
              .has_value());
}

TEST_CASE_FIXTURE(U04AFixture, "U04-A the work budget cuts off a catastrophic pattern")
{
    const auto snapshot = u04a_snapshot(u04a_config(nlohmann::json::array(
        {u04a_rule("nested", "reference", "(*NO_AUTO_POSSESS)(*NO_START_OPT)^(a+)+$", "Resistor"),
         u04a_rule("designator", "reference", "^R[0-9?]*$", "Resistor"),
         u04a_rule("light", "name", "^LIGHT$", "Capacitor")})));

    // 嵌套量词 + 确定的不匹配后缀：真实引擎会在这里回溯爆炸，必须被预算截住
    MatchSample heavy;
    heavy.reference = std::string(30, 'a') + "!";
    const auto decision = snapshot->evaluate(heavy);
    REQUIRE(decision.status == MatchStatus::EvaluationLimit);
    CHECK(std::string(classifier::match_status_name(decision.status)) == "evaluation_limit");
    CHECK(decision.type_id.empty());
    CHECK(decision.evidence.empty());  // 已经收集到的命中一律不采用
    CHECK(decision.reason.find("nested") != std::string::npos);  // 触发的是哪条规则

    // 预算属于单次 evaluate：紧接着的普通样本照常工作，不被上一次超限拖累
    MatchSample light;
    light.name = "LIGHT";
    CHECK(snapshot->evaluate(light).type_id == "Capacitor");
    MatchSample normal;
    normal.reference = "R?";
    CHECK(snapshot->evaluate(normal).type_id == "Resistor");
    // 超限的那一条本身在普通输入上仍然正常工作
    MatchSample plain;
    plain.reference = "aaa";
    CHECK(snapshot->evaluate(plain).type_id == "Resistor");
    // 重复求值互不影响：计数按次重置，再一次同样的恶例仍然确定地超限
    CHECK(snapshot->evaluate(heavy).status == MatchStatus::EvaluationLimit);
    classifier::RegexSession reused;
    for (const auto* sample : {&heavy, &light, &normal, &plain, &heavy})
    {
        const auto expected = snapshot->evaluate(*sample);
        const auto actual = snapshot->evaluate(*sample, reused);
        CHECK(actual.status == expected.status);
        CHECK(actual.type_id == expected.type_id);
        CHECK(actual.reason == expected.reason);
        REQUIRE(actual.evidence.size() == expected.evidence.size());
        for (std::size_t i = 0; i < actual.evidence.size(); ++i)
        {
            const auto& got = actual.evidence[i];
            const auto& want = expected.evidence[i];
            CHECK(got.source == want.source);
            CHECK(got.id == want.id);
            CHECK(got.field == want.field);
            CHECK(got.text == want.text);
            CHECK(got.priority == want.priority);
            CHECK(got.type_id == want.type_id);
        }
    }
}

TEST_CASE_FIXTURE(U04AFixture, "U04-A the work budget accumulates over start positions and rules")
{
    // 非锚起点累计：单个起点的开销很小，4096 个起点的总和才超过预算。
    std::string long_literal(200, 'a');
    long_literal.push_back('b');
    const auto unanchored = u04a_snapshot(u04a_config(nlohmann::json::array(
        {u04a_rule("scan", "name", "(*NO_START_OPT)" + long_literal, "Resistor")})));

    MatchSample scan_sample;
    scan_sample.name = std::string(4096, 'a');  // 上限之内的最长输入
    // 唯一那个 'b' 放在 4000 号位：任何「最后一个必需字符不在主题里」的快速失败都用不上，
    // 起点必须真的一个个试过去，而预算会在走到它之前就被耗尽。
    (*scan_sample.name)[4000] = 'b';
    const auto scanned = unanchored->evaluate(scan_sample);
    REQUIRE(scanned.status == MatchStatus::EvaluationLimit);
    CHECK(scanned.reason.find("scan") != std::string::npos);

    // 多规则累计：模式是两条永远不会命中的短分支，且没有重复组 ——
    // 每次尝试的回溯栈深度是常数（不先撞上 depth/heap 限额），单个起点开销很小。
    // 单条规则 4096 个起点加起来仍远在预算之内；同样的规则叠 40 条才超过预算。
    MatchSample linear_sample;
    linear_sample.name = std::string(4096, 'a');
    nlohmann::json rules = nlohmann::json::array();
    rules.push_back(u04a_rule("linear-0", "name", "(*NO_START_OPT)(?:bb|cc)", "Resistor"));
    const auto single = u04a_snapshot(u04a_config(rules));
    const auto single_decision = single->evaluate(linear_sample);
    REQUIRE(single_decision.status == MatchStatus::Unmatched);  // 一条规则：普通不匹配，没超限
    CHECK(single_decision.type_id.empty());

    for (int index = 1; index < 40; ++index)
        rules.push_back(u04a_rule("linear-" + std::to_string(index), "name", "(*NO_START_OPT)(?:bb|cc)",
                                  "Resistor"));
    const auto many = u04a_snapshot(u04a_config(rules));
    const auto combined = many->evaluate(linear_sample);
    REQUIRE(combined.status == MatchStatus::EvaluationLimit);
    CHECK(combined.type_id.empty());
    CHECK(combined.evidence.empty());
    CHECK(combined.reason.find("linear-") != std::string::npos);
}

TEST_CASE_FIXTURE(U04AFixture, "U04-A a limit or an engine error discards an already collected best hit")
{
    // 第一条规则先真的命中（较低优先级），随后最高优先级的重规则才把预算耗光：
    // 已经收集到的命中必须整次丢弃，不能返回它 —— 先命中后超限才是这条的关键。
    const std::string first_rule = "first-hit";
    MatchSample heavy;
    heavy.name = std::string(30, 'a') + "!";
    const auto first_only = u04a_snapshot(u04a_config(
        nlohmann::json::array({u04a_rule(first_rule, "name", "^a+!$", "Capacitor", 0)})));
    CHECK(first_only->evaluate(heavy).type_id == "Capacitor");  // 单独评估：这条规则确实命中

    const auto limited = u04a_snapshot(u04a_config(nlohmann::json::array(
        {u04a_rule(first_rule, "name", "^a+!$", "Capacitor", 0),
         u04a_rule("heavy-later", "name", "(*NO_AUTO_POSSESS)(*NO_START_OPT)^(a+)+$", "Resistor", 100)})));
    const auto decision = limited->evaluate(heavy);
    REQUIRE(decision.status == MatchStatus::EvaluationLimit);
    CHECK(std::string(classifier::match_status_name(decision.status)) == "evaluation_limit");
    CHECK(decision.type_id.empty());  // 不继承已收集到的 Capacitor
    CHECK(decision.evidence.empty());
    CHECK(decision.reason.find("heavy-later") != std::string::npos);  // 触发的是重规则
    CHECK(decision.reason.find(first_rule) == std::string::npos);

    // 同样的顺序换成真实引擎错误：官方 SDK 实测的递归循环模式在 subject "x" 上返回 -52，
    // 这不是编译错误、也不是不匹配，必须整次作废并指向触发规则。
    MatchSample symbol_x;
    symbol_x.reference = "x";
    const auto x_only = u04a_snapshot(u04a_config(
        nlohmann::json::array({u04a_rule(first_rule, "reference", "^x$", "Capacitor", 0)})));
    CHECK(x_only->evaluate(symbol_x).type_id == "Capacitor");  // 先确认这条规则真的命中

    const auto errored = u04a_snapshot(u04a_config(nlohmann::json::array(
        {u04a_rule(first_rule, "reference", "^x$", "Capacitor", 0),
         u04a_rule("recurseloop", "reference",
                   "(*NO_START_OPT)(?(DEFINE)(?<A>(?&B)|a)(?<B>(?&A)|b))(?&A)", "Resistor", 100)})));
    const auto failed = errored->evaluate(symbol_x);
    REQUIRE(failed.status == MatchStatus::EvaluationError);
    CHECK(std::string(classifier::match_status_name(failed.status)) == "evaluation_error");
    CHECK(failed.type_id.empty());  // 不继承已收集到的 Capacitor
    CHECK(failed.evidence.empty());
    CHECK(failed.reason.find("recurseloop") != std::string::npos);  // 触发规则 id
    CHECK(failed.reason.find("PCRE2 error") != std::string::npos);
    CHECK(failed.reason.find("-52") != std::string::npos);  // 真实引擎错误码，不是超限限额
    CHECK(failed.reason.find(first_rule) == std::string::npos);
}

TEST_CASE_FIXTURE(U04AFixture, "U04-A concurrent evaluations of one snapshot keep independent budgets")
{
    // 只有一条真实规则：两个线程共用这一份已编译 program，各自 evaluate 时创建自己的会话。
    // 正常样本 "aaa" 也命中同一条规则（不是靠缺字段跳过求值），只是不会触发回溯爆炸。
    const auto snapshot = u04a_snapshot(u04a_config(nlohmann::json::array(
        {u04a_rule("nested", "reference", "(*NO_AUTO_POSSESS)(*NO_START_OPT)^(a+)+$", "Resistor")})));

    constexpr int kRounds = 8;
    constexpr int kThreads = 2;
    std::barrier<> start(kThreads);  // 每轮共同起跑：串行调度不算并发证据
    std::vector<MatchStatus> heavy_status(kRounds, MatchStatus::Unmatched);
    std::vector<MatchStatus> light_status(kRounds, MatchStatus::Unmatched);
    std::vector<std::string> heavy_type(kRounds);
    std::vector<std::string> light_type(kRounds);
    std::vector<std::string> heavy_reason(kRounds);
    std::vector<std::string> light_rule(kRounds);
    std::string heavy_error;  // 各自线程写自己的字符串，join 之后主线程才读
    std::string light_error;

    std::thread heavy(
        [&]
        {
            for (int round = 0; round < kRounds; ++round)
            {
                start.arrive_and_wait();  // 异常也不能少到一次，否则另一个线程会卡在屏障上
                try
                {
                    MatchSample sample;
                    sample.reference = std::string(30, 'a') + "!";  // 确定的不匹配后缀
                    const auto decision = snapshot->evaluate(sample);
                    heavy_status[round] = decision.status;
                    heavy_type[round] = decision.type_id;
                    heavy_reason[round] = decision.reason;
                }
                catch (const std::exception& thrown)
                {
                    if (heavy_error.empty())
                        heavy_error = thrown.what();
                }
            }
        });
    std::thread light(
        [&]
        {
            for (int round = 0; round < kRounds; ++round)
            {
                start.arrive_and_wait();
                try
                {
                    MatchSample sample;
                    sample.reference = "aaa";  // 命中同一条 nested 规则，但不耗预算
                    const auto decision = snapshot->evaluate(sample);
                    light_status[round] = decision.status;
                    light_type[round] = decision.type_id;
                    light_rule[round] = decision.evidence.empty() ? std::string("(no evidence)")
                                                                 : decision.evidence.front().id;
                }
                catch (const std::exception& thrown)
                {
                    if (light_error.empty())
                        light_error = thrown.what();
                }
            }
        });
    heavy.join();
    light.join();

    CHECK(heavy_error.empty());
    CHECK(light_error.empty());
    for (int round = 0; round < kRounds; ++round)
    {
        // 重样本每轮都耗光自己的预算，另一个线程的预算不受影响
        CHECK(heavy_status[round] == MatchStatus::EvaluationLimit);
        CHECK(heavy_type[round].empty());
        CHECK(heavy_reason[round].find("nested") != std::string::npos);
        // 正常样本每轮都由同一个 compiled program 命中
        CHECK(light_status[round] == MatchStatus::Matched);
        CHECK(light_type[round] == "Resistor");
        CHECK(light_rule[round] == "nested");
    }
}

TEST_CASE_FIXTURE(U04AFixture, "U04-A a real symbol with an explicitly empty reference still has the field")
{
    const auto snapshot = u04a_snapshot(u04a_config(nlohmann::json::array(
        {u04a_rule("empty", "reference", "^$", "TestPoint"),
         u04a_rule("any", "reference", ".*", "TestPoint")})));

    // 真实 Symbol 上显式设置空 reference：字段存在且为空串，^$ 与 .* 都该命中
    core::Symbol explicit_empty;
    explicit_empty.set_name("EMPTY_REF");
    explicit_empty.set_property("reference", "");
    const MatchSample present = MatchSample::from_symbol(explicit_empty);
    REQUIRE(present.reference.has_value());
    CHECK(present.reference->empty());
    CHECK(snapshot->evaluate(present).type_id == "TestPoint");

    // 对照：没有这个属性（哪怕 name 看着像位号、前缀也是 R）就是没有字段，两条规则都不命中
    core::Symbol missing;
    missing.set_name("R123");
    missing.set_reference_prefix("R");
    const MatchSample absent = MatchSample::from_symbol(missing);
    CHECK_FALSE(absent.reference.has_value());
    CHECK(snapshot->evaluate(absent).status == MatchStatus::Unmatched);
}

TEST_CASE_FIXTURE(U04AFixture, "U04-A capacity is counted in utf-8 bytes and each table allows 500 entries")
{
    const std::string han = "中";  // 3 字节
    auto repeat = [&han](std::size_t count)
    {
        std::string text;
        text.reserve(count * han.size());
        for (std::size_t index = 0; index < count; ++index)
            text += han;
        return text;
    };

    // pattern：510 字节合法，513 字节拒绝 —— 上限算的是字节，不是字符数
    CHECK(classifier::compile_matching_config(u04a_config(
              nlohmann::json::array({u04a_rule("han", "name", repeat(170), "Resistor")})))
              .has_value());
    auto long_pattern = classifier::compile_matching_config(u04a_config(
        nlohmann::json::array({u04a_rule("han", "name", repeat(171), "Resistor")})));
    REQUIRE_FALSE(long_pattern.has_value());
    MESSAGE("long pattern: ", long_pattern.error().format_message());
    CHECK(long_pattern.error().message().find("pattern is 513 bytes") != std::string::npos);

    // 特例 key：4095 字节合法，4098 字节拒绝
    CHECK(classifier::compile_matching_config(u04a_config(
              nlohmann::json::array(),
              nlohmann::json::array({u04a_exception("k", "name", repeat(1365), "Resistor")})))
              .has_value());
    auto long_key = classifier::compile_matching_config(u04a_config(
        nlohmann::json::array(),
        nlohmann::json::array({u04a_exception("k", "name", repeat(1366), "Resistor")})));
    REQUIRE_FALSE(long_key.has_value());
    MESSAGE("long key: ", long_key.error().format_message());
    CHECK(long_key.error().message().find("key is 4098 bytes") != std::string::npos);

    // 源字段：4095 字节照常评估，4098 字节整体拒绝
    const auto snapshot = u04a_snapshot(
        u04a_config(nlohmann::json::array({u04a_rule("r", "reference", "^R", "Resistor")})));
    MatchSample sample;
    sample.reference = repeat(1365);
    CHECK(snapshot->evaluate(sample).status == MatchStatus::Unmatched);
    sample.reference = repeat(1366);
    CHECK(snapshot->evaluate(sample).status == MatchStatus::InputTooLong);

    // 两张表各自 500：同一份配置里 500 + 500 合法，各自第 501 条拒绝
    nlohmann::json rules = nlohmann::json::array();
    nlohmann::json exceptions = nlohmann::json::array();
    for (int index = 0; index < 500; ++index)
    {
        rules.push_back(u04a_rule("rule-" + std::to_string(index), "reference", "^R", "Resistor"));
        exceptions.push_back(u04a_exception("exception-" + std::to_string(index), "name",
                                            "KEY-" + std::to_string(index), "Resistor"));
    }
    const auto joint = u04a_snapshot(u04a_config(rules, exceptions));
    CHECK(joint->config().rules.size() == 500);
    CHECK(joint->config().exceptions.size() == 500);

    nlohmann::json extra_rule = rules;
    extra_rule.push_back(u04a_rule("rule-500", "reference", "^R", "Resistor"));
    auto too_many_rules = classifier::compile_matching_config(u04a_config(extra_rule, exceptions));
    REQUIRE_FALSE(too_many_rules.has_value());
    CHECK(too_many_rules.error().message().find("too many rules") != std::string::npos);

    nlohmann::json extra_exception = exceptions;
    extra_exception.push_back(u04a_exception("exception-500", "name", "KEY-500", "Resistor"));
    auto too_many_exceptions = classifier::compile_matching_config(u04a_config(rules, extra_exception));
    REQUIRE_FALSE(too_many_exceptions.has_value());
    CHECK(too_many_exceptions.error().message().find("too many exceptions") != std::string::npos);
}

TEST_CASE_FIXTURE(U04AFixture, "Distributed matching seed loads through the store and uses generic fields")
{
    const fs::path seed = u04a_project_seed_path();
    REQUIRE_FALSE(seed.empty());
    TypeMatchingStore store;
    REQUIRE(store.load(config.string(), seed.string()).has_value());
    CHECK_FALSE(fs::exists(config));
    CHECK(store.current()->revision() == 0);
    CHECK_FALSE(store.current()->referenced_type_ids().empty());
    for (const auto& rule : store.current()->config().rules)
    {
        CAPTURE(rule.id);
        CHECK((rule.field == classifier::MatchField::Reference ||
               rule.field == classifier::MatchField::Description ||
               rule.field == classifier::MatchField::Keywords ||
               rule.field == classifier::MatchField::Name ||
               rule.field == classifier::MatchField::Model));
    }
    MatchSample sample;
    sample.reference = "R?";
    CHECK(store.current()->evaluate(sample).type_id == "Resistor");

    // 控制：把当前工作目录换成一个放着同名「假种子」的临时目录。helper 不搜索 cwd，
    // 只能给出项目里那一份；cwd 由 RAII 还原，断言失败也不会把进程留在别处。
    const fs::path trap = temp.path() / "u04a_cwd_trap";
    const fs::path trap_seed = trap / "config" / "component_type_matching.json";
    write(trap_seed,
          u04a_config(nlohmann::json::array({u04a_rule("trap", "reference", "^TRAP$", "Resistor")})));
    {
        ScopedCurrentPath moved(trap);
        std::error_code error;
        const bool inside_trap = fs::equivalent(fs::current_path(error), trap, error);
        CHECK(inside_trap);
        const fs::path again = u04a_project_seed_path();
        REQUIRE_FALSE(again.empty());
        CHECK(again == seed);  // 还是项目里那一份，不是 cwd 里的假种子
        std::error_code same_error;
        const bool points_at_trap = fs::equivalent(again, trap_seed, same_error);
        CHECK_FALSE(points_at_trap);
        CHECK(read(again) != read(trap_seed));
    }
    CHECK(u04a_project_seed_path() == seed);  // cwd 已还原，种子依旧可定位
}

TEST_CASE_FIXTURE(U04AFixture, "U04-A a serialization failure is a save error and publishes nothing")
{
    TypeMatchingStore store;
    REQUIRE(store.load(config.string(), u04a_project_seed_path().string()).has_value());
    const std::string baseline = u04a_config(
        nlohmann::json::array({u04a_rule("only-r", "reference", "^R[0-9?]*$", "Resistor")}),
        nlohmann::json::array(), 0);
    REQUIRE(store.save(baseline, 0).has_value());
    const std::string before = read(config);
    const auto published = store.current();
    REQUIRE(published != nullptr);

    auto candidate = classifier::parse_matching_config_json(baseline);
    REQUIRE(candidate.has_value());
    candidate->revision = 1;
    // PCRE2 是 8-bit 按字节的引擎：这两个字节是合法模式，但不是合法 UTF-8，
    // JSON 序列化会抛 —— 公开接口只承诺 Result，必须转成明确错误且不发布任何东西。
    candidate->rules[0].pattern = std::string("\xff\xfe", 2);
    CHECK(classifier::compile_matching_config(*candidate, classifier::registry_has_component_type)
              .has_value());

    auto saved = store.save(*candidate, 1);
    if (saved.has_value())
        MESSAGE("expected the serialization to fail");
    REQUIRE_FALSE(saved.has_value());
    MESSAGE("serialization failure: ", saved.error().format_message());
    CHECK(read(config) == before);
    CHECK(store.current().get() == published.get());
    CHECK(store.current()->revision() == 1);
    CHECK(store.load_error().empty());
    CHECK_FALSE(fs::exists(config.string() + ".tmp"));
}

// ============================================================
// U04-A load-race：锁外读取与陈旧发布的确定性用例
//
// 屏障只负责事件顺序：被截停的那一次读取已经拿到真实结果 → 较新的操作完成 → 放行。
// 限时等待只是死锁看门狗，不用「某操作若干毫秒没完成」当正确性证据；也不 sleep 竞速。
// 前三组描述的是**期望语义**：陈旧读取必须被明确拒绝、不得回滚或污染已发布状态。
// 现阶段的 load 还没有代次核验，这三组预期为运行期语义红；第四组是绿控制。
// ============================================================

TEST_CASE_FIXTURE(U04AFixture, "U04-A load-race a stale good read must not roll back a newer save")
{
    const std::string first = u04a_config(
        nlohmann::json::array({u04a_rule("first", "reference", "^R[0-9?]*$", "Resistor")}),
        nlohmann::json::array(), 1);
    write(config, first);

    ReadGate gate;
    TypeMatchingStore store(classifier::registry_has_component_type, u04a_gated_reader());
    REQUIRE(store.load(config.string(), u04a_project_seed_path().string()).has_value());
    REQUIRE(store.current() != nullptr);
    CHECK(store.current()->revision() == 1);

    // 后台读者委托生产读取器，拿到 revision 1 的真实字节后停在自己的闸门里（配置锁外）
    PendingLoad stale(gate, store, config.string());
    const bool paused = gate.wait_until_paused(std::chrono::seconds(5));
    if (!paused)
        MESSAGE("the old read never reached the barrier");
    REQUIRE(paused);

    // 较新的操作先完成：真实写盘到 revision 2 并发布
    const std::string second = u04a_config(
        nlohmann::json::array({u04a_rule("second", "reference", "^C[0-9?]*$", "Capacitor")}),
        nlohmann::json::array(), 1);
    auto saved = store.save(second, 1);
    if (!saved)
        MESSAGE("newer save failed: ", saved.error().format_message());
    REQUIRE(saved.has_value());
    CHECK(*saved == 2);
    const std::string committed = read(config);
    const auto published = store.current();
    REQUIRE(published != nullptr);
    CHECK(published->revision() == 2);
    CHECK(store.path() == config.string());
    CHECK(store.load_error().empty());

    // 放行旧读取：它读到的是已经过期的 revision 1，必须返回明确的过期错误，
    // 磁盘、current、revision、绑定路径、load_error 一个都不许动
    stale.join();
    REQUIRE(stale.outcome_.has_value());
    REQUIRE_FALSE(stale.outcome_->has_value());
    MESSAGE("stale load: ", stale.outcome_->error().format_message());
    CHECK(stale.outcome_->error().message().find("stale") != std::string::npos);
    CHECK(read(config) == committed);
    CHECK(store.current().get() == published.get());
    CHECK(store.current()->revision() == 2);
    CHECK(store.path() == config.string());
    CHECK(store.load_error().empty());
    CHECK(store.acquire_reference_guard().has_value());
}

TEST_CASE_FIXTURE(U04AFixture, "U04-A load-race a stale failed read must not overwrite a newer good state")
{
    const std::string good = u04a_config(
        nlohmann::json::array({u04a_rule("first", "reference", "^R[0-9?]*$", "Resistor")}),
        nlohmann::json::array(), 1);
    write(config, good);

    ReadGate gate;
    TypeMatchingStore store(classifier::registry_has_component_type, u04a_gated_reader());
    REQUIRE(store.load(config.string(), u04a_project_seed_path().string()).has_value());
    REQUIRE(store.current() != nullptr);

    // 磁盘换成坏内容：旧读取拿到的就是这份真实的坏字节，然后停在锁外
    write(config, "{ not json");
    PendingLoad stale(gate, store, config.string());
    const bool paused = gate.wait_until_paused(std::chrono::seconds(5));
    if (!paused)
        MESSAGE("the old read never reached the barrier");
    REQUIRE(paused);

    // 较新的成功保存先完成：真实写盘 revision 2，把坏内容覆盖掉
    const std::string second = u04a_config(
        nlohmann::json::array({u04a_rule("second", "reference", "^C[0-9?]*$", "Capacitor")}),
        nlohmann::json::array(), 1);
    auto saved = store.save(second, 1);
    if (!saved)
        MESSAGE("newer save failed: ", saved.error().format_message());
    REQUIRE(saved.has_value());
    const std::string committed = read(config);
    const auto published = store.current();
    REQUIRE(published != nullptr);
    CHECK(published->revision() == 2);
    CHECK(store.load_error().empty());

    // 放行旧读取：它带来的是一份陈旧的解析失败，不能盖掉刚发布的健康状态
    stale.join();
    REQUIRE(stale.outcome_.has_value());
    REQUIRE_FALSE(stale.outcome_->has_value());
    MESSAGE("stale load: ", stale.outcome_->error().format_message());
    CHECK(stale.outcome_->error().message().find("stale") != std::string::npos);
    CHECK(read(config) == committed);
    CHECK(store.current().get() == published.get());
    CHECK(store.path() == config.string());
    CHECK(store.load_error().empty());
    CHECK(store.acquire_reference_guard().has_value());
}

TEST_CASE_FIXTURE(U04AFixture, "U04-A load-race a stale good read must not clear a newer failure state")
{
    const std::string good = u04a_config(
        nlohmann::json::array({u04a_rule("first", "reference", "^R[0-9?]*$", "Resistor")}),
        nlohmann::json::array(), 1);
    write(config, good);

    ReadGate crossing_gate;
    ReadGate after_failure_gate;
    TypeMatchingStore store(classifier::registry_has_component_type, u04a_gated_reader());
    REQUIRE(store.load(config.string(), u04a_project_seed_path().string()).has_value());
    const auto published = store.current();
    REQUIRE(published != nullptr);

    // 第一读者先拿到 revision 1 的真实好字节，停在锁外，随后要跨越两次坏 load。
    PendingLoad crossing(crossing_gate, store, config.string());
    REQUIRE(crossing_gate.wait_until_paused(std::chrono::seconds(5)));

    // 较新的一次失败 load 先完成：读的是另一个坏文件
    const fs::path bad = temp.path() / "u04a_bad_config.json";
    write(bad, "{ not json");
    REQUIRE_FALSE(store.load(bad.string()).has_value());
    const std::string failure = store.load_error();
    CHECK_FALSE(failure.empty());
    CHECK(store.current().get() == published.get());  // 失败保留最后有效快照
    CHECK(store.path() == config.string());

    // 第二读者必须在第一次失败已经发布 load_error 之后才启动：它拿到的仍是好字节，
    // 之后只跨越一次「完全相同的坏 load」—— 只按错误文本变化推进代次的实现
    // 会让它以为状态没变过，从而被这条分支检出来。
    PendingLoad after_failure(after_failure_gate, store, config.string());
    REQUIRE(after_failure_gate.wait_until_paused(std::chrono::seconds(5)));

    // 完全相同的坏 load 再来一次：错误字符串一个字都没变，但它仍是新的状态发布
    REQUIRE_FALSE(store.load(bad.string()).has_value());
    CHECK(store.load_error() == failure);

    // 放行两个读者（各自独立 release/join）：都必须是过期错误，且不能把较新的失败状态改回成功
    crossing.join();
    after_failure.join();
    REQUIRE(crossing.outcome_.has_value());
    REQUIRE(after_failure.outcome_.has_value());
    CHECK_FALSE(crossing.outcome_->has_value());
    if (crossing.outcome_->has_value())
        MESSAGE("the crossing reader was allowed to publish");
    else
        CHECK(crossing.outcome_->error().message().find("stale") != std::string::npos);
    CHECK_FALSE(after_failure.outcome_->has_value());
    if (after_failure.outcome_->has_value())
        MESSAGE("the reader started after the first failure was allowed to publish");
    else
        CHECK(after_failure.outcome_->error().message().find("stale") != std::string::npos);
    CHECK(store.load_error() == failure);
    CHECK(store.current().get() == published.get());
    CHECK(store.path() == config.string());
    CHECK_FALSE(store.acquire_reference_guard().has_value());  // 坏状态不能当成 0 引用
}

TEST_CASE_FIXTURE(U04AFixture, "U04-A load-race a failed save does not make an in-flight read stale")
{
    const std::string good = u04a_config(
        nlohmann::json::array({u04a_rule("first", "reference", "^R[0-9?]*$", "Resistor")}),
        nlohmann::json::array(), 1);
    write(config, good);

    ReadGate gate;
    TypeMatchingStore store(classifier::registry_has_component_type, u04a_gated_reader());
    REQUIRE(store.load(config.string(), u04a_project_seed_path().string()).has_value());
    const std::string before = read(config);
    const auto published = store.current();
    REQUIRE(published != nullptr);

    PendingLoad pending(gate, store, config.string());
    const bool paused = gate.wait_until_paused(std::chrono::seconds(5));
    if (!paused)
        MESSAGE("the read never reached the barrier");
    REQUIRE(paused);

    // 真实的写盘失败（.tmp 被占住）：失败保存不是状态发布，不该让在途读取过期
    fs::create_directories(config.string() + ".tmp");
    const std::string next = u04a_config(
        nlohmann::json::array({u04a_rule("second", "reference", "^C[0-9?]*$", "Capacitor")}),
        nlohmann::json::array(), 1);
    auto blocked = store.save(next, 1);
    REQUIRE_FALSE(blocked.has_value());
    MESSAGE("blocked save: ", blocked.error().format_message());
    CHECK(read(config) == before);
    CHECK(store.current().get() == published.get());
    CHECK(store.load_error().empty());
    CHECK(store.path() == config.string());

    // 绿控制：失败保存不是状态发布，在途读者照常成功 ——
    // 实现不能靠「保存尝试次数」推进代次，也不能因为一次保存尝试就取消旧读者。
    pending.join();
    REQUIRE(pending.outcome_.has_value());
    CHECK(pending.outcome_->has_value());  // ← 修正：这是一次正常成功的 load，不是失败
    if (!pending.outcome_->has_value())
        MESSAGE("the in-flight read was rejected: ", pending.outcome_->error().format_message());
    CHECK(store.load_error().empty());
    REQUIRE(store.current() != nullptr);
    CHECK(store.current()->revision() == 1);   // 读到的就是磁盘上那份 revision 1
    CHECK(store.path() == config.string());
    CHECK(read(config) == before);             // load 不写盘，失败保存也没改过文件
    MatchSample reloaded;
    reloaded.reference = "R7";
    CHECK(store.current()->evaluate(reloaded).type_id == "Resistor");  // 发布的是真实读到的内容
    fs::remove_all(config.string() + ".tmp");
}

// ============================================================
// U04-B1：普通导入与批量分类接统一核心（红测试）
//
// 只调用真实生产入口与真实核心：局部 TypeMatchingStore（临时文件、fixture 成员，
// 不动 singleton、不读用户数据目录）、ClassificationService、ImportPipeline、
// ImportManager。产品尚未消费 matcher 时的业务断言失败就是本轮红；
// 夹具/前提断言（REQUIRE）失败不算业务红，Root 需按语义区分。
// ============================================================


// ------------------------------------------------------------
// 组 01：分类类型决策独立于推荐库 —— 旧引擎没有推荐结果也必须写 custom
// ------------------------------------------------------------
TEST_CASE_FIXTURE(LibraryFixture, "U04-B1 classification uses the matching config even without a recommended library")
{
    u04b1_register_types({"custom:selector"});
    u04b1_store_config(matching_store, matching_config,
                       nlohmann::json::array({u04a_rule("b1-special", "name", "^SPECIAL_",
                                                        "custom:selector")}));

    U04B1Library lib(*db, matching_store, temp.path(), "Selector");
    // 0 pins、空 footprint、真实 Reference=U、原 Unknown：2 pins 会命中旧的 Small IC 规则
    const std::string symbol_id =
        lib.insert(u04b1_part("SPECIAL_PART", "U", std::string("U"), "", "", "Unknown"));

    const core::Symbol before = lib.read(symbol_id);
    REQUIRE(before.component_type_id == "Unknown");
    REQUIRE(before.pin_count() == 0);
    REQUIRE(before.footprint().empty());
    auto reference = before.property("reference");
    REQUIRE(reference.has_value());
    REQUIRE(*reference == "U");

    // 核心前提：真实快照对这个来源给出 custom:selector
    const auto decision =
        matching_store.current()->evaluate(classifier::MatchSample::from_symbol(before));
    if (decision.status != classifier::MatchStatus::Matched)
        MESSAGE("core decision: ", classifier::match_status_name(decision.status), " ",
                decision.reason);
    REQUIRE(decision.status == classifier::MatchStatus::Matched);
    REQUIRE(decision.type_id == "custom:selector");

    services::ClassificationService service(db.get(), &matching_store);

    // 只读对照：单符号分类不得暗中写库
    auto single = service.classify_symbol(symbol_id);
    CHECK(single.has_value());
    CHECK(fix02_stored_type(*db, symbol_id) == "Unknown");

    auto summary = service.classify_all();
    if (!summary)
        MESSAGE("classify_all failed: ", summary.error().format_message());
    REQUIRE(summary.has_value());
    MESSAGE("total=", summary->total, " matched=", summary->matched,
            " type_updated=", summary->type_updated);
    CHECK(summary->type_updated == 1);   // 红：旧逻辑 results.empty() 直接 continue
    CHECK(fix02_stored_type(*db, symbol_id) == "custom:selector");
}

// ------------------------------------------------------------
// 组 03：清空规则阻止分类隐藏默认映射
// ------------------------------------------------------------
TEST_CASE_FIXTURE(LibraryFixture, "U04-B1 an empty matching config stops the hidden reference mapping")
{
    u04b1_store_config(matching_store, matching_config, nlohmann::json::array());

    U04B1Library lib(*db, matching_store, temp.path(), "EmptyRules");
    // 三种未分类形态：真实 Reference R?、Reference 缺失、显式空 Reference
    const std::string with_reference =
        lib.insert(u04b1_part("U04B1EmptyRefR", "R", std::string("R?"), "", "", "Unknown"));
    const std::string missing_reference =
        lib.insert(u04b1_part("U04B1NoReference", "R", std::nullopt, "", "", "Unknown"));
    const std::string empty_reference =
        lib.insert(u04b1_part("U04B1BlankReference", "R", std::string(), "", "", "Unknown"));

    const core::Symbol sample = lib.read(with_reference);
    REQUIRE(sample.property("reference").has_value());
    REQUIRE(*sample.property("reference") == "R?");
    const core::Symbol missing_row = lib.read(missing_reference);
    REQUIRE_FALSE(missing_row.property("reference").has_value());       // 缺失 ≠ 空串
    const core::Symbol empty_row = lib.read(empty_reference);
    REQUIRE(empty_row.property("reference").has_value());
    REQUIRE(empty_row.property("reference")->empty());                  // 显式空串

    // 核心前提：空规则下三种输入一律 Unmatched（不是 Unknown，也不是 Resistor）
    for (const core::Symbol* row : {&sample, &missing_row, &empty_row})
    {
        const auto decision =
            matching_store.current()->evaluate(classifier::MatchSample::from_symbol(*row));
        REQUIRE(decision.status == classifier::MatchStatus::Unmatched);
        REQUIRE(decision.type_id.empty());
    }

    services::ClassificationService service(db.get(), &matching_store);
    auto summary = service.classify_all();
    if (!summary)
        MESSAGE("classify_all failed: ", summary.error().format_message());
    REQUIRE(summary.has_value());
    CHECK(summary->type_updated == 0);                          // 红：旧默认位号推断写 Resistor
    CHECK(fix02_stored_type(*db, with_reference) == "Unknown");   // 红
    CHECK(fix02_stored_type(*db, missing_reference) == "Unknown");
    CHECK(fix02_stored_type(*db, empty_reference) == "Unknown");
}

// ------------------------------------------------------------
// 组 04：普通导入基于真实 Value/MPN 与精确特例
// ------------------------------------------------------------
TEST_CASE_FIXTURE(LibraryFixture, "U04-B1 ordinary import matches the real Value and MPN fields")
{
    u04b1_register_types({"custom:selector", "custom:exact"});
    u04b1_store_config(
        matching_store, matching_config,
        nlohmann::json::array({u04a_rule("b1-value", "value", "^SEL-", "custom:selector", 10),
                               u04a_rule("b1-mpn", "model", "^MPN-SEL-", "custom:selector", 5)}),
        nlohmann::json::array({u04a_exception("b1-exact", "value", "SEL-EXACT", "custom:exact")}));

    U04B1Library lib(*db, matching_store, temp.path(), "ImportFields");
    const fs::path source_file = lib.target;   // 写进已登记的单库文件，目录里只有一个 .kicad_sym
    write(source_file, R"KICAD((kicad_symbol_lib (version 20231120)
  (symbol "U04B1Fields" (property "Reference" "U") (property "Value" "SEL-1") (property "MPN" "MPN-SEL-1"))))KICAD");

    // 真实 parser 前提：Value/MPN 进入 default_value/mpn
    auto parsed = parser::SymbolLibParser::parse(source_file);
    if (!parsed)
        MESSAGE("parse failed: ", parsed.error().format_message());
    REQUIRE(parsed.has_value());
    REQUIRE(parsed->items.size() == 1);
    REQUIRE(parsed->items.front().default_value() == "SEL-1");
    REQUIRE(parsed->items.front().mpn() == "MPN-SEL-1");

    // 核心前提：这个真实来源命中 custom:selector
    const auto decision = matching_store.current()->evaluate(
        classifier::MatchSample::from_symbol(parsed->items.front()));
    REQUIRE(decision.status == classifier::MatchStatus::Matched);
    REQUIRE(decision.type_id == "custom:selector");

    services::ImportPipeline first(*db, nullptr, false, &matching_store);
    auto imported = first | services::symbols_from{lib.symbol_dir.string(), ""} | services::execute;
    MESSAGE("first import: symbols=", imported.symbols, " skipped=", imported.skipped);
    REQUIRE(imported.symbols == 1);
    const std::string symbol_id = lib.find_id("U04B1Fields");
    CHECK(fix02_stored_type(*db, symbol_id) == "custom:selector");   // 红：当前新行 Unknown

    // 已存在 Unknown 行：源更新到命中值后必须补齐（UUID 保留、字段真更新、mtime 推进 2 秒）
    U04B1Library update_lib(*db, matching_store, temp.path(), "ImportUpdate");
    const fs::path update_file = update_lib.target;
    write(update_file, R"KICAD((kicad_symbol_lib (version 20231120)
  (symbol "U04B1Update" (property "Reference" "U") (property "Value" "v1") (property "MPN" "model1"))))KICAD");
    services::ImportPipeline first_pass(*db, nullptr, false, &matching_store);
    auto created = first_pass | services::symbols_from{update_lib.symbol_dir.string(), ""} |
                   services::execute;
    MESSAGE("update first pass: symbols=", created.symbols, " skipped=", created.skipped);
    REQUIRE(created.symbols == 1);
    const core::Symbol before = update_lib.read(update_lib.find_id("U04B1Update"));
    REQUIRE(before.component_type_id == "Unknown");
    REQUIRE(before.default_value() == "v1");
    REQUIRE(before.mpn() == "model1");

    write(update_file, R"KICAD((kicad_symbol_lib (version 20231120)
  (symbol "U04B1Update" (property "Reference" "U") (property "Value" "SEL-2") (property "MPN" "MPN-SEL-2"))))KICAD");
    fs::last_write_time(update_file,
                        fs::last_write_time(update_file) + std::chrono::seconds(2));

    services::ImportPipeline second_pass(*db, nullptr, false, &matching_store);
    auto updated = second_pass | services::symbols_from{update_lib.symbol_dir.string(), ""} |
                   services::execute;
    MESSAGE("update second pass: symbols=", updated.symbols, " skipped=", updated.skipped);
    REQUIRE(updated.symbols == 1);   // 没有被 mtime 快照跳过
    const core::Symbol after = update_lib.read(before.id());
    CHECK(after.id() == before.id());           // UUID 保留
    REQUIRE(after.default_value() == "SEL-2");  // 源字段确实更新
    REQUIRE(after.mpn() == "MPN-SEL-2");
    CHECK(after.component_type_id == "custom:selector");   // 红：当前保留 Unknown

    // 精确特例：原文相等优先于低层正则。大小写/空格不等时特例不命中，
    // 之后是否落正则由 ^SEL- 的实际语义决定（不 trim、不折叠大小写）。
    MatchSample exact;
    exact.value = "SEL-EXACT";
    const auto exact_decision = matching_store.current()->evaluate(exact);
    REQUIRE(exact_decision.status == classifier::MatchStatus::Matched);
    REQUIRE(exact_decision.type_id == "custom:exact");
    REQUIRE(exact_decision.evidence.front().source == classifier::MatchEvidenceSource::Exception);

    // 小写原文：特例区分大小写（不是特例），默认 icase 的 ^SEL- 正则可命中
    MatchSample case_miss;
    case_miss.value = "sel-exact";
    const auto case_decision = matching_store.current()->evaluate(case_miss);
    REQUIRE(case_decision.status == classifier::MatchStatus::Matched);
    REQUIRE(case_decision.type_id == "custom:selector");   // 落到正则，不是特例
    REQUIRE(case_decision.evidence.front().source == classifier::MatchEvidenceSource::Rule);

    // 尾随空格：特例原文不等；^SEL- 不锚定结尾，仍落正则
    MatchSample trailing_miss;
    trailing_miss.value = "SEL-EXACT ";
    const auto trailing_decision = matching_store.current()->evaluate(trailing_miss);
    REQUIRE(trailing_decision.status == classifier::MatchStatus::Matched);
    REQUIRE(trailing_decision.type_id == "custom:selector");
    REQUIRE(trailing_decision.evidence.front().source == classifier::MatchEvidenceSource::Rule);

    // 前导空格：^SEL- 的 ^ 锚点不命中，整体 Unmatched、type/evidence 为空
    MatchSample leading_miss;
    leading_miss.value = " SEL-EXACT";
    const auto leading_decision = matching_store.current()->evaluate(leading_miss);
    if (leading_decision.status != classifier::MatchStatus::Unmatched)
        MESSAGE("leading-space sample: ", classifier::match_status_name(leading_decision.status),
                " ", leading_decision.reason);
    REQUIRE(leading_decision.status == classifier::MatchStatus::Unmatched);
    REQUIRE(leading_decision.type_id.empty());
    REQUIRE(leading_decision.evidence.empty());
}

// ------------------------------------------------------------
// 组 05：普通导入在清空规则下不改写类型（含已有 Unknown 行的源更新）
// ------------------------------------------------------------
TEST_CASE_FIXTURE(LibraryFixture, "U04-B1 ordinary import keeps types unwritten under an empty config")
{
    u04b1_store_config(matching_store, matching_config, nlohmann::json::array());

    U04B1Library lib(*db, matching_store, temp.path(), "EmptyImport");
    const fs::path source_file = lib.target;   // 单库文件，目录里只有一个 .kicad_sym
    write(source_file, R"KICAD((kicad_symbol_lib (version 20231120)
  (symbol "U04B1EmptyImport" (property "Reference" "R?") (property "Value" "v1"))))KICAD");

    services::ImportPipeline first(*db, nullptr, false, &matching_store);
    auto created = first | services::symbols_from{lib.symbol_dir.string(), ""} | services::execute;
    REQUIRE(created.symbols == 1);
    const core::Symbol before = lib.read(lib.find_id("U04B1EmptyImport"));
    CHECK(before.component_type_id == "Unknown");   // 红：当前按前缀 R 落 Resistor

    // 源更新（Value 与真实 Reference 同时变）+ mtime 推进 2 秒
    write(source_file, R"KICAD((kicad_symbol_lib (version 20231120)
  (symbol "U04B1EmptyImport" (property "Reference" "U") (property "Value" "v2"))))KICAD");
    fs::last_write_time(source_file,
                        fs::last_write_time(source_file) + std::chrono::seconds(2));

    services::ImportPipeline second(*db, nullptr, false, &matching_store);
    auto updated = second | services::symbols_from{lib.symbol_dir.string(), ""} | services::execute;
    REQUIRE(updated.symbols == 1);
    const core::Symbol after = lib.read(before.id());
    CHECK(after.id() == before.id());
    REQUIRE(after.default_value() == "v2");
    REQUIRE(after.property("reference").has_value());
    REQUIRE(*after.property("reference") == "U");
    CHECK(after.component_type_id == "Unknown");    // 红：空配置下不许走私有默认映射

    // 核心全程 Unmatched（不是 Unknown 结论，也不是命中）
    const auto decision =
        matching_store.current()->evaluate(classifier::MatchSample::from_symbol(after));
    REQUIRE(decision.status == classifier::MatchStatus::Unmatched);
}

// ------------------------------------------------------------
// 组 06：已知类型身份在配置给出其他候选时仍原样保留（绿对照 + 配置前提）
// ------------------------------------------------------------
TEST_CASE_FIXTURE(LibraryFixture, "U04-B1 known type identities survive a different config candidate")
{
    u04b1_register_types({"custom:selector"});
    u04b1_store_config(matching_store, matching_config,
                       nlohmann::json::array({u04a_rule("b1-known", "reference", "^R[0-9?]*$",
                                                        "Resistor")}));

    U04B1Library lib(*db, matching_store, temp.path(), "KnownTypes");
    const std::string builtin = lib.insert(u04b1_part("U04B1KnownOpAmp", "R", std::string("R?"), "", "", "OpAmp"));
    const std::string custom = lib.insert(u04b1_part("U04B1KnownCustom", "R", std::string("R?"), "", "", "custom:selector"));
    const std::string raw = lib.insert(u04b1_part("U04B1KnownRaw", "R", std::string("R?"), "", "", "LegacyRawId"));
    const std::string unknown = lib.insert(u04b1_part("U04B1KnownUnknown", "R", std::string("R?"), "", "", "Unknown"));

    // 配置前提：同一来源的核心结论确实是另一个类型（Resistor）
    const auto decision = matching_store.current()->evaluate(
        classifier::MatchSample::from_symbol(lib.read(unknown)));
    REQUIRE(decision.status == classifier::MatchStatus::Matched);
    REQUIRE(decision.type_id == "Resistor");

    services::ClassificationService service(db.get(), &matching_store);
    auto summary = service.classify_all();
    REQUIRE(summary.has_value());
    CHECK(fix02_stored_type(*db, builtin) == "OpAmp");            // 绿：已知内置保护
    CHECK(fix02_stored_type(*db, custom) == "custom:selector");   // 绿：已登记 custom 保护
    CHECK(fix02_stored_type(*db, raw) == "LegacyRawId");          // 绿：未注册历史 raw ID 保护
    CHECK(fix02_stored_type(*db, unknown) == "Resistor");         // 绿对照：空/Unknown 才可补
}

// ------------------------------------------------------------
// 组 07：坏配置阻止分类，reload 后恢复；未 load 的显式 store 也拒绝业务
// ------------------------------------------------------------
TEST_CASE_FIXTURE(LibraryFixture, "U04-B1 a bad matching config blocks classification until reload")
{
    U04B1Library lib(*db, matching_store, temp.path(), "BadConfig");
    const std::string symbol_id =
        lib.insert(u04b1_part("U04B1BadConfig", "R", std::string("R?"), "", "", "Unknown"));

    // 先有效 load（fixture 已装默认种子），再写坏内容 load：last-valid 保留、业务拒绝
    write(matching_config, "{ this is not a matching config");
    auto bad = matching_store.load(matching_config.string());
    REQUIRE_FALSE(bad.has_value());                                         // 前提：坏内容确实被拒
    REQUIRE_FALSE(matching_store.load_error().empty());
    REQUIRE(matching_store.current() != nullptr);                           // 展示口仍是旧快照
    REQUIRE_FALSE(matching_store.acquire_business_snapshot().has_value());  // 业务领取必须失败

    services::ClassificationService service(db.get(), &matching_store);
    auto summary = service.classify_all();
    if (summary)
        MESSAGE("bad-config classify_all unexpectedly succeeded: total=", summary->total,
                " type_updated=", summary->type_updated);
    CHECK_FALSE(summary.has_value());                                  // 红：旧服务忽略 matcher
    CHECK(fix02_stored_type(*db, symbol_id) == "Unknown");             // 红：DB 原样
    auto single = service.classify_symbol(symbol_id);
    CHECK_FALSE(single.has_value());                                   // 红：单符号同样必须失败

    // 未 load 的显式局部 store：不能用 singleton、也不能用 last-valid 冒充健康
    classifier::TypeMatchingStore fresh;
    services::ClassificationService unloaded(db.get(), &fresh);
    CHECK_FALSE(unloaded.classify_all().has_value());
    CHECK(fix02_stored_type(*db, symbol_id) == "Unknown");

    // 修复文件并 reload 后，同一个 service 恢复正常分类
    write(matching_config, read(fs::path(KFORGE_TEST_PROJECT_ROOT) / "config/component_type_matching.json"));
    REQUIRE(matching_store.load(matching_config.string()).has_value());
    REQUIRE(matching_store.acquire_business_snapshot().has_value());
    auto fixed = service.classify_all();
    REQUIRE(fixed.has_value());
    CHECK(fix02_stored_type(*db, symbol_id) == "Resistor");   // 红：修复后必须真能补类型
}

// ------------------------------------------------------------
// 组 08：坏配置阻止普通导入、桥接与同源重试
// ------------------------------------------------------------
TEST_CASE_FIXTURE(LibraryFixture, "U04-B1 a bad matching config blocks ordinary import and allows retry after reload")
{
    U04B1Library lib(*db, matching_store, temp.path(), "BadImport");
    const fs::path source_file = lib.target;   // 单库文件：目录里只有一个 .kicad_sym
    write(source_file, R"KICAD((kicad_symbol_lib (version 20231120)
  (symbol "U04B1BadImport" (property "Reference" "R?") (property "Value" "b1"))))KICAD");
    const std::string source_bytes = read(source_file);

    write(matching_config, "{ broken");
    REQUIRE_FALSE(matching_store.load(matching_config.string()).has_value());
    REQUIRE_FALSE(matching_store.acquire_business_snapshot().has_value());

    // 坏配置下的每个入口独立 SUBCASE：各自全新的目录/DB 前提，
    // 不会出现「首个入口已消费 mtime，后两个入口只是被跳过」的假独立证据。
    const int libraries_before = count_rows(*db, "libraries");
    const int snapshots_before = u04b1_imported_files(*db);

    SUBCASE("symbols_from entry")
    {
        services::ImportPipeline pipe(*db, nullptr, false, &matching_store);
        auto blocked = pipe | services::symbols_from{lib.symbol_dir.string(), ""} | services::execute;
        MESSAGE("blocked import: symbols=", blocked.symbols, " skipped=", blocked.skipped);
        CHECK(blocked.symbols == 0);                         // 红：旧管道照样导入
        CHECK(u04b1_count_symbols(*db, "name = 'U04B1BadImport'") == 0);
        CHECK(u04b1_imported_files(*db) == snapshots_before);   // 源快照未被消费
        CHECK(count_rows(*db, "libraries") == libraries_before); // 不新增库行
        CHECK(read(source_file) == source_bytes);               // 源文件未被改写
    }

    SUBCASE("footprints_from entry")
    {
        // 该目录确实含 .kicad_sym：footprints_from 的路径同样必须被健康门挡住
        services::ImportPipeline fp_pipe(*db, nullptr, false, &matching_store);
        auto fp_blocked =
            fp_pipe | services::footprints_from{lib.symbol_dir.string()} | services::execute;
        MESSAGE("blocked footprint phase: symbols=", fp_blocked.symbols);
        CHECK(u04b1_count_symbols(*db, "name = 'U04B1BadImport'") == 0);
        CHECK(u04b1_imported_files(*db) == snapshots_before);
        CHECK(count_rows(*db, "libraries") == libraries_before);
        CHECK(read(source_file) == source_bytes);
    }

    SUBCASE("import manager entry")
    {
        // 经最外层 ImportManager（显式注入同一 store）
        api::ImportManager manager(*db, nullptr, &matching_store);
        auto managed = manager.import_directory(lib.symbol_dir.string());
        MESSAGE("blocked manager import: symbols=", managed.symbols);
        CHECK(managed.symbols == 0);
        CHECK(u04b1_count_symbols(*db, "name = 'U04B1BadImport'") == 0);
        CHECK(u04b1_imported_files(*db) == snapshots_before);
        CHECK(count_rows(*db, "libraries") == libraries_before);
        CHECK(read(source_file) == source_bytes);
    }

    SUBCASE("library service bridge")
    {
        // util::Result 桥：真实符号目录（不用「单文件当目录」那条已知不支持路径）
        services::LibraryService bridge(db.get(), &matching_store);
        auto bridged = bridge.import_directory(lib.symbol_dir);
        if (bridged)
            MESSAGE("blocked bridge import unexpectedly succeeded: symbols=", bridged->symbols);
        CHECK_FALSE(bridged.has_value());                    // 红：旧桥忽略 matcher 照样成功
        CHECK(u04b1_count_symbols(*db, "name = 'U04B1BadImport'") == 0);
        CHECK(u04b1_imported_files(*db) == snapshots_before);
        CHECK(count_rows(*db, "libraries") == libraries_before);
        CHECK(read(source_file) == source_bytes);
    }

    // 修复配置 reload：完全相同的源、不改 mtime 也要能重试成功
    write(matching_config, read(fs::path(KFORGE_TEST_PROJECT_ROOT) / "config/component_type_matching.json"));
    REQUIRE(matching_store.load(matching_config.string()).has_value());
    services::ImportPipeline retry(*db, nullptr, false, &matching_store);
    auto retried = retry | services::symbols_from{lib.symbol_dir.string(), ""} | services::execute;
    MESSAGE("retry: symbols=", retried.symbols, " skipped=", retried.skipped);
    CHECK(retried.symbols == 1);   // 红：旧管道第一次已导入并记录 mtime，重试只会 skip
    CHECK(u04b1_count_symbols(*db, "name = 'U04B1BadImport'") == 1);
}

// ------------------------------------------------------------
// 组 10：正式来源竞态 —— worker 改了任一匹配输入，旧决策不得写回
// ------------------------------------------------------------
TEST_CASE_FIXTURE(LibraryFixture, "U04-B1 a concurrent source change is not overwritten by a stale decision")
{
    // 每个 SUBCASE 走一遍完整用例体：来源计划 + 第二连接要执行的 UPDATE（不含 WHERE）
    std::string plan_name = "U04B1RaceRef";
    std::string plan_prefix = "R";
    std::optional<std::string> plan_reference = std::string("R?");
    std::string plan_sql;
    std::string plan_expect_field;
    std::string plan_expect_value;

    SUBCASE("reference")
    {
        // 只改真实 Reference 属性：缓存前缀列保持 R，防「只比较旧 prefix 列」的假修复
        plan_sql = "UPDATE symbols SET properties_json = json_set(properties_json, '$.reference', 'U')";
        plan_expect_field = "reference";
        plan_expect_value = "U";
    }
    SUBCASE("name")
    {
        plan_sql = "UPDATE symbols SET name = 'U04B1RaceRenamed'";
        plan_expect_field = "name";
        plan_expect_value = "U04B1RaceRenamed";
    }
    SUBCASE("value")
    {
        plan_sql = "UPDATE symbols SET default_value = 'v2'";
        plan_expect_field = "value";
        plan_expect_value = "v2";
    }
    SUBCASE("model")
    {
        plan_sql = "UPDATE symbols SET mpn = 'm2'";
        plan_expect_field = "model";
        plan_expect_value = "m2";
    }
    SUBCASE("description")
    {
        plan_sql = "UPDATE symbols SET description = 'Precision OpAmp'";
        plan_expect_field = "description";
        plan_expect_value = "Precision OpAmp";
    }
    SUBCASE("keywords")
    {
        plan_sql = "UPDATE symbols SET properties_json = json_set(properties_json, '$.keywords', 'opamp')";
        plan_expect_field = "keywords";
        plan_expect_value = "opamp";
    }
    SUBCASE("missing reference becomes explicit empty")
    {
        plan_name = "U04B1RaceMissing";
        plan_prefix = "R";
        plan_reference = std::nullopt;
        plan_sql = "UPDATE symbols SET properties_json = json_set(properties_json, '$.reference', '')";
        plan_expect_field = "reference";
        plan_expect_value = "";
        // 初始来源靠 name 命中 Resistor（旧的位号推断仍能进入写回：prefix R）
        u04b1_store_config(matching_store, matching_config,
                           nlohmann::json::array({u04a_rule("b1-race-name", "name",
                                                            "^U04B1RaceMissing$", "Resistor")}));
    }

    U04B1Library lib(*db, matching_store, temp.path(), "RaceSource");
    const std::string symbol_id =
        lib.insert(u04b1_part(plan_name, plan_prefix, plan_reference, "v1", "m1", "Unknown"));

    // 输入前提：原类型 Unknown、Reference 缺失/存在与计划一致
    const core::Symbol before = lib.read(symbol_id);
    REQUIRE(before.component_type_id == "Unknown");
    REQUIRE(before.property("reference").has_value() == plan_reference.has_value());

    // 核心前提：原来源在真实快照上命中 Resistor（只作验证，不参与产品写回）
    const auto decision =
        matching_store.current()->evaluate(classifier::MatchSample::from_symbol(before));
    if (decision.status != classifier::MatchStatus::Matched)
        MESSAGE("core decision: ", classifier::match_status_name(decision.status), " ",
                decision.reason);
    REQUIRE(decision.status == classifier::MatchStatus::Matched);
    REQUIRE(decision.type_id == "Resistor");

    U04B1SourceRace race(*db, db->path(), plan_sql + " WHERE id = '" + symbol_id + "'");
    services::ClassificationService service(db.get(), &matching_store);
    auto summary = service.classify_all();
    if (!summary)
        MESSAGE("classify_all failed: ", summary.error().format_message());

    // service 返回后先显式完成握手（放行 + join），再读任何跨线程状态：
    // 正常路径 worker 早已提交完；没进 BEGIN 的错误路径也不会与 worker 竞态。
    race.finish_join();
    REQUIRE_FALSE(race.callback_error);   // 回调异常只记录，不跨 C ABI

    // 夹具时序必须真的发生：否则测试失败，不当业务通过
    REQUIRE(race.worker_started);
    REQUIRE(race.begin_seen);
    REQUIRE_FALSE(race.worker_timeout);
    REQUIRE_FALSE(race.handshake_timeout);
    if (!race.worker_ok)
        MESSAGE("second connection failed: ", race.worker_error);
    REQUIRE(race.worker_ok);

    const core::Symbol after = lib.read(symbol_id);
    // 来源确实变了、类型仍 Unknown
    if (plan_expect_field == "reference")
    {
        REQUIRE(after.property("reference").has_value());
        if (plan_reference.has_value())
            CHECK(*after.property("reference") == plan_expect_value);
        else
            CHECK(after.property("reference")->empty());   // missing -> 显式空串
        CHECK(after.name() == plan_name);                  // 其他三个匹配输入未变
        CHECK(after.default_value() == "v1");
        CHECK(after.mpn() == "m1");
        CHECK(after.reference_prefix() == "R");            // 缓存前缀列没有被改动
    }
    else if (plan_expect_field == "name")
        CHECK(after.name() == plan_expect_value);
    else if (plan_expect_field == "value")
        CHECK(after.default_value() == plan_expect_value);
    else if (plan_expect_field == "model")
        CHECK(after.mpn() == plan_expect_value);
    else if (plan_expect_field == "description")
        CHECK(after.description() == plan_expect_value);
    else
        CHECK(after.property("keywords") == std::optional<std::string>(plan_expect_value));
    CHECK(after.component_type_id == "Unknown");       // 红：当前写 Resistor

    REQUIRE(summary.has_value());
    CHECK(summary->type_updated == 0);                 // 红：当前 1
}

// ------------------------------------------------------------
// 组 12：真 SQL NULL 的匹配、未匹配与 CAS 保护
// ------------------------------------------------------------
TEST_CASE_FIXTURE(LibraryFixture, "U04-B1 real SQL NULL types are matched, preserved and CAS-protected")
{
    U04B1Library lib(*db, matching_store, temp.path(), "NullType");
    const std::string fillable =
        lib.insert(u04b1_part("U04B1NullFill", "R", std::string("R?"), "", "", "Unknown"));
    const std::string staying =
        lib.insert(u04b1_part("U04B1NullStay", "R", std::string("R?"), "", "", "Unknown"));

    // 真 NULL（不是空串）并先用 sqlite3_column_type 证明
    u04b1_raw_exec(*db, "UPDATE symbols SET component_type = NULL WHERE id IN ('" + fillable +
                            "', '" + staying + "')");
    REQUIRE(u04b1_raw_column(*db, fillable, "component_type").is_null);
    REQUIRE(u04b1_raw_column(*db, staying, "component_type").is_null);
    {
        const core::Symbol row = lib.read(fillable);
        REQUIRE(row.component_type_id.empty());   // repo 读回 empty，不规范化成 Unknown
        REQUIRE(row.property("reference").has_value());
        REQUIRE(*row.property("reference") == "R?");
    }

    services::ClassificationService service(db.get(), &matching_store);
    // 默认配置：真实 Reference R? 把真 NULL 补成 Resistor
    auto filled = service.classify_all();
    if (!filled)
        MESSAGE("classify_all failed: ", filled.error().format_message());
    REQUIRE(filled.has_value());
    CHECK(filled->type_updated == 2);                    // 两行真 NULL 都按真实 Reference 补齐
    CHECK(fix02_stored_type(*db, fillable) == "Resistor");
    CHECK(fix02_stored_type(*db, staying) == "Resistor");

    // 空配置：另一行真 NULL 保持 NULL，不被规范化成 Unknown/Resistor
    REQUIRE(db->execute("UPDATE symbols SET component_type = NULL WHERE id = '" + staying + "'")
                .has_value());
    REQUIRE(u04b1_raw_column(*db, staying, "component_type").is_null);
    u04b1_store_config(matching_store, matching_config, nlohmann::json::array());
    const core::Symbol staying_before = lib.read(staying);
    const auto decision =
        matching_store.current()->evaluate(classifier::MatchSample::from_symbol(staying_before));
    REQUIRE(decision.status == classifier::MatchStatus::Unmatched);

    auto unmatched = service.classify_all();
    REQUIRE(unmatched.has_value());
    CHECK(unmatched->type_updated == 0);                       // 红：旧默认映射写 Resistor
    CHECK(u04b1_raw_column(*db, staying, "component_type").is_null);   // 红：仍是真 NULL

    // CAS 原语：另取一行真 NULL（不被上面的批量分类触碰），
    // NULL 快照（expected=""）之后被改成已知类型 → 拒绝，新元数据保留
    const std::string cas_row =
        lib.insert(u04b1_part("U04B1NullCas", "R", std::string("R?"), "", "", "Unknown"));
    u04b1_raw_exec(*db, "UPDATE symbols SET component_type = NULL WHERE id = '" + cas_row + "'");
    REQUIRE(u04b1_raw_column(*db, cas_row, "component_type").is_null);
    const std::string expected = lib.read(cas_row).component_type_id;
    REQUIRE(expected.empty());
    u04b1_raw_exec(*db, "UPDATE symbols SET component_type = 'OpAmp', mpn = 'changed' WHERE id = '" +
                            cas_row + "'");
    {
        auto session = db->session();
        auto changed = storage::SymbolRepository(session).update_component_type_if_current(
            cas_row, expected, "Resistor");
        REQUIRE(changed.has_value());
        CHECK_FALSE(*changed);                                  // 期望值不匹配 -> 不覆盖
    }
    CHECK(fix02_stored_type(*db, cas_row) == "OpAmp");
    CHECK(lib.read(cas_row).mpn() == "changed");

    // 字面 Unknown 快照同样保护（期望值不能和 NULL/empty 混用）
    u04b1_raw_exec(*db,
                   "UPDATE symbols SET component_type = 'Unknown' WHERE id = '" + fillable + "'");
    const std::string unknown_expected = lib.read(fillable).component_type_id;
    REQUIRE(unknown_expected == "Unknown");
    u04b1_raw_exec(*db,
                   "UPDATE symbols SET component_type = 'custom:local' WHERE id = '" + fillable +
                       "'");
    {
        auto session = db->session();
        auto changed = storage::SymbolRepository(session).update_component_type_if_current(
            fillable, unknown_expected, "Capacitor");
        REQUIRE(changed.has_value());
        CHECK_FALSE(*changed);
    }
    CHECK(fix02_stored_type(*db, fillable) == "custom:local");
}

// ------------------------------------------------------------
// 组 13：真 NULL 的同批回滚
// ------------------------------------------------------------
TEST_CASE_FIXTURE(LibraryFixture, "U04-B1 a failed batch rolls a real NULL type back to NULL")
{
    U04B1Library lib(*db, matching_store, temp.path(), "NullRollback");
    // 名字排序（find_all ORDER BY name）让 NULL 行先处理，第二行触发失败
    const std::string first =
        lib.insert(u04b1_part("U04B1NullA", "R", std::string("R?"), "keep-value", "keep-mpn", "Unknown"));
    const std::string second =
        lib.insert(u04b1_part("U04B1NullB", "R", std::string("R?"), "", "", "Unknown"));

    u04b1_raw_exec(*db, "UPDATE symbols SET component_type = NULL WHERE id = '" + first + "'");
    REQUIRE(u04b1_raw_column(*db, first, "component_type").is_null);
    u04b1_raw_exec(*db,
                   "CREATE TRIGGER u04b1_null_block BEFORE UPDATE ON symbols WHEN NEW.id = '" +
                       second + "' BEGIN SELECT RAISE(ABORT, 'u04b1 blocked'); END");

    services::ClassificationService service(db.get(), &matching_store);
    auto failed = service.classify_all();
    if (failed)
        MESSAGE("classify_all unexpectedly succeeded: type_updated=", failed->type_updated);
    REQUIRE_FALSE(failed.has_value());
    const std::string message = failed.error().format_message();
    MESSAGE("batch error: ", message);
    CHECK(message.find("0 committed") != std::string::npos);   // 此前已提交 0
    CHECK(u04b1_raw_column(*db, first, "component_type").is_null);   // 回到真 NULL，不是 empty/Unknown
    const core::Symbol restored = lib.read(first);
    CHECK(restored.default_value() == "keep-value");                 // 其他字段保留
    CHECK(restored.mpn() == "keep-mpn");
    REQUIRE(restored.property("reference").has_value());
    CHECK(*restored.property("reference") == "R?");

    // 移除触发器后重试：同一生产方法把两行都更新
    u04b1_raw_exec(*db, "DROP TRIGGER u04b1_null_block");
    auto retry = service.classify_all();
    if (!retry)
        MESSAGE("retry failed: ", retry.error().format_message());
    REQUIRE(retry.has_value());
    CHECK(retry->type_updated == 2);
    CHECK(fix02_stored_type(*db, first) == "Resistor");
    CHECK(fix02_stored_type(*db, second) == "Resistor");
}

// ------------------------------------------------------------
// 组 14：500 条边界（部分提交 + 读取失败）
// ------------------------------------------------------------
TEST_CASE_FIXTURE(LibraryFixture, "U04-B1 the 501st row fails after 500 committed and read failures are reported")
{
    U04B1Library lib(*db, matching_store, temp.path(), "BatchBoundary");
    std::vector<std::string> ids;
    ids.reserve(501);
    for (int index = 1; index <= 500; ++index)
    {
        char name[32];
        std::snprintf(name, sizeof(name), "U04B1Batch%03d", index);
        ids.push_back(lib.insert(u04b1_part(name, "R", std::string("R?"), "", "", "Unknown")));
    }
    // 排序在最后（ORDER BY name）的第 501 行：触发器让它的 UPDATE 失败
    const std::string last =
        lib.insert(u04b1_part("U04B1BatchLast", "R", std::string("R?"), "", "", "Unknown"));
    ids.push_back(last);
    REQUIRE(ids.size() == 501);
    u04b1_raw_exec(*db,
                   "CREATE TRIGGER u04b1_batch_block BEFORE UPDATE ON symbols WHEN NEW.id = '" +
                       last + "' BEGIN SELECT RAISE(ABORT, 'u04b1 batch blocked'); END");

    services::ClassificationService service(db.get(), &matching_store);
    auto failed = service.classify_all();
    if (failed)
        MESSAGE("classify_all unexpectedly succeeded: type_updated=", failed->type_updated);
    REQUIRE_FALSE(failed.has_value());
    const std::string message = failed.error().format_message();
    MESSAGE("boundary error: ", message);
    CHECK(message.find("500 committed") != std::string::npos);   // 首批已提交计数必须准确
    CHECK(u04b1_count_symbols(*db, "component_type = 'Resistor'") == 500);
    CHECK(fix02_stored_type(*db, last) == "Unknown");            // 失败行原样
    CHECK(fix02_stored_type(*db, ids.front()) == "Resistor");    // 首批确实落库

    // 真实 find_all 读取错误（表不存在 → prepare 失败）：报错而不是空 Summary。
    // 本用例再无其他读取，放在最后一步做。
    u04b1_raw_exec(*db, "DROP TRIGGER u04b1_batch_block");
    u04b1_raw_exec(*db, "DROP TABLE symbols");
    auto unreadable = service.classify_all();
    if (unreadable)
        MESSAGE("read failure was reported as a summary: total=", unreadable->total);
    CHECK_FALSE(unreadable.has_value());   // 读失败必须报错
}

// ------------------------------------------------------------
// B01：四个独立来源字段各自携带精确特例，经真实分类落 DB
// ------------------------------------------------------------
TEST_CASE_FIXTURE(LibraryFixture, "U04-B1 four independent source fields carry exact exceptions into classification")
{
    u04b1_register_types({"custom:selector", "custom:exact"});

    enum class B1Field
    {
        Name,
        Value,
        Model,
        Reference,
    };
    struct FieldPlan
    {
        B1Field field = B1Field::Name;
        std::string label;    // 配置字段名
        std::string prefix;   // 该字段文本前缀（正则为 ^<prefix>-）
        std::string exact;    // 精确特例 key（原文）
        std::string regex_only;
        std::string case_miss;
        std::string space_miss;
    };
    FieldPlan plan;
    SUBCASE("name field") { plan = {B1Field::Name, "name", "B1NAME"}; }
    SUBCASE("value field") { plan = {B1Field::Value, "value", "B1VALUE"}; }
    SUBCASE("model field") { plan = {B1Field::Model, "model", "B1MODEL"}; }
    SUBCASE("reference field") { plan = {B1Field::Reference, "reference", "B1REF"}; }
    plan.exact = plan.prefix + "-KEY";
    plan.regex_only = plan.prefix + "-REGEX";
    plan.case_miss = plan.prefix + "-key";   // 特例区分大小写 -> 不是特例
    plan.space_miss = " " + plan.exact;      // ^ 锚点 + 不 trim -> 不命中

    // 只登记所选字段的规则与特例：其他字段没有偷偷命中的机会
    // （model 样本尤其不能有 Value 规则更高优先级命中）。
    u04b1_store_config(
        matching_store, matching_config,
        nlohmann::json::array(
            {u04a_rule("b1-field-regex", plan.label, "^" + plan.prefix + "-", "custom:selector")}),
        nlohmann::json::array(
            {u04a_exception("b1-field-exact", plan.label, plan.exact, "custom:exact")}));

    auto sample_of = [&plan](const std::string& text)
    {
        classifier::MatchSample sample;
        switch (plan.field)
        {
            case B1Field::Name: sample.name = text; break;
            case B1Field::Value: sample.value = text; break;
            case B1Field::Model: sample.model = text; break;
            case B1Field::Reference: sample.reference = text; break;
        }
        return sample;
    };
    // 除 reference 样本外实际 Reference=U、0 pins、空 footprint：旧推荐库拿不到结论
    auto part_with = [&plan](const std::string& symbol_name, const std::string& text)
    {
        switch (plan.field)
        {
            case B1Field::Name:
                return u04b1_part(text, "U", std::string("U"), "plain-value", "plain-model");
            case B1Field::Value:
                return u04b1_part(symbol_name, "U", std::string("U"), text, "plain-model");
            case B1Field::Model:
                return u04b1_part(symbol_name, "U", std::string("U"), "plain-value", text);
            case B1Field::Reference:
                return u04b1_part(symbol_name, "U", text, "plain-value", "plain-model");
        }
        return core::Symbol();
    };

    U04B1Library lib(*db, matching_store, temp.path(), "FieldsCore");
    const std::string exact_id = lib.insert(part_with("U04B1B1Exact", plan.exact));
    const std::string regex_id = lib.insert(part_with("U04B1B1Regex", plan.regex_only));

    // 核心前提：精确原文 -> 特例；同字段不同原文 -> 低层正则
    const core::Symbol exact_row = lib.read(exact_id);
    REQUIRE(exact_row.pin_count() == 0);
    REQUIRE(exact_row.footprint().empty());
    const auto exact_decision =
        matching_store.current()->evaluate(classifier::MatchSample::from_symbol(exact_row));
    if (exact_decision.status != classifier::MatchStatus::Matched)
        MESSAGE("exact decision: ", classifier::match_status_name(exact_decision.status), " ",
                exact_decision.reason);
    REQUIRE(exact_decision.status == classifier::MatchStatus::Matched);
    REQUIRE(exact_decision.type_id == "custom:exact");
    REQUIRE_FALSE(exact_decision.evidence.empty());
    REQUIRE(exact_decision.evidence.front().source == classifier::MatchEvidenceSource::Exception);

    const auto regex_decision = matching_store.current()->evaluate(
        classifier::MatchSample::from_symbol(lib.read(regex_id)));
    REQUIRE(regex_decision.status == classifier::MatchStatus::Matched);
    REQUIRE(regex_decision.type_id == "custom:selector");
    REQUIRE_FALSE(regex_decision.evidence.empty());
    REQUIRE(regex_decision.evidence.front().source == classifier::MatchEvidenceSource::Rule);

    // 原文边界（依据该配置 regex 的实际语义，不写「全部仍匹配」的错误预期）
    const auto case_decision = matching_store.current()->evaluate(sample_of(plan.case_miss));
    REQUIRE(case_decision.status == classifier::MatchStatus::Matched);
    REQUIRE(case_decision.type_id == "custom:selector");
    REQUIRE(case_decision.evidence.front().source == classifier::MatchEvidenceSource::Rule);
    const auto space_decision = matching_store.current()->evaluate(sample_of(plan.space_miss));
    if (space_decision.status != classifier::MatchStatus::Unmatched)
        MESSAGE("space-miss decision: ", classifier::match_status_name(space_decision.status), " ",
                space_decision.reason);
    REQUIRE(space_decision.status == classifier::MatchStatus::Unmatched);
    REQUIRE(space_decision.type_id.empty());
    REQUIRE(space_decision.evidence.empty());

    services::ClassificationService service(db.get(), &matching_store);
    // 只读对照：单符号分类不得写库；旧推荐库没有结论时不假设一定有条目
    auto single = service.classify_symbol(exact_id);
    CHECK(single.has_value());
    if (single && !single->empty())
        MESSAGE("single-symbol type: ", single->front().type_id);
    CHECK(fix02_stored_type(*db, exact_id) == "Unknown");

    auto summary = service.classify_all();
    if (!summary)
        MESSAGE("classify_all failed: ", summary.error().format_message());
    REQUIRE(summary.has_value());   // 拆分复合断言：存在性是前提，计数是业务预期
    MESSAGE("field=", plan.label, " total=", summary->total,
            " type_updated=", summary->type_updated);
    CHECK(summary->type_updated == 2);                            // 红：旧路径无推荐结果就不写
    CHECK(fix02_stored_type(*db, exact_id) == "custom:exact");    // 红：应落精确特例
    CHECK(fix02_stored_type(*db, regex_id) == "custom:selector");
}

// ------------------------------------------------------------
// B02：精确特例与已知类型身份，经普通导入落 DB
// ------------------------------------------------------------
TEST_CASE_FIXTURE(LibraryFixture, "U04-B1 exact exceptions and known identities survive ordinary import")
{
    u04b1_register_types({"custom:selector", "custom:exact"});

    SUBCASE("new row with an exact Value")
    {
        u04b1_store_config(
            matching_store, matching_config,
            nlohmann::json::array({u04a_rule("b2-value", "value", "^B2VAL-", "custom:selector")}),
            nlohmann::json::array(
                {u04a_exception("b2-value-exact", "value", "B2VAL-KEY", "custom:exact")}));

        U04B1Library lib(*db, matching_store, temp.path(), "ImportExactValue");
        write(lib.target, R"KICAD((kicad_symbol_lib (version 20231120)
  (symbol "U04B1B2Value" (property "Reference" "U") (property "Value" "B2VAL-KEY"))))KICAD");

        auto parsed = parser::SymbolLibParser::parse(lib.target);
        if (!parsed)
            MESSAGE("parse failed: ", parsed.error().format_message());
        REQUIRE(parsed.has_value());
        REQUIRE(parsed->items.size() == 1);
        REQUIRE(parsed->items.front().default_value() == "B2VAL-KEY");
        REQUIRE(parsed->items.front().property("reference").has_value());
        REQUIRE(*parsed->items.front().property("reference") == "U");
        const auto decision = matching_store.current()->evaluate(
            classifier::MatchSample::from_symbol(parsed->items.front()));
        REQUIRE(decision.status == classifier::MatchStatus::Matched);
        REQUIRE(decision.type_id == "custom:exact");
        REQUIRE(decision.evidence.front().source == classifier::MatchEvidenceSource::Exception);

        services::ImportPipeline pipe(*db, nullptr, false, &matching_store);
        auto imported = pipe | services::symbols_from{lib.symbol_dir.string(), ""} | services::execute;
        MESSAGE("exact value import: symbols=", imported.symbols, " skipped=", imported.skipped);
        REQUIRE(imported.symbols == 1);   // 单库文件计数
        const std::string symbol_id = lib.find_id("U04B1B2Value");
        CHECK(fix02_stored_type(*db, symbol_id) == "custom:exact");   // 红：当前新行 Unknown
    }

    SUBCASE("old Unknown row updates to the exact Value")
    {
        u04b1_store_config(
            matching_store, matching_config,
            nlohmann::json::array({u04a_rule("b2-value", "value", "^B2VAL-", "custom:selector")}),
            nlohmann::json::array(
                {u04a_exception("b2-value-exact", "value", "B2VAL-KEY", "custom:exact")}));

        U04B1Library lib(*db, matching_store, temp.path(), "ImportExactUpdate");
        write(lib.target, R"KICAD((kicad_symbol_lib (version 20231120)
  (symbol "U04B1B2Update" (property "Reference" "U") (property "Value" "v1"))))KICAD");

        services::ImportPipeline first(*db, nullptr, false, &matching_store);
        auto created = first | services::symbols_from{lib.symbol_dir.string(), ""} | services::execute;
        REQUIRE(created.symbols == 1);
        const core::Symbol before = lib.read(lib.find_id("U04B1B2Update"));
        REQUIRE(before.component_type_id == "Unknown");
        REQUIRE(before.default_value() == "v1");
        const int snapshots_before = u04b1_imported_files(*db);
        REQUIRE(snapshots_before == 1);

        write(lib.target, R"KICAD((kicad_symbol_lib (version 20231120)
  (symbol "U04B1B2Update" (property "Reference" "U") (property "Value" "B2VAL-KEY"))))KICAD");
        fs::last_write_time(lib.target,
                            fs::last_write_time(lib.target) + std::chrono::seconds(2));

        services::ImportPipeline second(*db, nullptr, false, &matching_store);
        auto updated = second | services::symbols_from{lib.symbol_dir.string(), ""} | services::execute;
        MESSAGE("exact value update: symbols=", updated.symbols, " skipped=", updated.skipped);
        REQUIRE(updated.symbols == 1);   // 没有被 mtime 快照跳过
        const core::Symbol after = lib.read(before.id());
        CHECK(after.id() == before.id());                     // UUID 保留
        REQUIRE(after.default_value() == "B2VAL-KEY");        // 源字段确实更新
        CHECK(after.library_id() == before.library_id());     // 来源键保持
        CHECK(u04b1_imported_files(*db) == snapshots_before); // 不删快照
        CHECK(fix02_stored_type(*db, before.id()) == "custom:exact");   // 红：当前保留 Unknown
    }

    SUBCASE("new row with an exact MPN")
    {
        // 只有 model 规则：不会被 Value 字段更高优先级命中
        u04b1_store_config(
            matching_store, matching_config,
            nlohmann::json::array({u04a_rule("b2-model", "model", "^B2MPN-", "custom:selector")}),
            nlohmann::json::array(
                {u04a_exception("b2-model-exact", "model", "B2MPN-KEY", "custom:exact")}));

        U04B1Library lib(*db, matching_store, temp.path(), "ImportExactModel");
        write(lib.target, R"KICAD((kicad_symbol_lib (version 20231120)
  (symbol "U04B1B2Model" (property "Reference" "U") (property "Value" "plain-1") (property "MPN" "B2MPN-KEY"))))KICAD");

        auto parsed = parser::SymbolLibParser::parse(lib.target);
        if (!parsed)
            MESSAGE("parse failed: ", parsed.error().format_message());
        REQUIRE(parsed.has_value());
        REQUIRE(parsed->items.size() == 1);
        REQUIRE(parsed->items.front().mpn() == "B2MPN-KEY");
        REQUIRE(parsed->items.front().property("reference").has_value());
        REQUIRE(*parsed->items.front().property("reference") == "U");
        const auto decision = matching_store.current()->evaluate(
            classifier::MatchSample::from_symbol(parsed->items.front()));
        REQUIRE(decision.status == classifier::MatchStatus::Matched);
        REQUIRE(decision.type_id == "custom:exact");
        REQUIRE(decision.evidence.front().source == classifier::MatchEvidenceSource::Exception);

        services::ImportPipeline pipe(*db, nullptr, false, &matching_store);
        auto imported = pipe | services::symbols_from{lib.symbol_dir.string(), ""} | services::execute;
        MESSAGE("exact model import: symbols=", imported.symbols, " skipped=", imported.skipped);
        REQUIRE(imported.symbols == 1);
        const std::string symbol_id = lib.find_id("U04B1B2Model");
        CHECK(fix02_stored_type(*db, symbol_id) == "custom:exact");   // 红：当前新行 Unknown
    }

    SUBCASE("known identities survive a matching source change")
    {
        u04b1_store_config(
            matching_store, matching_config,
            nlohmann::json::array({u04a_rule("b2-keep", "value", "^B2KEEP-", "custom:selector")}),
            nlohmann::json::array(
                {u04a_exception("b2-keep-exact", "value", "B2KEEP-KEY", "custom:exact")}));

        U04B1Library lib(*db, matching_store, temp.path(), "ImportKnown");
        write(lib.target, R"KICAD((kicad_symbol_lib (version 20231120)
  (symbol "U04B1B2OpAmp" (property "Reference" "U") (property "Value" "v1"))
  (symbol "U04B1B2Custom" (property "Reference" "U") (property "Value" "v1"))
  (symbol "U04B1B2Raw" (property "Reference" "U") (property "Value" "v1"))))KICAD");

        services::ImportPipeline first(*db, nullptr, false, &matching_store);
        auto created = first | services::symbols_from{lib.symbol_dir.string(), ""} | services::execute;
        REQUIRE(created.symbols == 1);   // 三条符号同属一个库文件
        const std::string opamp_id = lib.find_id("U04B1B2OpAmp");
        const std::string custom_id = lib.find_id("U04B1B2Custom");
        const std::string raw_id = lib.find_id("U04B1B2Raw");
        for (const std::string& id : {opamp_id, custom_id, raw_id})
            REQUIRE(fix02_stored_type(*db, id) == "Unknown");   // 前提：先以不匹配源导入

        // 真实 repo 把三行设成已知类型（测试前提，不是待验证目标）
        auto set_known = [&](const std::string& id, const std::string& type_id)
        {
            auto session = db->session();
            auto changed = storage::SymbolRepository(session).update_component_type_if_current(
                id, "Unknown", type_id);
            REQUIRE(changed.has_value());
            REQUIRE(*changed);
        };
        set_known(opamp_id, "OpAmp");
        set_known(custom_id, "custom:selector");
        set_known(raw_id, "LegacyRawId");

        // 同源更新成 core 会给出别的类型（先证明该来源的真实结论）
        write(lib.target, R"KICAD((kicad_symbol_lib (version 20231120)
  (symbol "U04B1B2OpAmp" (property "Reference" "U") (property "Value" "B2KEEP-KEY") (property "MPN" "B2KEEP-MPN"))
  (symbol "U04B1B2Custom" (property "Reference" "U") (property "Value" "B2KEEP-KEY") (property "MPN" "B2KEEP-MPN"))
  (symbol "U04B1B2Raw" (property "Reference" "U") (property "Value" "B2KEEP-KEY") (property "MPN" "B2KEEP-MPN"))))KICAD");
        fs::last_write_time(lib.target,
                            fs::last_write_time(lib.target) + std::chrono::seconds(2));
        auto parsed = parser::SymbolLibParser::parse(lib.target);
        REQUIRE(parsed.has_value());
        REQUIRE(parsed->items.size() == 3);
        const auto decision = matching_store.current()->evaluate(
            classifier::MatchSample::from_symbol(parsed->items.front()));
        REQUIRE(decision.status == classifier::MatchStatus::Matched);
        REQUIRE(decision.type_id == "custom:exact");

        services::ImportPipeline second(*db, nullptr, false, &matching_store);
        auto updated = second | services::symbols_from{lib.symbol_dir.string(), ""} | services::execute;
        MESSAGE("known import update: symbols=", updated.symbols, " skipped=", updated.skipped);
        REQUIRE(updated.symbols == 1);
        CHECK(fix02_stored_type(*db, opamp_id) == "OpAmp");              // 绿：内置身份保护
        CHECK(fix02_stored_type(*db, custom_id) == "custom:selector");   // 绿：已登记 custom 保护
        CHECK(fix02_stored_type(*db, raw_id) == "LegacyRawId");          // 绿：历史 raw ID 原样
        for (const std::string& id : {opamp_id, custom_id, raw_id})
        {
            const core::Symbol row = lib.read(id);
            CHECK(row.default_value() == "B2KEEP-KEY");                  // 源字段确实刷新
            CHECK(row.mpn() == "B2KEEP-MPN");
            REQUIRE(row.property("reference").has_value());
            CHECK(*row.property("reference") == "U");
        }
    }
}

// ------------------------------------------------------------
// B03：冲突/过长/超限/引擎异常 —— 作废的决策不得写类型
// ------------------------------------------------------------
TEST_CASE_FIXTURE(LibraryFixture, "U04-B1 a discarded decision never writes a component type")
{
    SUBCASE("conflict keeps a true NULL row NULL")
    {
        // 同优先级、同字段、不同类型的两个合法正则 -> Conflict
        u04b1_store_config(matching_store, matching_config,
                           nlohmann::json::array(
                               {u04a_rule("b1-conflict-resistor", "value", "^B1CONFLICT$", "Resistor"),
                                u04a_rule("b1-conflict-capacitor", "value", "^B1CONFLICT$",
                                          "Capacitor")}));
        U04B1Library lib(*db, matching_store, temp.path(), "DecisionConflict");
        const std::string symbol_id = lib.insert(u04b1_part("U04B1DecisionConflict", "R",
                                                            std::string("R?"), "B1CONFLICT", "",
                                                            "Unknown"));
        // 至少 conflict 覆盖真 NULL：旧默认位号推断本来会补 Resistor
        u04b1_raw_exec(*db,
                       "UPDATE symbols SET component_type = NULL WHERE id = '" + symbol_id + "'");
        REQUIRE(u04b1_raw_column(*db, symbol_id, "component_type").is_null);
        const core::Symbol row = lib.read(symbol_id);
        REQUIRE(row.component_type_id.empty());

        const auto decision =
            matching_store.current()->evaluate(classifier::MatchSample::from_symbol(row));
        if (decision.status != classifier::MatchStatus::Conflict)
            MESSAGE("core conflict: ", classifier::match_status_name(decision.status), " ",
                    decision.reason);
        REQUIRE(decision.status == classifier::MatchStatus::Conflict);
        REQUIRE(decision.type_id.empty());   // 不替调用方选一个

        services::ClassificationService service(db.get(), &matching_store);
        auto summary = service.classify_all();
        if (!summary)
            MESSAGE("classify_all failed: ", summary.error().format_message());
        REQUIRE(summary.has_value());
        CHECK(summary->type_updated == 0);                                   // 红：旧默认映射会写
        CHECK(u04b1_raw_column(*db, symbol_id, "component_type").is_null);   // 红：真 NULL 保持
    }

    SUBCASE("input too long is not truncated into a match")
    {
        u04b1_store_config(
            matching_store, matching_config,
            nlohmann::json::array({u04a_rule("b1-toolong", "value", "^A+$", "Capacitor")}));
        U04B1Library lib(*db, matching_store, temp.path(), "DecisionTooLong");
        const std::string long_value(4097, 'A');   // 固定 ASCII，正好超过 4096 字节上限
        const std::string symbol_id = lib.insert(u04b1_part("U04B1DecisionTooLong", "R",
                                                            std::string("R?"), long_value, "",
                                                            "Unknown"));
        const core::Symbol row = lib.read(symbol_id);
        REQUIRE(row.default_value().size() == 4097);

        const auto decision =
            matching_store.current()->evaluate(classifier::MatchSample::from_symbol(row));
        if (decision.status != classifier::MatchStatus::InputTooLong)
            MESSAGE("core too-long: ", classifier::match_status_name(decision.status), " ",
                    decision.reason);
        REQUIRE(decision.status == classifier::MatchStatus::InputTooLong);   // 不是截断后的命中
        REQUIRE(decision.type_id.empty());
        REQUIRE(decision.evidence.empty());

        services::ClassificationService service(db.get(), &matching_store);
        auto summary = service.classify_all();
        if (!summary)
            MESSAGE("classify_all failed: ", summary.error().format_message());
        REQUIRE(summary.has_value());
        CHECK(summary->type_updated == 0);                            // 红
        CHECK(fix02_stored_type(*db, symbol_id) == "Unknown");        // 红：原值原样
    }

    SUBCASE("evaluation limit discards the already collected hit")
    {
        // A 已实测输入：先只用 first-hit 规则证明它真的命中（不是天生不匹配）
        const std::string subject = u04b1_limit_subject();
        auto first_only = u04a_snapshot(u04a_config(nlohmann::json::array(
            {u04a_rule("b1-limit-first", "value", "^a+!$", "Capacitor")})));
        classifier::MatchSample sample;
        sample.value = subject;
        const auto first_decision = first_only->evaluate(sample);
        REQUIRE(first_decision.status == classifier::MatchStatus::Matched);
        REQUIRE(first_decision.type_id == "Capacitor");

        // 完整配置：低优先级先命中，高优先级重模式随后触发 evaluation_limit
        u04b1_store_config(
            matching_store, matching_config,
            nlohmann::json::array(
                {u04a_rule("b1-limit-first", "value", "^a+!$", "Capacitor", 0),
                 u04a_rule("b1-limit-heavy", "value", kU04B1LimitPattern, "Resistor", 100)}));
        U04B1Library lib(*db, matching_store, temp.path(), "DecisionLimit");
        const std::string symbol_id = lib.insert(
            u04b1_part("U04B1DecisionLimit", "R", std::string("R?"), subject, "", "Unknown"));
        const core::Symbol row = lib.read(symbol_id);
        REQUIRE(row.default_value() == subject);

        const auto decision =
            matching_store.current()->evaluate(classifier::MatchSample::from_symbol(row));
        if (decision.status != classifier::MatchStatus::EvaluationLimit)
            MESSAGE("core limit: ", classifier::match_status_name(decision.status), " ",
                    decision.reason);
        REQUIRE(decision.status == classifier::MatchStatus::EvaluationLimit);   // 不能当 Unmatched
        REQUIRE(decision.type_id.empty());
        REQUIRE(decision.evidence.empty());   // 已收集的 Capacitor 命中被丢弃
        REQUIRE(decision.reason.find("b1-limit-heavy") != std::string::npos);
        REQUIRE(decision.reason.find("budget") != std::string::npos);

        services::ClassificationService service(db.get(), &matching_store);
        auto summary = service.classify_all();
        if (!summary)
            MESSAGE("classify_all failed: ", summary.error().format_message());
        REQUIRE(summary.has_value());
        CHECK(summary->type_updated == 0);                            // 红
        CHECK(fix02_stored_type(*db, symbol_id) == "Unknown");
    }

    SUBCASE("engine error discards the already collected hit")
    {
        // A 真实 PCRE2 RECURSELOOP 样本：先命中 ^x$，随后重规则求值报错
        auto first_only = u04a_snapshot(u04a_config(
            nlohmann::json::array({u04a_rule("b1-error-first", "value", "^x$", "Capacitor")})));
        classifier::MatchSample sample;
        sample.value = "x";
        const auto first_decision = first_only->evaluate(sample);
        REQUIRE(first_decision.status == classifier::MatchStatus::Matched);
        REQUIRE(first_decision.type_id == "Capacitor");

        u04b1_store_config(
            matching_store, matching_config,
            nlohmann::json::array(
                {u04a_rule("b1-error-first", "value", "^x$", "Capacitor", 0),
                 u04a_rule("b1-error-recursive", "value", kU04B1ErrorPattern, "Resistor", 100)}));
        U04B1Library lib(*db, matching_store, temp.path(), "DecisionError");
        const std::string symbol_id = lib.insert(
            u04b1_part("U04B1DecisionError", "R", std::string("R?"), "x", "", "Unknown"));
        const core::Symbol row = lib.read(symbol_id);
        REQUIRE(row.default_value() == "x");

        const auto decision =
            matching_store.current()->evaluate(classifier::MatchSample::from_symbol(row));
        if (decision.status != classifier::MatchStatus::EvaluationError)
            MESSAGE("core error: ", classifier::match_status_name(decision.status), " ",
                    decision.reason);
        REQUIRE(decision.status == classifier::MatchStatus::EvaluationError);   // 不是 Unmatched
        REQUIRE(decision.type_id.empty());
        REQUIRE(decision.evidence.empty());
        REQUIRE(decision.reason.find("b1-error-recursive") != std::string::npos);
        REQUIRE(decision.reason.find("PCRE2 error") != std::string::npos);
        REQUIRE(decision.reason.find("-52") != std::string::npos);

        services::ClassificationService service(db.get(), &matching_store);
        auto summary = service.classify_all();
        if (!summary)
            MESSAGE("classify_all failed: ", summary.error().format_message());
        REQUIRE(summary.has_value());
        CHECK(summary->type_updated == 0);                            // 红
        CHECK(fix02_stored_type(*db, symbol_id) == "Unknown");
    }
}

// ------------------------------------------------------------
// B04：普通导入对作废决策落 Unknown（源经真实 parser 进入）
// ------------------------------------------------------------
TEST_CASE_FIXTURE(LibraryFixture, "U04-B1 ordinary import keeps discarded decisions unclassified")
{
    nlohmann::json rules = nlohmann::json::array();
    std::string stem;
    std::string symbol_name;
    std::string value_text;
    classifier::MatchStatus expected = classifier::MatchStatus::Unmatched;

    SUBCASE("conflict source")
    {
        stem = "ImportConflict";
        symbol_name = "U04B1ImpConflict";
        value_text = "B1CONFLICT";
        expected = classifier::MatchStatus::Conflict;
        rules = nlohmann::json::array(
            {u04a_rule("b1-imp-conflict-resistor", "value", "^B1CONFLICT$", "Resistor"),
             u04a_rule("b1-imp-conflict-capacitor", "value", "^B1CONFLICT$", "Capacitor")});
    }
    SUBCASE("too long source")
    {
        stem = "ImportTooLong";
        symbol_name = "U04B1ImpTooLong";
        value_text = std::string(4097, 'A');
        expected = classifier::MatchStatus::InputTooLong;
        rules = nlohmann::json::array({u04a_rule("b1-imp-toolong", "value", "^A+$", "Capacitor")});
    }
    SUBCASE("evaluation limit source")
    {
        stem = "ImportLimit";
        symbol_name = "U04B1ImpLimit";
        value_text = u04b1_limit_subject();
        expected = classifier::MatchStatus::EvaluationLimit;
        rules = nlohmann::json::array(
            {u04a_rule("b1-imp-limit-first", "value", "^a+!$", "Capacitor", 0),
             u04a_rule("b1-imp-limit-heavy", "value", kU04B1LimitPattern, "Resistor", 100)});
    }
    SUBCASE("engine error source")
    {
        stem = "ImportError";
        symbol_name = "U04B1ImpError";
        value_text = "x";
        expected = classifier::MatchStatus::EvaluationError;
        rules = nlohmann::json::array(
            {u04a_rule("b1-imp-error-first", "value", "^x$", "Capacitor", 0),
             u04a_rule("b1-imp-error-recursive", "value", kU04B1ErrorPattern, "Resistor", 100)});
    }

    u04b1_store_config(matching_store, matching_config, rules);
    U04B1Library lib(*db, matching_store, temp.path(), stem);
    write(lib.target, "(kicad_symbol_lib (version 20231120)\n  (symbol \"" + symbol_name +
                          "\" (property \"Reference\" \"R?\") (property \"Value\" \"" + value_text +
                          "\")))\n");

    // 真实 parser：字段原文进入 Symbol（过长也不截断）
    auto parsed = parser::SymbolLibParser::parse(lib.target);
    if (!parsed)
        MESSAGE("parse failed: ", parsed.error().format_message());
    REQUIRE(parsed.has_value());
    REQUIRE(parsed->items.size() == 1);
    REQUIRE(parsed->items.front().default_value() == value_text);
    REQUIRE(parsed->items.front().property("reference").has_value());
    REQUIRE(*parsed->items.front().property("reference") == "R?");
    const auto decision = matching_store.current()->evaluate(
        classifier::MatchSample::from_symbol(parsed->items.front()));
    if (decision.status != expected)
        MESSAGE("core: ", classifier::match_status_name(decision.status), " ", decision.reason);
    REQUIRE(decision.status == expected);   // 真实核心状态，不是 Unmatched
    REQUIRE(decision.type_id.empty());

    services::ImportPipeline pipe(*db, nullptr, false, &matching_store);
    auto imported = pipe | services::symbols_from{lib.symbol_dir.string(), ""} | services::execute;
    MESSAGE("discarded decision import: symbols=", imported.symbols, " skipped=", imported.skipped);
    REQUIRE(imported.symbols == 1);   // 源库只有一个 target 文件
    const std::string symbol_id = lib.find_id(symbol_name);
    CHECK(fix02_stored_type(*db, symbol_id) == "Unknown");                 // 红：旧管道误写
    CHECK(u04b1_count_symbols(*db, "component_type = 'Resistor'") == 0);   // 不能采用私有猜测
}

// ------------------------------------------------------------
// B05：正式竞态绿色对照 —— 无关来源变化不能被过度拒绝，CAS 继续有效
// ------------------------------------------------------------
TEST_CASE_FIXTURE(LibraryFixture, "U04-B1 unrelated source changes keep classification writing")
{
    enum class Plan
    {
        Datasheet,
        Properties,
        KnownBuiltin,
        KnownCustom,
        KnownRaw,
        Deleted,
    };
    Plan plan = Plan::Datasheet;
    std::string known_type;
    SUBCASE("datasheet only") { plan = Plan::Datasheet; }
    SUBCASE("unrelated properties key only") { plan = Plan::Properties; }
    SUBCASE("concurrent known builtin type")
    {
        plan = Plan::KnownBuiltin;
        known_type = "OpAmp";
    }
    SUBCASE("concurrent registered custom type")
    {
        plan = Plan::KnownCustom;
        known_type = "custom:selector";
    }
    SUBCASE("concurrent legacy raw type")
    {
        plan = Plan::KnownRaw;
        known_type = "LegacyRawId";
    }
    SUBCASE("row deleted during classification") { plan = Plan::Deleted; }

    u04b1_register_types({"custom:selector"});   // 已知类型子用例的登记前提
    U04B1Library lib(*db, matching_store, temp.path(), "RaceGreen");
    const std::string symbol_id =
        lib.insert(u04b1_part("U04B1RaceGreen", "R", std::string("R?"), "v1", "m1", "Unknown"));

    const core::Symbol before = lib.read(symbol_id);
    REQUIRE(before.component_type_id == "Unknown");
    REQUIRE(before.description().empty());
    REQUIRE(before.datasheet().empty());
    const auto decision =
        matching_store.current()->evaluate(classifier::MatchSample::from_symbol(before));
    REQUIRE(decision.status == classifier::MatchStatus::Matched);
    REQUIRE(decision.type_id == "Resistor");

    std::string worker_sql;
    switch (plan)
    {
        case Plan::Datasheet:
            worker_sql =
                "UPDATE symbols SET datasheet = 'https://example.invalid/race'";
            break;
        case Plan::Properties:
            worker_sql = "UPDATE symbols SET properties_json = json_set(properties_json, "
                         "'$.unrelated_key', 'race-value')";
            break;
        case Plan::KnownBuiltin:
        case Plan::KnownCustom:
        case Plan::KnownRaw:
            worker_sql =
                "UPDATE symbols SET component_type = '" + known_type + "', description = 'race-known'";
            break;
        case Plan::Deleted:
            worker_sql = "DELETE FROM symbols";
            break;
    }
    worker_sql += " WHERE id = '" + symbol_id + "'";

    U04B1SourceRace race(*db, db->path(), worker_sql);
    services::ClassificationService service(db.get(), &matching_store);
    auto summary = service.classify_all();
    race.finish_join();   // service 返回后先完成握手，再读任何跨线程状态
    REQUIRE_FALSE(race.callback_error);
    REQUIRE(race.worker_started);
    REQUIRE(race.begin_seen);
    REQUIRE_FALSE(race.worker_timeout);
    REQUIRE_FALSE(race.handshake_timeout);
    if (!race.worker_ok)
        MESSAGE("second connection failed: ", race.worker_error);
    REQUIRE(race.worker_ok);
    if (!summary)
        MESSAGE("classify_all failed: ", summary.error().format_message());
    REQUIRE(summary.has_value());   // 下面各分支解引用 summary：存在性用 REQUIRE 挡住

    if (plan == Plan::Deleted)
    {
        // 删除行是跳过：summary 仍成功，repo NotFound 不能当 DBError
        auto session = db->session();
        auto row = storage::SymbolRepository(session).find_by_id(symbol_id);
        CHECK_FALSE(row.has_value());
        CHECK(summary->type_updated == 0);
        return;
    }

    if (plan == Plan::Datasheet)
    {
        CHECK(summary->type_updated == 1);   // 绿：无关字段不能被当成来源变化
        CHECK(fix02_stored_type(*db, symbol_id) == "Resistor");
        const core::Symbol after = lib.read(symbol_id);
        CHECK(after.description().empty());
        CHECK(after.datasheet() == "https://example.invalid/race");
    }
    else if (plan == Plan::Properties)
    {
        CHECK(summary->type_updated == 1);   // 绿：不能比较整 properties_json
        CHECK(fix02_stored_type(*db, symbol_id) == "Resistor");
        const core::Symbol after = lib.read(symbol_id);
        const classifier::MatchSample before_sample = classifier::MatchSample::from_symbol(before);
        const classifier::MatchSample after_sample = classifier::MatchSample::from_symbol(after);
        CHECK(after_sample.name == before_sample.name);          // 六字段完全相等
        CHECK(after_sample.value == before_sample.value);
        CHECK(after_sample.model == before_sample.model);
        CHECK(after_sample.reference == before_sample.reference);
        CHECK(after_sample.description == before_sample.description);
        CHECK(after_sample.keywords == before_sample.keywords);
        REQUIRE(after.property("unrelated_key").has_value());
        CHECK(*after.property("unrelated_key") == "race-value");
    }
    else
    {
        CHECK(summary->type_updated == 0);   // 绿：原值 CAS 继续有效
        CHECK(fix02_stored_type(*db, symbol_id) == known_type);
        const core::Symbol after = lib.read(symbol_id);
        CHECK(after.description() == "race-known");     // description 是来源列但竞态前已切为 known_type
        const classifier::MatchSample before_sample = classifier::MatchSample::from_symbol(before);
        const classifier::MatchSample after_sample = classifier::MatchSample::from_symbol(after);
        CHECK(after_sample.name == before_sample.name);
        CHECK(after_sample.value == before_sample.value);
        CHECK(after_sample.model == before_sample.model);
        CHECK(after_sample.reference == before_sample.reference);
        CHECK(after_sample.keywords == before_sample.keywords);
    }
}

// ------------------------------------------------------------
// B06：真 NULL 来源竞态与 optional Reference 变更
// ------------------------------------------------------------
TEST_CASE_FIXTURE(LibraryFixture, "U04-B1 a true NULL type and an optional reference change stay protected")
{
    SUBCASE("true SQL NULL survives a reference change")
    {
        U04B1Library lib(*db, matching_store, temp.path(), "RaceNull");
        const std::string symbol_id =
            lib.insert(u04b1_part("U04B1RaceNull", "R", std::string("R?"), "v1", "m1", "Unknown"));
        // 真 NULL（不是空串）：默认构造的 empty 不能代替 SQL NULL
        u04b1_raw_exec(*db,
                       "UPDATE symbols SET component_type = NULL WHERE id = '" + symbol_id + "'");
        REQUIRE(u04b1_raw_column(*db, symbol_id, "component_type").is_null);

        const core::Symbol before = lib.read(symbol_id);
        REQUIRE(before.component_type_id.empty());   // repo 读回 empty，不规范化成 Unknown
        REQUIRE(before.reference_prefix() == "R");
        REQUIRE(before.property("reference").has_value());
        REQUIRE(*before.property("reference") == "R?");
        const auto decision =
            matching_store.current()->evaluate(classifier::MatchSample::from_symbol(before));
        REQUIRE(decision.status == classifier::MatchStatus::Matched);
        REQUIRE(decision.type_id == "Resistor");

        // worker 只改真实 Reference 属性（prefix 保持 R），类型保持真 NULL
        U04B1SourceRace race(*db, db->path(),
                             "UPDATE symbols SET properties_json = json_set(properties_json, "
                             "'$.reference', 'U') WHERE id = '" + symbol_id + "'");
        services::ClassificationService service(db.get(), &matching_store);
        auto summary = service.classify_all();
        if (!summary)
            MESSAGE("classify_all failed: ", summary.error().format_message());
        race.finish_join();
        REQUIRE_FALSE(race.callback_error);
        REQUIRE(race.worker_started);
        REQUIRE(race.begin_seen);
        REQUIRE_FALSE(race.worker_timeout);
        REQUIRE_FALSE(race.handshake_timeout);
        if (!race.worker_ok)
            MESSAGE("second connection failed: ", race.worker_error);
        REQUIRE(race.worker_ok);

        const core::Symbol after = lib.read(symbol_id);
        REQUIRE(after.property("reference").has_value());
        CHECK(*after.property("reference") == "U");     // 来源确实变成 U
        CHECK(after.reference_prefix() == "R");         // 只改 actual reference 属性
        CHECK(u04b1_raw_column(*db, symbol_id, "component_type").is_null);   // 红：仍须是真 NULL
        REQUIRE(summary.has_value());
        CHECK(summary->type_updated == 0);   // 红：当前把 NULL 补成 Resistor
    }

    SUBCASE("missing reference becomes explicit empty")
    {
        // 初始靠 name 合法命中 Resistor，prefix R 让旧路径可写；Reference 初始缺失
        u04b1_store_config(matching_store, matching_config,
                           nlohmann::json::array({u04a_rule("b1-race-optional", "name",
                                                            "^U04B1RaceOptional$", "Resistor")}));
        U04B1Library lib(*db, matching_store, temp.path(), "RaceOptional");
        const std::string symbol_id =
            lib.insert(u04b1_part("U04B1RaceOptional", "R", std::nullopt, "v1", "m1", "Unknown"));

        const core::Symbol before = lib.read(symbol_id);
        REQUIRE(before.component_type_id == "Unknown");
        REQUIRE_FALSE(before.property("reference").has_value());   // optional 前值：缺失
        REQUIRE(before.reference_prefix() == "R");
        const auto decision =
            matching_store.current()->evaluate(classifier::MatchSample::from_symbol(before));
        REQUIRE(decision.status == classifier::MatchStatus::Matched);
        REQUIRE(decision.type_id == "Resistor");

        U04B1SourceRace race(*db, db->path(),
                             "UPDATE symbols SET properties_json = json_set(properties_json, "
                             "'$.reference', '') WHERE id = '" + symbol_id + "'");
        services::ClassificationService service(db.get(), &matching_store);
        auto summary = service.classify_all();
        if (!summary)
            MESSAGE("classify_all failed: ", summary.error().format_message());
        race.finish_join();
        REQUIRE_FALSE(race.callback_error);
        REQUIRE(race.worker_started);
        REQUIRE(race.begin_seen);
        REQUIRE_FALSE(race.worker_timeout);
        REQUIRE_FALSE(race.handshake_timeout);
        if (!race.worker_ok)
            MESSAGE("second connection failed: ", race.worker_error);
        REQUIRE(race.worker_ok);

        const core::Symbol after = lib.read(symbol_id);
        REQUIRE(after.property("reference").has_value());          // optional 后值：存在
        CHECK(after.property("reference")->empty());               // 且是显式空串
        CHECK(after.name() == "U04B1RaceOptional");                // 其他三输入未变
        CHECK(after.default_value() == "v1");
        CHECK(after.mpn() == "m1");
        CHECK(after.reference_prefix() == "R");
        CHECK(after.component_type_id == "Unknown");               // 红：当前写 Resistor
        REQUIRE(summary.has_value());
        CHECK(summary->type_updated == 0);                         // 红：当前 1
    }
}

// ------------------------------------------------------------
// B07：force 入口 —— 坏配置必须在清空 mtime 快照之前被拒（红），健康 force 仍真实重导（绿对照）
//
// 只走真实入口 api::ImportManager::import_all(Options)：Options{force=true} 先
// DELETE imported_files 再 run_now。判别证据是「不在启用目录里的停用来源快照」——
// 启用目标被错误重导后 mtime 会被重新记回，只有停用来源能暴露整表被清过。
// 全部临时 ComponentLibraries/ConfigStore，不读本机 KiCad 或用户库。
// ------------------------------------------------------------

