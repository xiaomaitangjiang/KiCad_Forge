-- MinGW Clang wrapper that locates MSYS2's bin directory even when the caller's
-- PATH does not include it (for example inside IDE build extensions).
toolchain("clang")
    set_kind("standalone")
    set_homepage("https://clang.llvm.org/")
    set_description("A C language family frontend for LLVM")

    set_toolset("cc",      "clang")
    set_toolset("cxx",     "clang++", "clang")
    set_toolset("ld",      "clang++", "clang")
    set_toolset("sh",      "clang++", "clang")
    set_toolset("ar",      "llvm-ar", "ar")
    set_toolset("strip",   "llvm-strip", "strip")
    set_toolset("ranlib",  "llvm-ranlib", "ranlib")
    set_toolset("objcopy", "llvm-objcopy", "objcopy")
    set_toolset("nm",      "llvm-nm", "nm")
    set_toolset("mm",      "clang")
    set_toolset("mxx",     "clang++", "clang")
    set_toolset("as",      "clang")
    set_toolset("mrc",     "llvm-rc")
    set_toolset("dlltool", "llvm-dlltool")
    if is_host("macosx") then
        set_toolset("dsymutil", "dsymutil")
    end

    on_check(function (toolchain)
        import("core.project.config")
        if toolchain:is_plat("mingw") then
            local function non_empty(value)
                return value ~= nil and value ~= ""
            end
            local clang_bin = is_host("windows") and "clang.exe" or "clang"
            local function has_clang(prefix)
                return non_empty(prefix) and os.isfile(path.join(prefix, "bin", clang_bin))
            end
            local msys2 = os.getenv("MSYS2_DIR")
            if not non_empty(msys2) then
                local env_mingw = os.getenv("MINGW_PREFIX")
                if has_clang(env_mingw) then
                    msys2 = env_mingw
                else
                    local cfg_mingw = config.get("mingw")
                    if has_clang(cfg_mingw) then
                        msys2 = cfg_mingw
                    elseif has_clang("D:/msys64/mingw64") then
                        msys2 = "D:/msys64/mingw64"
                    elseif has_clang("C:/msys64/mingw64") then
                        msys2 = "C:/msys64/mingw64"
                    end
                end
            end
            if non_empty(msys2) then
                local bindir = path.join(msys2, "bin")
                if os.isdir(bindir) then
                    bindir = path.translate(bindir)
                    os.addenv("PATH", bindir)
                    toolchain:config_set("bindir", bindir)
                end
            end
        end
        return import("toolchains.clang.check", {rootdir = os.programdir()})(toolchain, "")
    end)

    on_load(function (toolchain)
        if toolchain:is_plat("mingw") then
            local bindir = toolchain:bindir()
            if bindir and os.isdir(bindir) then
                bindir = path.translate(bindir)
                os.addenv("PATH", bindir)
                toolchain:add("runenvs", "PATH", bindir)
            end
        end
        import("toolchains.clang.load", {rootdir = os.programdir()})(toolchain, "")
    end)
toolchain_end()
