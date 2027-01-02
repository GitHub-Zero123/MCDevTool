#pragma once

#include <cstdint>
#include <filesystem>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include <nlohmann/json_fwd.hpp>

// mcdk run 的会话记录。由运行中的 mcdk 写入，其他 mcdk 命令读取，格式见 docs/cli.md。
namespace mcdk {

    // mcdk stop 用这个退出码结束游戏，以区别于崩溃。
    inline constexpr std::uint32_t SessionStopExitCode = 0x4D43444B;

    inline constexpr std::string_view SessionStateStarted = "process_started";
    inline constexpr std::string_view SessionStateReady  = "game_ready";
    inline constexpr std::string_view SessionStateExited = "exited";
    // 记录未写完 exited，mcdk 进程却已不在。
    inline constexpr std::string_view SessionStateLost = "lost";

    struct SessionRecord {
        std::string                  name;
        std::string                  state;
        std::uint32_t                mcdkPid       = 0;
        std::uint64_t                mcdkStartTime = 0;
        std::uint32_t                gamePid       = 0;
        std::string                  worldFolderName;
        std::string                  mcpHost;
        int                          mcpPort = 0;
        std::string                  lane; // Lane 级别，空表示没有隔离
        std::string                  laneRoot;
        std::string                  configFingerprint; // run --reuse 据此判断能否复用
        std::string                  launch;            // 启动参数 JSON，复用被拒时用来说明差异
        std::uint32_t                readyCount = 0;    // 进入存档的次数，重载存档后加一
        std::optional<std::uint32_t> exitCode;
    };

    [[nodiscard]] bool isValidSessionName(std::string_view name) noexcept;

    [[nodiscard]] std::filesystem::path sessionsDirectory(const std::filesystem::path& projectRoot);
    [[nodiscard]] std::filesystem::path
    sessionRecordPath(const std::filesystem::path& projectRoot, std::string_view name);

    // 原子替换，读取方不会看到写了一半的文件。
    void writeSessionRecord(const std::filesystem::path& path, const SessionRecord& record);
    [[nodiscard]] std::optional<SessionRecord> readSessionRecord(const std::filesystem::path& path);
    [[nodiscard]] std::vector<SessionRecord>   listSessionRecords(const std::filesystem::path& projectRoot);

    [[nodiscard]] nlohmann::ordered_json sessionRecordToJson(const SessionRecord& record);

    // 给本进程取一个没有被运行中的会话占着的名字：base、base-2、base-3……，写下记录占住它。
    // 游戏启动后记录由 SessionRecordWriter 接着写。
    [[nodiscard]] std::string
    reserveSessionName(const std::filesystem::path& projectRoot, std::string_view base, std::string launch);

    // 按 pid 和启动时间判断，pid 被复用时不会误判。
    [[nodiscard]] bool          isSessionAlive(const SessionRecord& record);
    // 进程已不在时返回 SessionStateLost，其余返回记录里的状态。
    [[nodiscard]] std::string   effectiveSessionState(const SessionRecord& record);
    [[nodiscard]] std::uint64_t currentProcessStartTime();
    // 从编辑器启动的游戏，人可能正在玩。
    [[nodiscard]] bool startedByEditor(const SessionRecord& record);

    // mcdk stop 在 macOS 上请游戏自己存档退出，退出码是 0；留个记号让运行中的 mcdk 知道这是主动停止。
    void               requestSessionStop(const std::filesystem::path& projectRoot, std::string_view name);
    [[nodiscard]] bool takeSessionStopRequest(const std::filesystem::path& projectRoot, std::string_view name);

    // 向系统要一个当前空闲的本地端口。
    [[nodiscard]] int allocateLocalPort(const std::string& host);
    // 从本机连接一个监听地址时用的地址：0.0.0.0 只能用来监听，Windows 不让连接。
    [[nodiscard]] std::string localConnectAddress(const std::string& listenAddress);
    // 端口在 IPv4、IPv6 上都没人监听，本机地址和全部地址都算。监听 localhost 时只会占到其中一个，都要看。
    [[nodiscard]] bool isLocalPortFree(int port);

    // 运行中的 mcdk 用它维护自己的记录，可跨线程调用。未 start 之前的更新不落盘。
    class SessionRecordWriter {
    public:
        SessionRecordWriter(std::filesystem::path path, SessionRecord record);

        void start(std::uint32_t gamePid, std::string_view state);
        void setState(std::string_view state);
        void clearMcpPort(); // 没能监听，端口上是别人的服务
        void finish(std::uint32_t exitCode);

    private:
        void flush();

        std::mutex            mMutex;
        std::filesystem::path mPath;
        SessionRecord         mRecord;
        bool                  mStarted = false;
    };

} // namespace mcdk
