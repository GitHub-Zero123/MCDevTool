#include <mcdk/mcp_server.hpp>

#include <algorithm>
#include <atomic>
#include <cctype>
#include <filesystem>
#include <fstream>
#include <string>
#include <vector>
#include <memory>
#include <cstdint>
#include <functional>
#include <stdexcept>
#include <mcdk/log_buffer.hpp>
#include <mcdk/log_query.hpp>
#include <mcdk/runtime/mcp_tool_registry.hpp>
#include <mcdk/mcp_tool_definitions.hpp>
#include <mcdk/mc_command_mcp.hpp>
#include <mcdk/mc_input_mcp.hpp>
#include <mcdk/mc_profiler_mcp.hpp>
#include <mcdk/mc_world_mcp.hpp>
#include <mcdk/jsonui_debugger.hpp>
#include <mcdk/jsonui_reload_support.hpp>
#include <nlohmann/json.hpp>
#include <mcp_server.h>
#include <base64.hpp>
#include <mcdevtool/style.h>

namespace mcdk {

    static bool writeTextFileUtf8(const std::filesystem::path& path, const std::string& text, std::string& error) {
        try {
            if (!path.is_absolute()) {
                error = "Output path must be absolute.";
                return false;
            }
            auto ext = path.extension().string();
            std::transform(ext.begin(), ext.end(), ext.begin(), [](unsigned char ch) {
                return static_cast<char>(std::tolower(ch));
            });
            if (ext != ".svg") {
                error = "Output path must end with .svg.";
                return false;
            }
            const auto parent = path.parent_path();
            if (!parent.empty()) {
                std::filesystem::create_directories(parent);
            }
            std::ofstream file(path, std::ios::binary | std::ios::trunc);
            if (!file) {
                error = "Failed to open output file.";
                return false;
            }
            file.write(text.data(), static_cast<std::streamsize>(text.size()));
            if (!file) {
                error = "Failed to write output file.";
                return false;
            }
            return true;
        } catch (const std::exception& exc) {
            error = exc.what();
            return false;
        } catch (...) {
            error = "Unknown file write error.";
            return false;
        }
    }

    // 专为MCBE设计的MCP服务器
    class MCPServer::Impl {
    public:
        using CodeExecuteHandler =
            std::function<nlohmann::json(const std::string& code, bool isClient, bool directReturn)>;
        using ProfilerHandler = std::function<nlohmann::json(const nlohmann::json& arguments)>;
        // 定义单次执行返回状态bool的Handler类型 无参数
        using SimpleHandler = std::function<bool()>;
        // 接收一个布尔参数的Handler类型（用于游戏/Addon重载）
        using BoolParamHandler = std::function<bool(bool param)>;
        using ToolResultHandler = MCPServer::ToolResultHandler;

    private:
        McpServerConfig              config;
        std::shared_ptr<LogBuffer>   logBuffer;          // 用于存储日志的缓冲区
        std::shared_ptr<LogBuffer>   errBuffer;          // 用于存储错误日志的缓冲区
        std::shared_ptr<mcp::server> server;             // MCP服务器实例
        CodeExecuteHandler           codeExecuteHandler; // 代码执行处理器
        ProfilerHandler              profilerHandler;
        BoolParamHandler             reloadGameHandler;  // 重载游戏/Addon处理器
        SimpleHandler                reloadUiHandler;    // 重载 UI definition 处理器
        ToolResultHandler            reloadScriptsHandler;
        MCDevTool::Input::TurnHandler turnHandler;
        mc_game::Requester            gameRequester;
        // The process id is published after server startup and read by HTTP worker threads.
        std::atomic<int>             mcPid = 0;

        // 工具先进注册表，start() 时才发布给 mcp::server。内置工具与插件工具共用这张表。
        std::shared_ptr<runtime::McpToolRegistry> toolRegistry =
            std::make_shared<runtime::McpToolRegistry>();
        bool builtinToolsRegistered = false;

