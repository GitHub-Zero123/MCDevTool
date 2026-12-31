#include <mcdk/cli.hpp>

#ifdef _MSC_VER
// 命令行代码不在性能路径上，按体积优化。CLI11 全部内联在这个编译单元里。
#pragma optimize("s", on)
#endif

#include <mcdk/application.hpp>
#include <mcdk/config.hpp>
#include <mcdk/console_output.hpp>
#include <mcdk/lane.hpp>
#include <mcdk/mcp_http_client.hpp>
#include <mcdk/mcp_tool_definitions.hpp>
#include <mcdk/mcp_tool_help.hpp>
#include <mcdk/plugin_declarations.hpp>
#include <mcdk/session_file.hpp>
#include <mcdk/session_log.hpp>

#include <algorithm>
#include <charconv>
#include <chrono>
#include <cstdio>
#include <exception>
#include <filesystem>
#include <format>
#include <fstream>
#include <iostream>
#include <iterator>
#include <functional>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

// 参数由 parse() 自己转成 UTF-8，CLI11 用不到 codecvt（它会带进上百 KB 的宽字符 locale 代码），
// 也用不到文件系统校验器。
#define CLI11_HAS_CODECVT 0
#define CLI11_HAS_FILESYSTEM 0
#include <CLI11.hpp>
#include <mcdevtool/env.h>
#include <mcdevtool/game_discovery.h>
#include <mcdevtool/utils.h>
#include <nlohmann/json.hpp>

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#else
#include <csignal>
#include <sys/wait.h>

#include <mcdevtool/macos.h>

#include "game_process/macos_game.hpp"
#include "game_process/macos_multiplayer.hpp"
#include "game_process/platform.hpp"
#include "macos_games.hpp"
#endif

namespace {
    namespace fs = std::filesystem;
    using Clock  = std::chrono::steady_clock;
    using Json   = nlohmann::ordered_json;

    enum ExitCode : int {
        ExitOk         = 0,
        ExitUsage      = 2,
        ExitConfig     = 3,
        ExitLaunch     = 4,
        ExitGameFailed = 5,
        ExitTimeout    = 6,
        ExitToolError  = 7,
    };

    constexpr auto ExitCodeHelp = "退出码：\n"
                                  "  0  成功\n"
                                  "  2  用法错误：命令、参数、工具名或工具的顶层参数名写错，stderr 会指出对应的 help\n"
                                  "  3  配置错误，或找不到可用的会话\n"
                                  "  4  启动失败（含 MCP 端口被占用、被插件否决）\n"
                                  "  5  游戏不是由 mcdk stop 结束的（自行退出、窗口被关闭或崩溃）\n"
                                  "  6  等待超时\n"
                                  "  7  工具调用返回错误，包括工具自己校验参数失败（如 mc_input 的步骤字段写错），原因同时写到 stderr";

    constexpr auto LaneHelp =
        "隔离会话（--session）使用 Lane：\n"
#ifdef __APPLE__
        "  每个会话有自己的数据目录，启动时交给游戏，包、存档、日志都放在里面。\n"
        "  目录的路径里有中文时，游戏经由链接 ~/.mcdk-lanes/<槽位> 访问它，数据本身仍在 Lane 目录里。\n"
        "  和下面的级别说明不同：设置只在创建 Lane 时复制一份，不会写回；日志总是独享；addons 只共享存档。\n"
#else
        "  mcdk 在游戏入口点之前注入 mcdev-lane-shim.dll，让游戏取到的 AppData 指向 Lane 目录。\n"
        "  这不是沙盒，游戏仍能访问其他路径；它只决定游戏把数据读写在哪里。\n"
        "  shim 没装上时游戏会被直接结束，不会在未隔离的状态下运行。\n"
        "  游戏的模组加载器写死了 AppData 必须是 5 段路径，所以游戏经由入口联接\n"
        "  %USERPROFILE%\\.mcdk-lanes\\<槽位> 访问 Lane 目录，数据本身仍在 Lane 目录里。\n"
        "  槽位按需复用，数量不超过同时运行的实例数，空闲槽位的联接会被自动摘掉。\n"
#endif
        "\n"
        "级别（--lane，默认 worlds）：\n"
        "  addons  只独享包目录。存档、设置、日志目录通过联接共享真实数据；会话的存档建在真实存档目录里，\n"
        "          文件夹名和游戏里的显示名都带 __<会话名> 后缀，mcdk lane remove 时一并删除\n"
        "  worlds  独享包目录、存档和日志，各会话可以使用同名存档互不冲突。设置目录仍共享\n"
        "  full    整个数据目录独享，从空白开始，不读写你的真实设置\n"
        "  addons、worlds 级别里，数据目录顶层的零散文件（如 deviceid.txt、mcp.log）在创建 Lane 时复制一份，之后各写各的。\n"
        "  旧版本建的 worlds Lane 里日志目录是联接，下次启动时只摘掉联接、改成独享，不会删到真实日志。\n"
        "\n"
        "怎么选：\n"
        "  一般用默认的 worlds：存档、日志互不冲突，删除 Lane 不留残留；代价是游戏里改的设置会写回真实设置。\n"
        "  测试会改设置，或要求完全干净、可复现时用 full（从默认设置开始）。\n"
        "  只有测试必须用到已有的真实存档时才用 addons；它的存档列表就是真实存档，不要在游戏里删存档。\n"
        "\n"
        "生命周期（类似容器）：\n"
        "  run 创建或沿用 Lane 并启动；stop 只结束进程，Lane 和存档保留，下次同名 run 接着用；\n"
        "  mcdk lane remove 删除 Lane 及其数据；mcdk ps --prune 清理已结束会话的记录。\n"
        "  这些都由调用方（通常是 AI）按需执行，mcdk 不会自动删除任何数据。\n"
        "\n"
        "Lane 目录（--lane-root）：\n"
        "  默认 <project>/.mcdev/lanes/<会话名>，并自动生成 .mcdev/lanes/.gitignore。\n"
        "  工程目录本身就是包（里面有 manifest.json）时，改在上级目录的 .mcdev/lanes/<工程目录名>/<会话名>。\n"
        "  建议放在对应的工程或 worktree 目录下，让数据跟着代码走；不要放进系统临时目录。\n"
        "  addons、worlds 级别里有指向真实游戏数据的目录联接，删除 Lane 请用 mcdk lane remove，\n"
        "  不要手动删除，部分工具（如 Windows PowerShell 5.1 的 Remove-Item -Recurse）会顺着联接删到真实数据。\n"
        "\n";

    constexpr auto WorkflowHelp =
        "注意：不带任何参数的 mcdk 是给编辑器用的交互式启动，会以前台、不隔离的方式直接启动游戏，\n"
        "并可能按配置重置存档。自动化请始终使用 mcdk run。\n"
        "\n"
        "测试流程：启动一次，反复迭代\n"
        "  mcdk run --session t --detach --reuse   启动会话；已在运行且配置相同时直接复用\n"
        "  mcdk wait --session t                   阻塞到玩家进入存档\n"
        "  mcdk logs --session t                   看最新日志并拿到游标，末行 [logs] next=N\n"
        "  改代码后 mcdk call reload_scripts       同步重载改过的 py，返回重载与失败的模块\n"
        "                                          （自动热更新默认关闭，需要时 run 加 --hot-reload）\n"
        "  mcdk logs --session t --since N         只看游标之后的新日志，可加 --errors、--grep\n"
        "  不要每个小测试都重启游戏；整轮工作结束后再 mcdk stop。\n"
        "\n"
        "重载存档：\n"
        "  一次改了很多 py 时，模块逐个重载，可能读到彼此的新旧版本而报错，这不是代码本身的问题。\n"
        "  此时重载存档，不要为了让热更新通过往代码里加 getattr、try 之类的兜底。\n"
        "  先记下 mcdk ps 里的 readyCount=R，mcdk call reload_game，再 mcdk wait --after R。\n"
        "\n"
        "日志：\n"
        "  长时间运行的日志很大，不要整段读取。用 logs 的游标增量读，用 --grep/--regex/--errors 过滤；\n"
        "  要等某行出现时用 logs --wait-for <正则> --timeout <秒> 阻塞。\n"
        "\n"
        "后台模式（run --background）：\n"
        "  游戏窗口不激活、待在其他窗口之下，不碰前台和鼠标，适合自动化期间用户继续做自己的事。\n"
#ifdef __APPLE__
        "  mc_input 不动真实的鼠标键盘，转视角用 turn（按角度）或 look（按鼠标位移）。\n"
#else
        "  mc_input 只能 post；视角用 turn 步骤（按角度），不能用 look。\n"
#endif
        "\n"
        "脚本化：\n"
        "  多步、重复或需要判断结果的测试，可以写 Python、PowerShell 等脚本串起 mcdk 命令。\n"
        "  每个命令都阻塞到完成或超时，用退出码判断结果；会话信息、call 的结果、logs --json 都是 JSON。\n"
        "  脚本放在工程目录里，每一步都设超时。\n"
        "\n";

    // 调用方写错了命令、参数或工具。带上应该查看的帮助主题，空表示 mcdk help。
    class UsageError : public std::runtime_error {
    public:
        UsageError(const std::string& message, std::string topic)
        : std::runtime_error(message),
          mTopic(std::move(topic)) {}

        [[nodiscard]] const std::string& topic() const noexcept { return mTopic; }

    private:
        std::string mTopic;
    };

    int reportUsage(const std::string& message, const std::string& topic) {
        std::cerr << "[ERROR] " << message << '\n'
                  << "用法见 mcdk help" << (topic.empty() ? std::string{} : " " + topic) << '\n';
        return ExitUsage;
    }

