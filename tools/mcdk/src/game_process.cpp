// MCDK
#include <mcdk/console_output.hpp>
#include <mcdk/game_process.hpp>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <functional>
#include <iostream>
#include <iterator>
#include <memory>
#include <mutex>
#include <format>
#include <optional>
#include <sstream>
#include <stdexcept>
#include <string>
#include <string_view>
#include <system_error>
#include <thread>
#include <unordered_map>
#include <utility>
#include <vector>


// mcdk modules
#include <mcdk/config.hpp>
#include <mcdk/console.hpp>
#include <mcdk/env.hpp>
#include <mcdk/game_environment.hpp>
#include <mcdk/hotreload.hpp>
#include <mcdk/host_bridge.hpp>
#include <mcdk/ipc_code_execution.hpp>
#include <mcdk/jsonui_reload_support.hpp>
#include <mcdk/level.hpp>
#include <mcdk/log_buffer.hpp>
#include <mcdk/material_reload_support.hpp>
#include <mcdk/mcp_server.hpp>
#include <mcdk/mod_dir_config.hpp>
#include <mcdk/mod_register.hpp>
#include <mcdk/particle_reload_support.hpp>
#include <mcdk/performance/profiler_runtime_owner.hpp>
#include <mcdk/plugin/abi/iface/info.h>
#include <mcdk/plugin_host/events.hpp>
#include <mcdk/plugin_host/session_binding.hpp>
#include <mcdk/plugin_host/host.hpp>
#include <mcdk/plugin_host/process_request.hpp>
#include <mcdk/performance/profiler_service_factory.hpp>
#include <mcdk/mc_profiler_mcp.hpp>
#include <mcdk/runtime/game_lifecycle.hpp>
#include <mcdk/runtime/session.hpp>
#include <mcdk/lane.hpp>
#include <mcdk/session_file.hpp>
#include <mcdk/shader_reload_support.hpp>
#include <mcdk/style_processor.hpp>
#include <mcdk/utils.hpp>
#include <mcdk/world_project.hpp>


// mcdevtool api
#include <mcdevtool/addon.h>
#include <mcdevtool/utils.h>
#include <mcdevtool/debug.h>
#include <mcdevtool/env.h>
#include <mcdevtool/level.h>
#include <mcdevtool/style.h>
#include <mcp_logger.h>
#include <nlohmann/json.hpp>

#ifdef _WIN32
#include <mcdev_lane_shim.h>
#endif

#include <mcdk/background_window.hpp>

#include "game_process/logging.hpp"
#include "game_process/platform.hpp"
#ifdef __APPLE__
#include "game_process/macos_game.hpp"
#include "game_process/macos_log.hpp"
#include "game_process/macos_multiplayer.hpp"
#endif

using mcdk::printColoredAtomic;
using mcdk::UserModDirConfig;
using mcdk::UserStyleProcessor;
#ifdef _WIN32
using mcdk::detail::convertUtf16ToUtf8;
using mcdk::detail::convertUtf8ToUtf16;
using mcdk::detail::UniqueHandle;
#endif
using mcdk::detail::createGameLogHandlers;
using mcdk::detail::currentExecutableDirectory;
using mcdk::detail::debuggerAttachToProcess;
using mcdk::detail::PipeReaderThreads;
using mcdk::detail::SafaiaLogReceiver;
using ConsoleColor = mcdk::ConsoleColor;

// 启动游戏可执行文件
namespace mcdk {

    // runtime 枚举 → ABI 取值。与 interfaces/info.cpp 里那份必须一致。
    [[nodiscard]] static std::uint32_t toAbiGameState(runtime::GameLifecycleState state) noexcept {
        switch (state) {
        case runtime::GameLifecycleState::Loading:
            return MCDK_GAME_LOADING;
        case runtime::GameLifecycleState::Menu:
            return MCDK_GAME_MENU;
        case runtime::GameLifecycleState::InWorld:
            return MCDK_GAME_IN_WORLD;
        case runtime::GameLifecycleState::Exited:
            return MCDK_GAME_EXITED;
        case runtime::GameLifecycleState::Unavailable:
        default:
            return MCDK_GAME_UNAVAILABLE;
        }
    }

    static void emitGameStateChanged(const runtime::GameLifecycleTransition& transition) {
        MCDK_EMIT(plugin_host::EventId::GameStateChanged, [&transition] {
            mcdk_ev_game_state payload{};
            payload.struct_size = static_cast<std::uint32_t>(sizeof(payload));
            payload.from        = toAbiGameState(transition.from);
            payload.to          = toAbiGameState(transition.to);
            return payload;
        });
    }

    static nlohmann::json toolText(bool isError, const std::string& text) {
        return {{"isError", isError}, {"content", nlohmann::json::array({{{"type", "text"}, {"text", text}}})}};
    }

    // reload_scripts 的 IPC 结果整理成一段文本：成功的模块一行，失败的附 traceback。
    static nlohmann::json formatReloadScriptsResult(const std::optional<MCDevTool::Debug::IPCJsonResult>& result) {
        if (!result) {
            return toolText(true, "Reload failed. The player may not be in the game.");
        }
        if (!result->success) {
            return toolText(true, "Reload failed: " + result->errorMessage);
        }
        const auto response =
            result->responseValue ? *result->responseValue : nlohmann::json::parse(result->responseJson, nullptr, false);
        if (!response.is_object() || !response.value("ok", false)) {
            const auto error = response.is_object() ? response.value("error", nlohmann::json::object()) : nlohmann::json{};
            return toolText(true, "Reload failed: " + (error.is_object() ? error.value("message", response.dump()) : response.dump()));
        }
        const auto  payload = response.value("result", nlohmann::json::object());
        const auto  updated = payload.value("updated", nlohmann::json::array());
        const auto  failed  = payload.value("failed", nlohmann::json::array());
        std::string text;
        if (updated.empty() && failed.empty()) {
            text = "No changed modules.";
        } else {
            text = "Reloaded " + std::to_string(updated.size()) + " module(s)";
            for (const auto& name : updated) {
                text += "\n  " + name.get<std::string>();
            }
        }
        if (!failed.empty()) {
            text += "\nFailed " + std::to_string(failed.size()) + " module(s):";
            for (const auto& item : failed) {
                text += "\n  " + item.value("module", std::string{}) + ": " + item.value("error", std::string{});
                text += "\n" + item.value("traceback", std::string{});
            }
            if (updated.size() + failed.size() > 1) {
                text += "\nSeveral modules changed together; the failure may only be reload order. Reload the world "
                        "with reload_game instead of adding getattr/try fallbacks to the code.";
            }
        }
        return toolText(!failed.empty(), text);
    }

} // namespace mcdk

