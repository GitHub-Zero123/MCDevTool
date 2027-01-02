#pragma once

// 运行中的游戏的控制通道：启动器在私有目录里开的 Unix socket，每行一条 JSON。
// 截图、键鼠、窗口和界面重载都走这里：不需要屏幕录制或辅助功能授权，也不碰用户的鼠标和前台窗口。
#ifdef __APPLE__
#include <chrono>
#include <cstdint>
#include <expected>
#include <filesystem>
#include <string>
#include <string_view>

#include <nlohmann/json.hpp>

namespace MCDevTool::MacOS {
    struct ControlError {
        enum class Kind : std::uint8_t {
            NotConnected, // 找不到这个游戏的控制通道，或连接断了：还没启动好，或已经退出
            Timeout,      // 启动器在时限内没有回答
            Rejected,     // 启动器拒绝了请求，原因见 code 和 message
        };

        Kind        kind = Kind::NotConnected;
        std::string code; // 启动器给出的错误码，只在 Rejected 时有
        std::string message;
    };

    // 一条连接，同一时刻只能由一个线程使用。以 hold=connection 按下的键在连接关闭时由启动器松开，
    // 所以 mcdk 无论怎么退出都不会把键留在游戏里。
    class LauncherControl {
    public:
        using Milliseconds = std::chrono::milliseconds;
        using Result       = std::expected<nlohmann::json, ControlError>;

        // 按 <数据目录>/python-control.json 连接。只认由 pid 这个进程写下的文件，
        // 上次崩溃留下的会被当作没有通道。
        [[nodiscard]] static std::expected<LauncherControl, ControlError> connect(int pid);

        ~LauncherControl();
        LauncherControl(LauncherControl&& other) noexcept;
        LauncherControl& operator=(LauncherControl&& other) noexcept;

        // 发出一个请求并等到回答。启动器以 state=failed 作答时算 Rejected。
        [[nodiscard]] Result call(std::string_view method, const nlohmann::json& params, Milliseconds timeout);

        // 在游戏客户端的 Python 里调用 module.function(*arguments)，返回它的返回值。
        [[nodiscard]] Result callPython(
            std::string_view      module,
            std::string_view      function,
            const nlohmann::json& arguments,
            Milliseconds          timeout
        );

        // 启动器放截图文件的目录。
        [[nodiscard]] const std::filesystem::path& directory() const noexcept { return mDirectory; }

    private:
        LauncherControl(int socket, std::filesystem::path directory) noexcept;

        int                   mSocket = -1;
        std::filesystem::path mDirectory;
        std::string           mReceived; // 还没有凑成一行的数据
        std::uint64_t         mLastId = 0;
    };

    // 32 位随机十六进制数，用作请求编号。
    [[nodiscard]] std::string randomRequestId();
} // namespace MCDevTool::MacOS
#endif
