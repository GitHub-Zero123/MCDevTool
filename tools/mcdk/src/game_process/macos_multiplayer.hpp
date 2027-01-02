#pragma once

// 同一台 Mac 上两个客户端联机：谁是主机，谁是访客，怎么找到对方。
#ifdef __APPLE__
#include <cstdint>
#include <filesystem>
#include <functional>
#include <memory>
#include <optional>

#include <mcdk/lane.hpp>
#include <mcdk/session_file.hpp>
#include <mcdk/settings.hpp>

#include "macos_relay.hpp"

namespace mcdk::detail {

    // 一次启动在联机里的角色，和游戏一起存在。主机持有中转；访客在构造时等主机打开存档。
    class Multiplayer {
    public:
        // opened 返回主机的存档是第几次打开的，没有打开时是 0。在中转线程上调用。
        Multiplayer(const UserConfig& config, std::function<int()> opened);
        ~Multiplayer();
        Multiplayer(const Multiplayer&)            = delete;
        Multiplayer& operator=(const Multiplayer&) = delete;

        [[nodiscard]] std::uint16_t                   relayPort() const { return mRelayPort; } // 0 表示单机
        [[nodiscard]] const std::optional<RelayHost>& host() const { return mHost; }           // 有值表示自己是访客

    private:
        std::uint16_t                mRelayPort = 0;
        std::unique_ptr<SignalRelay> mRelay;
        std::filesystem::path        mPortFile;
        std::optional<RelayHost>     mHost;
    };

    // appData 目录里正在运行的主机的中转端口，没有时为 0。
    [[nodiscard]] std::uint16_t hostRelayPort(const std::filesystem::path& appData);
    // 一个会话的中转端口，它还没启动完或者自己就是访客时为 0。
    [[nodiscard]] std::uint16_t hostRelayPort(const SessionRecord& record);

    // 不带 --session 启动时，照顾到同时开着的别的游戏：插件要求联机（子进程模式）就加入这个工程正开着的那个；
    // 默认数据目录被占用时给自己一个 Lane，存档仍是平时那些。laneEntry 要留到游戏退出。
    void prepareBesideOthers(UserConfig& config, std::optional<lane::EntrySlot>& laneEntry);

} // namespace mcdk::detail
#endif