    std::size_t editDistance(std::string_view a, std::string_view b) {
        std::vector<std::size_t> row(b.size() + 1);
        for (std::size_t j = 0; j <= b.size(); ++j) {
            row[j] = j;
        }
        for (std::size_t i = 1; i <= a.size(); ++i) {
            std::size_t diagonal = row[0];
            row[0]               = i;
            for (std::size_t j = 1; j <= b.size(); ++j) {
                const auto above = row[j];
                row[j] = std::min({row[j] + 1, row[j - 1] + 1, diagonal + (a[i - 1] == b[j - 1] ? 0 : 1)});
                diagonal = above;
            }
        }
        return row[b.size()];
    }

    // 与 word 最接近的候选，差得太远时不猜。
    std::string closestName(std::string_view word, const std::vector<std::string>& candidates) {
        std::string best;
        std::size_t bestDistance = std::max<std::size_t>(2, word.size() / 3) + 1;
        for (const auto& candidate : candidates) {
            const auto distance = editDistance(word, candidate);
            if (distance < bestDistance) {
                best         = candidate;
                bestDistance = distance;
            }
        }
        return best;
    }

    std::string suggestion(std::string_view word, const std::vector<std::string>& candidates) {
        const auto best = closestName(word, candidates);
        return best.empty() ? std::string{} : "，是不是 " + best + "？";
    }

    std::string joinNames(const std::vector<std::string>& names) {
        std::string text;
        for (const auto& name : names) {
            text += (text.empty() ? "" : "、") + name;
        }
        return text;
    }

    constexpr auto DefaultSessionName = "default";
    constexpr auto PollInterval       = std::chrono::milliseconds(200);

    struct RunOptions {
        std::string              project;
        std::string              config;
        std::string              session;
        std::vector<std::string> overrides;
        bool                     detach = false;
        std::string              lane;
        std::string              laneRoot;
        fs::path                 laneRootPath; // 已按调用者目录解析
        std::string              logFile;      // --detach 拉起的后台实例自己写轮转日志
        bool                     reuse      = false;
        bool                     background = false;
        bool                     hotReload  = false;
        std::string              join; // 要加入的会话，仅 macOS
        std::string              fingerprint;
    };

    fs::path laneRootFor(const RunOptions& options);

    // 本次启动的参数，写进会话记录；--reuse 不能复用时据此说清哪里不同。
    Json launchSummary(const RunOptions& options, const fs::path& configPath) {
        Json summary{
            {"config", MCDevTool::Utils::pathToGenericUtf8(configPath)},
            {"set", options.overrides},
            {"lane", options.lane.empty() ? std::string("worlds") : options.lane},
            {"laneRoot",
             options.session.empty() ? std::string{} : MCDevTool::Utils::pathToGenericUtf8(laneRootFor(options))},
            {"background", options.background},
            {"hotReload", options.hotReload},
        };
        if (!options.join.empty()) {
            summary["join"] = options.join;
        }
        return summary;
    }

    std::string describeLaunchDifference(const std::string& recorded, const Json& current) {
        const auto  previous = Json::parse(recorded, nullptr, false);
        std::string text;
        if (previous.is_object()) {
            for (const auto& [key, value] : current.items()) {
                if (previous.value(key, Json()) != value) {
                    text += "  " + key + "：运行中 " + previous.value(key, Json()).dump() + "，本次 " + value.dump() + "\n";
                }
            }
        }
        return text.empty() ? "  启动参数相同，配置文件内容已改动\n" : text;
    }

    // “1280x720”“-20,40”这样的两个整数，写错时返回空。
    std::optional<std::pair<int, int>> twoNumbers(std::string_view text, char separator) {
        const auto* const   end = text.data() + text.size();
        std::pair<int, int> numbers;
        const auto          first = std::from_chars(text.data(), end, numbers.first);
        if (first.ec != std::errc{} || first.ptr == end || *first.ptr != separator) {
            return std::nullopt;
        }
        const auto second = std::from_chars(first.ptr + 1, end, numbers.second);
        if (second.ec != std::errc{} || second.ptr != end) {
            return std::nullopt;
        }
        return numbers;
    }

    // 配置文件内容与影响启动结果的参数。相同才允许 --reuse 复用正在运行的会话。
    std::string runFingerprint(const RunOptions& options, const fs::path& configPath) {
        std::string material;
        if (std::ifstream input(configPath, std::ios::binary); input) {
            material.assign(std::istreambuf_iterator<char>(input), {});
        }
        for (const auto& expression : options.overrides) {
            material += '\0' + expression;
        }
        material += '\0' + (options.lane.empty() ? std::string("worlds") : options.lane);
        material += '\0' + MCDevTool::Utils::pathToGenericUtf8(options.laneRootPath);
        if (options.background) {
            material += std::string_view("\0background", 11);
        }
        if (options.hotReload) {
            material += std::string_view("\0hot-reload", 11);
        }
        if (!options.join.empty()) {
            material += std::string_view("\0join", 5);
            material += options.join;
        }
        std::uint64_t hash = 14695981039346656037ull;
        for (const unsigned char c : material) {
            hash = (hash ^ c) * 1099511628211ull;
        }
        return std::format("{:016x}", hash);
    }

    // 只建自己的 .gitignore，不碰上层已有的。
    void ensureIgnored(const fs::path& directory) {
        fs::create_directories(directory);
        const auto ignore = directory / ".gitignore";
        if (!fs::exists(ignore)) {
            std::ofstream(ignore, std::ios::binary) << "*\n";
        }
    }

    // Lane 目录；--lane-root 未给时用工程里的默认位置。
    fs::path laneRootFor(const RunOptions& options) {
        return options.laneRootPath.empty() ? mcdk::lane::defaultRoot(fs::current_path(), options.session)
                                            : options.laneRootPath;
    }

    struct SessionOptions {
        std::string project;
        std::string session;
        int         timeoutSeconds = 0;
    };

    void printJson(const Json& json) {
        std::cout << json.dump(2, ' ', false, Json::error_handler_t::replace) << '\n';
    }

    void enterProject(const std::string& project) {
        if (project.empty()) {
            return;
        }
        const auto path = fs::u8path(project);
        if (!fs::is_directory(path)) {
            throw std::runtime_error("项目目录不存在：" + project);
        }
        fs::current_path(path);
    }

    Json sessionToJson(const mcdk::SessionRecord& record) {
        auto json     = mcdk::sessionRecordToJson(record);
        json["state"] = mcdk::effectiveSessionState(record);
        return json;
    }

    // 未指定名称时，运行中的会话恰好只有一个才算明确。
    mcdk::SessionRecord resolveSession(const std::string& name) {
        const auto project = fs::current_path();
        if (!name.empty()) {
            auto record = mcdk::readSessionRecord(mcdk::sessionRecordPath(project, name));
            if (!record) {
                throw std::runtime_error("会话不存在：" + name);
            }
            return std::move(*record);
        }
        auto records = mcdk::listSessionRecords(project);
        std::erase_if(records, [](const auto& record) { return !mcdk::isSessionAlive(record); });
        if (records.empty()) {
            throw std::runtime_error("没有运行中的会话");
        }
        if (records.size() > 1) {
            std::string names;
            for (const auto& record : records) {
                names += (names.empty() ? "" : ", ") + record.name;
            }
            throw std::runtime_error("有多个运行中的会话，请用 --session 指定：" + names);
        }
        return std::move(records.front());
    }

    // 同名会话还在运行时拒绝，否则清掉上次的记录。
    void claimSessionName(const std::string& name) {
        const auto path = mcdk::sessionRecordPath(fs::current_path(), name);
        if (const auto record = mcdk::readSessionRecord(path); record && mcdk::isSessionAlive(*record)) {
            throw std::runtime_error(
                startedByEditor(*record)
                    ? "会话 " + name
                          + " 是从编辑器启动的，正在运行。直接用 mcdk call 操作它，或者加 --session <名字> 另开一个"
                    : "会话已在运行：" + name + "。继续使用它请加 --reuse，或先 mcdk stop"
            );
        }
        std::error_code error;
        fs::remove(path, error);
    }

#ifdef __APPLE__
    // 要加入的那个游戏的中转端口。default 也指不带参数启动的 mcdk，它没有会话记录。
    std::uint16_t relayPortOf(const std::string& name) {
        const auto deadline = Clock::now() + std::chrono::seconds(10);
        while (true) {
            const auto record = mcdk::readSessionRecord(mcdk::sessionRecordPath(fs::current_path(), name));
            const bool alive  = record && mcdk::isSessionAlive(*record);
            if (!alive && name != DefaultSessionName) {
                throw std::runtime_error("要加入的会话没有在运行：" + name);
            }
            const auto port = alive ? mcdk::detail::hostRelayPort(*record)
                                    : mcdk::detail::hostRelayPort(MCDevTool::MacOS::homeDirectory());
            if (port != 0) {
                return port;
            }
            // 主机刚启动时端口还没写出来。
            if (!alive || Clock::now() > deadline) {
                throw std::runtime_error("会话 " + name + " 没有打开自己的存档，加入不了");
            }
            std::this_thread::sleep_for(PollInterval);
        }
    }
#endif

