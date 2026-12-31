cmake_minimum_required(VERSION 3.15)

project(MC_DEV_TOOL_TEST LANGUAGES CXX C)

if(WIN32)
    add_executable(test1 test1.cpp)
    target_compile_features(test1 PRIVATE cxx_std_20)


    add_executable(test2 test2.cpp)
    target_compile_features(test2 PRIVATE cxx_std_23)
    target_link_libraries(test2 PRIVATE mcdevtool)

    add_executable(test3 test3.cpp)
    target_compile_features(test3 PRIVATE cxx_std_23)

    add_executable(mcp_server_test mcp_server_test.cpp)
    target_compile_features(mcp_server_test PRIVATE cxx_std_23)
    target_link_libraries(mcp_server_test PRIVATE mcdevtool mcp)
endif()

add_executable(mcp_port_conflict_test mcp_port_conflict_test.cpp)
target_compile_features(mcp_port_conflict_test PRIVATE cxx_std_23)
target_link_libraries(mcp_port_conflict_test PRIVATE mcp)
add_test(NAME mcp-port-conflict COMMAND mcp_port_conflict_test)

if(WIN32)
    add_executable(captureTest captureTest.cpp)
    target_compile_features(captureTest PRIVATE cxx_std_23)
    target_link_libraries(captureTest PRIVATE mcdevtool)
endif()

if(WIN32)
    # 需要交互式桌面及可用的 WGC / OpenGL 环境，按需运行。
    add_executable(window_capture_test window_capture_test.cpp)
    target_compile_features(window_capture_test PRIVATE cxx_std_23)
    target_link_libraries(window_capture_test PRIVATE mcdevtool opengl32 gdi32)

    # 会抢占前台并移动鼠标，同样按需手动运行。
    add_executable(window_input_test window_input_test.cpp)
    target_compile_features(window_input_test PRIVATE cxx_std_23)
    target_link_libraries(window_input_test PRIVATE mcdevtool)

    # 会弹出测试窗口，按需手动运行；要在非 100% 缩放下跑才有意义。
    add_executable(window_style_test window_style_test.cpp)
    target_compile_features(window_style_test PRIVATE cxx_std_23)
    target_link_libraries(window_style_test PRIVATE mcdevtool)
endif()

add_executable(hot_reload_filter_test hot_reload_filter_test.cpp)
target_compile_features(hot_reload_filter_test PRIVATE cxx_std_23)
target_link_libraries(hot_reload_filter_test PRIVATE mcdk_core)
add_test(NAME hot-reload-filters COMMAND hot_reload_filter_test)

if(WIN32)
    add_executable(game_environment_test game_environment_test.cpp)
    target_compile_features(game_environment_test PRIVATE cxx_std_23)
    target_link_libraries(game_environment_test PRIVATE mcdk_core)
    add_test(NAME game-environment COMMAND game_environment_test)
endif()

add_executable(mc_input_test mc_input_test.cpp)
target_compile_features(mc_input_test PRIVATE cxx_std_23)
target_link_libraries(mc_input_test PRIVATE mcdk_core)
add_test(NAME mc-input COMMAND mc_input_test)

add_executable(mc_game_tools_test mc_game_tools_test.cpp)
target_compile_features(mc_game_tools_test PRIVATE cxx_std_23)
target_link_libraries(mc_game_tools_test PRIVATE mcdk_core)
add_test(NAME mc-game-tools COMMAND mc_game_tools_test)

add_executable(config_override_test config_override_test.cpp)
target_compile_features(config_override_test PRIVATE cxx_std_23)
target_link_libraries(config_override_test PRIVATE mcdk_core)
add_test(NAME config-override COMMAND config_override_test)

add_executable(mcp_tool_help_test mcp_tool_help_test.cpp)
target_compile_features(mcp_tool_help_test PRIVATE cxx_std_23)
target_link_libraries(mcp_tool_help_test PRIVATE mcdk_core)
add_test(NAME mcp-tool-help COMMAND mcp_tool_help_test)