        // 内置工具重名属于编码错误，必须当场暴露，而不是静默少掉一个工具。
        void bindBuiltinTool(mcp::tool descriptor, runtime::McpToolHandler handler) {
            auto name   = descriptor.name;
            auto result = toolRegistry->bind(std::move(descriptor), std::move(handler), "builtin");
            if (!result) {
                throw std::runtime_error(
                    "Failed to register builtin MCP tool '" + name
                    + "': " + std::string(runtime::describeMcpToolBindError(result.error()))
                );
            }
        }

    public:
        explicit Impl(const McpServerConfig& cfg) : config(cfg) {}
        explicit Impl(McpServerConfig&& cfg) : config(std::move(cfg)) {}

        [[nodiscard]] const std::shared_ptr<runtime::McpToolRegistry>& registry() const { return toolRegistry; }

        void setLogBuffer(std::shared_ptr<LogBuffer> buffer) { logBuffer = std::move(buffer); }
        void setErrBuffer(std::shared_ptr<LogBuffer> buffer) { errBuffer = std::move(buffer); }
        void setCodeExecuteHandler(CodeExecuteHandler handler) { codeExecuteHandler = std::move(handler); }
        void setProfilerHandler(ProfilerHandler handler) { profilerHandler = std::move(handler); }
        void setReloadGameHandler(BoolParamHandler handler) { reloadGameHandler = std::move(handler); }
        void setReloadUiHandler(SimpleHandler handler) { reloadUiHandler = std::move(handler); }
        void setReloadScriptsHandler(ToolResultHandler handler) { reloadScriptsHandler = std::move(handler); }
        void setTurnHandler(MCDevTool::Input::TurnHandler handler) { turnHandler = std::move(handler); }
        void setGameRequester(mc_game::Requester requester) { gameRequester = std::move(requester); }
        void setMinecraftProcessId(int pid) { mcPid.store(pid, std::memory_order_relaxed); }
        int  getMinecraftProcessId() const { return mcPid.load(std::memory_order_relaxed); }

        static nlohmann::json _logVectorToJson(const std::vector<std::string>& logVector) {
            nlohmann::json jsonArray = nlohmann::json::array();
            for (const auto& log : logVector) {
                jsonArray.push_back({{"type", "text"}, {"text", log}});
            }
            return jsonArray;
        }

        // 初始化日志相关的工具
        void initLogTool() {
            bindBuiltinTool(
                mcp_tool_definitions::buildReadLogsTool(),
                [this](const nlohmann::json& params, const std::string&) -> nlohmann::json {
                    if (!logBuffer || !errBuffer) {
                        return nlohmann::json{
                            {"isError", true},
                            {"content", nlohmann::json::array({{{"type", "text"}, {"text", "Log buffer not set"}}})}
                        };
                    }
                    return log_query::readLogs(*logBuffer, *errBuffer, params);
                }
            );

            mcp::tool logTool = mcp_tool_definitions::buildGetLatestLogsTool();

            bindBuiltinTool(
                logTool,
                [this](const nlohmann::json& params, const std::string& /* session_id */) -> nlohmann::json {
                    size_t      maxCount = params.value("max_count", 100);
                    std::string order    = params.value("order", "asc");
                    if (!logBuffer) {
                        return nlohmann::json{
                            {"isError", true},
                            {"content", nlohmann::json::array({{{"type", "text"}, {"text", "Log buffer not set"}}})}
                        };
                    }
                    if (order == "desc") {
                        return _logVectorToJson(logBuffer->getLatestReversed(maxCount));
                    }
                    return _logVectorToJson(logBuffer->getLatest(maxCount));
                }
            );

            mcp::tool rangeLogTool = mcp_tool_definitions::buildGetLogRangeTool();

            bindBuiltinTool(
                rangeLogTool,
                [this](const nlohmann::json& params, const std::string& /* session_id */) -> nlohmann::json {
                    size_t      startIndex = params.value("start_index", 0);
                    size_t      endIndex   = params.value("end_index", 100);
                    std::string order      = params.value("order", "asc");
                    if (!logBuffer) {
                        return nlohmann::json{
                            {"isError", true},
                            {"content", nlohmann::json::array({{{"type", "text"}, {"text", "Log buffer not set"}}})}
                        };
                    }
                    if (order == "desc") {
                        return _logVectorToJson(logBuffer->getRangeReversed(startIndex, endIndex));
                    }
                    return _logVectorToJson(logBuffer->getRange(startIndex, endIndex));
                }
            );

            // 错误日志查询工具
            // 与普通日志不同，错误日志仅包含stderr的输出，甚至不一定包含非py的错误信息，例如游戏JSON错误等，完整日志需要另外查询普通日志
            mcp::tool errLogTool = mcp_tool_definitions::buildGetLatestErrorLogsTool();

            bindBuiltinTool(
                errLogTool,
                [this](const nlohmann::json& params, const std::string& /* session_id */) -> nlohmann::json {
                    size_t      maxCount = params.value("max_count", 100);
                    std::string order    = params.value("order", "asc");
                    if (!errBuffer) {
                        return nlohmann::json{
                            {"isError", true},
                            {"content",
                             nlohmann::json::array({{{"type", "text"}, {"text", "Error log buffer not set"}}})}
                        };
                    }
                    if (order == "desc") {
                        return _logVectorToJson(errBuffer->getLatestReversed(maxCount));
                    }
                    return _logVectorToJson(errBuffer->getLatest(maxCount));
                }
            );
        }

