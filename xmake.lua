-- MCDevTool xmake configuration
-- By Dofes

add_rules("mode.debug", "mode.release")

set_languages("c++20")

if is_plat("windows") then
    if is_mode("release") then
        set_runtimes("MT")
    else
        set_runtimes("MTd")
    end
end

add_repositories("groupmountain-repo https://github.com/GroupMountain/xmake-repo.git")

package("binarystream")
    set_homepage("https://github.com/GlacieTeam/BinaryStream")
    set_license("MPL-2.0")
    add_urls("https://github.com/GlacieTeam/BinaryStream/archive/refs/tags/v$(version).tar.gz")
    add_versions("2.3.2", "bd9fbb46948202a2b9c514d030aa1000988a9773fa4f6f3e98884333734e6349")
    on_install(function (package)
        io.replace("xmake.lua", "set_runtimes%(\"MD\"%)", "-- patched", {plain = false})
        import("package.tools.xmake").install(package)
        os.cp("include/*", package:installdir("include"))
    end)
package_end()

add_requires(
    "binarystream 2.3.2",
    "zlib 1.3.1"
)

option("build_test")
    set_default(false)
    set_showmenu(true)
    set_description("Build test executables")
option_end()

option("build_mcdk")
    set_default(true)
    set_showmenu(true)
    set_description("Build MCDK executable")
option_end()

-- 与 CMake 的 MCDK_ENABLE_PLUGINS 保持一致。关闭时所有事件发射点在预处理阶段消失，
-- 插件也不再加载。两套构建系统的开关必须同名同默认值，否则「CMake 能过」什么都证明不了。
option("mcdk_enable_plugins")
    set_default(true)
    set_showmenu(true)
    set_description("Enable the mcdk plugin system")
option_end()


if is_plat("windows") then
    add_cxflags("/utf-8", "/EHsc")
    add_defines("_CRT_SECURE_NO_WARNINGS")
    add_defines("UNICODE", "_UNICODE")
    -- CMake 在 MSVC 下会默认链接这组系统库（CMAKE_CXX_STANDARD_LIBRARIES），xmake 不会。
    -- 不补齐的话，同一份代码在两套构建下的链接结果就不一样，而且是逐个目标随机踩雷。
    add_syslinks(
        "kernel32", "user32", "gdi32", "winspool", "shell32",
        "ole32", "oleaut32", "uuid", "comdlg32", "advapi32"
    )
end

if is_plat("linux") then
    add_cxxflags("-stdlib=libc++")
    add_defines("_LIBCPP_STD_VER=23")
end

includes("libs/nbt")

-- 目标划分与各 CMakeLists 一一对应，方便两套构建互相对照。
--
-- 唯一的缺口：xmake 不构建可选的原生性能分析组件
-- （components/profiler/tracy-bridge，需要抓取 Tracy 与 Capstone）。
-- mcdev_profiler_core 只是运行时按需加载那个 DLL 的加载器，缺少 DLL 时性能分析
-- 会在运行时报告不可用，其余功能不受影响。需要该组件请使用 CMake 构建。
-- Lane shim（components/lane/shim，需要抓取 MinHook）同样只由 CMake 构建；
-- 缺少 mcdev-lane-shim.dll 时 mcdk run --session 会拒绝启动，其余功能不受影响。

target("mcp")
    set_kind("static")
    set_languages("c++17")
    add_files("libs/cpp-mcp/src/*.cpp")
    -- cpp-mcp 的公开头直接 include <nlohmann/json.hpp>。CMake 那边由根目录的
    -- include_directories 全局提供，xmake 没有等价物，必须在这里显式给出。
    add_includedirs(
        "libs/cpp-mcp/include",
        "libs/cpp-mcp/common",
        "libs/nlohmann",
        {public = true}
    )
    if is_plat("windows") then
        add_syslinks("ws2_32", {public = true})
    end
target_end()

target("mcdevtool_utils")
    set_kind("static")
    set_languages("c++23")
    add_files("src/utils.cpp")
    add_includedirs("include", {public = true})
target_end()

target("mcdevtool_game_discovery")
    set_kind("static")
    set_languages("c++23")
    add_files("src/game_discovery.cpp")
    add_includedirs("include", {public = true})
    add_deps("mcdevtool_utils")
target_end()

target("mcdevtool")
    set_kind("object")
    -- include/mcdevtool/style.h 使用 std::expected，必须是 C++23。
    set_languages("c++23")
    add_files(
        "src/env.cpp",
        "src/level.cpp",
        "src/addon.cpp",
        "src/reload.cpp",
        "src/debug.cpp",
        "src/style.cpp",
        "src/window_capture.cpp",
        "src/window_input.cpp"
    )
    add_includedirs("include", {public = true})
    add_includedirs("libs/nlohmann", {public = true})
    add_includedirs("libs/nbt/include", {public = true})
    add_packages("binarystream", "zlib", {public = true})
    add_deps("NBT", "mcdevtool_game_discovery")

    if is_plat("windows") then
        add_syslinks(
            "user32", "shell32", "d3d11", "dwmapi", "windowsapp", "windowscodecs", "ole32", "uuid",
            {public = true}
        )
    end