if(WIN32)
    add_executable(session_file_test session_file_test.cpp)
    target_compile_features(session_file_test PRIVATE cxx_std_23)
    target_link_libraries(session_file_test PRIVATE mcdk_core)
    add_test(NAME session-file COMMAND session_file_test)
endif()

add_executable(log_query_test log_query_test.cpp)
target_compile_features(log_query_test PRIVATE cxx_std_23)
target_link_libraries(log_query_test PRIVATE mcdk_core)
add_test(NAME log-query COMMAND log_query_test)

if(WIN32)
    add_executable(session_log_test session_log_test.cpp)
    target_compile_features(session_log_test PRIVATE cxx_std_23)
    target_link_libraries(session_log_test PRIVATE mcdk_core)
    add_test(NAME session-log COMMAND session_log_test)
endif()

if(WIN32)
    add_executable(world_pack_link_test world_pack_link_test.cpp)
    target_compile_features(world_pack_link_test PRIVATE cxx_std_23)
    target_link_libraries(world_pack_link_test PRIVATE mcdk_core)
    add_test(NAME world-pack-link COMMAND world_pack_link_test)
endif()

if(WIN32)
    add_executable(window_post_input_test window_post_input_test.cpp)
    target_compile_features(window_post_input_test PRIVATE cxx_std_23)
    target_link_libraries(window_post_input_test PRIVATE mcdevtool)
    add_test(NAME window-post-input COMMAND window_post_input_test)
endif()

if(WIN32)
    add_executable(lane_layout_test lane_layout_test.cpp)
    target_compile_features(lane_layout_test PRIVATE cxx_std_23)
    target_link_libraries(lane_layout_test PRIVATE mcdk_core)
    add_test(NAME lane-layout COMMAND lane_layout_test)
endif()

if(TARGET mcdev-lane-shim)
    add_executable(lane_probe lane_probe.cpp)
    target_link_libraries(lane_probe PRIVATE shell32 ole32)

    add_executable(lane_injection_test lane_injection_test.cpp)
    target_compile_features(lane_injection_test PRIVATE cxx_std_23)
    target_link_libraries(lane_injection_test PRIVATE mcdk_core shell32 ole32)
    target_compile_definitions(lane_injection_test PRIVATE
        MCDK_LANE_SHIM_PATH=L"$<TARGET_FILE:mcdev-lane-shim>"
        MCDK_LANE_PROBE_PATH=L"$<TARGET_FILE:lane_probe>"
    )
    add_dependencies(lane_injection_test mcdev-lane-shim lane_probe)
    add_test(NAME lane-injection COMMAND lane_injection_test)
endif()

add_executable(rpc_registry_test rpc_registry_test.cpp)
target_compile_features(rpc_registry_test PRIVATE cxx_std_23)
target_link_libraries(rpc_registry_test PRIVATE mcdk_core)
add_test(NAME rpc-registry COMMAND rpc_registry_test)

add_executable(log_classifier_test log_classifier_test.cpp)
target_compile_features(log_classifier_test PRIVATE cxx_std_23)
target_link_libraries(log_classifier_test PRIVATE mcdk_core)
add_test(NAME log-classifier COMMAND log_classifier_test)

add_executable(mcp_tool_registry_test mcp_tool_registry_test.cpp)
target_compile_features(mcp_tool_registry_test PRIVATE cxx_std_23)
target_link_libraries(mcp_tool_registry_test PRIVATE mcdk_runtime)
add_test(NAME mcp-tool-registry COMMAND mcp_tool_registry_test)