        // 初始化代码执行相关的工具
        void initCodeExecutionTool() {
            mcp::tool codeExecTool = mcp_tool_definitions::buildExecuteCodeTool();

            bindBuiltinTool(
                codeExecTool,
                [this](const nlohmann::json& params, const std::string& session_id) -> nlohmann::json {
                    if (!codeExecuteHandler) {
                        return nlohmann::json{
                            {"isError", true},
                            {"content",
                             nlohmann::json::array({{{"type", "text"}, {"text", "Code execution handler not set"}}})}
                        };
                    }

                    std::string code         = params.value("code", "");
                    bool        isClient     = params.value("is_client", true);
                    bool        directReturn = params.value("direct_return", true);

                    return codeExecuteHandler(code, isClient, directReturn);
                }
            );
        }

        void initProfilerTool() {
            bindBuiltinTool(
                mcp_tool_definitions::buildMcProfilerTool(),
                [this](const nlohmann::json& params, const std::string& /* session_id */) -> nlohmann::json {
                    if (!profilerHandler) {
                        if (auto localResult = mc_profiler_mcp::tryBuildLocalResult(params)) {
                            return std::move(*localResult);
                        }
                        return mc_profiler_mcp::buildErrorResult(
                            params.value("op", ""),
                            "PROFILER_RUNTIME_UNAVAILABLE",
                            "The profiler runtime backend has not been attached to this MCDK instance.",
                            true
                        );
                    }

                    nlohmann::json result;
                    try {
                        result = profilerHandler(params);
                    } catch (const std::exception& error) {
                        return mc_profiler_mcp::buildErrorResult(
                            params.value("op", ""),
                            "PROFILER_ADAPTER_EXCEPTION",
                            error.what(),
                            false
                        );
                    } catch (...) {
                        return mc_profiler_mcp::buildErrorResult(
                            params.value("op", ""),
                            "PROFILER_ADAPTER_EXCEPTION",
                            "The profiler runtime adapter raised an unknown exception.",
                            false
                        );
                    }
                    if (!result.is_object() || !result.contains("structuredContent")) {
                        return mc_profiler_mcp::buildErrorResult(
                            params.value("op", ""),
                            "PROFILER_ADAPTER_INVALID_RESPONSE",
                            "The profiler runtime adapter returned no structuredContent envelope.",
                            false
                        );
                    }
                    std::string validationError;
                    if (!mc_profiler_mcp::validateProfilerEnvelope(result["structuredContent"], validationError)) {
                        return mc_profiler_mcp::buildErrorResult(
                            params.value("op", ""),
                            "PROFILER_ADAPTER_INVALID_RESPONSE",
                            validationError,
                            false
                        );
                    }
                    return result;
                }
            );
        }