    mcdk::UserConfig loadRunConfig(const RunOptions& options, const fs::path& configPath) {
        auto config                        = mcdk::loadUserConfig(configPath, options.overrides);
        config.mcpServer.required          = true;
        config.automation.killGameWithMcdk = true;
        config.automation.sessionName      = options.session.empty() ? DefaultSessionName : options.session;
        config.automation.configFingerprint = options.fingerprint;
        config.automation.launchSummary     = launchSummary(options, configPath).dump();
        // 自动化默认不自动热更新：代码何时生效由 reload_scripts 决定，同一工程的多个会话也不会被一次保存一起带动。
        if (!options.hotReload) {
            config.hotReload.mods      = false;
            config.hotReload.ui        = false;
            config.hotReload.shaders   = false;
            config.hotReload.materials = false;
            config.hotReload.particles = false;
        }
        if (options.background) {
            config.automation.background        = true;
            config.mcpServer.preferPostInput    = true;
            config.mcpServer.requirePostInput   = true;
            config.windowStyle.alwaysOnTop      = false;
        }

#ifdef __APPLE__
        if (!options.join.empty()) {
            config.multiplayer.joinPort = relayPortOf(options.join);
            config.multiplayer.guestTag = options.session;
        }
#endif

        if (!options.session.empty()) {
            // 隔离会话：数据目录按 Lane 级别隔离，端口和输入也归自己。
            const auto level = mcdk::lane::parseLevel(options.lane.empty() ? "worlds" : options.lane);
            if (!level) {
                throw std::runtime_error("--lane 只能是 addons、worlds 或 full：" + options.lane);
            }
            config.automation.laneLevel = *level;
            config.automation.laneRoot  = laneRootFor(options);
            // 包只链接到 Lane 自己的包目录，存档里不放任何联接，不受配置影响。
            config.packLinkMode = mcdk::PackLinkMode::Global;
            // addons 级别的存档目录与其他实例共享，用会话名区分。
            if (*level == mcdk::lane::Level::Addons) {
                config.world.folderName += "__" + options.session;
                config.world.name += "__" + options.session; // 游戏里的存档列表靠显示名区分
            }
            config.mcpServer.enabled   = true;
            config.mcpServer.preferPostInput = true;
            const bool portSpecified   = std::ranges::any_of(options.overrides, [](std::string_view expression) {
                return expression.starts_with("mcp_server_config.server_port=");
            });
            if (!portSpecified) {
                config.mcpServer.serverPort = mcdk::allocateLocalPort(config.mcpServer.serverIp);
            }
        }

        // 提前定下游戏路径，否则 startGame 会询问用户并写回配置。
        if (!fs::is_regular_file(config.gameExecutablePath)) {
            const auto& discovered = MCDevTool::autoMatchGameExePaths();
            if (discovered.empty()) {
                throw std::runtime_error(mcdk::noGameMessage());
            }
            config.gameExecutablePath = discovered.front();
#ifdef __APPLE__
            std::cout << "[MCDK] 配置中的游戏版本没有导入，本次使用最新版本："
                      << MCDevTool::gameVersionName(config.gameExecutablePath) << '\n';
#else
            std::cout << "[MCDK] 配置中的游戏路径无效，本次使用最新版本："
                      << MCDevTool::Utils::pathToGenericUtf8(config.gameExecutablePath) << '\n';
#endif
        }
        return config;
    }

    int runForeground(const RunOptions& options, const fs::path& configPath) {
        // 管道下 stdout 默认全缓冲，调用方会读不到实时日志。
        std::setvbuf(stdout, nullptr, _IONBF, 0);

        mcdk::UserConfig config;
        // 入口槽位要占到游戏退出为止。
        std::optional<mcdk::lane::EntrySlot> laneEntry;
        try {
            config = loadRunConfig(options, configPath);
            if (config.automation.laneLevel) {
                const auto& laneRoot = config.automation.laneRoot;
                mcdk::cli::enterLane(
                    config,
                    options.laneRootPath.empty() ? laneRoot.parent_path() : laneRoot,
                    laneEntry
                );
            }
#ifdef __APPLE__
            if (config.multiplayer.joinPort == 0) {
                mcdk::detail::claimWorld(config, config.automation.sessionName);
            }
#endif
        } catch (const std::exception& exception) {
            std::cerr << "[ERROR] " << exception.what() << '\n';
            return ExitConfig;
        }

        try {
            const auto result = mcdk::runGame(config);
            if (!result.started) {
                std::cerr << "[ERROR] 游戏启动被插件否决\n";
                return ExitLaunch;
            }
            if (result.exitCode != 0 && result.exitCode != mcdk::SessionStopExitCode) {
                std::cerr << std::format("[ERROR] 游戏异常退出，退出码 {:#010x}\n", result.exitCode);
                return ExitGameFailed;
            }
            return ExitOk;
        } catch (const std::exception& exception) {
            std::cerr << "[ERROR] " << exception.what() << '\n';
            return ExitLaunch;
        }
    }

    std::string sessionNameOf(const RunOptions& options) {
        return options.session.empty() ? std::string(DefaultSessionName) : options.session;
    }

    fs::path detachedLogPath(const RunOptions& options) {
        return mcdk::sessionsDirectory(fs::current_path()) / (sessionNameOf(options) + ".log");
    }

    // 后台实例的参数：和这次的一样，另外指定日志文件。
    std::vector<std::string>
    detachedArguments(const RunOptions& options, const fs::path& configPath, const fs::path& logPath) {
        using MCDevTool::Utils::pathToUtf8;
        std::vector<std::string> arguments{"run"};
        const auto               add = [&arguments](const char* option, const std::string& value) {
            if (!value.empty()) {
                arguments.insert(arguments.end(), {option, value});
            }
        };
        add("--config", pathToUtf8(configPath));
        add("--log-file", pathToUtf8(logPath));
        add("--session", options.session);
        for (const auto& expression : options.overrides) {
            add("--set", expression);
        }
        add("--lane", options.lane);
        add("--lane-root", pathToUtf8(options.laneRootPath));
        add("--join", options.join);
        if (options.background) {
            arguments.emplace_back("--background");
        }
        if (options.hotReload) {
            arguments.emplace_back("--hot-reload");
        }
        return arguments;
    }

    // 等后台实例写下会话记录，打印会话信息。它先退出了就返回它的退出码；exited 在它还运行时返回空。
    int awaitDetached(const RunOptions& options, std::uint32_t pid, const std::function<std::optional<int>()>& exited) {
        const auto recordPath = mcdk::sessionRecordPath(fs::current_path(), sessionNameOf(options));
        // 加入别人的存档时，后台实例要先等主机打开存档，最多 120 秒。
        const auto deadline = Clock::now() + std::chrono::seconds(options.join.empty() ? 60 : 150);
        int        exitCode = ExitTimeout;
        while (Clock::now() < deadline) {
            if (const auto record = mcdk::readSessionRecord(recordPath); record && record->mcdkPid == pid) {
                printJson(sessionToJson(*record));
                return ExitOk;
            }
            if (const auto code = exited()) {
                exitCode = *code;
                break;
            }
            std::this_thread::sleep_for(PollInterval);
        }
        if (exitCode != ExitOk) {
            // 原因在后台实例的日志里，把其中的错误行直接转出来，调用方不必再去翻日志。
            const auto    logPath = detachedLogPath(options);
            std::ifstream input(logPath, std::ios::binary);
            for (std::string line; std::getline(input, line);) {
                if (line.ends_with('\r')) {
                    line.pop_back();
                }
                if (line.starts_with("[ERROR]")) {
                    std::cerr << line << '\n';
                }
            }
            std::cerr << "[ERROR] 后台启动失败，完整日志见 " << MCDevTool::Utils::pathToGenericUtf8(logPath) << '\n';
        }
        return exitCode;
    }

#ifdef _WIN32
    // 按 CommandLineToArgvW 的规则转义。
    std::wstring quoteArgument(const std::wstring& argument) {
        std::wstring quoted = L"\"";
        std::size_t  slashes = 0;
        for (const wchar_t character : argument) {
            if (character == L'\\') {
                ++slashes;
                continue;
            }
            quoted.append(character == L'"' ? slashes * 2 + 1 : slashes, L'\\');
            slashes = 0;
            quoted.push_back(character);
        }
        quoted.append(slashes * 2, L'\\');
        quoted.push_back(L'"');
        return quoted;
    }

    std::wstring currentExecutablePath() {
        std::wstring path(32768, L'\0');
        path.resize(GetModuleFileNameW(nullptr, path.data(), static_cast<DWORD>(path.size())));
        return path;
    }

    int runDetached(const RunOptions& options, const fs::path& configPath) {
        const auto logPath = detachedLogPath(options);
        fs::create_directories(logPath.parent_path());

        auto command = quoteArgument(currentExecutablePath());
        for (const auto& argument : detachedArguments(options, configPath, logPath)) {
            command += L" " + quoteArgument(fs::u8path(argument).wstring());
        }

        // 后台实例自己把输出写进轮转日志，这里只给它 NUL。
        SECURITY_ATTRIBUTES inherit{sizeof(inherit), nullptr, TRUE};
        HANDLE log = CreateFileW(L"NUL", GENERIC_WRITE, FILE_SHARE_WRITE, &inherit, OPEN_EXISTING, 0, nullptr);
        HANDLE input = CreateFileW(L"NUL", GENERIC_READ, FILE_SHARE_READ, &inherit, OPEN_EXISTING, 0, nullptr);
        if (log == INVALID_HANDLE_VALUE || input == INVALID_HANDLE_VALUE) {
            throw std::runtime_error("无法打开 NUL 设备");
        }

        // 只继承这两个句柄。调用方的 stdout 管道一旦被后台实例持有，调用方会一直等到实例退出。
        HANDLE inherited[] = {log, input};
        SIZE_T attributeSize = 0;
        InitializeProcThreadAttributeList(nullptr, 1, 0, &attributeSize);
        std::vector<char> attributeBuffer(attributeSize);
        auto*             attributes = reinterpret_cast<LPPROC_THREAD_ATTRIBUTE_LIST>(attributeBuffer.data());
        if (!InitializeProcThreadAttributeList(attributes, 1, 0, &attributeSize)
            || !UpdateProcThreadAttribute(
                attributes, 0, PROC_THREAD_ATTRIBUTE_HANDLE_LIST, inherited, sizeof(inherited), nullptr, nullptr
            )) {
            throw std::runtime_error("无法配置后台 mcdk 的句柄继承");
        }

        STARTUPINFOEXW startup{};
        startup.StartupInfo.cb         = sizeof(startup);
        startup.StartupInfo.dwFlags    = STARTF_USESTDHANDLES;
        startup.StartupInfo.hStdInput  = input;
        startup.StartupInfo.hStdOutput = log;
        startup.StartupInfo.hStdError  = log;
        startup.lpAttributeList        = attributes;

        // 调用方所在的作业结束时，后台实例不应被一起杀掉。不允许脱离时退回普通方式。
        PROCESS_INFORMATION process{};
        for (const DWORD flags : {DWORD{CREATE_NO_WINDOW | CREATE_BREAKAWAY_FROM_JOB}, DWORD{CREATE_NO_WINDOW}}) {
            auto mutableCommand = command;
            if (CreateProcessW(
                    nullptr,
                    mutableCommand.data(),
                    nullptr,
                    nullptr,
                    TRUE,
                    flags | EXTENDED_STARTUPINFO_PRESENT,
                    nullptr,
                    nullptr,
                    &startup.StartupInfo,
                    &process
                )) {
                break;
            }
        }
        DeleteProcThreadAttributeList(attributes);
        CloseHandle(log);
        CloseHandle(input);
        if (process.hProcess == nullptr) {
            throw std::runtime_error("无法启动后台 mcdk");
        }
        CloseHandle(process.hThread);

        const int exitCode = awaitDetached(options, process.dwProcessId, [&process]() -> std::optional<int> {
            if (WaitForSingleObject(process.hProcess, 0) != WAIT_OBJECT_0) {
                return std::nullopt;
            }
            DWORD childExit = ExitLaunch;
            GetExitCodeProcess(process.hProcess, &childExit);
            return static_cast<int>(childExit);
        });
        CloseHandle(process.hProcess);
        return exitCode;
    }

