set_xmakever("3.0.9")
set_project("KiCad_Forge")
local version_python = is_host("windows") and "python" or "python3"
-- Actions validates VERSION before xmake enters a toolchain environment.
local app_version = os.getenv("GITHUB_ACTIONS") == "true" and os.getenv("KFORGE_PACKAGE_VERSION")
if not app_version then
    local version_script = path.join(os.scriptdir(), "scripts", "app_version.py")
    app_version = '$(shell ' .. version_python .. ' -B "' .. version_script .. '")'
end
set_version(app_version)
set_configvar("KFORGE_VERSION", app_version)
set_policy("build.always_update_configfiles", true)
add_configfiles("src/version.h.in")
add_includedirs("$(builddir)/generated")
set_configdir("$(builddir)/generated")
set_languages("cxx23")
set_defaultmode("debug")
add_rules("mode.debug", "mode.release")
if os.getenv("KFORGE_NO_COMPILE_COMMANDS") ~= "1" then
    add_rules("plugin.compile_commands.autoupdate", {lsp = "clangd"})
end
set_targetdir("$(builddir)/$(plat)/$(arch)/$(mode)")

if is_host("windows") then
    set_defaultplat("mingw")
end

local function non_empty(value)
    return value ~= nil and value ~= ""
end

local function resolve_msys2(mingw_cfg)
    local env_msys2 = os.getenv("MSYS2_DIR")
    if non_empty(env_msys2) then return env_msys2 end
    local env_mingw = os.getenv("MINGW_PREFIX")
    if non_empty(env_mingw) and os.isdir(env_mingw) then return env_mingw end
    if non_empty(mingw_cfg) then return mingw_cfg end
    if os.isdir("D:/msys64/mingw64") then return "D:/msys64/mingw64" end
    if os.isdir("C:/msys64/mingw64") then return "C:/msys64/mingw64" end
    return "D:/msys64/mingw64"
end

local msys2 = resolve_msys2(get_config("mingw"))
option("portable_deps")
    set_default(not is_host("windows"))
    set_showmenu(true)
    set_description("Use the vendored, SHA256-locked official xmake dependency recipes")
option_end()
option("build_tests")
    set_default(true)
    set_showmenu(true)
    set_description("Build C++ test and benchmark targets")
option_end()

if is_plat("mingw") then
    add_toolchaindirs("dependencies/xmake-toolchains")
    set_toolchains("clang", {target = "x86_64-w64-windows-gnu"})
    add_cxflags("--target=x86_64-w64-windows-gnu")
    add_ldflags("-fuse-ld=lld", {force = true})
    add_defines("_WIN32_WINNT=0x0A00")
    add_syslinks("ws2_32", "ole32", "oleaut32", "shell32", "uuid", "imm32", "shlwapi", "version")
end
if is_plat("linux", "mingw") then add_syslinks("pthread") end
if is_plat("linux") then add_syslinks("dl") end
add_includedirs("src", "src/third_party", "libs/launcher/include")

add_repositories("locked dependencies/xmake-repo", {rootdir = os.scriptdir()})
set_policy("package.requires_lock", true)
set_policy("package.precompiled", false)
set_policy("package.cmake_generator.ninja", false)
add_requireconfs("**.cmake", {system = true, override = true})
add_requires("locked@cpptrace 1.0.4", {alias = "cpptrace", system = false, configs = {shared = false}})
add_requireconfs("cpptrace.libdwarf", {version = "2.3.1", system = false, override = true, configs = {shared = false, tools = false}})
add_requireconfs("cpptrace.libdwarf.zlib", {version = "1.3.2", system = false, override = true, configs = {shared = false}})
add_requireconfs("cpptrace.libdwarf.zstd", {version = "1.5.7", system = false, override = true, configs = {shared = false, cmake = false}})