        void initJsonUiDebuggerTool() {
            mcp::tool jsonUiTool = mcp_tool_definitions::buildJsonUiDebuggerTool();

            bindBuiltinTool(
                jsonUiTool,
                [this](const nlohmann::json& params, const std::string& /* session_id */) -> nlohmann::json {
                    const std::string cmd = params.value("cmd", "/help");
                    if (cmd.empty() || cmd.rfind("/help", 0) == 0) {
                        const auto help = jsonui_debugger::buildLocalHelpJson(cmd.empty() ? "/help" : cmd);
                        return nlohmann::json{
                            {"isError", false},
                            {"content", nlohmann::json::array({{{"type", "text"}, {"text", help.dump(2)}}})}
                        };
                    }

                    const std::string trimmedCmd = jsonui_debugger::trimCopy(cmd);
                    if (trimmedCmd == "/reload-ui"
                        || (jsonui_debugger::startsWith(trimmedCmd, "/reload-ui ")
                            && !jsonui_debugger::startsWith(trimmedCmd, "/reload-ui-"))) {
                        nlohmann::json preservePrepare = nullptr;
                        if (jsonui_debugger::commandHasFlag(trimmedCmd, "--preserve-mod-ui")) {
                            if (!codeExecuteHandler) {
                                const auto out = nlohmann::json{
                                    {"ok", false},
                                    {"cmd", "/reload-ui"},
                                    {"error",
                                     {{"code", "CODE_EXECUTION_UNAVAILABLE"},
                                      {"message",
                                       "Cannot prepare ModSDK UI preserve transaction without code execution."}}}
                                };
                                return nlohmann::json{
                                    {"isError", true},
                                    {"content", nlohmann::json::array({{{"type", "text"}, {"text", out.dump(2)}}})}
                                };
                            }

                            auto rawPrepare = codeExecuteHandler(
                                jsonui_reload_support::buildPreparePreserveModUiPythonCode(),
                                true,
                                true
                            );
                            if (rawPrepare.value("isError", false)) {
                                return rawPrepare;
                            }

                            std::string prepareText;
                            if (rawPrepare.contains("content") && rawPrepare["content"].is_array()
                                && !rawPrepare["content"].empty()) {
                                const auto& first = rawPrepare["content"][0];
                                if (first.is_object()) {
                                    prepareText = first.value("text", "");
                                }
                            }
                            if (prepareText.empty()) {
                                prepareText = rawPrepare.dump();
                            }
                            preservePrepare = jsonui_debugger::parseFirstJsonFromDirtyText(prepareText);
                            if (!preservePrepare.is_object() || !preservePrepare.value("ok", false)) {
                                const auto out = nlohmann::json{
                                    {"ok", false},
                                    {"cmd", "/reload-ui"},
                                    {"error",
                                     {{"code", "PRESERVE_MOD_UI_PREPARE_FAILED"},
                                      {"message",
                                       "Failed to prepare ModSDK UI preserve transaction; Ctrl+R was not triggered."},
                                      {"prepare", preservePrepare}}}
                                };
                                return nlohmann::json{
                                    {"isError", true},
                                    {"content", nlohmann::json::array({{{"type", "text"}, {"text", out.dump(2)}}})}
                                };
                            }
                        }

                        if (reloadUiHandler && reloadUiHandler()) {
                            const auto out = nlohmann::json{
                                {"ok", true},
                                {"cmd", "/reload-ui"},
                                {"data",
                                 {{"trigger", "Ctrl+R"},
                                  {"preserve_mod_ui", !preservePrepare.is_null()},
                                  {"preserve_prepare", preservePrepare},
                                  {"message",
                                   preservePrepare.is_null()
                                       ? "Native JSON UI definition reload was triggered from the host process."
                                       : "Native JSON UI definition reload was triggered after freezing a temporary "
                                         "ModSDK user UI snapshot; the snapshot will be restored after the engine "
                                         "reload event."},
                                  {"warning",
                                   preservePrepare.is_null()
                                       ? "The engine may reset pushed screens or mod HUD UI; ModSDK ScreenNode state "
                                         "may need a follow-up recovery pass."
                                       : "During reload, ModSDK UI is temporarily cleared and restored from a "
                                         "Python-side snapshot. UiInitFinished is not broadcast."}}}
                            };
                            return nlohmann::json{
                                {"isError", false},
                                {"content", nlohmann::json::array({{{"type", "text"}, {"text", out.dump(2)}}})}
                            };
                        }
                        nlohmann::json rollbackRestore = nullptr;
                        if (!preservePrepare.is_null() && codeExecuteHandler) {
                            auto rawRollback = codeExecuteHandler(
                                jsonui_reload_support::buildRestorePreservedModUiPythonCode(),
                                true,
                                true
                            );
                            std::string rollbackText;
                            if (rawRollback.contains("content") && rawRollback["content"].is_array()
                                && !rawRollback["content"].empty()) {
                                const auto& first = rawRollback["content"][0];
                                if (first.is_object()) {
                                    rollbackText = first.value("text", "");
                                }
                            }
                            if (rollbackText.empty()) {
                                rollbackText = rawRollback.dump();
                            }
                            rollbackRestore = jsonui_debugger::parseFirstJsonFromDirtyText(rollbackText);
                        }
                        const auto out = nlohmann::json{
                            {"ok", false},
                            {"cmd", "/reload-ui"},
                            {"error",
                             {{"code", "RELOAD_UI_FAILED"},
                              {"message",
                               "Failed to trigger Ctrl+R. The game window may not exist, may be minimized, or may "
                               "not accept background key messages."},
                              {"preserve_prepare", preservePrepare},
                              {"rollback_restore", rollbackRestore}}}
                        };
                        return nlohmann::json{
                            {"isError", true},
                            {"content", nlohmann::json::array({{{"type", "text"}, {"text", out.dump(2)}}})}
                        };
                    }

                    if (!codeExecuteHandler) {
                        return nlohmann::json{
                            {"isError", true},
                            {"content",
                             nlohmann::json::array({{{"type", "text"}, {"text", "Code execution handler not set"}}})}
                        };
                    }

                    const std::string code = jsonui_debugger::buildPythonCode(cmd);
                    auto              raw  = codeExecuteHandler(code, true, true);

                    if (raw.value("isError", false)) {
                        return raw;
                    }

                    std::string text;
                    if (raw.contains("content") && raw["content"].is_array() && !raw["content"].empty()) {
                        const auto& first = raw["content"][0];
                        if (first.is_object()) {
                            text = first.value("text", "");
                        }
                    }
                    if (text.empty()) {
                        text = raw.dump();
                    }

                    auto parsed = jsonui_debugger::parseFirstJsonFromDirtyText(text);
                    jsonui_debugger::attachHtmlPseudoIfRequested(cmd, parsed);
                    jsonui_debugger::attachSvgDiagramIfRequested(cmd, parsed);
                    const bool isError = !parsed.is_object() || !parsed.value("ok", false);

                    const bool unsafeSvgImageRequested = jsonui_debugger::commandHasFlag(cmd, "--unsafe-svg-image");
                    const auto outSvgPath              = jsonui_debugger::commandOptionValue(cmd, "out");
                    const bool wantsImageFallback      = jsonui_debugger::commandHasFlag(cmd, "--image")
                                                 || unsafeSvgImageRequested || outSvgPath.has_value();

                    if (!isError && wantsImageFallback && parsed.contains("data") && parsed["data"].is_object()
                        && parsed["data"].contains("svg") && parsed["data"]["svg"].is_string()) {
                        const auto     svg            = parsed["data"]["svg"].get<std::string>();
                        nlohmann::json textOnly       = parsed;
                        bool           svgWriteFailed = false;
                        if (textOnly.contains("data") && textOnly["data"].is_object()) {
                            if (outSvgPath.has_value()) {
                                std::string writeError;
                                if (writeTextFileUtf8(std::filesystem::u8path(*outSvgPath), svg, writeError)) {
                                    textOnly["data"]["svg_written"] = true;
                                    textOnly["data"]["svg_path"]    = *outSvgPath;
                                } else {
                                    textOnly["ok"] = false;
                                    textOnly["data"]["error"] =
                                        {{"code", "SVG_WRITE_FAILED"}, {"message", writeError}, {"path", *outSvgPath}};
                                    svgWriteFailed = true;
                                }
                            }
                            textOnly["data"].erase("svg");
                            if (unsafeSvgImageRequested) {
                                textOnly["data"]["unsafe_svg_image_disabled"] = true;
                                textOnly["data"]["image_note"] =
                                    "--unsafe-svg-image was requested, but direct MCP image/svg+xml content is "
                                    "disabled "
                                    "by this server to avoid breaking subsequent AI turns in clients that mix tool "
                                    "images "
                                    "into later model context. Use --out=<absolute.svg> for user visual inspection.";
                            } else if (outSvgPath.has_value()) {
                                textOnly["data"]["image_note"] = "The SVG was written to disk and omitted from the "
                                                                 "tool text payload to avoid mixing "
                                                                 "large SVG/image data into later model context.";
                            } else {
                                textOnly["data"]["image_note"] =
                                    "--image requested compact text fallback only. Direct MCP image/svg+xml content is "
                                    "disabled by default because some clients mix tool images into later model context "
                                    "and break subsequent AI turns. Use --out=<absolute.svg> for user visual "
                                    "inspection.";
                            }
                        }

                        return nlohmann::json{
                            {"isError", !textOnly.value("ok", true)},
                            {"content", nlohmann::json::array({{{"type", "text"}, {"text", textOnly.dump(2)}}})}
                        };
                    }

                    return nlohmann::json{
                        {"isError", isError},
                        {"content", nlohmann::json::array({{{"type", "text"}, {"text", parsed.dump(2)}}})}
                    };
                }
            );
        }