    void terminateGame(const mcdk::SessionRecord& record) {
        // 游戏进程还没创建时结束 mcdk 自己。
        HANDLE game = OpenProcess(PROCESS_TERMINATE, FALSE, record.gamePid != 0 ? record.gamePid : record.mcdkPid);
        if (game != nullptr) {
            TerminateProcess(game, mcdk::SessionStopExitCode);
            CloseHandle(game);
        }
    }
#else
    int runDetached(const RunOptions& options, const fs::path& configPath) {
        const auto logPath = detachedLogPath(options);
        fs::create_directories(logPath.parent_path());

        auto arguments = detachedArguments(options, configPath, logPath);
        arguments.insert(arguments.begin(), mcdk::detail::currentExecutablePath().string());
        // 后台实例自成会话，自己把输出写进轮转日志；调用方的管道一个都不继承，否则调用方会一直等到实例退出。
        const int child = mcdk::detail::spawnProcess(arguments, {});
        return awaitDetached(options, static_cast<std::uint32_t>(child), [child]() -> std::optional<int> {
            int status = 0;
            if (::waitpid(child, &status, WNOHANG) != child) {
                return std::nullopt;
            }
            return WIFEXITED(status) ? WEXITSTATUS(status) : static_cast<int>(ExitLaunch);
        });
    }

    // 由运行中的 mcdk 让游戏存档退出：停在断点上的游戏要先放开，只有它做得到。
    void terminateGame(const mcdk::SessionRecord& record) {
        mcdk::requestSessionStop(fs::current_path(), record.name);
        if (record.mcdkPid > 1) {
            ::kill(static_cast<pid_t>(record.mcdkPid), SIGTERM);
        }
    }
#endif

    int runCommand(RunOptions options) {
        std::optional<mcdk::RotatingOutputCapture> capture;
        if (!options.logFile.empty()) {
            capture.emplace(fs::u8path(options.logFile));
        }
        fs::path configPath;
        try {
            if (!options.session.empty() && !mcdk::isValidSessionName(options.session)) {
                throw std::runtime_error("会话名只能包含字母、数字、_ 和 -：" + options.session);
            }
            if (options.session.empty() && (!options.lane.empty() || !options.laneRoot.empty())) {
                throw std::runtime_error("--lane 和 --lane-root 需要配合 --session 使用");
            }
            if (!options.join.empty() && (options.session.empty() || options.join == options.session)) {
                throw std::runtime_error("--join 需要配合 --session 使用，并且不能加入自己");
            }
            // --config 等相对路径相对调用者所在目录，要赶在切到 --project 之前解析。
            if (!options.config.empty()) {
                configPath = fs::absolute(fs::u8path(options.config));
            }
            if (!options.laneRoot.empty()) {
                options.laneRootPath = fs::absolute(fs::u8path(options.laneRoot));
            }
            enterProject(options.project);
            if (configPath.empty()) {
                configPath = fs::current_path() / ".mcdev.json";
            }
        } catch (const std::exception& exception) {
            std::cerr << "[ERROR] " << exception.what() << '\n';
            return ExitConfig;
        }

        if (const auto unknown = mcdk::unknownOverrideKeys(configPath, options.overrides); !unknown.empty()) {
            const auto known = mcdk::knownConfigKeys();
            std::vector<std::string> described;
            for (const auto& key : unknown) {
                const auto best = closestName(key, known);
                described.push_back(key + (best.empty() ? std::string{} : "（是不是 " + best + "）"));
            }
            return reportUsage("--set 的配置键不存在：" + joinNames(described), "run");
        }
        options.fingerprint = runFingerprint(options, configPath);
        const auto name     = sessionNameOf(options);
        if (options.reuse) {
            const auto record = mcdk::readSessionRecord(mcdk::sessionRecordPath(fs::current_path(), name));
            if (record && mcdk::isSessionAlive(*record) && !startedByEditor(*record)) {
                if (record->configFingerprint != options.fingerprint) {
                    std::cerr << "[ERROR] 会话 " << name << " 正在运行，但与本次启动不同，不能复用：\n"
                              << describeLaunchDifference(record->launch, launchSummary(options, configPath))
                              << "先 mcdk stop --session " << name << " 再启动\n";
                    return ExitConfig;
                }
                printJson(sessionToJson(*record));
                return ExitOk;
            }
        }
        try {
            claimSessionName(name);
            return options.detach ? runDetached(options, configPath) : runForeground(options, configPath);
        } catch (const std::exception& exception) {
            std::cerr << "[ERROR] " << exception.what() << '\n';
            return ExitLaunch;
        }
    }

#ifdef __APPLE__
    constexpr auto GameConfigKey = "macos_game_version";
#else
    constexpr auto GameConfigKey = "game_executable_path";
#endif

    // 本机找到的 modpc，新版本在前；标出工程配置当前用的是哪个。
    int gamesCommand(const SessionOptions& options) {
        enterProject(options.project);
        std::string configured;
        if (const auto config = mcdk::plugin_host::detail::readConfigJson(fs::current_path() / ".mcdev.json");
            config && config->is_object()) {
            configured = config->value(GameConfigKey, std::string{});
        }
        const auto& paths = MCDevTool::autoMatchGameExePaths();
#ifdef __APPLE__
        const auto configuredPath = MCDevTool::MacOS::gameLibrary(MCDevTool::MacOS::gamesDirectory() / configured);
#else
        const auto configuredPath = fs::u8path(configured);
#endif
        std::error_code ignored;
        auto            games = Json::array();
        for (std::size_t index = 0; index < paths.size(); ++index) {
            games.push_back({
                {"version", MCDevTool::gameVersionName(paths[index])},
                {"path", MCDevTool::Utils::pathToGenericUtf8(paths[index])},
                {"latest", index == 0},
                {"configured", !configured.empty() && fs::equivalent(paths[index], configuredPath, ignored)},
            });
        }
        printJson(Json{
            {"configured", configured.empty() ? Json() : Json(configured)},
            {"configuredExists", !configured.empty() && fs::is_regular_file(configuredPath, ignored)},
            {"games", std::move(games)},
        });
        if (paths.empty()) {
#ifdef _WIN32
            std::cerr << "[ERROR] 没有找到 modpc：各磁盘根目录下都没有 MCStudioDownload\\game\\MinecraftPE_Netease\n";
#else
            std::cerr << "[ERROR] " << mcdk::noGameMessage() << '\n';
#endif
            return ExitConfig;
        }
        return ExitOk;
    }

    int psCommand(const SessionOptions& options, bool all, bool prune) {
        enterProject(options.project);
        auto sessions = Json::array();
        for (const auto& record : mcdk::listSessionRecords(fs::current_path())) {
            const bool alive = mcdk::isSessionAlive(record);
            // Lane 还在时保留记录：lane remove 要靠它找到 addons 会话建在真实目录里的存档。
            const bool laneLeft = !record.laneRoot.empty() && fs::exists(fs::u8path(record.laneRoot));
            if (prune && !alive && !laneLeft) {
                const auto path = mcdk::sessionRecordPath(fs::current_path(), record.name);
                std::error_code ignored;
                fs::remove(path, ignored);
                for (const auto* suffix : {".log", ".log.1"}) {
                    fs::remove(mcdk::sessionsDirectory(fs::current_path()) / (record.name + suffix), ignored);
                }
                continue;
            }
            if (alive || all) {
                sessions.push_back(sessionToJson(record));
            }
        }
        printJson(sessions);
        return ExitOk;
    }

