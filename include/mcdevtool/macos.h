#pragma once

// macOS 平台层的公共部分：mcdk 的数据目录、旁边的运行时、导入过的游戏。
#ifdef __APPLE__
#include <cstdint>
#include <filesystem>
#include <vector>

namespace MCDevTool::MacOS {
    // $MCDK_HOME，缺省 ~/Library/Application Support/mcdk。
    std::filesystem::path homeDirectory();

    // 正在运行的程序，链接已解开。
    std::filesystem::path executablePath();

    // mcdk 旁边的 McdkRuntime.app，启动游戏的程序，见 components/macos-runtime。
    std::filesystem::path runtimeApp();

    // 导入的游戏在 <home>/games/<版本>/，内容是 APK 里的清单、assets 和 arm64 库。
    // mcdk 用其中的 libminecraftpe.so 代表“游戏可执行文件”。
    std::filesystem::path              gamesDirectory();
    std::filesystem::path              gameLibrary(const std::filesystem::path& directory);
    std::filesystem::path              gameDirectory(const std::filesystem::path& library);
    std::vector<std::filesystem::path> gameLibraries(); // 新版本在前

    // 最前面的普通窗口属于哪个进程，没有时为 0。
    std::int32_t foregroundProcess();
} // namespace MCDevTool::MacOS
#endif