        // 初始化游戏相关工具
        void initGameTools() {
            // 提供重新加载游戏的工具
            mcp::tool reloadGameTool = mcp_tool_definitions::buildReloadGameTool();
            bindBuiltinTool(
                reloadGameTool,
                [this](const nlohmann::json& params, const std::string& /* session_id */) -> nlohmann::json {
                    const bool reloadAddons = params.value("reload_addons", false);
                    if (reloadGameHandler) {
                        if (reloadGameHandler(reloadAddons)) {
                            const char* message =
                                reloadAddons ? "Addon and game reload triggered" : "Game reload triggered";
                            return nlohmann::json{
                                {"isError", false},
                                {"content", nlohmann::json::array({{{"type", "text"}, {"text", message}}})}
                            };
                        } else {
                            // 也许玩家不在游戏中，无法执行重载
                            const char* message = reloadAddons
                                                    ? "Addon and game reload failed. Player may not be in the game."
                                                    : "Game reload failed. Player may not be in the game.";
                            return nlohmann::json{
                                {"isError", true},
                                {"content", nlohmann::json::array({{{"type", "text"}, {"text", message}}})}
                            };
                        }
                    } else {
                        return nlohmann::json{
                            {"isError", true},
                            {"content", nlohmann::json::array({{{"type", "text"}, {"text", "Reload handler not set"}}})}
                        };
                    }
                }
            );
        }