target_end()

target("mcdev_mod_resource")
    set_kind("object")
    add_includedirs("mods/Resource", {public = true})

    on_load(function (target)
        local resfile = path.join(os.projectdir(), "mods/Resource/INCLUDE_MOD.cpp")
        local script = path.join(os.projectdir(), "mods/generate.py")

        local need_generate = not os.isfile(resfile)
        if not need_generate then
            local srcdir = path.join(os.projectdir(), "mods/INCLUDE_TEST_MOD")
            if os.isdir(srcdir) then
                local resmtime = os.mtime(resfile)
                -- 递归检查所有源文件的修改时间
                local srcfiles = os.files(path.join(srcdir, "**"))
                for _, srcfile in ipairs(srcfiles) do
                    if os.mtime(srcfile) > resmtime then
                        need_generate = true
                        break
                    end
                end
            end
        end

        if need_generate then
            cprint("${green}generating embedded resources...${clear}")
            local oldir = os.cd(path.join(os.projectdir(), "mods"))
            os.exec("python generate.py")
            os.cd(oldir)
        end

        if os.isfile(resfile) then
            target:add("files", resfile)
        end
    end)
target_end()

target("MCDevLink")
    set_kind("static")
    set_default(false)
    set_languages("c++20")
    add_files(
        "components/MCDevLink/src/Runtime.cpp",
        "components/MCDevLink/src/Detail/ProtocolFrame.cpp",
        "components/MCDevLink/src/Protocol/Safaia/SafaiaService.cpp"
    )
    add_includedirs("components/MCDevLink/include", {public = true})
    add_includedirs(
        "components/MCDevLink/src",
        "components/MCDevLink/third_party/asio/include",
        "libs/nlohmann"
    )
    add_defines("ASIO_STANDALONE", "ASIO_NO_DEPRECATED")
    if is_plat("windows") then
        add_defines("WIN32_LEAN_AND_MEAN", "NOMINMAX")
        add_syslinks("iphlpapi", "ws2_32", {public = true})
    end
target_end()

