#pragma once

// mc_command 与 mc_world 共用：向游戏内调试模组发请求、严格校验参数、拼结果信封。

#include <cstdint>
#include <expected>
#include <functional>
#include <initializer_list>
#include <memory>
#include <string>
#include <string_view>

#include <nlohmann/json.hpp>

namespace MCDevTool::Debug {
    class DebugIPCServer;
}

namespace mcdk::mc_game {

    inline constexpr int DefaultTimeoutMs = 10000;

    struct Failure {
        std::string code;
        std::string message;
        bool        retryable = false;
    };

    template <typename T>
    using Outcome = std::expected<T, Failure>;

    // 返回游戏内处理函数的 result。
    using Requester =
        std::function<Outcome<nlohmann::json>(std::string_view method, nlohmann::json params, std::uint32_t waitMs)>;

    [[nodiscard]] Requester makeIpcRequester(std::shared_ptr<MCDevTool::Debug::DebugIPCServer> ipcServer);

    [[nodiscard]] std::unexpected<Failure> invalid(std::string message);

    // value 必须是对象，且只含列出的字段。
    [[nodiscard]] Outcome<void>
    onlyFields(const nlohmann::json& value, std::initializer_list<std::string_view> allowed, std::string_view where);

    [[nodiscard]] Outcome<int> readTimeoutMs(const nlohmann::json& args);

    struct Request {
        std::string    op;
        nlohmann::json args;
    };

    // {op, args} 外层。
    [[nodiscard]] Outcome<Request> parseRequest(const nlohmann::json& arguments, std::string_view operations);

    [[nodiscard]] std::string opOf(const nlohmann::json& arguments);

    [[nodiscard]] nlohmann::json successResult(std::string_view op, nlohmann::json data, const std::string& summary);

    [[nodiscard]] nlohmann::json failureResult(std::string_view op, const Failure& failure);

} // namespace mcdk::mc_game