        // 同步重载已修改的 Python 模块，不依赖窗口焦点
        void initReloadScriptsTool() {
            bindBuiltinTool(
                mcp_tool_definitions::buildReloadScriptsTool(),
                [this](const nlohmann::json&, const std::string&) -> nlohmann::json {
                    if (reloadScriptsHandler) {
                        return reloadScriptsHandler();
                    }
                    return nlohmann::json{
                        {"isError", true},
                        {"content", nlohmann::json::array({{{"type", "text"}, {"text", "Reload handler not set"}}})}
                    };
                }
            );
        }

        // 初始化游戏窗口工具（如获取画面，模拟点击）
        void initGameWindowTools() {
            // 截图工具：捕获游戏窗口画面，返回 480p JPEG base64 图片
            mcp::tool captureTool = mcp_tool_definitions::buildCaptureGameWindowTool();

            bindBuiltinTool(
                captureTool,
                [this](const nlohmann::json& params, const std::string& /* session_id */) -> nlohmann::json {
                    const int pid = mcPid.load(std::memory_order_relaxed);
                    if (pid <= 0) {
                        return nlohmann::json{
                            {"isError", true},
                            {"content",
                             nlohmann::json::array(
                                 {{{"type", "text"},
                                   {"text", "Game process ID not set. The game window does not exist."}}}
                             )}
                        };
                    }

                    MCDevTool::Style::CaptureOptions options;
                    if (const auto found = params.find("max_height");
                        found != params.end() && found->is_number()) {
                        // 上限同时保护返回体积：图越大，编码出来的 base64 越长。
                        options.maxHeight =
                            static_cast<unsigned>(std::clamp(found->get<double>(), 120.0, 1080.0));
                    }
                    if (const auto found = params.find("region"); found != params.end() && found->is_object()) {
                        const auto axis = [&](const char* key, double fallback) {
                            const auto entry = found->find(key);
                            return entry != found->end() && entry->is_number() ? entry->get<double>() : fallback;
                        };
                        options.region = {axis("left", 0.0), axis("top", 0.0), axis("right", 1.0),
                                          axis("bottom", 1.0)};
                    }

                    auto result = MCDevTool::Style::captureMinecraftWindowJpeg(pid, options);
                    if (!result.has_value() || result->empty()) {
                        const auto reason =
                            result.has_value() ? MCDevTool::Style::CaptureError::Failed : result.error();
                        return nlohmann::json{
                            {"isError", true},
                            {"content",
                             nlohmann::json::array(
                                 {{{"type", "text"},
                                   {"text", std::string{MCDevTool::Style::describeCaptureError(reason)}}}}
                             )}
                        };
                    }

                    // 将 JPEG 数据编码为 base64
                    std::string b64 = base64::encode(reinterpret_cast<const char*>(result->data()), result->size());

                    return nlohmann::json{
                        {"isError", false},
                        {"content",
                         nlohmann::json::array({{{"type", "image"}, {"data", b64}, {"mimeType", "image/jpeg"}}})}
                    };
                }
            );

            // 输入工具：一次调用完成一整串键鼠操作
            bindBuiltinTool(
                mcp_tool_definitions::buildMcInputTool(),
                [this](const nlohmann::json& params, const std::string& /* session_id */) -> nlohmann::json {
                    return mc_input_mcp::handleRequest(
                        mcPid.load(std::memory_order_relaxed),
                        params,
                        mc_input_mcp::Environment{
                            .logBuffer   = logBuffer.get(),
                            .preferPost  = config.preferPostInput,
                            .requirePost = config.requirePostInput,
                            .turn        = turnHandler,
                        }
                    );
                }
            );
        }