if has_config("portable_deps") then
    -- Official recipe install logic and selected archive checksums are committed
    -- together; URL-only adapters remove unverified Git-tag fallbacks.
    -- Resolve/install in the explicit CI dependency preparation step, before build.
    add_requires("locked@spdlog 1.17.0", {alias = "spdlog", system = false, configs = {header_only = true}})
    add_requires("locked@nlohmann_json 3.12.0", {alias = "nlohmann_json", system = false})
    add_requires("locked@toml++ 3.4.0", {alias = "toml++", system = false})
    add_requires("locked@doctest 2.5.2", {alias = "doctest", system = false, configs = {cmake = false}})
    if is_plat("macosx") then
        add_requires("locked@fast_float 8.3.0", {alias = "fast_float", system = false})
        add_packages("fast_float")
    end
    add_requires("locked@sqlite3 3.53.0+400", {alias = "sqlite3", system = false, configs = {shared = false}})
    -- Reuse runner/local CMake; do not bootstrap an unlocked tool dependency.
    add_packages("spdlog", "nlohmann_json", "toml++")
else
    -- Preserve the existing, locally verified MSYS2 SDK for developer builds.
    add_includedirs(path.join(msys2, "include"))
    add_links(path.join(msys2, "lib/libfmt.dll.a"))
    add_runenvs("PATH", path.join(msys2, "bin"))
end

rule("pcre2.locked")
    on_load(function (target)
        local json = import("core.base.json")
        local config = import("core.project.config")
        local root = os.projectdir()
        local lock = json.loadfile(path.join(root, "dependencies/pcre2.lock.json"))
        local function verify(file, expected)
            assert(os.isfile(file), "Locked dependency missing: " .. file .. "; run scripts/prepare_dependencies.py")
            assert(hash.sha256(file):lower() == expected:lower(), "Locked dependency SHA256 mismatch: " .. file)
        end
        for _, entry in pairs(lock.licenses) do verify(path.join(root, entry.vendored), entry.sha256) end
        local sdk = os.getenv("PCRE2_SDK_DIR")
        if not non_empty(sdk) then sdk = nil end
        if target:is_plat("mingw") then
            local prepared = path.join(root, "build/dependencies/pcre2", target:plat(), target:arch(), config.mode(), "install")
            if not sdk then
                if config.get("portable_deps") or os.isdir(prepared) then
                    sdk = prepared
                else
                    sdk = resolve_msys2(config.get("mingw"))
                end
            end
            for _, entry in ipairs(lock.sdk.files) do verify(path.join(sdk, entry.path), entry.sha256) end
        else
            sdk = sdk or path.join(root, "build/dependencies/pcre2", target:plat(), target:arch(), config.mode(), "install")
            verify(path.join(root, lock.source.archive), lock.source.sha256)
            local manifest = json.loadfile(path.join(sdk, "kforge-sdk.json"))
            assert(manifest.source_sha256 == lock.source.sha256, "PCRE2 SDK was built from another source archive")
            assert(manifest.plat == target:plat() and manifest.arch == target:arch() and manifest.mode == config.mode(),
                   "PCRE2 SDK platform/architecture/mode mismatch")
            for _, entry in ipairs(manifest.files) do verify(path.join(sdk, entry.path), entry.sha256) end
        end
        local header = io.readfile(path.join(sdk, lock.sdk.version_header)) or ""
        local major = tonumber(header:match("#define%s+PCRE2_MAJOR%s+(%d+)"))
        local minor = tonumber(header:match("#define%s+PCRE2_MINOR%s+(%d+)"))
        assert(major == lock.sdk.version_macros.PCRE2_MAJOR and minor == lock.sdk.version_macros.PCRE2_MINOR,
               "Expected locked PCRE2 10.47 headers")
        target:add("includedirs", path.join(sdk, lock.link.include_dir), {public = true})
        target:add("defines", lock.link.define, {public = true})
        target:add("links", path.join(sdk, lock.link.library), {public = true})
    end)
rule_end()

