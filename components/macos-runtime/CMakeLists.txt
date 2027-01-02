cmake_minimum_required(VERSION 3.24)

project(mcdk-runtime LANGUAGES CXX OBJCXX)

if(NOT APPLE)
    message(FATAL_ERROR "mcdk-runtime runs on Apple silicon Macs only")
endif()

include(FetchContent)

# OpenGL ES 的实现，用 Metal 画。
FetchContent_Declare(
    angle
    URL https://github.com/kivy/angle-builder/releases/download/chromium-7151_rev2/angle-macos-arm64.tar.gz
    URL_HASH SHA256=2d6a26c839121752c4e4a01131ddc9a28a5bac01a1765efd893061f3a3799643
    DOWNLOAD_DIR "${MCDEV_DEPS_DOWNLOAD_CACHE}"
    DOWNLOAD_NAME "angle-macos-arm64-chromium-7151_rev2.tar.gz"
    DOWNLOAD_EXTRACT_TIMESTAMP FALSE
)
FetchContent_MakeAvailable(angle)

set(_bionic
    src/bionic/bionic.cpp
    src/bionic/dynamic.cpp
    src/bionic/events.cpp
    src/bionic/files.cpp
    src/bionic/format.cpp
    src/bionic/locale.cpp
    src/bionic/log.cpp
    src/bionic/math.cpp
    src/bionic/memory.cpp
    src/bionic/network.cpp
    src/bionic/process.cpp
    src/bionic/quad.cpp
    src/bionic/stdio.cpp
    src/bionic/system.cpp
    src/bionic/threads.cpp
    src/bionic/time.cpp
    src/bionic/translate.cpp
    src/bionic/virtual_files.cpp
)
set(_java
    src/android/android.cpp
    src/android/looper.cpp
    src/jni/device.cpp
    src/jni/environment.cpp
    src/jni/http_classes.cpp
    src/jni/image.cpp
    src/jni/main_activity.cpp
    src/jni/object.cpp
    src/jni/security_classes.cpp
    src/jni/system_classes.cpp
)
set(_loader
    src/loader/code_patches.cpp
    src/loader/crash_reporter.cpp
    src/loader/elf_image.cpp
    src/loader/loader.cpp
    src/loader/memory.cpp
    src/log.cpp
)
set(_input
    src/log.cpp
    src/options.cpp
    src/platform/input.cpp
    src/platform/keys.cpp
    src/platform/text_field.cpp
    src/platform/user_input.cpp
)
set(_control
    src/control/commands.cpp
    src/control/control.cpp
    src/control/fields.cpp
    src/control/input_channel.cpp
    src/control/input_events.cpp
    src/control/jobs.cpp
    src/control/loop.cpp
    src/control/screenshots.cpp
    src/control/server.cpp
    src/control/shutdown.cpp
    src/control/window_channel.cpp
)
set(_platform
    src/platform/arrange.cpp
    src/platform/audio.cpp
    src/platform/graphics.cpp
    src/platform/main_thread.cpp
    src/platform/window.mm
)
set(_frameworks
    "-framework AudioToolbox"
    "-framework Cocoa"
    "-framework CoreFoundation"
    "-framework CoreGraphics"
    "-framework ImageIO"
    "-framework QuartzCore"
    "-framework Security"
)

function(_mcdk_runtime_options target)
    target_compile_features(${target} PRIVATE cxx_std_23)
    target_compile_options(${target} PRIVATE $<$<COMPILE_LANGUAGE:OBJCXX>:-fobjc-arc>)
    target_include_directories(${target} PRIVATE third_party ../../libs/nlohmann)
    target_include_directories(${target} SYSTEM PRIVATE "${angle_SOURCE_DIR}/include")
    set_target_properties(${target} PROPERTIES OSX_ARCHITECTURES arm64)
endfunction()

set(_angle_libraries "${angle_SOURCE_DIR}/libEGL.dylib" "${angle_SOURCE_DIR}/libGLESv2.dylib")
add_executable(mcdk-runtime MACOSX_BUNDLE
    ${_bionic}
    ${_java}
    ${_loader}
    ${_input}
    ${_control}
    ${_platform}
    src/control/world_files.cpp
    src/game/engine.cpp
    src/game/engine_search.cpp
    src/game/game.cpp
    src/game/profiler.cpp
    src/main.mm
    resources/AppIcon.icns
    "${angle_SOURCE_DIR}/LICENSE"
    ${_angle_libraries}
)
_mcdk_runtime_options(mcdk-runtime)
target_link_libraries(mcdk-runtime PRIVATE ${_frameworks})
set_target_properties(mcdk-runtime PROPERTIES
    OUTPUT_NAME McdkRuntime
    MACOSX_BUNDLE_INFO_PLIST "${CMAKE_CURRENT_SOURCE_DIR}/resources/Info.plist.in"
    BUILD_WITH_INSTALL_RPATH TRUE
    INSTALL_RPATH "@executable_path/../Frameworks"
)
set_source_files_properties(resources/AppIcon.icns PROPERTIES MACOSX_PACKAGE_LOCATION Resources)
set_source_files_properties("${angle_SOURCE_DIR}/LICENSE" PROPERTIES MACOSX_PACKAGE_LOCATION Resources/licenses/ANGLE)
set_source_files_properties(${_angle_libraries} PROPERTIES MACOSX_PACKAGE_LOCATION Frameworks)

# 链接器只给程序本身签名，不包括程序包里的其他文件。
set(_contents "$<TARGET_BUNDLE_CONTENT_DIR:mcdk-runtime>")
add_custom_command(TARGET mcdk-runtime POST_BUILD
    COMMAND codesign --force --sign -
        "${_contents}/Frameworks/libEGL.dylib"
        "${_contents}/Frameworks/libGLESv2.dylib"
        "$<TARGET_BUNDLE_DIR:mcdk-runtime>"
    VERBATIM
)

if(MC_DEV_TOOL_BUILD_TEST)
    enable_testing()
    function(_mcdk_runtime_test name)
        add_executable(runtime_${name}_test tests/${name}_test.cpp ${ARGN})
        _mcdk_runtime_options(runtime_${name}_test)
        add_test(NAME runtime-${name} COMMAND runtime_${name}_test)
    endfunction()

    _mcdk_runtime_test(android ${_java})
    target_link_libraries(runtime_android_test PRIVATE ${_frameworks})
    _mcdk_runtime_test(arrange src/platform/arrange.cpp)
    _mcdk_runtime_test(bionic ${_bionic})
    _mcdk_runtime_test(control ${_input} ${_control})
    _mcdk_runtime_test(engine ${_loader} src/game/engine_search.cpp) # 给出游戏的库所在的目录才真的检查
    _mcdk_runtime_test(jni src/jni/environment.cpp src/jni/object.cpp)
    _mcdk_runtime_test(loader ${_loader})
    _mcdk_runtime_test(profiler ${_loader} src/game/profiler.cpp)
    # 要登录着的桌面，会开一个后台窗口。
    _mcdk_runtime_test(platform ${_input} ${_platform})
    target_link_libraries(runtime_platform_test PRIVATE ${_frameworks})
    set_target_properties(runtime_platform_test PROPERTIES BUILD_RPATH "${angle_SOURCE_DIR}")
    _mcdk_runtime_test(text_field src/platform/text_field.cpp)
endif()
