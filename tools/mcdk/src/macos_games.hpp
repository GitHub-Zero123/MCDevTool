#pragma once

#ifdef __APPLE__
#include <filesystem>

namespace mcdk {

    // 从网易「手机版测试工具」的 APK 导入游戏，返回它的库文件。已经导入过的版本直接返回。
    // 过程说明写到 stderr，失败抛异常。
    std::filesystem::path importGame(const std::filesystem::path& apk);

    // 请用户把 APK 拖进终端，然后导入。
    std::filesystem::path askForGame();

} // namespace mcdk
#endif