        // 执行命令与读写世界状态
        void initWorldTools() {
            bindBuiltinTool(
                mcp_tool_definitions::buildMcCommandTool(),
                [this](const nlohmann::json& params, const std::string&) -> nlohmann::json {
                    return mc_command_mcp::handleRequest(gameRequester, params);
                }
            );
            bindBuiltinTool(
                mcp_tool_definitions::buildMcWorldTool(),
                [this](const nlohmann::json& params, const std::string&) -> nlohmann::json {
                    return mc_world_mcp::handleRequest(gameRequester, params);
                }
            );
        }

        // 把全部内置工具注册进注册表。幂等，重复调用是空操作。
        // 调用方应在插件注册之前调用它，使内置工具先占位、重名能被检出。
        void registerBuiltinTools() {
            if (builtinToolsRegistered) {
                return;
            }
            builtinToolsRegistered = true;
            initLogTool();
            initCodeExecutionTool();
            initProfilerTool();
            initJsonUiDebuggerTool();
            initGameTools();
            initReloadScriptsTool();
            initGameWindowTools();
            initWorldTools();
        }

        // 启动MCP服务器
        bool start() {
            if (!config.enabled || server.get() != nullptr) {
                return true;
            }
            // 兜底：调用方未显式注册内置工具时在此补上。
            registerBuiltinTools();
            // 注册窗口到此关闭，其后注册表只读。
            toolRegistry->seal();

            mcp::server::configuration srv_conf;
            srv_conf.host = config.serverIp;
            srv_conf.port = config.serverPort;
            server        = std::make_shared<mcp::server>(srv_conf);
            server->set_server_info("Minecraft(BE) MCP Server(MCDK)", "0.1.0");
            // 按注册表发布，发布顺序即注册顺序
            toolRegistry->forEach([this](const runtime::McpToolEntry& entry) {
                server->register_tool(entry.descriptor, entry.handler);
            });
            if (!server->start(false)) { // 非阻塞启动
                server.reset();
                return false;
            }
            return true;
        }

