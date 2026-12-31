#pragma once

#ifdef __APPLE__
#include <filesystem>
#include <string_view>

namespace mcdk {

    // .mcdev.json 两个系统共用，里面常有 D:\… 这样的路径。
    [[nodiscard]] bool isWindowsPath(std::string_view text) noexcept;

    // Windows 路径换成这台 Mac 上的对应位置：在工程的上级目录里找末尾相同的，
    // 如 D:\work\AddOn\共用模组 → ../共用模组。找不到时原样返回，由调用方报告。分隔符一律换成 /。
    [[nodiscard]] std::filesystem::path localizePath(std::string_view text);

} // namespace mcdk
#endif