    int waitCommand(const SessionOptions& options, const std::string& target, std::optional<std::uint32_t> after) {
        enterProject(options.project);
        const auto wanted   = target == "exited" ? std::string(mcdk::SessionStateExited) : std::string(mcdk::SessionStateReady);
        const auto deadline = Clock::now() + std::chrono::seconds(options.timeoutSeconds);
        std::string lastError = "会话尚未出现";
        bool        seen      = false;
        while (true) {
            if (options.session.empty()) {
                auto records = mcdk::listSessionRecords(fs::current_path());
                std::erase_if(records, [](const auto& record) { return !mcdk::isSessionAlive(record); });
                if (records.size() > 1) {
                    resolveSession(options.session); // 抛出列出全部会话名的错误
                }
            }
            try {
                const auto record = resolveSession(options.session);
                seen              = true;
                const auto state  = mcdk::effectiveSessionState(record);
                // --after N：要等第 N 次之后的那次进入存档，用于重载存档后确认已重新进入。
                if (state == wanted && (!after || state != mcdk::SessionStateReady || record.readyCount > *after)) {
                    printJson(sessionToJson(record));
                    return ExitOk;
                }
                if (state == mcdk::SessionStateExited || state == mcdk::SessionStateLost) {
                    printJson(sessionToJson(record));
                    return ExitGameFailed;
                }
                lastError = "当前状态：" + state;
            } catch (const std::runtime_error& error) {
                // 会话可能正在启动，记录还没写出来。
                lastError = error.what();
            }
            if (Clock::now() >= deadline) {
                std::cerr << "[ERROR] 等待超时，" << lastError << '\n';
                return seen ? ExitTimeout : ExitConfig;
            }
            std::this_thread::sleep_for(PollInterval);
        }
    }

    int stopCommand(const SessionOptions& options, bool all) {
        enterProject(options.project);
        std::vector<mcdk::SessionRecord> targets;
        if (all) {
            targets = mcdk::listSessionRecords(fs::current_path());
            std::erase_if(targets, [](const auto& record) {
                if (!mcdk::isSessionAlive(record)) {
                    return true;
                }
                const bool skipped = startedByEditor(record);
                if (skipped) {
                    std::cerr << "保留从编辑器启动的 " << record.name << "，要结束它请用 mcdk stop --session "
                              << record.name << '\n';
                }
                return skipped;
            });
        } else {
            targets.push_back(resolveSession(options.session));
            if (options.session.empty() && startedByEditor(targets.front())) {
                throw std::runtime_error(
                    "运行中的 " + targets.front().name
                    + " 是从编辑器启动的，有人可能正在玩。确定要结束它请写明 --session " + targets.front().name
                );
            }
        }

        for (const auto& record : targets) {
            if (mcdk::isSessionAlive(record)) {
                terminateGame(record);
            }
        }

        // 等到 mcdk 进程结束，此时端口已释放，同名会话可以马上重开。
        const auto deadline = Clock::now() + std::chrono::seconds(options.timeoutSeconds);
        auto       stopped  = Json::array();
        for (const auto& target : targets) {
            const auto path    = mcdk::sessionRecordPath(fs::current_path(), target.name);
            auto       current = target;
            while (mcdk::isSessionAlive(current)) {
                if (Clock::now() >= deadline) {
                    std::cerr << "[ERROR] 等待会话退出超时：" << target.name
#ifdef __APPLE__
                              << "。再执行一次 mcdk stop 会强制结束它，最近的改动可能丢失"
#endif
                              << '\n';
                    return ExitTimeout;
                }
                std::this_thread::sleep_for(PollInterval);
                current = mcdk::readSessionRecord(path).value_or(current);
            }
            // 循环里最后读到的可能是退出前的记录，mcdk 写完 exited 才退出，此时再读一次。
            current = mcdk::readSessionRecord(path).value_or(current);
            if (current.gamePid == 0 && current.state != mcdk::SessionStateExited) {
                // 游戏还没创建，mcdk 直接结束了，没有人写最后的状态。
                current.state    = mcdk::SessionStateExited;
                current.exitCode = mcdk::SessionStopExitCode;
                mcdk::writeSessionRecord(path, current);
            }
            stopped.push_back(sessionToJson(current));
        }
        printJson(stopped);
        return ExitOk;
    }

    int laneRemoveCommand(const SessionOptions& options, const std::string& rootOption) {
        const auto custom = rootOption.empty() ? fs::path{} : fs::absolute(fs::u8path(rootOption));
        enterProject(options.project);
        const auto record = mcdk::readSessionRecord(mcdk::sessionRecordPath(fs::current_path(), options.session));
        if (record && mcdk::isSessionAlive(*record)) {
            throw std::runtime_error("会话仍在运行，先 mcdk stop --session " + options.session);
        }
        const auto root = custom.empty() ? mcdk::lane::defaultRoot(fs::current_path(), options.session) : custom;
        if (!fs::exists(root)) {
            std::cerr << "[ERROR] Lane 不存在：" << MCDevTool::Utils::pathToGenericUtf8(root) << '\n';
            return ExitConfig;
        }
        const bool addons = mcdk::lane::readLevel(root) == mcdk::lane::Level::Addons;
        mcdk::lane::remove(root);
        // 顺带摘掉空闲槽位的入口，其中可能有指向刚删除目录的。
        mcdk::lane::sweepEntries(mcdk::lane::defaultEntryDirectory());
        Json result{{"removed", MCDevTool::Utils::pathToGenericUtf8(root)}};

        // addons 的存档建在真实存档目录里，名字带 __<会话名>。只删这一个，不顺着联接。
        if (addons) {
            const auto suffix = "__" + options.session;
            if (record && record->worldFolderName.ends_with(suffix)) {
                const auto world = MCDevTool::getMinecraftWorldsPath() / fs::u8path(record->worldFolderName);
                if (fs::is_directory(world) && !MCDevTool::isLink(world)) {
                    MCDevTool::removeAllNoFollow(world);
                    result["removedWorld"] = MCDevTool::Utils::pathToGenericUtf8(world);
                }
            } else if (!record) {
                std::cerr << "[WARN] 找不到会话记录，真实存档目录里名字以 " << suffix << " 结尾的存档需要手动删除\n";
            }
        }
        printJson(result);
        return ExitOk;
    }

    Json readCallArguments(const std::string& text, const std::string& file) {
        if (!text.empty() && !file.empty()) {
            throw CLI::ValidationError("--args 与 --args-file 只能选一个");
        }
        std::string content = text;
        if (!file.empty()) {
            std::ifstream input(fs::u8path(file), std::ios::binary);
            if (!input) {
                throw std::runtime_error("无法读取参数文件：" + file);
            }
            content.assign(std::istreambuf_iterator<char>(input), std::istreambuf_iterator<char>());
        }
        if (content.empty()) {
            return Json::object();
        }
        auto arguments = Json::parse(content, nullptr, false);
        if (!arguments.is_object()) {
            throw UsageError("工具参数必须是 JSON 对象：" + content.substr(0, 80), "call");
        }
        return arguments;
    }

    // 一次命令内复用的 MCP 连接。析构时关闭服务端会话，否则每次调用都留下一个要闲置一小时才回收的会话。
    class SessionConnection {
    public:
        SessionConnection(const mcdk::SessionRecord& record, int timeoutSeconds)
        : mClient({
              .host                  = record.mcpHost,
              .port                  = record.mcpPort,
              .clientName            = "mcdk-cli",
              .clientVersion         = "1",
              .requestTimeoutSeconds = timeoutSeconds,
          }) {
            if (!mcdk::isSessionAlive(record)) {
                throw std::runtime_error("会话已结束：" + record.name);
            }
            if (record.mcpPort == 0) {
                throw std::runtime_error(
                    record.gamePid == 0 ? "会话 " + record.name + " 还在启动，先执行 mcdk wait --session " + record.name
                                        : "会话 " + record.name + " 没有提供 MCP，命令行操作不了它，原因见它的启动日志"
                );
            }
            std::string error;
            if (!mClient.initialize(error)) {
                throw std::runtime_error("无法连接会话 " + record.name + " 的 MCP：" + error);
            }
        }

        ~SessionConnection() { mClient.close(); }

        SessionConnection(const SessionConnection&)            = delete;
        SessionConnection& operator=(const SessionConnection&) = delete;

        // 会话实际发布的工具。会话可能用 --config 或 --set 换了插件，与工程配置里声明的不同。
        std::vector<mcp::tool> listTools() {
            Json        response;
            std::string error;
            const Json  request{{"jsonrpc", "2.0"}, {"id", mClient.nextId()}, {"method", "tools/list"}};
            std::vector<mcp::tool> tools;
            if (!mClient.post(request, response, error) || !response.contains("result")) {
                return tools;
            }
            for (const auto& item : response["result"].value("tools", Json::array())) {
                mcp::tool tool;
                tool.name              = item.value("name", std::string{});
                tool.description       = item.value("description", std::string{});
                tool.parameters_schema = mcp::json::parse(item.value("inputSchema", Json::object()).dump());
                tools.push_back(std::move(tool));
            }
            return tools;
        }

        // 返回 tools/call 的 result；连接或协议出错时抛出。
        Json callTool(const std::string& tool, const Json& arguments) {
            Json        response;
            std::string error;
            // 服务端异步处理 initialized 通知，紧跟的请求可能先到，稍等重发。
            for (int attempt = 0; attempt < 40; ++attempt) {
                const Json request{
                    {"jsonrpc", "2.0"},
                    {"id", mClient.nextId()},
                    {"method", "tools/call"},
                    {"params", {{"name", tool}, {"arguments", arguments}}}
                };
                if (!mClient.post(request, response, error)) {
                    throw std::runtime_error(error);
                }
                if (!response.contains("error") || response["error"].value("code", 0) != -32600) {
                    break;
                }
                std::this_thread::sleep_for(std::chrono::milliseconds(50));
            }
            if (!response.contains("result")) {
                throw std::runtime_error(response.dump());
            }
            return response["result"];
        }

    private:
        mcdk::McpHttpClient mClient;
    };

    std::string firstText(const Json& result) {
        const auto content = result.find("content");
        if (content == result.end() || !content->is_array() || content->empty()) {
            return {};
        }
        return content->front().value("text", std::string{});
    }

