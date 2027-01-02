#pragma once

// 两个客户端联机用的信令中转，代替网易的在线大厅服务。
// 只在本机转发双方的连接信息，游戏数据由两个客户端直接互传，不经过这里。
#ifdef __APPLE__
#include <array>
#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <thread>
#include <vector>

#include <nlohmann/json_fwd.hpp>

namespace mcdk::detail {

    class SignalRelay {
    public:
        // 引擎把自己的网络编号写在连接地址里，主机和访客靠地址里的 seed 段区分。
        static constexpr auto HostSeed  = "host";
        static constexpr auto GuestSeed = "guest";

        // 在 127.0.0.1 的空闲端口上开始服务。describe 给出 GET /host 的回答里除 id 以外的内容，
        // 返回空对象表示存档还没打开；在中转线程上调用。
        explicit SignalRelay(std::function<nlohmann::json()> describe);
        ~SignalRelay();
        SignalRelay(const SignalRelay&)            = delete;
        SignalRelay& operator=(const SignalRelay&) = delete;

        [[nodiscard]] std::uint16_t port() const { return mPort; }

    private:
        struct Client;

        void serve();
        // 返回 false 表示连接该关闭了。
        bool        receive(Client& client);
        bool        handshake(Client& client);
        bool        readFrames(Client& client);
        void        deliver(Client& sender, const std::string& text);
        std::string hostAnswer() const;

        int                                  mListener = -1;
        std::uint16_t                        mPort     = 0;
        std::array<int, 2>                   mWake{-1, -1};
        std::vector<std::unique_ptr<Client>> mClients;
        std::function<nlohmann::json()>      mDescribe;
        std::thread                          mThread;
    };

    struct RelayHost {
        std::string player;
        std::string world;
    };

    enum class RelayAnswer {
        Ready,
        NotReady,    // 主机还没打开存档
        Unreachable, // 中转不在了，或者端口上是别的程序
    };

    // 问中转：主机是谁。只有 Ready 时才写 host。
    [[nodiscard]] RelayAnswer queryRelayHost(std::uint16_t port, RelayHost& host);

} // namespace mcdk::detail
#endif