# 端到端：真的去 LoadLibrary 示例插件，走完整的 C ABI 握手。
# MCDK_ENABLE_PLUGINS=OFF 时插件压根不会被加载，这组测试也就不适用。
if(TARGET hello_plugin AND MCDK_ENABLE_PLUGINS)
    add_executable(plugin_host_test plugin_host_test.cpp)
    target_compile_features(plugin_host_test PRIVATE cxx_std_23)
    target_link_libraries(plugin_host_test PRIVATE mcdk_runtime)
    add_dependencies(plugin_host_test hello_plugin)
    target_compile_definitions(plugin_host_test PRIVATE
        MCDEV_TEST_HELLO_PLUGIN="$<TARGET_FILE:hello_plugin>"
    )
    add_test(NAME plugin-host COMMAND plugin_host_test)
endif()

if(TARGET world_plugin AND MCDK_ENABLE_PLUGINS)
    add_executable(plugin_editor_test plugin_editor_test.cpp)
    target_compile_features(plugin_editor_test PRIVATE cxx_std_23)
    target_link_libraries(plugin_editor_test PRIVATE mcdk_runtime)
    add_dependencies(plugin_editor_test world_plugin)
    target_compile_definitions(plugin_editor_test PRIVATE
        MCDEV_TEST_WORLD_PLUGIN="$<TARGET_FILE:world_plugin>"
    )
    add_test(NAME plugin-editor COMMAND plugin_editor_test)
endif()

if(TARGET launcher_plugin AND MCDK_ENABLE_PLUGINS)
    add_executable(plugin_launcher_test plugin_launcher_test.cpp)
    target_compile_features(plugin_launcher_test PRIVATE cxx_std_23)
    target_link_libraries(plugin_launcher_test PRIVATE mcdk_runtime)
    add_dependencies(plugin_launcher_test launcher_plugin)
    target_compile_definitions(plugin_launcher_test PRIVATE
        MCDEV_TEST_LAUNCHER_PLUGIN="$<TARGET_FILE:launcher_plugin>"
    )
    add_test(NAME plugin-launcher COMMAND plugin_launcher_test)
endif()

# 零插件开销基准。它是唯一会因为「变慢了」而失败的测试，故意留在常规 ctest 里
# 而不是另开一个只有 CI 跑的靶——本地改坏了当场就能看到。
add_executable(plugin_event_bench plugin_event_bench.cpp)
target_compile_features(plugin_event_bench PRIVATE cxx_std_23)
target_link_libraries(plugin_event_bench PRIVATE mcdk_runtime)
add_test(NAME plugin-event-bench COMMAND plugin_event_bench)

add_executable(profiler_foundation_test profiler_foundation_test.cpp)
target_compile_features(profiler_foundation_test PRIVATE cxx_std_23)
target_link_libraries(profiler_foundation_test PRIVATE mcdk_core)
add_test(NAME profiler-foundation COMMAND profiler_foundation_test)
if(TARGET mcdk_native_profiler_component)
    add_dependencies(profiler_foundation_test mcdk_native_profiler_component)
    target_compile_definitions(profiler_foundation_test PRIVATE
        MCDEV_TEST_MCDK_DIR="$<TARGET_FILE_DIR:mcdk>"
    )
endif()

add_executable(host_bridge_test host_bridge_test.cpp)
target_compile_features(host_bridge_test PRIVATE cxx_std_23)
target_link_libraries(host_bridge_test PRIVATE mcdk_runtime)
if(WIN32)
    target_link_libraries(host_bridge_test PRIVATE ws2_32)
endif()
add_test(NAME host-bridge COMMAND host_bridge_test)
set_tests_properties(host-bridge PROPERTIES TIMEOUT 60)

# stdio 代理的端到端：工具清单（含 plugin.json 声明的）、转发、后端离线恢复。
if(TARGET mcdk_stdio_bridge)
    find_package(Python3 COMPONENTS Interpreter QUIET)
    if(Python3_Interpreter_FOUND)
        add_test(NAME stdio-bridge COMMAND ${Python3_EXECUTABLE}
            ${CMAKE_CURRENT_SOURCE_DIR}/stdio_bridge_test.py $<TARGET_FILE:mcdk_stdio_bridge>)
        set_tests_properties(stdio-bridge PROPERTIES TIMEOUT 120)
    endif()
