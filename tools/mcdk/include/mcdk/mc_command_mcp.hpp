#pragma once

#include <mcdk/mc_game_request.hpp>

namespace mcdk::mc_command_mcp {

    inline constexpr std::string_view ToolName = "mc_command";

    // 不抛异常：任何失败都返回结构化的工具结果。request 为空时只有 /help 可用。
    [[nodiscard]] nlohmann::json
    handleRequest(const mc_game::Requester& request, const nlohmann::json& arguments) noexcept;

} // namespace mcdk::mc_command_mcp
