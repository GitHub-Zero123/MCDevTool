#pragma once

#include <filesystem>
#include <string>
#include <vector>

#include <mcdevtool/addon.h>
#include <mcdevtool/env.h>

#include <mcdk/mod_dir_config.hpp>

namespace mcdk {
    // 把调试模组里只给安卓引擎用的脚本（mods/…/Android*.py）写到 path，由 macOS 的启动流程在引擎里执行。
    void writeEngineScript(const std::string& name, const std::filesystem::path& path);

    [[nodiscard]] MCDevTool::Addon::PackInfo registerDebugMod(const MCDevTool::RuntimePackRoots& roots);

    void linkUserConfigModDirs(
        std::vector<UserModDirConfig>&           configs,
        std::vector<MCDevTool::Addon::PackInfo>& linkedPacks,
        const MCDevTool::RuntimePackRoots&       roots,
        bool                                     updateConfigPaths = false
    );

} // namespace mcdk
