#pragma once

#include <cstdint>
#include <filesystem>
#include <string_view>
#include <vector>

#include <mcdevtool/addon.h>

#include <mcdk/mod_dir_config.hpp>
#include <mcdk/settings.hpp>

namespace mcdk {

    struct GameRunResult {
        bool          started  = false; // false 表示被插件否决，游戏进程没有创建
        std::uint32_t exitCode = 0;
    };

#ifdef __APPLE__
    // 占住数据目录，正被另一个游戏使用时抛异常。要赶在清理包目录之前，否则会清掉正在运行的那个游戏的包。
    void requireFreeDataDirectory();
#endif

    // 阻塞到游戏退出。
    GameRunResult launchGameExe(
        const std::filesystem::path&                   executablePath,
        std::string_view                               runtimeConfigPath,
        const UserConfig&                              userConfig,
        const std::vector<UserModDirConfig>*           modDirectories,
        const std::vector<MCDevTool::Addon::PackInfo>* linkedPacks
    );

} // namespace mcdk