    std::vector<mcp::tool> availableTools();

    // 能明确指到一个运行中的会话时返回它，否则返回空，不报错。
    std::optional<mcdk::SessionRecord> liveSession(const std::string& name) {
        try {
            auto record = resolveSession(name);
            if (mcdk::isSessionAlive(record)) {
                return record;
            }
        } catch (const std::runtime_error&) {
        }
        return std::nullopt;
    }

    bool hasTool(const std::vector<mcp::tool>& tools, const std::string& name) {
        return std::ranges::find(tools, name, &mcp::tool::name) != tools.end();
    }

    // 连接游戏之前按工具定义检查，写错的工具名或参数名不会被静默忽略。
    void checkToolCall(const std::string& name, const Json& arguments, const std::vector<mcp::tool>& tools) {
        const auto tool  = std::ranges::find(tools, name, &mcp::tool::name);
        if (tool == tools.end()) {
            std::vector<std::string> names;
            for (const auto& known : tools) {
                names.push_back(known.name);
            }
            throw UsageError("未知工具：" + name + suggestion(name, names), "");
        }
        const auto& schema = tool->parameters_schema;
        if (!schema.is_object()) {
            return;
        }
        if (const auto properties = schema.find("properties");
            properties != schema.end() && properties->is_object() && !schema.value("additionalProperties", false)) {
            std::vector<std::string> known;
            for (const auto& [key, value] : properties->items()) {
                known.push_back(key);
            }
            std::vector<std::string> unknown;
            for (const auto& [key, value] : arguments.items()) {
                if (!properties->contains(key)) {
                    const auto best = closestName(key, known);
                    unknown.push_back(key + (best.empty() ? std::string{} : "（是不是 " + best + "）"));
                }
            }
            if (!unknown.empty()) {
                throw UsageError(
                    "工具 " + name + " 没有这些参数：" + joinNames(unknown)
                        + (known.empty() ? "。它不接受参数" : "。可用参数：" + joinNames(known)),
                    name
                );
            }
        }
        if (const auto required = schema.find("required"); required != schema.end() && required->is_array()) {
            std::vector<std::string> missing;
            for (const auto& key : *required) {
                if (key.is_string() && !arguments.contains(key.get<std::string>())) {
                    missing.push_back(key.get<std::string>());
                }
            }
            if (!missing.empty()) {
                throw UsageError("工具 " + name + " 缺少必需参数：" + joinNames(missing), name);
            }
        }
    }

    std::string decodeBase64(std::string_view text) {
        std::string out;
        int         buffer = 0;
        int         bits   = 0;
        for (const char c : text) {
            int value = -1;
            if (c >= 'A' && c <= 'Z') value = c - 'A';
            else if (c >= 'a' && c <= 'z') value = c - 'a' + 26;
            else if (c >= '0' && c <= '9') value = c - '0' + 52;
            else if (c == '+') value = 62;
            else if (c == '/') value = 63;
            if (value < 0) continue;
            buffer = (buffer << 6) | value;
            bits += 6;
            if (bits >= 8) {
                bits -= 8;
                out.push_back(static_cast<char>((buffer >> bits) & 0xFF));
            }
        }
        return out;
    }

    // 把结果里第一张图片解码写入文件，原位置换成文件路径，stdout 不再塞满 base64。
    void saveFirstImage(Json& result, const std::string& path) {
        for (auto& item : result["content"]) {
            if (item.value("type", std::string{}) == "image") {
                std::ofstream(fs::u8path(path), std::ios::binary) << decodeBase64(item.value("data", std::string{}));
                item["data"] = "<saved to " + path + ">";
                return;
            }
        }
        throw std::runtime_error("工具结果里没有图片，未写入 " + path);
    }

    int callCommand(
        const SessionOptions& options,
        const std::string&    tool,
        const std::string&    argumentsText,
        const std::string&    argumentsFile,
        const std::string&    output,
        const std::string&    image
    ) {
        const auto arguments = readCallArguments(argumentsText, argumentsFile);
        enterProject(options.project);
        // 先按工程配置检查；不认识的工具再问运行中的会话，它可能是用别的配置启动的。
        auto                             tools = availableTools();
        std::optional<SessionConnection> connection;
        if (!hasTool(tools, tool)) {
            if (const auto record = liveSession(options.session)) {
                connection.emplace(*record, options.timeoutSeconds);
                tools = connection->listTools();
            }
        }
        checkToolCall(tool, arguments, tools);
        if (!connection) {
            connection.emplace(resolveSession(options.session), options.timeoutSeconds);
        }
        Json              result;
        try {
            result = connection->callTool(tool, arguments);
        } catch (const std::runtime_error& error) {
            std::cerr << "[ERROR] " << error.what() << '\n';
            return ExitToolError;
        }
        if (!image.empty()) {
            saveFirstImage(result, image);
        }
        if (output.empty()) {
            printJson(result);
        } else {
            std::ofstream(fs::u8path(output), std::ios::binary)
                << result.dump(2, ' ', false, Json::error_handler_t::replace);
        }
        if (result.value("isError", false)) {
            const auto text = firstText(result);
            std::cerr << "[ERROR] " << text.substr(0, text.find('\n')) << '\n';
            return ExitToolError;
        }
        return ExitOk;
    }

    struct LogsOptions {
        std::optional<std::uint64_t> since;
        int                          limit = 50;
        std::string                  contains;
        std::string                  regex;
        bool                         ignoreCase = false;
        bool                         errors     = false;
        bool                         json       = false;
        std::string                  waitFor;
    };

    int logsCommand(const SessionOptions& options, const LogsOptions& logs) {
        enterProject(options.project);
        const auto        record = resolveSession(options.session);
        SessionConnection connection(record, 30);
        Json arguments{{"limit", logs.limit}, {"stream", logs.errors ? "errors" : "all"}, {"format", "json"}};
        if (!logs.contains.empty()) {
            arguments["contains"] = logs.contains;
        }
        if (!logs.regex.empty()) {
            arguments["regex"] = logs.regex;
        }
        if (logs.ignoreCase) {
            arguments["ignore_case"] = true;
        }

        auto query = [&](const Json& extra) {
            auto request = arguments;
            request.update(extra);
            const auto result = connection.callTool("read_logs", request);
            if (result.value("isError", false)) {
                const auto text = firstText(result);
                if (text.starts_with("Invalid regex")) {
                    throw UsageError("正则表达式无效：" + request.value("regex", std::string{}), "logs");
                }
                throw std::runtime_error(text);
            }
            return Json::parse(firstText(result));
        };

        auto print = [&](const Json& page) {
            if (logs.json) {
                printJson(page);
                return;
            }
            for (const auto& line : page["lines"]) {
                std::cout << line.value("text", std::string{}) << '\n';
            }
            std::cout << "[logs] next=" << page.value("next", std::uint64_t{0});
            if (const auto skipped = page.value("skipped", std::uint64_t{0}); skipped > 0) {
                std::cout << " skipped=" << skipped;
            }
            if (page.value("more", false)) {
                std::cout << " more";
            }
            std::cout << '\n';
        };

        if (logs.waitFor.empty()) {
            print(query(logs.since ? Json{{"since", *logs.since}} : Json::object()));
            return ExitOk;
        }

        // 阻塞到出现匹配 --wait-for 的行。没给 --since 时从现在算起，之前的行不算。
        auto cursor = logs.since ? *logs.since : query(Json{{"limit", 1}}).value("next", std::uint64_t{0});
        const auto deadline = Clock::now() + std::chrono::seconds(options.timeoutSeconds);
        while (true) {
            const auto page = query(Json{{"since", cursor}, {"regex", logs.waitFor}});
            if (!page["lines"].empty()) {
                print(page);
                return ExitOk;
            }
            cursor = page.value("next", cursor);
            if (Clock::now() >= deadline) {
                std::cerr << "[ERROR] 等待超时，没有出现匹配 " << logs.waitFor << " 的日志\n";
                std::cout << "[logs] next=" << cursor << '\n';
                return ExitTimeout;
            }
            if (!mcdk::isSessionAlive(record)) {
                std::cerr << "[ERROR] 会话已结束\n";
                return ExitGameFailed;
            }
            std::this_thread::sleep_for(PollInterval);
        }
    }

    std::vector<mcp::tool> availableTools() {
        auto tools = mcdk::mcp_tool_definitions::buildAllTools();
        for (auto& tool : mcdk::plugin_host::detail::declaredMcpTools(fs::current_path())) {
            const auto duplicated = std::ranges::any_of(tools, [&tool](const auto& known) {
                return known.name == tool.name;
            });
            if (!duplicated) {
                tools.push_back(std::move(tool));
            }
        }
        return tools;
    }

    std::string toolListFooter() {
        return std::string(WorkflowHelp) + "工具（mcdk call <工具>，mcdk help <工具> 查看详情）：\n"
             + mcdk::mcp_tool_help::formatToolList(availableTools());
    }

    std::vector<std::string> commandNames(const CLI::App& app) {
        std::vector<std::string> names;
        for (const auto* command : app.get_subcommands([](const CLI::App*) { return true; })) {
            names.push_back(command->get_name());
        }
        return names;
    }