endif()

if(TARGET mcdk)
    find_package(Python3 COMPONENTS Interpreter QUIET)
    if(Python3_Interpreter_FOUND)
        add_test(NAME cli-usage COMMAND ${Python3_EXECUTABLE}
            ${CMAKE_CURRENT_SOURCE_DIR}/cli_usage_test.py $<TARGET_FILE:mcdk>)
        set_tests_properties(cli-usage PROPERTIES TIMEOUT 120)
        if(WIN32)
            add_test(NAME cli-session COMMAND ${Python3_EXECUTABLE}
                ${CMAKE_CURRENT_SOURCE_DIR}/cli_session_test.py $<TARGET_FILE:mcdk>)
            set_tests_properties(cli-session PROPERTIES TIMEOUT 120)
        endif()
    endif()
endif()

if(TARGET mcdk-api)
    add_executable(mcdk_api_test mcdk_api_test.c)
    target_link_libraries(mcdk_api_test PRIVATE mcdk-api)
endif()

# ABI 一致性套件：异常屏障双向验证 + 多实例回归。
if(TARGET abi_conformance_plugin AND MCDK_ENABLE_PLUGINS)
    add_executable(plugin_abi_conformance_test plugin_abi_conformance_test.cpp)
    target_compile_features(plugin_abi_conformance_test PRIVATE cxx_std_23)
    target_link_libraries(plugin_abi_conformance_test PRIVATE mcdk_runtime)
    add_dependencies(plugin_abi_conformance_test abi_conformance_plugin)
    target_compile_definitions(plugin_abi_conformance_test PRIVATE
        MCDEV_TEST_CONFORMANCE_PLUGIN="$<TARGET_FILE:abi_conformance_plugin>"
    )
    add_test(NAME plugin-abi-conformance COMMAND plugin_abi_conformance_test)

    # 同时加载全部工具链产物。本地只有一种工具链，CI 通过
    # MCDEV_TEST_PLUGIN_PATHS 把五种产物的路径一起交进来。
    add_executable(plugin_load_all_test plugin_load_all_test.cpp)
    target_compile_features(plugin_load_all_test PRIVATE cxx_std_23)
    target_link_libraries(plugin_load_all_test PRIVATE mcdk_runtime)
    add_dependencies(plugin_load_all_test abi_conformance_plugin)
    target_compile_definitions(plugin_load_all_test PRIVATE
        MCDEV_TEST_CONFORMANCE_PLUGIN="$<TARGET_FILE:abi_conformance_plugin>"
    )
    add_test(NAME plugin-load-all COMMAND plugin_load_all_test)
endif()

# 加载器模式：一个 DLL 充当其他插件的宿主（多实例 + 动态身份）。
if(TARGET script_host_plugin AND MCDK_ENABLE_PLUGINS)
    add_executable(plugin_loader_pattern_test plugin_loader_pattern_test.cpp)
    target_compile_features(plugin_loader_pattern_test PRIVATE cxx_std_23)
    target_link_libraries(plugin_loader_pattern_test PRIVATE mcdk_runtime)
    add_dependencies(plugin_loader_pattern_test script_host_plugin)
    target_compile_definitions(plugin_loader_pattern_test PRIVATE
        MCDEV_TEST_LOADER_PLUGIN="$<TARGET_FILE:script_host_plugin>"
    )
    add_test(NAME plugin-loader-pattern COMMAND plugin_loader_pattern_test)

    # 清单解析与依赖拓扑排序。复用 02-loader：它按 config 报出动态身份，
    # 同一个 DLL 声明多次就能扮演多个身份不同的插件。
    add_executable(plugin_manifest_test plugin_manifest_test.cpp)
    target_compile_features(plugin_manifest_test PRIVATE cxx_std_23)
    target_link_libraries(plugin_manifest_test PRIVATE mcdk_runtime)
    add_dependencies(plugin_manifest_test script_host_plugin)
    target_compile_definitions(plugin_manifest_test PRIVATE
        MCDEV_TEST_SCRIPT_HOST_PLUGIN="$<TARGET_FILE:script_host_plugin>"
    )
    add_test(NAME plugin-manifest COMMAND plugin_manifest_test)
