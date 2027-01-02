#pragma once

#include <vector>

#include <mcp_tool.h>

namespace mcdk::mcp_tool_definitions {

    [[nodiscard]] mcp::tool              buildReadLogsTool();
    [[nodiscard]] mcp::tool              buildGetLatestLogsTool();
    [[nodiscard]] mcp::tool              buildGetLogRangeTool();
    [[nodiscard]] mcp::tool              buildGetLatestErrorLogsTool();
    [[nodiscard]] mcp::tool              buildExecuteCodeTool();
    [[nodiscard]] mcp::tool              buildReloadGameTool();
    [[nodiscard]] mcp::tool              buildReloadScriptsTool();
    [[nodiscard]] mcp::tool              buildCaptureGameWindowTool();
    [[nodiscard]] mcp::tool              buildMcInputTool();
    [[nodiscard]] mcp::tool              buildJsonUiDebuggerTool();
    [[nodiscard]] mcp::tool              buildMcProfilerTool();
    [[nodiscard]] mcp::tool              buildMcCommandTool();
    [[nodiscard]] mcp::tool              buildMcWorldTool();
    [[nodiscard]] std::vector<mcp::tool> buildAllTools();

} // namespace mcdk::mcp_tool_definitions