if has_config("build_mcdk") then
    target("mcdev_profiler_core")
        set_kind("static")
        set_languages("c++23")
        add_files(
            "tools/mcdk/src/performance/native_bridge_loader.cpp",
            "tools/mcdk/src/performance/profiler_runtime_owner.cpp",
            "tools/mcdk/src/performance/profiler_service.cpp",
            "tools/mcdk/src/performance/profiler_types.cpp"
        )
        add_includedirs("tools/mcdk/include", {public = true})
        add_includedirs("libs/nlohmann")
        if is_plat("windows") then
            add_files("tools/mcdk/src/performance/native_platform_windows.cpp")
            add_syslinks("bcrypt", "iphlpapi", "ws2_32", {public = true})
        end
    target_end()

    -- 只读清单，不加载任何动态库。mcdk 与 mcdk_stdio_bridge 共用——两份解析必然分叉，
    -- 而分叉的表现是 tools/list 列出的工具和实际注册的对不上。
    target("mcdk_plugin_manifest")
        set_kind("static")
        set_languages("c++23")
        add_files("tools/mcdk/src/plugin_host/manifest.cpp")
        add_files("tools/mcdk/src/plugin_host/declarations.cpp")
        add_includedirs("tools/mcdk/include", {public = true})
        add_includedirs("tools/mcdk/src", {public = true})
        add_includedirs("sdk/plugin-sdk/include", {public = true})
        add_includedirs("libs/nlohmann", {public = true})
        add_deps("mcp")
    target_end()

    -- 工具描述由 mcdk 和只做转发的 stdio bridge 共用，因此单独成库。
    target("mcdk_mcp_tools")
        set_kind("static")
        set_languages("c++20")
        add_files(
            "tools/mcdk/src/mcp_http_client.cpp",
            "tools/mcdk/src/mcp_tool_definitions.cpp",
            "tools/mcdk/src/mcp_tool_help.cpp"
        )
        add_includedirs("tools/mcdk/include", {public = true})
        add_includedirs("libs/nlohmann", {public = true})
        add_deps("mcp")
    target_end()

    target("mcdk_core")
        set_kind("static")
        set_languages("c++23")
        add_files(
            "tools/mcdk/src/config.cpp",
            "tools/mcdk/src/env.cpp",
            "tools/mcdk/src/game_environment.cpp",
            "tools/mcdk/src/hotreload.cpp",
            "tools/mcdk/src/ipc_code_execution.cpp",
            "tools/mcdk/src/json_diagnostics.cpp",
            "tools/mcdk/src/jsonui_debugger.cpp",
            "tools/mcdk/src/jsonui_reload_support.cpp",
            "tools/mcdk/src/level.cpp",
            "tools/mcdk/src/log_buffer.cpp",
            "tools/mcdk/src/log_query.cpp",
            "tools/mcdk/src/background_window.cpp",
            "tools/mcdk/src/log_classifier.cpp",
            "tools/mcdk/src/mc_command_mcp.cpp",
            "tools/mcdk/src/mc_game_request.cpp",
            "tools/mcdk/src/mc_input_mcp.cpp",
            "tools/mcdk/src/mc_profiler_mcp.cpp",
            "tools/mcdk/src/mc_world_mcp.cpp",
            "tools/mcdk/src/mod_dir_config.cpp",
            "tools/mcdk/src/lane.cpp",
            "tools/mcdk/src/session_file.cpp",
            "tools/mcdk/src/session_log.cpp",
            "tools/mcdk/src/mod_register.cpp",
            "tools/mcdk/src/reload_code.cpp",
            "tools/mcdk/src/rpc_registry.cpp",
            "tools/mcdk/src/style_processor.cpp",
            "tools/mcdk/src/utils.cpp",
            "tools/mcdk/src/world_project.cpp"
        )
        add_includedirs("components/lane/shim/include", {public = true})
        add_includedirs("tools/mcdk/include", {public = true})
        add_deps("mcdevtool", "mcdev_profiler_core", "mcdk_mcp_tools", "mcdk_plugin_manifest", "mcp", "mcdev_mod_resource")
    target_end()

    target("mcdk_runtime")
        set_kind("static")
        set_languages("c++23")
        add_files(
            "tools/mcdk/src/application.cpp",
            "tools/mcdk/src/console/console_output.cpp",
            "tools/mcdk/src/game_process.cpp",
            "tools/mcdk/src/game_process/logging.cpp",
            "tools/mcdk/src/game_process/platform.cpp",
            "tools/mcdk/src/host_bridge.cpp",
            "tools/mcdk/src/mcp_server.cpp",
            "tools/mcdk/src/plugin_host/abi_layout_check.cpp",
            "tools/mcdk/src/plugin_host/event_bus.cpp",
            "tools/mcdk/src/plugin_host/guard.cpp",
            "tools/mcdk/src/plugin_host/host.cpp",
            "tools/mcdk/src/plugin_host/images.cpp",
            "tools/mcdk/src/plugin_host/process_request.cpp",
            "tools/mcdk/src/plugin_host/world_request.cpp",
            "tools/mcdk/src/plugin_host/registry.cpp",
            "tools/mcdk/src/plugin_host/session_binding.cpp",
            "tools/mcdk/src/plugin_host/interfaces/console.cpp",
            "tools/mcdk/src/plugin_host/interfaces/core.cpp",
            "tools/mcdk/src/plugin_host/interfaces/events.cpp",
            "tools/mcdk/src/plugin_host/interfaces/game.cpp",
            "tools/mcdk/src/plugin_host/interfaces/info.cpp",
            "tools/mcdk/src/plugin_host/interfaces/log.cpp",
            "tools/mcdk/src/plugin_host/interfaces/mcp.cpp",
            "tools/mcdk/src/runtime/game_lifecycle.cpp",
            "tools/mcdk/src/runtime/mcp_tool_registry.cpp",
            "tools/mcdk/src/runtime/session.cpp"
        )
        add_includedirs("sdk/plugin-sdk/include", {public = true})
        -- PUBLIC 语义：events.hpp 是公开头，宏的展开必须在所有使用方一致。
        if has_config("mcdk_enable_plugins") then
            add_defines("MCDK_ENABLE_PLUGINS=1", {public = true})
        else
            add_defines("MCDK_ENABLE_PLUGINS=0", {public = true})
        end
        add_deps("mcdk_core", "mcdk_plugin_manifest", "mcp", "MCDevLink")
        if is_plat("windows") then
            add_syslinks("ws2_32")
        end
    target_end()

    target("mcdk")
        set_kind("binary")
        set_languages("c++23")
        add_files("tools/mcdk/main.cpp", "tools/mcdk/src/cli.cpp")
        add_deps("mcdk_runtime")
        add_includedirs("tools/mcdk/libs")

        if is_plat("windows") then
            on_load(function (target)
                if target:toolchain("clang") or target:toolchain("clang-cl") then
                    target:add("cxflags", "-Wno-implicit-const-int-float-conversion")
                end
            end)
        end
    target_end()

    -- 只做转发的 stdio MCP 桥：离线也要能回答 tools/list，因此只依赖共享的工具描述库。
    target("mcdk_stdio_bridge")
        set_kind("binary")
        set_languages("c++20")
        add_files("tools/mcdk_stdio_bridge/main.cpp")
        add_includedirs("tools/mcdk/include")
        add_deps("mcdk_mcp_tools", "mcdk_plugin_manifest", "mcp")
        if is_plat("windows") then
            add_syslinks("ws2_32")
        end
    target_end()

    target("mcdk-api")
        set_kind("shared")
        set_languages("c++23")
        add_files("tools/mcdk_api/src/mcdk_api.cpp")
        add_defines("MCDK_API_BUILD")
        add_includedirs("tools/mcdk_api/include", {public = true})
        add_deps("mcdevtool_game_discovery")
    target_end()
