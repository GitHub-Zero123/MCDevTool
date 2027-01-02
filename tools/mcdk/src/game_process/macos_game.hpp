#pragma once

#ifdef __APPLE__
#include <chrono>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <optional>
#include <string>
#include <vector>

#include <mcdevtool/addon.h>

#include <mcdk/settings.hpp>

namespace mcdk::detail {

    class Multiplayer;

    struct MacLaunchRequest {
        std::filesystem::path                          library; // libminecraftpe.so，在 mcdk 里代表“游戏可执行文件”
        std::vector<std::string>                       environment;
        const std::vector<MCDevTool::Addon::PackInfo>* packs       = nullptr;
        const Multiplayer*                             multiplayer = nullptr; // 访客不开自己的存档，加入主机的
        bool                                           debugger    = false;   // 打开 Python 断点调试
    };

    // 运行中的游戏进程。游戏由 mcdk 旁边的运行时启动，只能访问本机网络。
    // mcdk 退出（包括被强杀）时游戏会收到 SIGTERM，先存档再退出。
    class MacGame {
    public:
        MacGame(const MacLaunchRequest& request, const UserConfig& config);
        ~MacGame();

        MacGame(const MacGame&)            = delete;
        MacGame& operator=(const MacGame&) = delete;

        [[nodiscard]] std::uint32_t pid() const noexcept { return static_cast<std::uint32_t>(mPid); }
        [[nodiscard]] int           standardOutput() const noexcept { return mOutput; }
        [[nodiscard]] int           standardError() const noexcept { return mError; }

        // 阻塞到游戏退出。期间收到 Ctrl+C、终端关闭或 SIGTERM 时，让游戏存档退出。
        // 返回退出码；被信号结束时是 128 + 信号编号。
        // beforeStop 在让游戏退出之前调用一次。
        [[nodiscard]] std::uint32_t wait(const std::function<void()>& beforeStop);

    private:
        void startWatchdog();

        int mPid      = -1;
        int mOutput   = -1;
        int mError    = -1;
        int mWatchdog = -1; // 看护进程的管道，写端关闭即表示 mcdk 不在了
        int mEvents   = -1; // 停止信号和游戏退出的 kqueue
    };

    // 让启动器在游戏线程上反复调用 WorldReload.advance，直到存档重新打开。游戏发来 reopen_world 事件时调用。
    void scheduleWorldReopen(int gamePid);

    // 访客被主机断开、停在错误提示上时调用：退回菜单，等主机可以加入时再进去。会等游戏回答。
    void rejoinHost(int gamePid);

    // 占住当前的数据目录，已被别的游戏占用时返回 false。锁由随后启动的游戏继承，一直占到游戏退出，
    // 所以从清理包目录到游戏打开存档，别的 mcdk 都插不进来。
    [[nodiscard]] bool claimDataDirectory();

    // 同样占住要打开的存档。几个游戏可能共用存档目录，同一个存档只能开一次，正开着时换成名字带会话名的另一个。
    void claimWorld(UserConfig& config, const std::string& session);

    // `mcdk __watchdog <pid>`：标准输入读到 EOF 时结束游戏。
    int runWatchdog(int gamePid);

} // namespace mcdk::detail
#endif
