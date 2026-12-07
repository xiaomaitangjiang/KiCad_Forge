package("cpptrace")
    set_homepage("https://github.com/jeremy-rifkin/cpptrace")
    set_description("Lightweight, zero-configuration-required, and cross-platform stacktrace library for C++")
    set_license("MIT")

    add_urls("https://github.com/jeremy-rifkin/cpptrace/archive/refs/tags/$(version).tar.gz")

    add_versions("v1.0.4", "5c9f5b301e903714a4d01f1057b9543fa540f7bfcc5e3f8bd1748e652e24f9ea")


    add_configs("libunwind", {description = "Enable libunwind for stack unwinding", default = false, type = "boolean"})

    if is_plat("windows", "mingw") then
        add_syslinks("dbghelp")
    elseif is_plat("linux", "cross") then
        add_syslinks("dl")
    end

    add_deps("cmake")
    if not is_plat("windows") then
        add_deps("libdwarf")
    end

    on_load(function (package)
        if package:config("libunwind") then
            package:add("deps", "libunwind")
        end
    end)

    on_install("linux", "macosx", "windows", "mingw", "cross", function (package)
        if not package:config("shared") then
            package:add("defines", "CPPTRACE_STATIC_DEFINE")
        end

        io.replace("CMakeLists.txt", "/WX", "", {plain = true})

        local configs = {
            "-DBUILD_TESTING=OFF",
            "-DCPPTRACE_USE_EXTERNAL_LIBDWARF=ON",
            "-DCPPTRACE_USE_EXTERNAL_ZSTD=ON",
            "-DCPPTRACE_VCPKG=ON",
        }
        table.insert(configs, "-DCPPTRACE_UNWIND_WITH_LIBUNWIND=" .. (package:config("libunwind") and "ON" or "OFF"))
        table.insert(configs, "-DCMAKE_BUILD_TYPE=" .. (package:is_debug() and "Debug" or "Release"))
        table.insert(configs, "-DBUILD_SHARED_LIBS=" .. (package:config("shared") and "ON" or "OFF"))
        local options = {cmake_build = true}
        if package:is_plat("mingw") and is_host("windows") then
            options.cmake_generator = "MinGW Makefiles"
        end
        import("package.tools.cmake").install(package, configs, options)
    end)

    on_test(function (package)
        local code
        if package:gitref() or package:version():gt("0.1") then
            code = [[
                void test() {
                    cpptrace::generate_trace().print();
                }
            ]]
        else
            code = [[
                void test() {
                    cpptrace::print_trace();
                }
            ]]
        end

        local languages = "c++11"
        if package:is_plat("windows") and package:has_tool("cxx", "clang", "clangxx") then
            languages = "c++14"
        end
        assert(package:check_cxxsnippets({test = code}, {configs = {languages = languages}, includes = {"cpptrace/cpptrace.hpp"}}))
    end)