local function stacktrace_compile_flags()
    add_cxflags("-fno-omit-frame-pointer")
    if is_mode("release") then
        add_cxflags("-ffile-prefix-map=" .. os.projectdir() .. "=.")
        if is_plat("linux") then
            add_cxflags("-g1")
        elseif is_plat("mingw") then
            -- MinGW's DWARF reader needs subprogram DIEs for local throw sites.
            add_cxflags("-g", "-fno-standalone-debug")
        else
            add_cxflags("-gline-tables-only")
        end
    end
end
rule("kforge.dsym")
    after_link(function(target)
        os.vrunv("xcrun", {"dsymutil", target:targetfile(), "-o", target:targetfile() .. ".dSYM"})
    end)
rule_end()
local function stacktrace_binary_symbols()
    stacktrace_compile_flags()
    if is_plat("linux") then add_ldflags("-Wl,--build-id=sha1") end
    if is_mode("release") then
        set_strip("none")
        if is_plat("linux") then add_ldflags("-rdynamic") end
        if is_plat("macosx") then add_rules("kforge.dsym") end
    end
end
local function register_test()
    if has_config("portable_deps") then add_packages("doctest") end
    set_rundir("$(projectdir)")
    add_tests("default", {run_timeout = 120000})
end
local function internal_static_lib(name, configure)
    target(name)
        set_kind("static")
        set_default(false)
        set_targetdir("$(builddir)/$(plat)/$(arch)/$(mode)/lib")
        stacktrace_compile_flags()
        configure()
    target_end()
end

internal_static_lib("kforge_files", function ()
    add_files("src/core/filesystem/**.cpp")
end)

internal_static_lib("kforge_util", function ()
    add_files("src/util/config_store.cpp", "src/util/stacktrace.cpp")
    add_packages("cpptrace", {public = true})
end)

internal_static_lib("kforge_model", function ()
    add_files("src/core/model/**.cpp")
end)

internal_static_lib("kforge_sexpr", function ()
    add_files("src/core/io/sexpr/**.cpp")
    add_deps("kforge_files", {public = true})
end)

internal_static_lib("kforge_graphics", function ()
    add_files("src/core/graphics/**.cpp")
    add_deps("kforge_sexpr", {public = true})
end)

internal_static_lib("kforge_classifier", function ()
    add_files("src/classifier/**.cpp")
    add_deps("kforge_model", {public = true})
    add_rules("pcre2.locked")
end)

internal_static_lib("kforge_correspondence", function ()
    add_files("src/correspondence/**.cpp")
    add_deps("kforge_model", {public = true})
    add_deps("kforge_classifier", {public = true})
    add_deps("kforge_util", {public = true})
end)

internal_static_lib("kforge_storage", function ()
    add_files("src/core/db/**.cpp", "src/core/repo/**.cpp", "src/core/io/source_mutation.cpp",
              "src/core/io/parser/**.cpp")
    add_deps("kforge_files", {public = true})
    add_deps("kforge_model", {public = true})
    add_deps("kforge_sexpr", {public = true})
    if has_config("portable_deps") then
        add_packages("sqlite3", {public = true})
    else
        add_links(path.join(msys2, "lib/libsqlite3.a"), {public = true})
    end
end)

internal_static_lib("kforge_plugin", function ()
    add_files("src/plugin/plugin_manager.cpp", "src/plugin/task_service.cpp")
    add_deps("kforge_files")
    add_deps("kforge_util", {public = true})
    add_deps("kforge_model", {public = true})
end)

internal_static_lib("kforge_services", function ()
    add_files("src/interface/service/**.cpp")
    add_deps("kforge_files", {public = true})
    add_deps("kforge_storage", {public = true})
    add_deps("kforge_classifier", {public = true})
    add_deps("kforge_correspondence", {public = true})
    add_deps("kforge_graphics", {public = true})
end)

internal_static_lib("kforge_api", function ()
    add_files("src/interface/api/**.cpp")
    add_deps("kforge_files")
    add_deps("kforge_services", {public = true})
    add_deps("kforge_plugin", {public = true})
    add_deps("kforge_util", {public = true})
end)