        // 停止MCP服务器
        void stop() {
            if (!config.enabled || server.get() == nullptr) {
                return;
            }
            server->stop();
            server.reset();
        }
    };

    MCPServer::MCPServer(const McpServerConfig& config) : mImpl(std::make_unique<Impl>(config)) {}

    MCPServer::MCPServer(McpServerConfig&& config) : mImpl(std::make_unique<Impl>(std::move(config))) {}

    MCPServer::~MCPServer() {
        // Keep exceptional exits symmetric with explicit shutdown so the non-blocking server cannot outlive its state.
        if (!mImpl) return;
        try {
            mImpl->stop();
        } catch (...) {
            // Destruction must remain noexcept even if the underlying server reports a shutdown failure.
        }
    }

    MCPServer::MCPServer(MCPServer&&) noexcept = default;

    MCPServer& MCPServer::operator=(MCPServer&& other) noexcept {
        if (this == &other) return *this;
        // Moving over a live instance must stop its background server before releasing the old implementation.
        if (mImpl) {
            try {
                mImpl->stop();
            } catch (...) {
                // Preserve the declared noexcept move contract while releasing the old server state.
            }
        }
        mImpl = std::move(other.mImpl);
        return *this;
    }

    void MCPServer::setLogBuffer(std::shared_ptr<LogBuffer> buffer) { mImpl->setLogBuffer(std::move(buffer)); }

    void MCPServer::setErrBuffer(std::shared_ptr<LogBuffer> buffer) { mImpl->setErrBuffer(std::move(buffer)); }

    void MCPServer::setCodeExecuteHandler(CodeExecuteHandler handler) {
        mImpl->setCodeExecuteHandler(std::move(handler));
    }

    void MCPServer::setProfilerHandler(ProfilerHandler handler) { mImpl->setProfilerHandler(std::move(handler)); }

    void MCPServer::setReloadGameHandler(BoolParamHandler handler) { mImpl->setReloadGameHandler(std::move(handler)); }

    void MCPServer::setReloadUiHandler(SimpleHandler handler) { mImpl->setReloadUiHandler(std::move(handler)); }

    void MCPServer::setReloadScriptsHandler(ToolResultHandler handler) {
        mImpl->setReloadScriptsHandler(std::move(handler));
    }

    void MCPServer::setTurnHandler(MCDevTool::Input::TurnHandler handler) { mImpl->setTurnHandler(std::move(handler)); }

    void MCPServer::setGameRequester(mc_game::Requester requester) { mImpl->setGameRequester(std::move(requester)); }

    void MCPServer::setMinecraftProcessId(int processId) { mImpl->setMinecraftProcessId(processId); }

    int MCPServer::getMinecraftProcessId() const { return mImpl->getMinecraftProcessId(); }

    const std::shared_ptr<runtime::McpToolRegistry>& MCPServer::toolRegistry() const { return mImpl->registry(); }

    void MCPServer::registerBuiltinTools() { mImpl->registerBuiltinTools(); }

    bool MCPServer::start() { return mImpl->start(); }

    void MCPServer::stop() { mImpl->stop(); }
} // namespace mcdk