end

if has_config("build_test") then
    if is_plat("windows") then
        -- 需要交互式桌面及可用的 WGC / OpenGL 环境，按需运行。
        target("window_capture_test")
            set_kind("binary")
            set_languages("c++23")
            add_files("tests/window_capture_test.cpp")
            add_deps("mcdevtool")
            add_syslinks("opengl32", "gdi32")
        target_end()

        -- 会抢占前台并移动鼠标，同样按需手动运行。
        target("window_input_test")
            set_kind("binary")
            set_languages("c++23")
            add_files("tests/window_input_test.cpp")
            add_deps("mcdevtool")
        target_end()
    end

    target("test1")
        set_kind("binary")
        set_languages("c++20")
        add_files("tests/test1.cpp")
    target_end()

    target("test2")
        set_kind("binary")
        set_languages("c++23")
        add_files("tests/test2.cpp")
        add_deps("mcdevtool")
    target_end()

    target("test3")
        set_kind("binary")
        set_languages("c++23")
        add_files("tests/test3.cpp")
    target_end()

    target("captureTest")
        set_kind("binary")
        set_languages("c++23")
        add_files("tests/captureTest.cpp")
        add_deps("mcdevtool")
    target_end()

    target("mcp_server_test")
        set_kind("binary")
        set_languages("c++23")
        add_files("tests/mcp_server_test.cpp")
        add_deps("mcdevtool", "mcp")
    target_end()

    target("mcp_port_conflict_test")
        set_kind("binary")
        set_languages("c++23")
        add_files("tests/mcp_port_conflict_test.cpp")
        add_deps("mcp")
    target_end()

    if has_config("build_mcdk") then
        target("rpc_registry_test")
            set_kind("binary")
            set_languages("c++23")
            add_files("tests/rpc_registry_test.cpp")
            add_deps("mcdk_core")
        target_end()

        target("hot_reload_filter_test")
            set_kind("binary")
            set_languages("c++23")
            add_files("tests/hot_reload_filter_test.cpp")
            add_deps("mcdk_core")
        target_end()

        target("game_environment_test")
            set_kind("binary")
            set_languages("c++23")
            add_files("tests/game_environment_test.cpp")
            add_deps("mcdk_core")
        target_end()

        target("mc_input_test")
            set_kind("binary")
            set_languages("c++23")
            add_files("tests/mc_input_test.cpp")
            add_deps("mcdk_core")
        target_end()

        target("config_override_test")
            set_kind("binary")
            set_languages("c++23")
            add_files("tests/config_override_test.cpp")
            add_deps("mcdk_core")
        target_end()

        target("window_post_input_test")
            set_kind("binary")
            set_languages("c++23")
            add_files("tests/window_post_input_test.cpp")
            add_deps("mcdevtool")
        target_end()

        target("lane_layout_test")
            set_kind("binary")
            set_languages("c++23")
            add_files("tests/lane_layout_test.cpp")
            add_deps("mcdk_core")
        target_end()

        target("mcp_tool_help_test")
            set_kind("binary")
            set_languages("c++23")
            add_files("tests/mcp_tool_help_test.cpp")
            add_deps("mcdk_core")
        target_end()

        target("session_file_test")
            set_kind("binary")
            set_languages("c++23")
            add_files("tests/session_file_test.cpp")
            add_deps("mcdk_core")
        target_end()

        target("world_pack_link_test")
            set_kind("binary")
            set_languages("c++23")
            add_files("tests/world_pack_link_test.cpp")
            add_deps("mcdk_core")
        target_end()

        target("profiler_foundation_test")
            set_kind("binary")
            set_languages("c++23")
            add_files("tests/profiler_foundation_test.cpp")
            add_deps("mcdk_core")
        target_end()

        target("host_bridge_test")
            set_kind("binary")
            set_languages("c++23")
            add_files("tests/host_bridge_test.cpp")
            add_deps("mcdk_runtime")
            if is_plat("windows") then
                add_syslinks("ws2_32")
            end
        target_end()
    end

end
