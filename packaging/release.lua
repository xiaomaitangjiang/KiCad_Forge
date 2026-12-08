task("release")
    set_menu {
        usage = "xmake release [options]",
        description = "Build and verify a native release",
        options = {
            {nil, "plat", "kv", nil, "Native platform"},
            {nil, "arch", "kv", nil, "Native architecture"},
            {nil, "portable-deps", "kv", "y", "Use locked portable dependencies (y/n)"},
            {nil, "output", "kv", "dist/installers", "Output directory"},
            {nil, "formats", "kv", nil, "Comma-separated XPack formats"},
            {nil, "download-packaging-deps", "k", nil, "Download locked packaging inputs"},
            {nil, "no-pack", "k", nil, "Build without installers"},
            {nil, "skip-tests", "k", nil, "Skip C++ tests"},
            {nil, "smoke", "k", nil, "Smoke-test generated packages"},
            {nil, "keep-config", "k", nil, "Configure the current development tree"},
            {"j", "jobs", "kv", "2", "Parallel build jobs"}
        }
    }
    on_run(function()
        import("core.base.option")
        local args = {"-B", "scripts/release.py"}
        for _, name in ipairs({"plat","arch","portable-deps","output","formats","jobs"}) do
            local value = option.get(name)
            if value ~= nil then
                if type(value) == "boolean" then value = value and "y" or "n" end
                table.insert(args, "--" .. name .. "=" .. tostring(value))
            end
        end
        for _, name in ipairs({"download-packaging-deps","no-pack","skip-tests","smoke","keep-config"}) do
            if option.get(name) then table.insert(args, "--" .. name) end
        end
        os.mkdir(".xmake")
        local lock = assert(io.openlock(".xmake/.release.lock"))
        assert(lock:trylock(), "Another xmake release is running")
        try {
            function() os.execv(is_host("windows") and "python" or "python3", args) end,
            finally {function(ok, err)
                lock:unlock()
                lock:close()
                if not ok then raise(err) end
            end}
        }
    end)
task_end()