internal_static_lib("kforge_cli_commands", function ()
    add_files("src/cli/commands.cpp")
end)

target("KiCad_Forge")
    stacktrace_binary_symbols()
    add_deps("kiforge-cli", {inherit = false})
    add_deps("kforge_api")
    set_kind("binary")
    add_files("src/main.cpp")
    if is_plat("mingw") then
        add_sysincludedirs("src/third_party/webview", "src/third_party/webview2")
        add_defines("WEBVIEW_EDGE")
        add_files("packaging/windows/app.rc")
        if is_mode("release") then add_ldflags("-mwindows") end
    end
    -- 前端依赖在构建前准备；dist 落后于源码时使用已安装的工具链。
    -- 不做这一步，发布构建会直接打包上一次留下的 dist。
    before_build(function(target)
        local root = os.projectdir()
        local webui = path.join(root, "webui")
        local shared_status = path.join(webui, "packages", "shared", "footprintStatus.ts")
        local index = path.join(webui, "dist", "index.html")
        local stale = not os.isfile(index)
        if not stale then
            local built = os.mtime(index)
            local inputs = os.files(path.join(webui, "src", "**"))
            table.insert(inputs, shared_status)
            table.join2(inputs, os.files(path.join(webui, "index.html")))
            table.join2(inputs, os.files(path.join(webui, "package.json")))
            table.join2(inputs, os.files(path.join(webui, "package-lock.json")))
            table.join2(inputs, {path.join(webui, "tsconfig.json"), path.join(webui, "tsconfig.worker.json"), path.join(webui, "vite.config.js")})
            table.join2(inputs, os.files(path.join(webui, "prototype", "**")))
            -- The shared runtime imports SDK source; plugin source is NOT an
            -- input here. Changing one plugin must not rebuild the host.
            table.join2(inputs, os.files(path.join(webui, "packages", "plugin-sdk", "src", "**")))
            for _, f in ipairs(inputs) do
                if os.mtime(f) > built then stale = true break end
            end
        end
        if stale then
            local npm = is_host("windows") and "npm.cmd" or "npm"
            if not os.isdir(path.join(webui, "node_modules")) then
                raise("Missing host dependencies: npm ci --prefix webui")
            end
            print("  -> npm run build (webui)")
            if not os.execv(npm, {"run", "build"}, {curdir = webui}) then
                raise("webui: npm run build failed — 界面产物缺失或过期")
            end
        end

        -- Plugin/SDK outputs are tracked independently. Rebuild them when an
        -- input is newer, but never put plugin sources into the webui inputs.
        local sdk_dist = path.join(webui, "packages", "plugin-sdk", "dist", "index.js")
        local plugins_stale = not os.isfile(sdk_dist)
        if not plugins_stale then
            local sdk_built = os.mtime(sdk_dist)
            for _, f in ipairs(os.files(path.join(webui, "packages", "plugin-sdk", "src", "**"))) do
                if os.mtime(f) > sdk_built then plugins_stale = true break end
            end
        end
        local cli = path.join(webui, "packages", "plugin-cli")
        local cli_inputs = os.files(path.join(cli, "src", "**"))
        table.join2(cli_inputs, os.files(path.join(cli, "bin", "**")))
        for _, name in ipairs({"package.json", "package-lock.json", "tsconfig.base.json"}) do
            table.insert(cli_inputs, path.join(cli, name))
        end
        local examples = path.join(root, "examples", "plugins")
        if not plugins_stale and os.isdir(examples) then
            for _, manifest in ipairs(os.files(path.join(examples, "*", "manifest.json"))) do
                local dir = path.directory(manifest)
                local out = path.join(dir, "dist", "index.js")
                if not os.isfile(out) then plugins_stale = true break end
                local built = os.mtime(out)
                local inputs = os.files(path.join(dir, "src", "**"))
                table.join2(inputs, cli_inputs)
                table.join2(inputs, {manifest, path.join(dir, "package.json"), path.join(dir, "tsconfig.json")})
                for _, f in ipairs(inputs) do
                    if os.mtime(f) > built then plugins_stale = true break end
                end
                if plugins_stale then break end
            end
        end
        -- First-party plugin frontends live in plugins/<id>/frontend and are
        -- built independently from the host webui.
        local first_party_frontends = {
            path.join(root, "plugins", "git_version", "frontend"),
            path.join(root, "plugins", "lcsc_import", "frontend"),
        }
        if not plugins_stale then
            for _, frontend in ipairs(first_party_frontends) do
                local out = path.join(frontend, "dist", "index.js")
                if not os.isfile(out) then plugins_stale = true break end
                local built = os.mtime(out)
                local inputs = os.files(path.join(frontend, "src", "**"))
                table.join2(inputs, cli_inputs)
                table.join2(inputs, {path.join(frontend, "package.json"), path.join(frontend, "tsconfig.json")})
                for _, f in ipairs(inputs) do
                    if os.mtime(f) > built then plugins_stale = true break end
                end
                if plugins_stale then break end
            end
        end
        if plugins_stale then
            if not os.isdir(path.join(cli, "node_modules")) then
                raise("Missing plugin CLI dependencies: npm ci --prefix webui/packages/plugin-cli")
            end
            print("  -> build plugins (SDK + examples)")
            if not os.execv("node", {path.join(root, "scripts", "build_plugins.mjs")}, {curdir = root}) then
                raise("plugins: SDK/example build failed — 插件产物缺失或过期")
            end
        end
    end)

    after_build(function (target)
        local root = path.absolute(path.directory(target:targetfile()), os.projectdir())
        local find_tool = import("lib.detect.find_tool")
        local python = find_tool(is_host("windows") and "python" or "python3") or find_tool("python")
        assert(python, "Python is required to validate and stage runtime assets")
        os.execv(python.program, {"-B", "-X", "utf8", path.join(os.projectdir(), "scripts/sync_runtime_assets.py"),
                                "--project", os.projectdir(), "--output", root})
        os.mkdir(path.join(root, "data"))
        local config = import("core.project.config")
        if target:is_plat("mingw") then
            local msys2_dir = resolve_msys2(config.get("mingw"))
            local cxx = target:tool("cxx")
            local bindir = path.directory(cxx)
            for _, name in ipairs({"libstdc++-6.dll", "libgcc_s_seh-1.dll", "libwinpthread-1.dll"}) do
                local source = path.join(bindir, name)
                if not os.isfile(source) then source = path.join(msys2_dir, "bin", name) end
                assert(os.isfile(source), "Missing MinGW runtime: " .. source)
                os.cp(source, path.join(root, name))
            end
            if not config.get("portable_deps") then
                os.cp(path.join(msys2_dir, "bin/libfmt-12.dll"), path.join(root, "libfmt-12.dll"))
            end
        end
        local json = import("core.base.json")
        local mode = config.mode()
        json.savefile(path.join(root, "kforge-build-meta.json"), {
            schema_version = 1, mode = mode, plat = target:plat(), arch = target:arch(),
            version = target:version(), binary_sha256 = hash.sha256(target:targetfile()),
            cli_sha256 = hash.sha256(target:dep("kiforge-cli"):targetfile()),
            symbols = mode == "release" and (target:is_plat("mingw") and "limited-dwarf" or "line-tables") or "full"
        })
    end)