    // CLI11 的报错是英文，且只提示 --help；改成中文并指向出错命令自己的帮助。
    int reportParseError(const CLI::App& app, const CLI::ParseError& error) {
        std::string     topic;
        const CLI::App* current = &app;
        while (true) {
            const auto parsed = current->get_subcommands();
            if (parsed.empty()) {
                break;
            }
            current = parsed.back();
            topic += (topic.empty() ? "" : " ") + current->get_name();
        }
        std::string message = error.what();
        const auto  detail  = [&message] {
            const auto colon = message.find(": ");
            return colon == std::string::npos ? message : message.substr(colon + 2);
        };
        if (dynamic_cast<const CLI::ExtrasError*>(&error) != nullptr) {
            message = "无法识别的参数：" + detail();
        } else if (dynamic_cast<const CLI::ConversionError*>(&error) != nullptr) {
            message = "参数值无法转换：" + detail();
        } else if (dynamic_cast<const CLI::RequiredError*>(&error) != nullptr) {
            const auto suffix = message.rfind(" is required");
            message           = message.starts_with("A subcommand")
                                  ? std::string("缺少子命令")
                                  : "缺少必需参数：" + (suffix == std::string::npos ? message : message.substr(0, suffix));
        } else if (dynamic_cast<const CLI::ValidationError*>(&error) != nullptr) {
            message = "参数值无效：" + message;
        }
        return reportUsage(message, topic);
    }

    int helpCommand(const CLI::App& app, const std::string& project, const std::vector<std::string>& words) {
        std::string topic;
        for (const auto& word : words) {
            topic += (topic.empty() ? "" : " ") + word;
        }
        enterProject(project);
        // App::help 会转发给已解析的子命令，也就是 help 自己，这里要绕过。
        const auto print = [](const CLI::App* target, const std::string& name) {
            std::cout << target->get_formatter()->make_help(target, name, CLI::AppFormatMode::Normal);
        };
        if (topic.empty()) {
            print(&app, "mcdk");
            return ExitOk;
        }
        const CLI::App* command = &app;
        for (const auto& word : words) {
            command = command->get_subcommand_no_throw(word);
            if (command == nullptr) {
                break;
            }
        }
        if (command != nullptr) {
            print(command, "mcdk " + topic);
            return ExitOk;
        }
        auto tools = availableTools();
        if (!hasTool(tools, topic)) {
            if (const auto record = liveSession("")) {
                try {
                    tools = SessionConnection(*record, 10).listTools();
                } catch (const std::runtime_error&) {
                    // 连不上会话时按工程配置回答即可，帮助不该因此失败。
                }
            }
        }
        const auto tool = std::ranges::find(tools, topic, &mcp::tool::name);
        if (tool == tools.end()) {
            auto names = commandNames(app);
            for (const auto& known : tools) {
                names.push_back(known.name);
            }
            return reportUsage("未知命令或工具：" + topic + suggestion(topic, names), "");
        }
        std::cout << mcdk::mcp_tool_help::formatToolHelp(*tool);
        return ExitOk;
    }

    void addProjectOption(CLI::App* command, std::string& project) {
        command->add_option("--project", project, "项目目录，相对路径都以它为基准（默认当前目录）")->type_name("DIR");
    }

    void addSessionOption(CLI::App* command, std::string& session) {
        command->add_option("--session", session, "会话名（只有一个运行中的会话时可省略）")->type_name("NAME");
    }
} // namespace

namespace mcdk::cli {

    void enterLane(UserConfig& config, const fs::path& ignored, std::optional<lane::EntrySlot>& entry) {
        auto& automation = config.automation;
        ensureIgnored(ignored);
        lane::prepare(MCDevTool::getAppDataPath(), automation.laneRoot, *automation.laneLevel);
        entry.emplace(lane::defaultEntryDirectory(), automation.laneRoot);
        automation.laneEntry = entry->path();
#ifndef _WIN32
        automation.laneEntryLock = entry->descriptor();
#endif
        // 之后 mcdk 计算的包目录、存档目录也走同一个入口，和游戏看到的路径一致。
        MCDevTool::setAppDataPathOverride(automation.laneEntry);
    }