mcdk::GameRunResult mcdk::launchGameExe(
    const std::filesystem::path&                   exePath,
    std::string_view                               config,
    const mcdk::UserConfig&                        userConfig,
    const std::vector<UserModDirConfig>*           modDirList,
    const std::vector<MCDevTool::Addon::PackInfo>* linkedPacks
) {
    const bool             autoHotReload          = userConfig.hotReload.mods;
    const bool             autoHotReloadUi        = userConfig.hotReload.ui;
    const bool             autoHotReloadShaders   = userConfig.hotReload.shaders;
    const bool             autoHotReloadMaterials = userConfig.hotReload.materials;
    const bool             autoHotReloadParticles = userConfig.hotReload.particles;
#ifdef _WIN32
    const bool             useSafaiaLogs          = userConfig.logProtocol == GameLogProtocol::Safaia;
#else
    constexpr bool useSafaiaLogs = false; // 其他平台的输出都走管道
#endif
    const auto&            mcpServerConfig        = userConfig.mcpServer;
    auto                   hostBridgeConfig       = mcdk::getEnvHostBridgeConfig();
    GameEnvironmentBuilder environment;

    // The embedded Python Mod reads all launch-specific data from this child environment.
    environment.setUtf8(GameEnvironmentVariables::DebugOptions, userConfig.debugOptions.serializedJson);
    environment.setUtf8(
        GameEnvironmentVariables::TargetModDirs,
        modDirList != nullptr ? UserModDirConfig::toHotReloadListString(*modDirList) : "[]"
    );
    environment.set(GameEnvironmentVariables::LogProtocol, useSafaiaLogs ? L"1" : L"0");
    const auto& laneLevel = userConfig.automation.laneLevel;
#ifdef _WIN32
    if (laneLevel) {
        environment.set(MCDEV_LANE_ROOT_ENV, userConfig.automation.laneEntry.wstring());
        if (const wchar_t* trace = _wgetenv(L"MCDEV_LANE_TRACE"); trace != nullptr && *trace != L'\0') {
            environment.set(L"MCDEV_LANE_TRACE", trace);
        }
        // 游戏的 Python 层与原生层看到同一个 AppData。
        environment.set(L"APPDATA", userConfig.automation.laneEntry.wstring());
    }
#endif
    auto hotReloadDirs =
        modDirList != nullptr ? UserModDirConfig::toPathList(*modDirList) : std::vector<std::filesystem::path>();
    const bool enableResourceHotReload =
        autoHotReloadUi || autoHotReloadShaders || autoHotReloadMaterials || autoHotReloadParticles;
    const auto hotReloadResourcePackDirs =
        enableResourceHotReload && modDirList != nullptr && linkedPacks != nullptr
            ? UserModDirConfig::collectHotReloadResourcePackPaths(*modDirList, *linkedPacks)
            : std::vector<std::filesystem::path>();
    auto hotReloadUiDirs     = autoHotReloadUi
                                 ? UserModDirConfig::collectResourceSubdirPaths(hotReloadResourcePackDirs, "ui")
                                 : std::vector<std::filesystem::path>();
    auto hotReloadShaderDirs = autoHotReloadShaders
                                 ? UserModDirConfig::collectResourceSubdirPaths(hotReloadResourcePackDirs, "shaders")
                                 : std::vector<std::filesystem::path>();
    auto hotReloadMaterialDirs =
        autoHotReloadMaterials ? UserModDirConfig::collectResourceSubdirPaths(hotReloadResourcePackDirs, "materials")
                               : std::vector<std::filesystem::path>();
    auto hotReloadParticleDirs =
        autoHotReloadParticles ? UserModDirConfig::collectResourceSubdirPaths(hotReloadResourcePackDirs, "particles")
                               : std::vector<std::filesystem::path>();
    bool enablePyHotReload       = autoHotReload && !hotReloadDirs.empty();
    bool enableUiHotReload       = autoHotReloadUi && !hotReloadUiDirs.empty();
    bool enableShaderHotReload   = autoHotReloadShaders && !hotReloadShaderDirs.empty();
    bool enableMaterialHotReload = autoHotReloadMaterials && !hotReloadMaterialDirs.empty();
    bool enableParticleHotReload = autoHotReloadParticles && !hotReloadParticleDirs.empty();
    bool enableAnyHotReload = enablePyHotReload || enableUiHotReload || enableShaderHotReload || enableMaterialHotReload
                           || enableParticleHotReload;
    bool enableIPC     = mcpServerConfig.enabled || enableAnyHotReload || hostBridgeConfig.enabled;
#ifdef __APPLE__
    // 重载存档要靠 mcdk 接应，见 scheduleWorldReopen。
    enableIPC = enableIPC || userConfig.includeDebugMod;
#endif
    bool needLogBuffer = false;

    // 游戏启动前的唯一否决点。刻意放在所有子系统搭起来之前：此处返回不需要
    // 拆卸任何东西。零插件时这整段是一次原子读加一次分支。
    {
        // 路径转 UTF-8 写在工厂里，只在确有订阅者时执行；arena 负责让那串
        // 活过整个 dispatch（见 events.hpp 的 PayloadArena）。
        const bool vetoed = MCDK_EMIT_VETOABLE(mcdk::plugin_host::EventId::GameLaunchBefore, [&](auto& arena) {
            mcdk_ev_game_launch_before payload{};
            payload.struct_size         = static_cast<std::uint32_t>(sizeof(payload));
            payload.exe_path            = arena.hold(MCDevTool::Utils::pathToGenericUtf8(exePath));
            payload.dev_config_path.ptr = config.data();
            payload.dev_config_path.len = config.size();
            return payload;
        });
        if (vetoed) {
            printColoredAtomic("[MCDK] 游戏启动被插件否决", ConsoleColor::Yellow);
            return {};
        }
    }

    // 运行期子系统集中由 mcdk::runtime::Session 持有，便于插件宿主统一访问。
    // 详见 docs/plugin-system/08-host-integration.md。
    mcdk::runtime::Session session(
        userConfig,
        std::move(hostBridgeConfig),
        {
            .executableDirectory = currentExecutableDirectory(),
            .profileStorageRoot  = std::filesystem::current_path() / ".mcdev" / "profiles",
        }
    );

    // 沿用原有局部名字引用 session 的成员，函数其余部分无需改动。
    auto& ipcServer          = session.ipcServer();
    auto& logBuffer          = session.logBuffer();
    auto& errBuffer          = session.errBuffer();
    auto& profilerGamePid    = session.profilerGamePid();
    auto& profilerRuntime    = session.profilerRuntime();
    auto& mcpServer          = session.mcpServer();
    auto& pyReloadTask       = session.pyReloadTask();
    auto& uiReloadTask       = session.uiReloadTask();
    auto& shaderReloadTask   = session.shaderReloadTask();
    auto& materialReloadTask = session.materialReloadTask();
    auto& particleReloadTask = session.particleReloadTask();
    auto& styleProcessor     = session.styleProcessor();
    auto& hostBridgeTask     = session.hostBridgeTask();
    // 会话记录。不是从编辑器启动的无参启动没有它，也不留下任何文件。
    std::shared_ptr<mcdk::SessionRecordWriter> sessionRecord;
    // 后台模式看守游戏窗口，进出存档时游戏可能再次抢前台。
    const auto backgroundGuard =
        userConfig.automation.background ? std::make_shared<mcdk::BackgroundWindowGuard>() : nullptr;
    if (!userConfig.automation.sessionName.empty()) {
        const auto& name = userConfig.automation.sessionName;
        sessionRecord    = std::make_shared<mcdk::SessionRecordWriter>(
            mcdk::sessionRecordPath(std::filesystem::current_path(), name),
            mcdk::SessionRecord{
                   .name            = name,
                   .mcdkPid         = mcdk::detail::currentProcessId(),
                   .mcdkStartTime   = mcdk::currentProcessStartTime(),
                   .worldFolderName = userConfig.world.folderName,
                   .mcpHost         = mcpServerConfig.enabled ? mcdk::localConnectAddress(mcpServerConfig.serverIp) : std::string{},
                   .mcpPort         = mcpServerConfig.enabled ? mcpServerConfig.serverPort : 0,
                   .lane            = laneLevel ? std::string(mcdk::lane::levelName(*laneLevel)) : std::string{},
                   .laneRoot        = laneLevel ? MCDevTool::Utils::pathToGenericUtf8(userConfig.automation.laneRoot)
                                                : std::string{},
                   .configFingerprint = userConfig.automation.configFingerprint,
                   .launch            = userConfig.automation.launchSummary,
            }
        );
    }

    // 把运行期子系统接给插件接口层。尽早做：插件在 mcdk.mcp.register.before
    // 里就可能要读 mcdk.info，而那个事件就在几十行之后。此刻游戏进程还没创建，
    if (!mcdk::plugin_host::instance().empty()) {
        mcdk::plugin_host::SessionBinding binding;
        binding.facts.mcdkPid    = mcdk::detail::currentProcessId();
        binding.facts.mcpPort    = static_cast<std::uint16_t>(mcpServerConfig.serverPort);
        binding.facts.mcpEnabled = mcpServerConfig.enabled;
        binding.facts.mcpIp      = mcpServerConfig.serverIp;
        binding.facts.gameExePath      = MCDevTool::Utils::pathToGenericUtf8(exePath);
        binding.facts.projectRoot      = MCDevTool::Utils::pathToGenericUtf8(std::filesystem::current_path());
        binding.facts.worldName        = userConfig.world.name;
        binding.facts.worldFolderName  = userConfig.world.folderName;
        binding.facts.worldRuntimePath = MCDevTool::Utils::pathToGenericUtf8(
            MCDevTool::getMinecraftWorldsPath() / std::filesystem::u8path(userConfig.world.folderName)
        );
        // startGame 已计算过同一值；此处重复探测仅发生在单次启动流程中。
        if (const auto worldSource = mcdk::resolveWorldSourcePath(userConfig.world.source)) {
            binding.facts.worldSourcePath = MCDevTool::Utils::pathToGenericUtf8(*worldSource);
        }
        binding.gamePid         = profilerGamePid;
        binding.ipcServer       = ipcServer;
        binding.logBuffer       = logBuffer;
        binding.errBuffer       = errBuffer;
        binding.mcpToolRegistry = session.mcpToolRegistry();
        binding.gameLifecycle   = session.gameLifecycle();
        mcdk::plugin_host::bindSession(std::move(binding));
    }

    if (mcpServerConfig.enabled) {
        // 自动化会话每次调用都会产生几行 INFO 请求日志，长时间运行时会淹没游戏日志。
        if (!userConfig.automation.sessionName.empty() && !userConfig.automation.interactive) {
            mcp::logger::instance().set_level(mcp::log_level::warning);
        }
        // 若启用MCP服务器将自动启用IPC调试功能
        enableIPC     = true;
        needLogBuffer = true;
        printColoredAtomic(
            "[MCDK] MCP Server " + mcpServerConfig.serverIp + ":" + std::to_string(mcpServerConfig.serverPort),
            ConsoleColor::Green
        );
        mcpServer.setLogBuffer(logBuffer);
        mcpServer.setErrBuffer(errBuffer);
        mcpServer.setProfilerHandler([profilerRuntime](const nlohmann::json& arguments) {
            return mcdk::mc_profiler_mcp::handleRuntimeRequest(profilerRuntime->provider(), arguments);
        });

        mcpServer.setGameRequester(mcdk::mc_game::makeIpcRequester(ipcServer));

        // 代码执行Handler
        mcpServer.setCodeExecuteHandler(
            [ipcServer](const std::string& code, bool isClient, bool directReturn) -> nlohmann::json {
                auto makeTextResult = [](bool isError, const std::string& text) -> nlohmann::json {
                    return nlohmann::json{
                        {"isError", isError},
                        {"content", nlohmann::json::array({{{"type", "text"}, {"text", text}}})}
                    };
                };

                if (ipcServer->getClientCount() == 0) {
                    return makeTextResult(
                        true,
                        "Code execution failed. The player may not be in the game or the target is unavailable."
                    );
                }

                if (!directReturn) {
                    bool success = ipcServer->sendMessage(
                        isClient ? 3 : 4, // 3 = CLIENT_CODE_EXECUTE, 4 = SERVER_CODE_EXECUTE
                        code
                    ); // CODE EXECUTE
                    if (!success) {
                        return makeTextResult(
                            true,
                            "Code execution failed. The player may not be in the game or the target is unavailable."
                        );
                    }
                    return makeTextResult(
                        false,
                        "Code executed successfully on the target side. Please use get_latest_logs to observe the "
                        "execution result."
                    );
                }

                nlohmann::json params = {{"code", code}, {"is_client", isClient}};
                auto           result = ipcServer->requestJsonValue("execute_code", std::move(params), 10000);
                if (!result.success) {
                    return makeTextResult(true, "Code execution failed: " + result.errorMessage);
                }

                // Reuse the response DOM parsed for IPC id routing and avoid parsing large return values twice.
                auto response = result.responseValue ? std::move(*result.responseValue)
                                                     : nlohmann::json::parse(result.responseJson, nullptr, false);
                if (response.is_discarded() || !response.is_object()) {
                    return makeTextResult(true, "Code execution returned invalid JSON: " + result.responseJson);
                }
                // The response DOM is retained, so release the duplicate wire payload before formatting its result.
                result.responseJson.clear();
                if (!response.value("ok", false)) {
                    std::string message = response.dump();
                    if (response.contains("error")) {
                        const auto& error = response["error"];
                        if (error.is_object() && error.contains("message")) {
                            message = error.value("message", message);
                        }
                    }
                    return makeTextResult(true, "Code execution failed: " + message);
                }

                nlohmann::json payload = nlohmann::json::object();
                if (response.contains("result")) {
                    // This response DOM is exclusively owned here, so move a potentially large result subtree.
                    payload = std::move(response["result"]);
                }
                std::ostringstream text;
                text << "Code executed successfully on " << (isClient ? "client" : "server") << ".";
                if (payload.is_object()) {
                    if (payload.contains("return_type")) {
                        text << "\nReturn type: " << payload.value("return_type", "unknown");
                    }
                    if (payload.contains("return_repr")) {
                        text << "\nReturn repr: " << payload.value("return_repr", "");
                    }
                    if (payload.contains("return_value")) {
                        text << "\nReturn value JSON: " << payload["return_value"].dump(2);
                    }
                } else {
                    text << "\nReturn value JSON: " << payload.dump(2);
                }
                return makeTextResult(false, text.str());
            }
        );

        // 重载游戏，reloadAddons=true 时同时重载 Addon 数据
        mcpServer.setReloadGameHandler([ipcServer, logBuffer, errBuffer](bool reloadAddons) -> bool {
            if (ipcServer->getClientCount() == 0) {
                return false; // 没有连接的客户端，无法执行
            }
            const int messageId = reloadAddons ? 8 : 5; // 8 = ADDON AND GAME RELOAD, 5 = GAME RELOAD
            if (!ipcServer->sendMessage(messageId)) {
                return false;
            }
            logBuffer->clear();
            errBuffer->clear();
            return true;
        });

        // 触发游戏窗口原生 Ctrl+R UI definition 热重载
        mcpServer.setReloadUiHandler([profilerGamePid]() -> bool {
            const auto pid = profilerGamePid->load(std::memory_order_acquire);
            if (pid <= 0) {
                return false;
            }
            return MCDevTool::Style::triggerMinecraftUiReloadShortcut(pid);
        });
        mcpServer.setTurnHandler([ipcServer](const MCDevTool::Input::TurnStep& step) -> std::optional<std::string> {
            if (ipcServer->getClientCount() == 0) {
                return "the player is not in a world";
            }
            const auto code = std::format(
                "import mod.client.extraClientApi as c\n"
                "comp = c.GetEngineCompFactory().CreateRot(c.GetLocalPlayerId())\n"
                "p, y = (0.0, 0.0) if {2} else comp.GetRot()\n"
                "_result = comp.SetRot((max(-90.0, min(90.0, p + {1})), y + {0}))",
                step.yaw,
                step.pitch,
                step.absolute ? "True" : "False"
            );
            auto result = ipcServer->requestJsonValue("execute_code", {{"code", code}, {"is_client", true}}, 5000);
            if (!result.success) {
                return result.errorMessage;
            }
            const auto response = result.responseValue ? *result.responseValue
                                                       : nlohmann::json::parse(result.responseJson, nullptr, false);
            if (!response.is_object() || !response.value("ok", false)) {
                return response.dump();
            }
            const auto value = response.value("result", nlohmann::json::object()).value("return_value", nlohmann::json{});
            if (value != true) {
                return "SetRot returned " + value.dump();
            }
            return std::nullopt;
        });

        mcpServer.setReloadScriptsHandler([ipcServer]() -> nlohmann::json {
            if (ipcServer->getClientCount() == 0) {
                return mcdk::formatReloadScriptsResult(std::nullopt);
            }
            return mcdk::formatReloadScriptsResult(
                ipcServer->requestJsonValue("reload_scripts", nlohmann::json::object(), 35000)
            );
        });
        // 内置工具先进注册表，各自占住名字，重名的插件工具才能被检出。
        mcpServer.registerBuiltinTools();

        // 清单声明的插件工具先占位，插件在窗口里给它们补 handler。
        const auto& toolRegistry = mcpServer.toolRegistry();
        mcdk::plugin_host::instance().declareMcpTools(*toolRegistry);

        // 插件的注册窗口。before 之后插件可以补充工具，start() 内部会封存注册表。
        MCDK_EMIT(mcdk::plugin_host::EventId::McpRegisterBefore, [&] {
            mcdk_ev_mcp_register payload{};
            payload.struct_size = static_cast<std::uint32_t>(sizeof(payload));
            payload.tool_count  = static_cast<std::uint32_t>(toolRegistry->size());
            return payload;
        });

        // 声明了却没人实现的工具会被发布成一个只会报错的占位，AI 调到才发现。
        // 宁可在这里直说。
        if (const auto unbound = toolRegistry->unboundTools(); !unbound.empty()) {
            std::string names;
            for (const auto& name : unbound) {
                names += (names.empty() ? "" : "、") + name;
            }
            printColoredAtomic(
                "[MCDK] plugin.json 声明了以下工具但没有插件实现它们：" + names,
                ConsoleColor::Red
            );
        }

        // Publish the MCP server only after every buffer and callback has been configured.
        if (!mcpServer.start()) {
            const auto message = "MCP Server 无法监听 " + mcpServerConfig.serverIp + ":"
                               + std::to_string(mcpServerConfig.serverPort) + "，端口可能已被其他实例占用";
            if (mcpServerConfig.required) {
                throw std::runtime_error(message);
            }
            printColoredAtomic("[MCDK] " + message + "，本次启动不提供 MCP", ConsoleColor::Red);
            if (sessionRecord) {
                sessionRecord->clearMcpPort(); // 否则命令行会连到占着端口的那个游戏
            }
        }

        // 注册表此时已封存，工具清单不再变化。
        MCDK_EMIT(mcdk::plugin_host::EventId::McpRegisterFinish, [&] {
            mcdk_ev_mcp_register payload{};
            payload.struct_size = static_cast<std::uint32_t>(sizeof(payload));
            payload.tool_count  = static_cast<std::uint32_t>(toolRegistry->size());
            return payload;
        });
    }
    const bool debugCapabilityEnabled = userConfig.includeDebugMod && enableIPC;
    session.gameLifecycle()->setDebugCapabilityEnabled(debugCapabilityEnabled);

    auto mustBindHostMethod = [](std::expected<void, mcdk::RpcBindError> result) {
        if (!result) {
            throw std::runtime_error("Failed to register Host Bridge game RPC method");
        }
    };
    auto invalidHostParams = [](std::string detail) -> mcdk::RpcResult {
        return std::unexpected(
            mcdk::RpcError{
                .code    = -32602,
                .message = "Invalid params",
                .data    = {{"code", "INVALID_PARAMS"}, {"detail", std::move(detail)}},
            }
        );
    };
    auto gameWorldNotReady = []() -> mcdk::RpcResult {
        return std::unexpected(
            mcdk::RpcError{
                .code    = -32011,
                .message = "Minecraft has not entered a world",
                .data    = {{"code", "GAME_WORLD_NOT_READY"}, {"retryable", true}},
            }
        );
    };

    mcdk::RpcMethodOptions ipcStatusOptions;
    ipcStatusOptions.execution        = mcdk::RpcExecutionPolicy::Inline;
    ipcStatusOptions.gameAvailability = mcdk::GameAvailability::None;
    ipcStatusOptions.timeout          = std::chrono::seconds(2);
    ipcStatusOptions.maxConcurrency   = 1;
    mustBindHostMethod(hostBridgeTask.registry().bindRaw(
        {
            .name         = "game/ipc/is-ready",
            .paramsSchema = {{"type", "object"}},
            .resultSchema =
                {
                    {"type", "object"},
                    {"required", {"ready", "debugCapabilityEnabled", "clientCount"}},
                },
        },
        ipcStatusOptions,
        [ipcServer, debugCapabilityEnabled](const mcdk::RpcContext&, const nlohmann::json& params) -> mcdk::RpcResult {
            if (!params.is_object()) {
                return std::unexpected(
                    mcdk::RpcError{
                        .code    = -32602,
                        .message = "Invalid params",
                        .data    = {{"code", "INVALID_PARAMS"}, {"detail", "params must be an object"}},
                    }
                );
            }
            const auto clientCount = ipcServer->getClientCount();
            return nlohmann::json{
                {"ready", debugCapabilityEnabled && clientCount > 0},
                {"debugCapabilityEnabled", debugCapabilityEnabled},
                {"clientCount", clientCount},
            };
        }
    ));

    mcdk::RpcMethodOptions gameMethodOptions;
    gameMethodOptions.modes            = mcdk::RpcMode::Request | mcdk::RpcMode::Notification;
    gameMethodOptions.execution        = mcdk::RpcExecutionPolicy::GameSerial;
    gameMethodOptions.gameAvailability = mcdk::GameAvailability::InWorld;
    gameMethodOptions.timeout          = std::chrono::seconds(10);
    gameMethodOptions.maxConcurrency   = 1;

    mustBindHostMethod(hostBridgeTask.registry().bindRaw(
        {
            .name = "game/code/execute",
            .paramsSchema =
                {
                    {"type", "object"},
                    {"required", {"code"}},
                    {"properties", {{"code", {{"type", "string"}}}, {"isClient", {{"type", "boolean"}}}}},
                },
            .resultSchema = nullptr,
        },
        gameMethodOptions,
        [ipcServer, invalidHostParams, gameWorldNotReady](const mcdk::RpcContext& context, const nlohmann::json& params)
            -> mcdk::RpcResult {
            if (!params.is_object() || !params.contains("code") || !params["code"].is_string()) {
                return invalidHostParams("code must be a string");
            }
            if (params.contains("isClient") && !params["isClient"].is_boolean()) {
                return invalidHostParams("isClient must be a boolean");
            }

            const auto& code     = params["code"].get_ref<const std::string&>();
            const bool  isClient = params.value("isClient", true);
            if (context.notification) {
                if (!ipcServer->sendMessage(isClient ? 3 : 4, code)) {
                    return gameWorldNotReady();
                }
                return nlohmann::json{{"accepted", true}};
            }

            auto ipcResult =
                ipcServer->requestJsonValue("execute_code", {{"code", code}, {"is_client", isClient}}, 10000);
            if (!ipcResult.success) {
                if (ipcResult.timeout) {
                    return std::unexpected(
                        mcdk::RpcError{
                            .code    = -32014,
                            .message = "Game IPC handler timed out",
                            .data    = {{"code", "HANDLER_TIMEOUT"}},
                        }
                    );
                }
                return gameWorldNotReady();
            }

            auto response = ipcResult.responseValue ? std::move(*ipcResult.responseValue)
                                                    : nlohmann::json::parse(ipcResult.responseJson, nullptr, false);
            if (response.is_discarded() || !response.is_object()) {
                return std::unexpected(
                    mcdk::RpcError{
                        .code    = -32603,
                        .message = "Game IPC returned invalid JSON",
                        .data    = {{"code", "INTERNAL_ERROR"}},
                    }
                );
            }
            if (!response.value("ok", false)) {
                std::string message   = "Python code execution failed";
                std::string gameCode  = "execute_code_error";
                const auto  gameError = response.find("error");
                if (gameError != response.end() && gameError->is_object()) {
                    message  = gameError->value("message", message);
                    gameCode = gameError->value("code", gameCode);
                }
                return std::unexpected(
                    mcdk::RpcError{
                        .code    = -32100,
                        .message = std::move(message),
                        .data    = {
                            {"code", "PYTHON_EXECUTION_FAILED"},
                            {"gameCode", std::move(gameCode)},
                            {"side", isClient ? "client" : "server"},
                        },
                    }
                );
            }

            auto result = response.find("result");
            if (result == response.end() || !result->is_object() || !result->contains("return_value")) {
                return std::unexpected(
                    mcdk::RpcError{
                        .code    = -32603,
                        .message = "Game IPC response has no return value",
                        .data    = {{"code", "INTERNAL_ERROR"}},
                    }
                );
            }

            auto cleanResult = std::move((*result)["return_value"]);
            if (cleanResult.is_string()) {
                const auto& serialized = cleanResult.get_ref<const std::string&>();
                auto        nested     = nlohmann::json::parse(serialized, nullptr, false);
                if (!nested.is_discarded()) {
                    return nested;
                }
            }
            return cleanResult;
        }
    ));

    mustBindHostMethod(hostBridgeTask.registry().bindRaw(
        {
            .name = "game/reload",
            .paramsSchema =
                {
                    {"type", "object"},
                    {"properties", {{"addons", {{"type", "boolean"}}}}},
                },
            .resultSchema = {{"type", "object"}},
        },
        gameMethodOptions,
        [ipcServer, logBuffer, errBuffer, invalidHostParams, gameWorldNotReady](
            const mcdk::RpcContext&,
            const nlohmann::json& params
        ) -> mcdk::RpcResult {
            if (!params.is_object() || (params.contains("addons") && !params["addons"].is_boolean())) {
                return invalidHostParams("addons must be a boolean");
            }
            const bool reloadAddons = params.value("addons", false);
            if (!ipcServer->sendMessage(reloadAddons ? 8 : 5)) {
                return gameWorldNotReady();
            }
            logBuffer->clear();
            errBuffer->clear();
            return nlohmann::json{{"accepted", true}, {"addons", reloadAddons}};
        }
    ));
    pyReloadTask.setHotReloadAction([ipcServer](const mcdk::ReloadNames& targetPaths) {
        ipcServer->sendMessage(2, nlohmann::json(targetPaths).dump()); // FAST RELOAD
    });
    uiReloadTask.setUiHotReloadAction([ipcServer, &mcpServer]() {
        if (ipcServer->getClientCount() == 0) {
            printColoredAtomic(
                "[HotReload] UI hot reload skipped: IPC is not connected. The player may not be in game.",
                ConsoleColor::Yellow
            );
            return;
        }

        const int pid = mcpServer.getMinecraftProcessId();
        if (pid <= 0) {
            printColoredAtomic(
                "[HotReload] UI hot reload skipped: Minecraft process id is unavailable.",
                ConsoleColor::Red
            );
            return;
        }

        auto prepare = mcdk::ipc_code_execution::requestClientCodeReturnValueJson(
            ipcServer,
            mcdk::jsonui_reload_support::buildPreparePreserveModUiPythonCode(),
            10000
        );
        if (!prepare.is_object() || !prepare.value("ok", false)) {
            printColoredAtomic(
                "[HotReload] UI hot reload skipped: failed to freeze ModSDK UI snapshot. " + prepare.dump(),
                ConsoleColor::Red
            );
            return;
        }

        if (MCDevTool::Style::triggerMinecraftUiReloadShortcut(pid)) {
            printColoredAtomic(
                "[HotReload] UI hot reload triggered for resource-pack ui json changes.",
                ConsoleColor::Green
            );
            return;
        }

        auto restore = mcdk::ipc_code_execution::requestClientCodeReturnValueJson(
            ipcServer,
            mcdk::jsonui_reload_support::buildRestorePreservedModUiPythonCode(),
            10000
        );
        printColoredAtomic(
            "[HotReload] UI hot reload failed to trigger Ctrl+R; rollback restore result: " + restore.dump(),
            ConsoleColor::Red
        );
    });
    shaderReloadTask.setShaderHotReloadAction([ipcServer](const mcdk::ReloadNames& shaderNames) {
        if (ipcServer->getClientCount() == 0) {
            printColoredAtomic(
                "[HotReload] Shader hot reload skipped: IPC is not connected. The player may not be in game.",
                ConsoleColor::Yellow
            );
            return;
        }

        auto result = mcdk::ipc_code_execution::requestClientCodeReturnValueJson(
            ipcServer,
            mcdk::shader_reload_support::buildReloadShadersPythonCode(shaderNames, true),
            60000
        );
        if (!result.is_object() || !result.value("ok", false)) {
            printColoredAtomic("[HotReload] Shader hot reload failed: " + result.dump(), ConsoleColor::Red);
            return;
        }
        const auto attempted = result.value("attempted", 0);
        const auto reloaded  = result.value("reloaded", 0);
        const auto failed    = result.value("failed", nlohmann::json::array());
        if (!failed.empty()) {
            printColoredAtomic(
                "[HotReload] Shader hot reload finished with failures: " + result.dump(),
                ConsoleColor::Yellow
            );
            return;
        }
        printColoredAtomic(
            "[HotReload] Shader hot reload finished: " + std::to_string(reloaded) + "/" + std::to_string(attempted)
                + " shader(s) reloaded.",
            ConsoleColor::Green
        );
    });
    materialReloadTask.setMaterialHotReloadAction([ipcServer](const mcdk::ReloadNames& materialPaths) {
        if (ipcServer->getClientCount() == 0) {
            printColoredAtomic(
                "[HotReload] Material hot reload skipped: IPC is not connected. The player may not be in game.",
                ConsoleColor::Yellow
            );
            return;
        }

        auto result = mcdk::ipc_code_execution::requestClientCodeReturnValueJson(
            ipcServer,
            mcdk::material_reload_support::buildReloadMaterialsPythonCode(materialPaths, true),
            60000
        );
        if (!result.is_object() || !result.value("ok", false)) {
            if (result.is_object() && result.value("unsupported", false)) {
                printColoredAtomic(
                    "[HotReload] Material hot reload is not supported by this MC version. Please update to MC 3.9 or "
                    "newer.",
                    ConsoleColor::Yellow
                );
                return;
            }
            printColoredAtomic("[HotReload] Material hot reload failed: " + result.dump(), ConsoleColor::Red);
            return;
        }
        const auto attempted = result.value("attempted", 0);
        const auto reloaded  = result.value("reloaded", 0);
        const auto failed    = result.value("failed", nlohmann::json::array());
        if (!failed.empty()) {
            printColoredAtomic(
                "[HotReload] Material hot reload finished with failures: " + result.dump(),
                ConsoleColor::Yellow
            );
            return;
        }
        printColoredAtomic(
            "[HotReload] Material hot reload finished: " + std::to_string(reloaded) + "/" + std::to_string(attempted)
                + " material file(s) reloaded.",
            ConsoleColor::Green
        );
    });
    particleReloadTask.setParticleHotReloadAction([ipcServer](const mcdk::ReloadNames& particlePaths) {
        if (ipcServer->getClientCount() == 0) {
            printColoredAtomic(
                "[HotReload] Particle hot reload skipped: IPC is not connected. The player may not be in game.",
                ConsoleColor::Yellow
            );
            return;
        }

        auto result = mcdk::ipc_code_execution::requestClientCodeReturnValueJson(
            ipcServer,
            mcdk::particle_reload_support::buildReloadParticlesPythonCode(particlePaths),
            60000
        );
        if (!result.is_object() || !result.value("ok", false)) {
            if (result.is_object() && result.value("unsupported", false)) {
                printColoredAtomic(
                    "[HotReload] Particle hot reload is not supported by this MC version.",
                    ConsoleColor::Yellow
                );
                return;
            }
            printColoredAtomic("[HotReload] Particle hot reload failed: " + result.dump(), ConsoleColor::Red);
            return;
        }
        const auto attempted = result.value("attempted", 0);
        const auto reloaded  = result.value("reloaded", 0);
        const auto failed    = result.value("failed", nlohmann::json::array());
        if (!failed.empty()) {
            printColoredAtomic(
                "[HotReload] Particle hot reload finished with failures: " + result.dump(),
                ConsoleColor::Yellow
            );
            return;
        }
        printColoredAtomic(
            "[HotReload] Particle hot reload finished: " + std::to_string(reloaded) + "/" + std::to_string(attempted)
                + " particle file(s) reloaded.",
            ConsoleColor::Green
        );
    });
    pyReloadTask.setOutputCallback(printColoredAtomic);
    uiReloadTask.setOutputCallback(printColoredAtomic);
    shaderReloadTask.setOutputCallback(printColoredAtomic);
    materialReloadTask.setOutputCallback(printColoredAtomic);
    particleReloadTask.setOutputCallback(printColoredAtomic);
    styleProcessor.setOutputCallback(printColoredAtomic);
    hostBridgeTask.setOutputCallback(printColoredAtomic);

#ifdef __APPLE__
    const auto worldsOpened = std::make_shared<std::atomic<int>>(0); // 存档打开过几次
#endif
    if (enableIPC) {
        // 插件侧的 mcdk.ipc.client.*。DebugIPCServer 在 mcdevtool 层，不认识插件系统，
        // 所以由它提供钩子、这里负责发事件。回调跑在 accept / 客户端读线程上。
        ipcServer->setClientCountChangedCallback(
            [tracker = session.gameLifecycle(),
             sessionRecord,
#ifdef __APPLE__
             worldsOpened,
#endif
             backgroundGuard](std::size_t clientCount, bool connected, unsigned short peerPort) {
#ifdef __APPLE__
                if (connected && clientCount == 1) {
                    ++*worldsOpened;
                }
#endif
                const auto eventId = connected ? mcdk::plugin_host::EventId::IpcClientConnected
                                               : mcdk::plugin_host::EventId::IpcClientDisconnected;
                MCDK_EMIT(eventId, [clientCount, peerPort] {
                    mcdk_ev_ipc_client payload{};
                    payload.struct_size  = static_cast<std::uint32_t>(sizeof(payload));
                    payload.client_count = static_cast<std::uint32_t>(clientCount);
                    payload.port         = peerPort;
                    return payload;
                });
                // 首次握手 / 最后一个客户端断开，都可能改变游戏生命周期状态。
                if (const auto transition = tracker->onIpcClientCountChanged(clientCount)) {
                    mcdk::emitGameStateChanged(*transition);
                    if (sessionRecord) {
                        sessionRecord->setState(mcdk::runtime::gameLifecycleStateName(transition->to));
                    }
                    if (backgroundGuard) {
                        backgroundGuard->armFor(std::chrono::seconds(20));
                    }
                }
            }
        );
#ifdef __APPLE__
        ipcServer->setEventCallback([profilerGamePid](const nlohmann::json& event) {
            if (event.value("event", nlohmann::json()) == "reopen_world") {
                mcdk::detail::scheduleWorldReopen(static_cast<int>(profilerGamePid->load(std::memory_order_acquire)));
            }
        });
#endif
        ipcServer->start();
        const int port = ipcServer->getPort();
        printColoredAtomic("[MCDK] IPC Bridge listening on port " + std::to_string(port), ConsoleColor::Green);
        environment.set(GameEnvironmentVariables::DebugIpcPort, std::to_wstring(port));
    }

#ifdef _WIN32
    STARTUPINFOW        si = {sizeof(si)};
    PROCESS_INFORMATION pi = {};

    SECURITY_ATTRIBUTES sa{};
    sa.nLength              = sizeof(sa);
    sa.bInheritHandle       = TRUE;
    sa.lpSecurityDescriptor = nullptr;

    // 创建 stdout/stderr 分开管道
    // Every launch handle is owned immediately so all intermediate failures close already-created resources.
    UniqueHandle outRead;
    UniqueHandle outWrite;
    UniqueHandle errRead;
    UniqueHandle errWrite;
    UniqueHandle nullOutput;

    if (useSafaiaLogs) {
        nullOutput.reset(CreateFileW(
            L"NUL",
            GENERIC_WRITE,
            FILE_SHARE_READ | FILE_SHARE_WRITE,
            &sa,
            OPEN_EXISTING,
            FILE_ATTRIBUTE_NORMAL,
            nullptr
        ));
        if (nullOutput.get() == INVALID_HANDLE_VALUE) {
            throw std::runtime_error("CreateFileW(NUL output) failed");
        }
        si.hStdOutput = nullOutput.get();
        si.hStdError  = nullOutput.get();
    } else {
        if (!CreatePipe(outRead.receive(), outWrite.receive(), &sa, 0)) {
            throw std::runtime_error("CreatePipe(stdout) failed");
        }
        if (!SetHandleInformation(outRead.get(), HANDLE_FLAG_INHERIT, 0)) {
            throw std::runtime_error("SetHandleInformation(stdout) failed");
        }
        if (!CreatePipe(errRead.receive(), errWrite.receive(), &sa, 0)) {
            throw std::runtime_error("CreatePipe(stderr) failed");
        }
        if (!SetHandleInformation(errRead.get(), HANDLE_FLAG_INHERIT, 0)) {
            throw std::runtime_error("SetHandleInformation(stderr) failed");
        }
        si.hStdOutput = outWrite.get();
        si.hStdError  = errWrite.get();
    }

    si.dwFlags |= STARTF_USESTDHANDLES;
    if (userConfig.automation.background) {
        // 游戏第一次 ShowWindow 时按这里的方式显示：不激活。
        si.dwFlags     |= STARTF_USESHOWWINDOW;
        si.wShowWindow  = SW_SHOWNOACTIVATE;
    }

    // Do not expose MCDK's terminal as Minecraft stdin. A Mod calling input()
    // would otherwise block the game thread while waiting for terminal input.
    UniqueHandle nullInput(CreateFileW(
        L"NUL",
        GENERIC_READ,
        FILE_SHARE_READ | FILE_SHARE_WRITE,
        &sa,
        OPEN_EXISTING,
        FILE_ATTRIBUTE_NORMAL,
        nullptr
    ));
    if (nullInput.get() == INVALID_HANDLE_VALUE) {
        throw std::runtime_error("CreateFileW(NUL) failed");
    }
    si.hStdInput = nullInput.get();

    // Build command
    std::string cmd = "\"" + MCDevTool::Utils::pathToUtf8(exePath) + "\"";
    if (!userConfig.netease.chatExtension) {
        cmd.append(" chatExtension=false");
    }

    // 自定义config启动参数
    if (!config.empty()) {
        cmd.append(" config=\"" + std::string(config) + "\"");
    }

    // ptvsd 调试参数（官方调试器接口）
    auto        ptvsdConfig = mcdk::resolvePtvsdConfig(userConfig.ptvsdDebugger);
    std::string ptvsdArgs   = mcdk::buildPtvsdLaunchArgs(ptvsdConfig);
    if (!ptvsdArgs.empty()) {
        cmd.append(" " + ptvsdArgs);
        printColoredAtomic(
            "[MCDK] ptvsd 调试已启用: " + ptvsdConfig.ip + ":" + std::to_string(ptvsdConfig.port),
            ConsoleColor::Cyan
        );
    }

    auto cmdUtf16        = convertUtf8ToUtf16(cmd);
    auto gameEnvironment = std::move(environment).build();

    // 插件可以在这里接管进程创建（04-events.md §4.4）。受理窗口在工厂里才开，
    // 零插件时这里只有一次原子读。
    std::optional<mcdk::plugin_host::ProcessRequest> processRequest;
    const auto                                       processVerdict = MCDK_EMIT_UNTIL(
        mcdk::plugin_host::EventId::GameProcessCreate,
        [&] { return processRequest->settled(); },
        [&](auto& arena) {
            processRequest.emplace();
            mcdk_ev_game_process_create payload{};
            payload.struct_size      = static_cast<std::uint32_t>(sizeof(payload));
            payload.request          = processRequest->handle();
            payload.exe_path         = arena.hold(MCDevTool::Utils::pathToGenericUtf8(exePath));
            payload.command_line.ptr = cmd.data();
            payload.command_line.len = cmd.size();
            payload.environment      = arena.hold(convertUtf16ToUtf8(gameEnvironment));
            payload.std_input        = reinterpret_cast<std::uintptr_t>(si.hStdInput);
            payload.std_output       = reinterpret_cast<std::uintptr_t>(si.hStdOutput);
            payload.std_error        = reinterpret_cast<std::uintptr_t>(si.hStdError);
            return payload;
        }
    );
    auto committed = processRequest ? processRequest->take() : std::nullopt;

    UniqueHandle processHandle;
    UniqueHandle primaryThreadHandle;
    DWORD        pid = 0;
    if (committed) {
        processHandle.reset(committed->process);
        primaryThreadHandle.reset(committed->thread);
        pid = committed->pid;
        printColoredAtomic("[MCDK] 游戏进程由插件 " + committed->ownerId + " 创建", ConsoleColor::Cyan);
    } else if (processVerdict.result != MCDK_EVENT_CONTINUE) {
        const auto owner = mcdk::plugin_host::pluginIdOf(processVerdict.owner);
        throw std::runtime_error(
            processVerdict.result == MCDK_EVENT_VETO
                ? "插件 " + owner + " 接管游戏进程创建失败，启动中止"
                : "插件 " + owner + " 截停了游戏进程创建却没有交回进程（commit_process），启动中止"
        );
    } else {
        const DWORD creationFlags =
            CREATE_UNICODE_ENVIRONMENT | (useSafaiaLogs || laneLevel ? CREATE_SUSPENDED : 0);
        if (!CreateProcessW(
                nullptr,
                cmdUtf16.data(),
                nullptr,
                nullptr,
                TRUE, // 继承句柄
                creationFlags,
                gameEnvironment.data(),
                nullptr,
                &si,
                &pi
            )) {
            throw std::runtime_error("CreateProcessW failed");
        }
        processHandle.reset(pi.hProcess);
        primaryThreadHandle.reset(pi.hThread);
        pid = pi.dwProcessId;
    }
    nullInput.reset();
    nullOutput.reset();

    UniqueHandle gameJob;
    if (userConfig.automation.killGameWithMcdk) {
        gameJob.reset(CreateJobObjectW(nullptr, nullptr));
        JOBOBJECT_EXTENDED_LIMIT_INFORMATION limits{};
        limits.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
        if (gameJob.get() == nullptr
            || !SetInformationJobObject(gameJob.get(), JobObjectExtendedLimitInformation, &limits, sizeof(limits))
            || !AssignProcessToJobObject(gameJob.get(), processHandle.get())) {
            printColoredAtomic("[MCDK] 无法把游戏绑定到 mcdk，mcdk 异常退出时游戏可能残留", ConsoleColor::Yellow);
        }
    }

    // 插件交回的进程一律是挂起的，与 Safaia 模式共用「先就绪、再恢复」这一步。
    const bool startedSuspended = committed.has_value() || useSafaiaLogs || laneLevel.has_value();
    std::unique_ptr<SafaiaLogReceiver> safaiaReceiver;
    if (startedSuspended) {
        try {
            // Lane shim 必须赶在游戏入口点之前加载，所以在恢复主线程前排队。
            std::optional<mcdk::lane::ShimInjection> laneShim;
            if (laneLevel) {
                laneShim.emplace(
                    processHandle.get(),
                    primaryThreadHandle.get(),
                    pid,
                    mcdk::lane::shimPath(currentExecutableDirectory())
                );
            }
            if (useSafaiaLogs) {
                safaiaReceiver = std::make_unique<SafaiaLogReceiver>(pid);
                if (const auto error = safaiaReceiver->start()) {
                    throw std::system_error(error, "Failed to start the Safaia log receiver");
                }
                const auto endpoint = safaiaReceiver->localEndpoint();
                printColoredAtomic(
                    "[MCDK] Safaia log receiver listening on " + endpoint.address + ":"
                        + std::to_string(endpoint.port),
                    ConsoleColor::Cyan
                );
            }
            const DWORD previousCount = ResumeThread(primaryThreadHandle.get());
            if (previousCount == static_cast<DWORD>(-1)) {
                throw std::runtime_error("ResumeThread failed for the game launch");
            }
            // 恰好挂起一次才对：0 说明进程早已在跑，>1 说明恢复后仍然挂着。
            if (committed && previousCount != 1) {
                throw std::runtime_error(
                    "插件 " + committed->ownerId + " 交回的进程挂起计数为 " + std::to_string(previousCount)
                    + "，不符合接管契约（须以 CREATE_SUSPENDED 创建且只挂起一次），启动中止"
                );
            }
            if (laneShim) {
                laneShim->waitArmed(std::chrono::seconds(15));
                printColoredAtomic(
                    "[MCDK] Lane " + std::string(mcdk::lane::levelName(*laneLevel)) + "："
                        + MCDevTool::Utils::pathToGenericUtf8(userConfig.automation.laneRoot) + "（入口 "
                        + MCDevTool::Utils::pathToGenericUtf8(userConfig.automation.laneEntry) + "）",
                    ConsoleColor::Cyan
                );
            }
        } catch (...) {
            if (safaiaReceiver) {
                safaiaReceiver->stop();
            }
            TerminateProcess(processHandle.get(), static_cast<UINT>(-1));
            WaitForSingleObject(processHandle.get(), INFINITE);
            throw;
        }
    }
#elif defined(__APPLE__)
    // 地址经环境变量传给游戏里的 AndroidDebugger.py。
    const auto ptvsdConfig = mcdk::resolvePtvsdConfig(userConfig.ptvsdDebugger);
    const bool debugging   = ptvsdConfig.enabled;
    if (debugging) {
        environment.setUtf8(L"MCDEV_PTVSD_IP", ptvsdConfig.ip);
        if (mcdk::getEnvIsPluginEnv()) {
            environment.setUtf8(L"MCDEV_PTVSD_WAIT", "10"); // 编辑器在端口打开后一两秒内就会附加
        }
        environment.setUtf8(L"MCDEV_PTVSD_PORT", std::to_string(ptvsdConfig.port));
        printColoredAtomic(
            "[MCDK] ptvsd 调试已启用: " + ptvsdConfig.ip + ":" + std::to_string(ptvsdConfig.port),
            ConsoleColor::Cyan
        );
    }
    const auto engineLogPath = MCDevTool::getAppDataPath() / "logs" / "engine.log";
    if (sessionRecord) {
        // 上次停止留下的记号不能算到这一次头上。
        (void)mcdk::takeSessionStopRequest(std::filesystem::current_path(), userConfig.automation.sessionName);
    }
    // 没有加载调试模组时无从得知存档开了没有，当作开着。
    const mcdk::detail::Multiplayer multiplayer(userConfig, [ipcServer, enableIPC, worldsOpened] {
        return !enableIPC ? 1 : ipcServer->getClientCount() > 0 ? worldsOpened->load() : 0;
    });

    const mcdk::detail::MacLaunchRequest request{
        .library     = exePath,
        .environment = std::move(environment).build(),
        .packs       = linkedPacks,
        .multiplayer = &multiplayer,
        .debugger    = debugging,
    };
    mcdk::detail::MacGame game(request, userConfig);

    const std::uint32_t pid = game.pid();
    printColoredAtomic(
        "[MCDK] 游戏 " + MCDevTool::gameVersionName(exePath) + "，数据目录 "
            + MCDevTool::Utils::pathToGenericUtf8(MCDevTool::getMinecraftDataPath()) + "，完整日志 "
            + MCDevTool::Utils::pathToGenericUtf8(engineLogPath),
        ConsoleColor::Cyan
    );
#else
#error "mcdk 目前支持 Windows 和 macOS"
#endif
    // 把进程 id 分发给 profiler、样式处理器与 MCP 服务
    session.onGameProcessStarted(pid);
    if (backgroundGuard) {
        backgroundGuard->armFor(std::chrono::minutes(3));
        backgroundGuard->start(static_cast<std::uint32_t>(pid));
    }
    if (sessionRecord) {
        sessionRecord->start(pid, mcdk::runtime::gameLifecycleStateName(session.gameLifecycle()->state()));
    }

    // 运行期子系统均已就绪、游戏进程已创建。
    mcdk::plugin_host::instance().advance(MCDK_STAGE_RUNTIME);

    MCDK_EMIT(mcdk::plugin_host::EventId::GameLaunchFinish, [&](auto& arena) {
        mcdk_ev_game_launch_finish payload{};
        payload.struct_size = static_cast<std::uint32_t>(sizeof(payload));
        payload.pid         = static_cast<std::uint32_t>(pid);
        payload.exe_path    = arena.hold(MCDevTool::Utils::pathToGenericUtf8(exePath));
        return payload;
    });

    if (hostBridgeTask.enabled()) {
        hostBridgeTask.setGameLifecycle(session.gameLifecycle());
        hostBridgeTask.setGameStateProvider([ipcServer, debugCapabilityEnabled] {
            return mcdk::HostBridgeGameState{
                .debugCapabilityEnabled = debugCapabilityEnabled,
                .gameIpcClientCount     = ipcServer->getClientCount(),
            };
        });
        hostBridgeTask.setSessionInfo({
            .mcdkPid                = mcdk::detail::currentProcessId(),
            .minecraftPid           = pid,
            .gameIpcPort            = enableIPC ? ipcServer->getPort() : std::uint16_t{0},
            .debugCapabilityEnabled = debugCapabilityEnabled,
            .projectRoot            = std::filesystem::current_path(),
            .worldName              = userConfig.world.name,
            .worldFolderName        = userConfig.world.folderName,
            .worldRuntimePath =
                MCDevTool::getMinecraftWorldsPath() / std::filesystem::u8path(userConfig.world.folderName),
            .worldSourcePath = mcdk::resolveWorldSourcePath(userConfig.world.source),
        });
    }
    hostBridgeTask.start();

#ifdef _WIN32
    // 父进程不需要写端
    outWrite.reset();
    errWrite.reset();
#endif

    auto logHandlers = createGameLogHandlers(needLogBuffer, logBuffer, errBuffer);

    // ===================== 用户配置后置处理 =====================
#ifdef _WIN32
    if (safaiaReceiver) {
        safaiaReceiver->setLineHandlers(logHandlers.output, logHandlers.traceback);
    }
#endif
    // 是否过滤非Python输出
    bool filterPython = userConfig.includeDebugMod;
    // 调试器端口（0为不启用）
    int debuggerPort = mcdk::getEnvDebuggerPort();
    if (debuggerPort == 0) {
        if (userConfig.modPcDebugger.enabled) {
            debuggerPort = userConfig.modPcDebugger.port;
        }
    }

#ifdef __APPLE__
    mcdk::detail::EngineLogFilter engineLog(logHandlers.output, logHandlers.traceback, filterPython, engineLogPath);
    if (multiplayer.host()) {
        // 等游戏回答时不能停下读日志，另起线程。
        engineLog.onDisconnected([pid] {
            std::thread([pid] { mcdk::detail::rejoinHost(static_cast<int>(pid)); }).detach();
        });
    }
#endif
    // 启动两个线程并行读取（避免任何死锁）
    PipeReaderThreads pipeReaders;
#ifdef _WIN32
    if (!useSafaiaLogs) {
        pipeReaders.start(outRead.get(), errRead.get(), filterPython, logHandlers.output, logHandlers.traceback);
    }
#else
    pipeReaders.start(
        game.standardOutput(),
        game.standardError(),
        false,
        [&engineLog](std::string line) { engineLog.addOutput(std::move(line)); },
        [&engineLog](std::string line) { engineLog.addError(std::move(line)); }
    );
#endif

    if (debuggerPort > 0) {
        // 尝试启动mcdbg调试器附加（在官方调试器之前的历史产物）
        debuggerAttachToProcess(pid, debuggerPort);
    }

    if (enableAnyHotReload && modDirList != nullptr) {
        std::cout << "[HotReload] Watchers\n";
        // 自动化会话的窗口多半不在前台，等焦点就永远不会重载。
        const bool requireForeground = userConfig.automation.sessionName.empty() || userConfig.automation.interactive;
        pyReloadTask.setRequireForeground(requireForeground);
        uiReloadTask.setRequireForeground(requireForeground);
        shaderReloadTask.setRequireForeground(requireForeground);
        materialReloadTask.setRequireForeground(requireForeground);
        particleReloadTask.setRequireForeground(requireForeground);
        if (modDirList) {
            for (const auto& modDirConfig : *modDirList) {
                if (modDirConfig.hotReload) {
                    std::cout << "  Mods     " << modDirConfig.getAbsoluteU8String() << "\n";
                }
            }
        }

        if (enablePyHotReload) {
            pyReloadTask.setProcessId(pid);
            pyReloadTask.setModDirs(std::vector<std::filesystem::path>(hotReloadDirs));
            pyReloadTask.start();
        }

        if (enableUiHotReload && !hotReloadUiDirs.empty()) {
            for (const auto& uiDir : hotReloadUiDirs) {
                std::cout << "  JsonUi   " << MCDevTool::Utils::pathToGenericUtf8(uiDir) << "\n";
            }
            uiReloadTask.setProcessId(pid);
            uiReloadTask.setModDirs(std::move(hotReloadUiDirs));
            uiReloadTask.start();
        }

        if (enableShaderHotReload && !hotReloadShaderDirs.empty()) {
            for (const auto& shaderDir : hotReloadShaderDirs) {
                std::cout << "  Shaders  " << MCDevTool::Utils::pathToGenericUtf8(shaderDir) << "\n";
            }
            shaderReloadTask.setProcessId(pid);
            shaderReloadTask.setModDirs(std::move(hotReloadShaderDirs));
            shaderReloadTask.start();
        }

        if (enableMaterialHotReload && !hotReloadMaterialDirs.empty()) {
            for (const auto& materialDir : hotReloadMaterialDirs) {
                std::cout << "  Material " << MCDevTool::Utils::pathToGenericUtf8(materialDir) << "\n";
            }
            materialReloadTask.setProcessId(pid);
            materialReloadTask.setModDirs(std::move(hotReloadMaterialDirs));
            materialReloadTask.start();
        }

        if (enableParticleHotReload && !hotReloadParticleDirs.empty()) {
            for (const auto& particleDir : hotReloadParticleDirs) {
                std::cout << "  Particle " << MCDevTool::Utils::pathToGenericUtf8(particleDir) << "\n";
            }
            particleReloadTask.setProcessId(pid);
            particleReloadTask.setModDirs(std::move(hotReloadParticleDirs));
            particleReloadTask.start();
        }
    }
    styleProcessor.start();
#ifdef _WIN32
    // 等待子进程退出（子进程退出后会关闭写端，使 ReadFile 返回
    // ERROR_BROKEN_PIPE）
    if (safaiaReceiver) {
        constexpr DWORD safaiaTicksPerSecond = 20;
        constexpr DWORD safaiaTickMilliseconds = 1000 / safaiaTicksPerSecond;
        while (true) {
            const auto waitResult = WaitForSingleObject(processHandle.get(), safaiaTickMilliseconds);
            safaiaReceiver->poll();
            if (waitResult == WAIT_OBJECT_0) {
                break;
            }
            if (waitResult == WAIT_FAILED) {
                throw std::system_error(
                    static_cast<int>(GetLastError()),
                    std::system_category(),
                    "WaitForSingleObject failed while polling Safaia"
                );
            }
        }
        safaiaReceiver->stop();
    } else {
        WaitForSingleObject(processHandle.get(), INFINITE);
    }

    DWORD minecraftExitCode = 0;
    if (!GetExitCodeProcess(processHandle.get(), &minecraftExitCode)) {
        minecraftExitCode = static_cast<DWORD>(-1);
    }
#else
    std::uint32_t minecraftExitCode = game.wait([&] {
        worldsOpened->store(0); // 从现在起不再接受加入
        // 停在断点上的游戏不处理退出请求，先放开它。
        if (debugging && ipcServer->getClientCount() > 0) {
            (void)ipcServer->requestJsonValue("release_debugger", nlohmann::json::object(), 2000);
        }
    });
    if (minecraftExitCode != 0) {
        printColoredAtomic(
            "[MCDK] 游戏没有正常退出（" + std::to_string(minecraftExitCode) + "），原因见 "
                + MCDevTool::Utils::pathToGenericUtf8(engineLogPath),
            ConsoleColor::Red
        );
    }
    if (sessionRecord
        && mcdk::takeSessionStopRequest(std::filesystem::current_path(), userConfig.automation.sessionName)) {
        minecraftExitCode = SessionStopExitCode;
    }
#endif
    if (const auto transition = session.gameLifecycle()->onMinecraftExited()) {
        mcdk::emitGameStateChanged(*transition);
    }
    MCDK_EMIT(mcdk::plugin_host::EventId::GameExit, [&] {
        mcdk_ev_game_exit payload{};
        payload.struct_size = static_cast<std::uint32_t>(sizeof(payload));
        payload.pid         = static_cast<std::uint32_t>(pid);
        payload.exit_code   = static_cast<std::int32_t>(minecraftExitCode);
        return payload;
    });

    // 先让插件收到 SHUTDOWN 并终结，再拆运行期子系统：插件的 onShutdown 里
    // 可能还要用到它们。终结顺序见 docs/plugin-system/03-abi-reference.md §5。
    mcdk::plugin_host::instance().advance(MCDK_STAGE_SHUTDOWN);
    mcdk::plugin_host::instance().shutdown();

    // 插件已经全部终结，把运行期子系统从接口层解绑，释放那几个 shared_ptr。
    mcdk::plugin_host::unbindSession();

    if (backgroundGuard) {
        backgroundGuard->stop();
    }
    // 按依赖关系逆序停止全部子系统，顺序约束见 mcdk::runtime::Session::shutdown 的实现
    session.shutdown(minecraftExitCode);

    // 等待读线程退出并关闭读端句柄
    pipeReaders.join();
#ifdef __APPLE__
    engineLog.finish();
#endif
    // 放在最后：记录变成 exited 时端口已释放，同名会话可以马上重开。
    if (sessionRecord) {
        sessionRecord->finish(minecraftExitCode);
    }
    return {.started = true, .exitCode = minecraftExitCode};
}