target_end()

target("kiforge-cli")
    stacktrace_binary_symbols()
    set_kind("binary")
    add_files("src/cli/main.cpp", "src/cli/host.cpp")
    add_deps("kforge_cli_commands", "kforge_util")
target_end()

if has_config("build_tests") then
    target("bench_import")
        set_kind("binary")
        set_default(false)
        add_files("tests/benchmarks/bench_import.cpp")
        add_deps("kforge_services")
    target_end()

    target("audit_kicad_official")
        set_kind("binary")
        set_default(false)
        add_defines('KFORGE_TEST_PROJECT_ROOT="' .. string.gsub(os.projectdir(), "\\", "/") .. '"')
        add_files("tests/benchmarks/audit_kicad_official.cpp")
        add_deps("kforge_api")
        if has_config("portable_deps") then add_packages("doctest") end
    target_end()

    target("test_unit")
        set_kind("binary")
        add_files("tests/cpp/test_main.cpp",
                  "tests/cpp/test_logger.cpp",
                  "tests/cpp/test_platform.cpp",
                  "tests/cpp/test_symbol_hash.cpp",
                  "tests/cpp/test_graphics_core.cpp",
                  "tests/cpp/test_app_window.cpp",
                  "tests/cpp/test_config_store.cpp",
                  "tests/cpp/test_text_util.cpp")
        add_deps("kforge_files", "kforge_graphics", "kforge_model", "kforge_util")
        register_test()
        if is_plat("mingw") then
            add_sysincludedirs("src/third_party/webview", "src/third_party/webview2")
            add_defines("WEBVIEW_EDGE")
        end
    target_end()

    target("test_runtime")
        set_kind("binary")
        add_files("tests/cpp/test_main.cpp",
                  "tests/cpp/test_plugin_manager.cpp",
                  "tests/cpp/test_task_service.cpp")
        add_deps("kforge_files", "kforge_plugin", "kforge_util")
        register_test()
    target_end()

    target("test_launcher_standalone")
        set_kind("binary")
        add_files("libs/launcher/tests/launcher_tests.cpp")
        set_rundir("$(projectdir)")
        add_tests("default", {run_timeout = 120000})
    target_end()

    target("test_data_integrity")
        set_kind("binary")
        add_defines('KFORGE_TEST_PROJECT_ROOT="' .. string.gsub(os.projectdir(), "\\", "/") .. '"')
        add_files("tests/cpp/test_main.cpp",
                  "tests/cpp/test_service_startup.cpp",
                  "tests/cpp/workflows_binding.cpp",
                  "tests/cpp/workflows_mutation.cpp",
                  "tests/cpp/workflows_lcsc.cpp",
                  "tests/cpp/workflows_classifier.cpp",
                  "tests/cpp/workflows_import.cpp",
                  "tests/cpp/test_import_contract.cpp",
                  "tests/cpp/test_symbol_inheritance.cpp",
                  "tests/cpp/test_graphics_service.cpp",
                  "tests/cpp/test_public_queries.cpp",
                  "tests/cpp/test_library_manifest.cpp",
                  "tests/cpp/test_editing_commands.cpp")
        add_deps("kforge_api", "kforge_files")
        register_test()
    target_end()

    -- GNU --wrap is supported by ELF ld and MinGW lld. Apple ld has no equivalent;
    -- macOS still runs the ordinary matcher and library workflow regressions above.
    if is_plat("linux", "mingw") then
        target("test_matching_regex_raii")
            set_kind("binary")
            add_files("tests/cpp/test_matching_regex_raii.cpp")
            add_deps("kforge_classifier")
            add_ldflags("-Wl,--wrap=pcre2_compile_context_create_8", "-Wl,--wrap=pcre2_compile_context_free_8",
                        "-Wl,--wrap=pcre2_match_context_create_8",
                        "-Wl,--wrap=pcre2_match_data_create_from_pattern_8", "-Wl,--wrap=pcre2_match_data_free_8")
            register_test()
        target_end()
    end

    target("test_stacktrace")
        set_kind("binary")
        add_defines("KFORGE_TEST_TRACE_FAILURE")
        add_files("tests/cpp/test_stacktrace.cpp", "src/util/stacktrace.cpp")
        add_packages("cpptrace")
        stacktrace_binary_symbols()
        register_test()
    target_end()

    target("test_cli_diagnostics")
        set_kind("binary")
        add_files("src/cli/main.cpp", "tests/cpp/cli_throw_fixture.cpp")
        add_deps("kforge_cli_commands", "kforge_util")
        stacktrace_binary_symbols()
    target_end()
end

includes("packaging/xpack.lua")
includes("packaging/release.lua")