    void registerEditorSession(UserConfig& config) {
        auto&       server = config.mcpServer;
        const auto  launch = Json{{"startedBy", "editor"}}.dump();
        std::string name;
        int         freePort = 0;
        try {
            freePort = allocateLocalPort("127.0.0.1");
            name     = reserveSessionName(fs::current_path(), DefaultSessionName, launch);
        } catch (const std::exception& exception) {
            // 只是命令行接不上，不能因此启动不了游戏。
            printColoredAtomic(
                std::string("[MCDK] 没有登记会话，命令行操作不了这个游戏：") + exception.what(),
                ConsoleColor::Yellow
            );
            return;
        }
        config.automation.launchSummary = launch;
        config.automation.sessionName   = name;
        config.automation.interactive   = true;
        // 命令行经 MCP 操作会话。配置里没有打开时由 mcdk 打开，只给本机用，不管配置里写的是什么地址。
        const bool asked = std::exchange(server.enabled, true);
        if (!asked) {
            server.serverIp = "127.0.0.1";
        } else if (name == DefaultSessionName && isLocalPortFree(server.serverPort)) {
            return;
        }
        // 配置里的端口可能是同时开着的第二个游戏或别的工程在用，照用的话命令会发到那边去。
        const int configured = std::exchange(server.serverPort, freePort);
        if (asked) {
            printColoredAtomic(
                std::format(
                    "[MCDK] MCP 端口 {} 已被占用，这个游戏改用 {}。连着 {} 的 AI 客户端操作的是另一个游戏",
                    configured,
                    server.serverPort,
                    configured
                ),
                ConsoleColor::Yellow
            );
        }
    }

#ifdef _WIN32
    int parse(int argc, wchar_t* argv[]) {
#else
    int parse(int argc, char* argv[]) {
#endif
        CLI::App app{"MCDK 游戏自动化命令行", "mcdk"};
        app.require_subcommand(1);
        // 工具列表和退出码自带排版，不能让 CLI11 重新折行。
        app.get_formatter()->enable_footer_formatting(false);
        app.footer(toolListFooter);

        std::string              helpProject;
        std::vector<std::string> helpTopic;
        auto*                    help = app.add_subcommand("help", "查看命令或工具的说明");
        addProjectOption(help, helpProject);
        help->add_option("topic", helpTopic, "命令名或工具名，子命令用空格隔开，如 lane remove");
        help->footer("");

        RunOptions runOptions;
        auto*      run = app.add_subcommand("run", "启动游戏，全程不询问、不改配置文件");
        addProjectOption(run, runOptions.project);
        run->add_option("--config", runOptions.config, "配置文件（默认 <project>/.mcdev.json）")->type_name("FILE");
        run->add_option("--set", runOptions.overrides, "覆写配置项，可重复，如 world_name=冒烟测试")
            ->type_name("KEY=VALUE")
            ->allow_extra_args(false);
        run->add_option("--session", runOptions.session, "隔离会话名：独立的包、存档和 MCP 端口，可多开")
            ->type_name("NAME");
        run->add_flag("--detach", runOptions.detach, "后台运行，游戏进程创建后打印会话信息并返回");
        run->add_flag(
            "--reuse",
            runOptions.reuse,
            "同名会话已在运行且配置与参数相同时直接复用，打印会话信息并返回；不同则报错"
        );
        run->add_option("--lane", runOptions.lane, "Lane 级别：addons、worlds（默认）、full，需要 --session")
            ->type_name("LEVEL");
        run->add_option("--lane-root", runOptions.laneRoot, "Lane 目录，默认 <project>/.mcdev/lanes/<会话名>")
            ->type_name("DIR");
        run->add_flag(
            "--background",
            runOptions.background,
            "后台模式：游戏窗口不激活、待在其他窗口之下，游戏抢前台时交还给你；mc_input 只允许 post，"
            "转视角用 turn 步骤。适合自动化期间继续做自己的事"
        );
        run->add_option_function<std::string>(
               "--window-size",
               [&runOptions](const std::string& text) {
                   const auto size = twoNumbers(text, 'x');
                   if (!size || size->first <= 0 || size->second <= 0) {
                       throw UsageError("--window-size 要写成 宽x高，如 1280x720：" + text, "run");
                   }
                   runOptions.overrides.push_back(
                       std::format("window_style.fixed_size=[{},{}]", size->first, size->second)
                   );
               },
               "窗口画面的大小，单位是像素，如 1280x720"
        )
            ->type_name("WxH");
        run->add_option_function<std::string>(
               "--window-position",
               [&runOptions](const std::string& text) {
                   const auto position = twoNumbers(text, ',');
                   if (!position) {
                       throw UsageError("--window-position 要写成 左,上，如 0,40：" + text, "run");
                   }
                   runOptions.overrides.emplace_back("window_style.lock_corner=null");
                   runOptions.overrides.push_back(
                       std::format("window_style.fixed_position=[{},{}]", position->first, position->second)
                   );
               },
               "窗口左上角的位置，单位是像素，如 0,40"
#ifdef __APPLE__
               "。不写时自动避开别的游戏窗口，让每个都露出来"
#endif
        )
            ->type_name("X,Y");
        run->add_flag(
            "--hot-reload",
            runOptions.hotReload,
            "保存文件就自动热更新。默认关闭：改完代码用 mcdk call reload_scripts 重载并拿到结果，"
            "避免同一工程的多个会话被一次保存一起带动、模块被重复执行"
        );
#ifdef __APPLE__
        run->add_option(
               "--join",
               runOptions.join,
               "加入另一个会话开着的存档，两个客户端联机；default 指不带 --session 的那个游戏"
        )
            ->type_name("NAME");
#endif
        run->add_option("--log-file", runOptions.logFile)->group("");
        run->footer(std::string(LaneHelp) + ExitCodeHelp);

        SessionOptions laneOptions;
        std::string    laneRemoveRoot;
        auto*          laneCommand = app.add_subcommand("lane", "管理 Lane 目录");
        laneCommand->require_subcommand(1);
        auto* laneRemove = laneCommand->add_subcommand("remove", "删除 Lane：联接只摘链接，不会删到真实游戏数据");
        addProjectOption(laneRemove, laneOptions.project);
        laneRemove->add_option("--session", laneOptions.session, "会话名")->type_name("NAME")->required();
        laneRemove->add_option("--lane-root", laneRemoveRoot, "Lane 目录，默认 <project>/.mcdev/lanes/<会话名>")
            ->type_name("DIR");

        SessionOptions psOptions;
        bool           psAll   = false;
        bool           psPrune = false;
        auto*          ps      = app.add_subcommand("ps", "列出运行中的会话");
        addProjectOption(ps, psOptions.project);
        ps->add_flag("--all", psAll, "也列出已结束的会话");
        ps->add_flag(
            "--prune",
            psPrune,
            "删除已结束会话的记录和日志。Lane 还在的会话保留记录，先用 mcdk lane remove 删 Lane"
        );
        ps->footer(
            "会话状态：\n"
            "  process_started   正在启动，还没进入存档；gamePid 是 0 时游戏进程还没创建\n"
            "  game_ready        已进入存档，工具可用\n"
            "  game_unavailable  不在存档内，或没有包含调试 MOD\n"
            "  exited            已退出，见 exitCode；stopped=true 表示由 mcdk stop 结束\n"
            "                    （此时 exitCode 是 1296254027，即 0x4D43444B，\"MCDK\"）\n"
            "  lost              mcdk 进程已不在，但记录没有写完\n"
            "readyCount 是进入存档的次数，重载存档后加一，配合 mcdk wait --after 使用。"
        );

        SessionOptions gamesOptions;
        auto*          games = app.add_subcommand("games", "列出本机的游戏版本");
        addProjectOption(games, gamesOptions.project);
#ifdef __APPLE__
        std::string gameApk;
        auto*       gamesInstall = games->add_subcommand("install", "从网易「手机版测试工具」的 APK 导入游戏");
        gamesInstall->add_option("apk", gameApk, "APK 文件")->required();
        games->footer(
            "Mac 上运行的是网易「手机版测试工具」，到 https://mcdev.webapp.163.com 下载 APK，导入一次即可。\n"
            "列表里新版本在前，configured 是工程 .mcdev.json 里的 macos_game_version；没有指定时用最新的。\n"
            "只换这一次：mcdk run --set macos_game_version=<版本>\n\n"
            + std::string(ExitCodeHelp)
        );
#else
        games->footer(
            "从各磁盘根目录下的 MCStudioDownload\\game\\MinecraftPE_Netease\\<版本>\\Minecraft.Windows.exe 查找，新版本在前。\n"
            "configured 是工程 .mcdev.json 里的 game_executable_path，configuredExists 表示它是否还存在。\n"
            "run 时配置的路径无效会改用最新版本，只影响本次；指定版本用\n"
            "  mcdk run --set game_executable_path=<path>\n\n"
            + std::string(ExitCodeHelp)
        );
#endif

        SessionOptions waitOptions{.timeoutSeconds = 120};
        std::string    waitState = "ready";
        auto*          wait      = app.add_subcommand("wait", "等待会话进入存档或退出");
        addProjectOption(wait, waitOptions.project);
        addSessionOption(wait, waitOptions.session);
        wait->add_option("--state", waitState, "目标状态（默认 ready）")->check(CLI::IsMember({"ready", "exited"}));
        wait->add_option("--timeout", waitOptions.timeoutSeconds, "超时秒数（默认 120）");
        std::optional<std::uint32_t> waitAfter;
        wait->add_option(
                "--after",
                waitAfter,
                "等到 readyCount 大于 N 的那次进入存档。重载存档前记下会话信息里的 readyCount，"
                "传给它就不会把重载前的状态当成已就绪"
            )
            ->type_name("N");
        wait->footer(ExitCodeHelp);

        SessionOptions stopOptions{.timeoutSeconds = 30};
        bool           stopAll = false;
        auto*          stop    = app.add_subcommand("stop", "结束会话的游戏进程并等待 mcdk 退出");
        addProjectOption(stop, stopOptions.project);
        addSessionOption(stop, stopOptions.session);
        stop->add_flag("--all", stopAll, "结束本项目全部运行中的会话，从编辑器启动的除外");
        stop->add_option("--timeout", stopOptions.timeoutSeconds, "超时秒数（默认 30）");
        stop->footer(
            "从编辑器启动的游戏（mcdk ps 里 launch.startedBy 是 editor）有人可能正在玩，要写明 --session "
            "才会结束它。\n\n"
            + std::string(ExitCodeHelp)
        );

        SessionOptions logsOptions{.timeoutSeconds = 60};
        LogsOptions    logsQuery;
        auto*          logs = app.add_subcommand("logs", "按游标增量读取游戏日志，可过滤，可阻塞等待某行出现");
        addProjectOption(logs, logsOptions.project);
        addSessionOption(logs, logsOptions.session);
        logs->add_option("--since", logsQuery.since, "从上次输出末尾 [logs] next=N 的 N 开始读")->type_name("N");
        logs->add_option("--limit", logsQuery.limit, "最多输出行数（默认 50，上限 500）")
            ->check(CLI::Range(1, 500));
        logs->add_option("--grep", logsQuery.contains, "只保留包含该文本的行")->type_name("TEXT");
        logs->add_option("--regex", logsQuery.regex, "只保留匹配该正则（ECMAScript）的行")->type_name("REGEX");
        logs->add_flag("-i,--ignore-case", logsQuery.ignoreCase, "--grep/--regex/--wait-for 忽略大小写");
        logs->add_flag("--errors", logsQuery.errors, "只读 stderr；它有自己的游标");
        logs->add_flag("--json", logsQuery.json, "输出 JSON：{lines:[{seq,text}], next, skipped, more}");
        logs->add_option("--wait-for", logsQuery.waitFor, "阻塞到出现匹配该正则的行，输出匹配行后返回")
            ->type_name("REGEX");
        logs->add_option("--timeout", logsOptions.timeoutSeconds, "--wait-for 的超时秒数（默认 60）");
        logs->footer(
            "不带 --since 时输出最新的 --limit 行，用来先看一眼并拿到游标；之后带 --since 只读新增的行。\n"
            "skipped=K 表示游标之后有 K 行在读取前已被挤出内存缓冲（约保留最近 1000 行，reload_game 会清空）。\n"
            "more 表示达到 --limit，用新游标继续读。\n"
            "--wait-for 不带 --since 时只看命令开始之后的行；要避免漏掉先前触发的输出，\n"
            "先记下触发动作之前的游标再传给 --since。\n"
            "游标比当前序号还大时视为上一次运行留下的，从头读起。\n\n"
            + std::string(ExitCodeHelp)
        );

        SessionOptions callOptions{.timeoutSeconds = 60};
        std::string    callTool;
        std::string    callArguments;
        std::string    callArgumentsFile;
        std::string    callOutput;
        auto*          call = app.add_subcommand("call", "调用运行中会话的工具");
        call->add_option("tool", callTool, "工具名")->required();
        addProjectOption(call, callOptions.project);
        addSessionOption(call, callOptions.session);
        call->add_option("--args", callArguments, "工具参数，JSON 对象")->type_name("JSON");
        call->add_option("--args-file", callArgumentsFile, "从文件读取工具参数")->type_name("FILE");
        std::string callImage;
        call->add_option("--output", callOutput, "完整结果 JSON 写入文件而不是 stdout")->type_name("FILE");
        call->add_option("--image", callImage, "把结果里的图片解码保存为文件，例如截图存成 .jpg")->type_name("FILE");
        call->add_option("--timeout", callOptions.timeoutSeconds, "超时秒数（默认 60）");

        // CLI11 的 vector 重载按逆序消费参数。
        std::vector<std::string> arguments;
        for (int index = argc - 1; index > 0; --index) {
#ifdef _WIN32
            arguments.push_back(MCDevTool::Utils::pathToUtf8(fs::path(argv[index])));
#else
            arguments.emplace_back(argv[index]);
#endif
        }

        try {
            // 拼错的命令名在 CLI11 里会被报成“缺少子命令”，先自己认出来。
            if (!arguments.empty()) {
                const auto& first = arguments.back();
                if (!first.starts_with('-') && app.get_subcommand_no_throw(first) == nullptr) {
                    return reportUsage("未知命令：" + first + suggestion(first, commandNames(app)), "");
                }
            }
            app.parse(arguments);

            if (help->parsed()) {
                return helpCommand(app, helpProject, helpTopic);
            }
#ifdef __APPLE__
            if (gamesInstall->parsed()) {
                const auto version = MCDevTool::gameVersionName(mcdk::importGame(gameApk));
                printJson(Json{{"version", version}});
                return ExitOk;
            }
#endif
            if (run->parsed()) {
                return runCommand(runOptions);
            }
            if (ps->parsed()) {
                return psCommand(psOptions, psAll, psPrune);
            }
            if (wait->parsed()) {
                return waitCommand(waitOptions, waitState, waitAfter);
            }
            if (stop->parsed()) {
                return stopCommand(stopOptions, stopAll);
            }
            if (games->parsed()) {
                return gamesCommand(gamesOptions);
            }
            if (logs->parsed()) {
                return logsCommand(logsOptions, logsQuery);
            }
            if (laneRemove->parsed()) {
                return laneRemoveCommand(laneOptions, laneRemoveRoot);
            }
            return callCommand(callOptions, callTool, callArguments, callArgumentsFile, callOutput, callImage);
        } catch (const CLI::ParseError& error) {
            // --help 这类“错误”的退出码是 0，交给 CLI11 打印帮助。
            return error.get_exit_code() == 0 ? app.exit(error) : reportParseError(app, error);
        } catch (const UsageError& error) {
            return reportUsage(error.what(), error.topic());
        } catch (const std::exception& exception) {
            std::cerr << "[ERROR] " << exception.what() << '\n';
            return ExitConfig;
        }
    }

} // namespace mcdk::cli