endif()

# 游戏生命周期状态机。纯逻辑，不需要游戏也不需要插件。
# 声明式 MCP 工具：清单解析、注册表 declare/attach、纯磁盘的工具清单查询。
add_executable(plugin_mcp_tools_test plugin_mcp_tools_test.cpp)
target_compile_features(plugin_mcp_tools_test PRIVATE cxx_std_23)
target_link_libraries(plugin_mcp_tools_test PRIVATE mcdk_runtime mcdk_plugin_manifest)
add_test(NAME plugin-mcp-tools COMMAND plugin_mcp_tools_test)

add_executable(game_lifecycle_test game_lifecycle_test.cpp)
target_compile_features(game_lifecycle_test PRIVATE cxx_std_23)
target_link_libraries(game_lifecycle_test PRIVATE mcdk_runtime)
add_test(NAME game-lifecycle COMMAND game_lifecycle_test)

if(APPLE)
    add_executable(macos_support_test macos_support_test.cpp)
    target_compile_features(macos_support_test PRIVATE cxx_std_23)
    target_link_libraries(macos_support_test PRIVATE mcdk_runtime)
    add_test(NAME macos-support COMMAND macos_support_test)

    # 截图、键鼠、窗口样式、界面重载，对着进程内的假启动器跑。
    add_executable(macos_window_test macos_window_test.cpp)
    target_compile_features(macos_window_test PRIVATE cxx_std_23)
    target_link_libraries(macos_window_test PRIVATE mcdevtool)
    add_test(NAME macos-window COMMAND macos_window_test)
endif()

# native.cpu 的端到端：被测进程编进真正的 Tracy 客户端，引擎用过的两个版本各一个，选项和引擎一致。
if(APPLE AND TARGET mcdk_native_profiler_component)
    foreach(protocol 69 83)
        get_target_property(_tracy_client mcdev-tracy-bridge MCDEV_TRACY_CLIENT_DIR_${protocol})
        add_executable(traced_process_${protocol} traced_process.cpp "${_tracy_client}/TracyClient.cpp")
        target_compile_features(traced_process_${protocol} PRIVATE cxx_std_20)
        target_compile_definitions(traced_process_${protocol} PRIVATE
            TRACY_ENABLE TRACY_ON_DEMAND TRACY_ONLY_LOCALHOST TRACY_ONLY_IPV4 TRACY_NO_BROADCAST TRACY_NO_CRASH_HANDLER
        )
        target_include_directories(traced_process_${protocol} SYSTEM PRIVATE "${_tracy_client}")
        set_source_files_properties("${_tracy_client}/TracyClient.cpp" PROPERTIES COMPILE_OPTIONS "-w")
    endforeach()

    add_executable(native_capture_test native_capture_test.cpp)
    target_compile_features(native_capture_test PRIVATE cxx_std_23)
    target_link_libraries(native_capture_test PRIVATE mcdk_core)
    add_dependencies(native_capture_test mcdk_native_profiler_component traced_process_69 traced_process_83)
    target_compile_definitions(native_capture_test PRIVATE
        MCDEV_TEST_MCDK_DIR="$<TARGET_FILE_DIR:mcdk>"
        MCDEV_TEST_TRACED_PROCESS_69="$<TARGET_FILE:traced_process_69>"
        MCDEV_TEST_TRACED_PROCESS_83="$<TARGET_FILE:traced_process_83>"
    )
    add_test(NAME native-capture COMMAND native_capture_test)
    set_tests_properties(native-capture PROPERTIES TIMEOUT 60)
endif()
