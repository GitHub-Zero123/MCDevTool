#pragma once

#include <filesystem>
#include <functional>
#include <map>
#include <string>

#include <nlohmann/json.hpp>

#include "loop.hpp"

namespace runtime {
    using Json = nlohmann::json;

    // 回答一条请求。任何线程都能调用，对方已经断开时什么也不发生。
    using Reply = std::function<void(Json)>;

    // 业务上的失败，放在回答的 result 里。
    Json failure(std::string_view code, std::string_view message);

    // 控制通道的 socket，每行一个 JSON 对象。socket 在 /tmp 下一个新建的私有目录里，路径写在
    // 数据目录的 python-control.json；能连上的人可以在游戏里执行代码，所以两者都只有本人能读。
    class Server {
    public:
        // 都在循环线程上调用；client 是连接的编号，不会重复。
        struct Handler {
            // 不认识 method 时返回 false。
            std::function<bool(int client, const std::string& method, const Json& params, const Reply& reply)> request;
            std::function<void(int client)> disconnected;
        };

        Server(Loop& loop, const std::filesystem::path& dataDirectory);
        void start(Handler handler);
        // 循环线程：断开所有连接，删掉目录和 python-control.json。
        void close();

        [[nodiscard]] const std::filesystem::path& directory() const { return mDirectory; }

    private:
        struct Client {
            int         socket = -1;
            std::string input;
            std::string output;
        };

        void accept();
        void serve(int id, short events);
        void handle(int id, const std::string& line);
        void send(int id, const Json& answer);
        void drop(int id);

        Loop&                 mLoop;
        Handler               mHandler;
        std::filesystem::path mDirectory;
        std::filesystem::path mMetadata; // python-control.json
        int                   mListener   = -1;
        int                   mLastClient = 0;
        std::map<int, Client> mClients;
    };
} // namespace runtime
