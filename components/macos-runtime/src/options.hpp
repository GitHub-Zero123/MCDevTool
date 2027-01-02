#pragma once

#include <filesystem>
#include <optional>
#include <string>
#include <vector>

namespace runtime {
    // 命令行，main 解析一次，之后只读。
    struct Options {
        std::filesystem::path    gameDirectory;      // --game-dir：以版本号命名，里面是 assets/ 和 lib/arm64-v8a/
        std::filesystem::path    dataDirectory;      // --data-dir：存档、设置、包；引擎眼里的“内部存储”
        std::filesystem::path    cacheDirectory;     // --cache-dir
        std::vector<std::string> commands;           // --command，按给出的顺序执行，见 control/commands.hpp
        bool                     lan        = false; // --lan：告诉引擎有网络，联机要用
        bool                     background = false; // --background：窗口不抢前台，待在其他窗口之下
        int                      width      = 1440;  // 画面的初始大小，单位是像素
        int                      height     = 960;
        std::optional<int>       x, y;          // --x、--y：窗口外框的左上角，也是像素；不写时避开别的游戏窗口
        std::string              name;          // --name：写在标题最前面
        int                      frameRate = 0; // --frame-rate：每秒最多几帧；不写时由窗口的情况决定，见 window.mm
    };

    // 参数不对时向 stderr 说明并退出。
    void                         parseOptions(int argc, char** argv);
    [[nodiscard]] const Options& options();
} // namespace runtime
