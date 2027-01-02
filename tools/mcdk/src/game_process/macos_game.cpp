#include "macos_game.hpp"

#include "macos_multiplayer.hpp"
#include "platform.hpp"

#include <array>
#include <cerrno>
#include <csignal>
#include <format>
#include <fstream>
#include <map>
#include <stdexcept>
#include <string_view>
#include <system_error>
#include <thread>

#include <copyfile.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <sys/event.h>
#include <sys/file.h>
#include <sys/socket.h>
#include <sys/wait.h>
#include <unistd.h>

#include <mcdevtool/env.h>
#include <mcdevtool/game_discovery.h>
#include <mcdevtool/launcher_control.h>
#include <mcdevtool/macos.h>
#include <mcdevtool/utils.h>
#include <nlohmann/json.hpp>

#include <mcdk/console_output.hpp>
#include <mcdk/game_process.hpp>
#include <mcdk/mod_register.hpp>

namespace mcdk::detail {
    namespace fs = std::filesystem;
    using Json   = nlohmann::json;

    namespace {
        // 只放行本机（包括本机自己的局域网地址，两个客户端联机要用）。
        // 域名解析走系统服务，不受网络规则约束，单独关掉；也不让游戏打开浏览器。
        constexpr auto SandboxProfile =
            "(version 1) (allow default) (deny network*)"
            " (allow network* (local unix-socket) (remote unix-socket))"
            " (deny network-outbound (literal \"/private/var/run/mDNSResponder\"))"
            " (deny mach-lookup (global-name \"com.apple.dnssd.service\"))"
            " (allow network-bind (local ip \"localhost:*\"))"
            " (allow network-inbound (local ip \"localhost:*\"))"
            " (allow network-outbound (remote ip \"localhost:*\"))"
            " (deny process-exec (literal \"/usr/bin/open\") (literal \"/usr/bin/osascript\"))";

        std::system_error systemError(const std::string& what) { return {errno, std::generic_category(), what}; }

        // Python 2 的字符串字面量，UTF-8 原样保留。
        std::string pythonString(std::string_view text) {
            std::string quoted = "'";
            for (const char character : text) {
                switch (character) {
                case '\\':
                    quoted += "\\\\";
                    break;
                case '\'':
                    quoted += "\\'";
                    break;
                case '\n':
                    quoted += "\\n";
                    break;
                case '\r':
                    quoted += "\\r";
                    break;
                default:
                    quoted += character;
                }
            }
            return quoted + "'";
        }

        // JSON 值写成 Python 2 的字面量。
        std::string pythonLiteral(const Json& value) {
            std::string text;
            switch (value.type()) {
            case Json::value_t::null:
                return "None";
            case Json::value_t::boolean:
                return value.get<bool>() ? "True" : "False";
            case Json::value_t::string:
                return pythonString(value.get_ref<const std::string&>());
            case Json::value_t::array:
                for (const auto& item : value) text += pythonLiteral(item) + ", ";
                return "[" + text + "]";
            case Json::value_t::object:
                for (const auto& [key, item] : value.items())
                    text += pythonString(key) + ": " + pythonLiteral(item) + ", ";
                return "{" + text + "}";
            default:
                return value.dump();
            }
        }

        // 玩家编号由名字算出，同名玩家每次进来都是同一个人，背包得以保留。
        std::uint32_t playerId(std::string_view name) {
            std::uint32_t hash = 2166136261u;
            for (const unsigned char byte : name) {
                hash = (hash ^ byte) * 16777619u;
            }
            return hash % 2147483646u + 1;
        }

        void cloneFile(const fs::path& source, const fs::path& target) {
            std::error_code ignored;
            fs::remove(target, ignored);
            // 同一个 APFS 卷上是写时复制，不占额外空间。
            if (copyfile(source.c_str(), target.c_str(), nullptr, COPYFILE_CLONE) != 0) {
                throw systemError("无法复制 " + source.string());
            }
        }

        struct Player {
            std::string   name;
            std::uint32_t id = 0;
        };

        Player playerFor(const UserConfig& config, const Multiplayer& multiplayer) {
            auto name = config.player.name;
            // 同一份配置开两个客户端时名字相同，主机会把访客当成自己。
            if (multiplayer.host() && multiplayer.host()->player == name) {
                name += "_" + config.multiplayer.guestTag;
            }
            return {name, playerId(name)};
        }

        // 向系统要一个空闲的 UDP 端口。
        int freeUdpPort(int family) {
            const int        socket = ::socket(family, SOCK_DGRAM, 0);
            sockaddr_storage address{};
            address.ss_family = static_cast<sa_family_t>(family);
            socklen_t length  = family == AF_INET ? sizeof(sockaddr_in) : sizeof(sockaddr_in6);
            int       port    = 0;
            if (::bind(socket, reinterpret_cast<const sockaddr*>(&address), length) == 0
                && ::getsockname(socket, reinterpret_cast<sockaddr*>(&address), &length) == 0) {
                port = ntohs(
                    family == AF_INET ? reinterpret_cast<const sockaddr_in&>(address).sin_port
                                      : reinterpret_cast<const sockaddr_in6&>(address).sin6_port
                );
            }
            ::close(socket);
            return port;
        }

        // 引擎启动前要求就位的几个文件。换了引擎版本时整套更新。
        void prepareData(const fs::path& data, const fs::path& library, std::uint32_t player) {
            const auto games   = data / "games/com.netease";
            const auto assets  = MCDevTool::MacOS::gameDirectory(library) / "assets/assets";
            const auto stamp   = data / "mcdk-game-version.txt";
            const auto version = MCDevTool::gameVersionName(library);
            fs::create_directories(games);

            std::string installed;
            std::getline(std::ifstream(stamp), installed);
            for (const auto* name :
                 {"vanilla.mcp", "netease_resource_packs.json", "client_cfg.json", "rnconfig.json"}) {
                if (installed != version || !fs::exists(games / name)) {
                    cloneFile(assets / name, games / name);
                }
            }
            std::ofstream(stamp, std::ios::trunc) << version << '\n';

            // 引擎按手机显卡的型号定画质，认不出 Mac，会落到中等。所以一开始就用它的“高清”档，之后由用户在游戏里调。
            const auto options = games / "minecraftpe/options.txt";
            if (!fs::exists(options)) {
                fs::create_directories(options.parent_path());
                std::ofstream(options) << "gfx_graphics_level_default:2\n" // 少了它，引擎会重新定一次画质
                                          "gfx_graphics_level:3\n"
                                          "gfx_viewdistance:160\n"
                                          "gfx_smoothlighting:1\n"
                                          "gfx_fancyskies:1\n"
                                          "graphics_mode:1\n";
            }

            // 引擎从这里读本机玩家的编号，读不到就是 0。两个编号都是 0 的客户端联机时会被判身份冲突。
            const auto users = games / "storge/stream/users"; // 引擎里就是这么拼写的
            fs::create_directories(users);
            std::ofstream(users / "last_user_id", std::ios::trunc) << Json{{"last_user_id", std::to_string(player)}};
        }

        Json pythonCall(const char* module, const char* function, Json arguments) {
            return {
                {"module_name", module},
                {"func_name", function},
                {"args", std::move(arguments)},
                {"use_instance", false}
            };
        }

        std::vector<Json> startCommands(
            const MacLaunchRequest& request,
            const UserConfig&       config,
            const Player&           player,
            const fs::path&         data,
            const fs::path&         loader
        ) {
            std::vector<std::string> behaviors;
            std::vector<std::string> resources;
            std::vector<std::string> folders;                // 上面这些包的完整路径
            Json                     roots = Json::object(); // 引擎看到的目录 → 工程里的源目录
            if (request.packs != nullptr) {
                for (const auto& pack : *request.packs) {
                    const auto name = MCDevTool::Utils::pathToUtf8(pack.path.filename());
                    folders.push_back(MCDevTool::Utils::pathToUtf8(pack.path));
                    if (pack.type == MCDevTool::Addon::PackType::BEHAVIOR) {
                        behaviors.push_back(name);
                        const auto& source = pack.srcPath.empty() ? pack.path : pack.srcPath;
                        roots[MCDevTool::Utils::pathToUtf8(pack.path)] =
                            MCDevTool::Utils::pathToUtf8(fs::weakly_canonical(source));
                    } else if (pack.type == MCDevTool::Addon::PackType::RESOURCE) {
                        resources.push_back(name);
                    }
                }
            }

            // 地图工程自带的包，服务端是按存档目录里的路径加载的。
            const auto      inWorld = data / "minecraftWorlds" / fs::path(config.world.folderName) / "behavior_packs";
            std::error_code none;
            for (const auto& entry : fs::directory_iterator(inWorld, none)) {
                if (entry.is_directory()) {
                    roots[MCDevTool::Utils::pathToUtf8(entry.path())] =
                        MCDevTool::Utils::pathToUtf8(fs::weakly_canonical(entry.path()));
                }
            }

            std::vector<Json> commands;
            // 收起开始界面的背景，免得盖在进入世界后的画面上。
            auto hide = pythonCall(
                "__builtin__",
                "eval",
                Json::array({"getattr(__import__('sys').modules.get('launcher.launcher'), 'base_scene', "
                             "None).setVisible(False)"})
            );
            hide["readiness"] = "python";
            hide["wait_for"]  = "(lambda scene: bool(scene) and scene.getName() == 'launcher_scene')("
                                "getattr(__import__('sys').modules.get('launcher.launcher'), 'base_scene', None))";
            commands.push_back(std::move(hide));

            const auto& multiplayer = *request.multiplayer;
            const bool  guest       = multiplayer.host().has_value();
            // 整个启动必须是一个表达式，拆成几次调用会让引擎崩溃。
            std::string start = "(";
            if (multiplayer.relayPort() != 0) {
                // 和网易的在线大厅走同一条路，只是登录的是本机的中转。
                start += std::format(
                    "__import__('setting').enable_use_mobile_data_once(), "
                    "__import__('setting').setSignalingServiceConfig({{'url': 'ws://127.0.0.1:{}/', 'uid': '{}', "
                    "'seed': '{}', 'ticket': 'local'}}, 'NeteaseSignalingAuthToken'), "
                    "__import__('setting').set_P2PService_enabled(True), ",
                    multiplayer.relayPort(),
                    player.id,
                    guest ? SignalRelay::GuestSeed : SignalRelay::HostSeed
                );
                if (!guest) {
                    start += "__import__('network').signInOrOutSignalingServiceForHostingGame(True), ";
                }
            }
            start += std::format(
                "__import__('application').instance.InitOfflinePlayer({}, {}), "
                "__import__('engine_notify_handler').instance.set_offline_start('1')",
                player.id,
                pythonString(player.name)
            );
            Json       host; // 访客要加入的主机
            const Json who{{"user_name", player.name}, {"user_id", std::to_string(player.id)}};
            const auto image =
                config.player.skin && !config.player.skin->path.empty()
                    ? fs::absolute(config.player.skin->path)
                    : MCDevTool::MacOS::gameDirectory(request.library) / "assets/assets/skin_packs/vanilla/steve.png";
            const Json skin{
                {"skin_path", MCDevTool::Utils::pathToUtf8(image)},
                {"skin_slim", config.player.skin && config.player.skin->slim},
                {"skin_sync", true},
                {"in_package", false},
            };
            if (guest) {
                host = {{"relay", multiplayer.relayPort()}, {"player", who}, {"skin", skin}, {"packs", folders}};
            } else {
                const bool open = multiplayer.relayPort() != 0;
                Json world = Json::array({config.world.folderName, config.world.name, resources, behaviors, who, skin});
                world.push_back({{"multiplayer_game_type", open ? 3 : 0}});
                world.push_back(
                    open ? Json{{"ipv4_port", freeUdpPort(AF_INET)}, {"ipv6_port", freeUdpPort(AF_INET6)}} : Json()
                );
                start += ", __import__('world').play_world(*" + pythonLiteral(world) + ")";
            }
            start += ")[-1]";
            if (guest || !roots.empty()) {
                // 安卓引擎只认打包过的脚本，源码形式的 .py 由我们的加载器读取。
                commands.push_back(pythonCall(
                    "__builtin__",
                    "execfile",
                    Json::array({
                        MCDevTool::Utils::pathToUtf8(loader),
                        {{"ROOTS", roots}, {"START", start}, {"HOST", pythonLiteral(host)}},
                    })
                ));
            }

            auto open = pythonCall("__builtin__", "eval", Json::array({start}));
            if (request.debugger) {
                const auto script = loader.parent_path() / "mcdk_debugger.py";
                writeEngineScript("AndroidDebugger.py", script);
                commands.push_back(pythonCall(
                    "__builtin__",
                    "execfile",
                    Json::array({
                        MCDevTool::Utils::pathToUtf8(script),
                        {{"PTVSD", MCDevTool::Utils::pathToUtf8(currentExecutableDirectory() / "ptvsd")}},
                    })
                ));
                // 等编辑器附加上来再打开存档，断点才能停在模组的初始化代码里。
                open["wait_for"] = "__import__('sys')._mcdk_debugger_ready()";
            }
            commands.push_back(std::move(open));
            if (guest) {
                auto join        = pythonCall("__builtin__", "eval", Json::array({"True"}));
                join["wait_for"] = "__import__('sys')._mcdk_world_reload.advance()";
                commands.push_back(std::move(join));
            }
            return commands;
        }

        std::map<fs::path, int> gLocks; // 占着的锁文件，由随后启动的游戏接着持有

        // 占住一个锁文件，正被别的游戏占着时返回 false。
        bool claim(const fs::path& file) {
            if (gLocks.contains(file)) {
                return true;
            }
            fs::create_directories(file.parent_path());
            const int lock = ::open(file.c_str(), O_RDWR | O_CREAT | O_CLOEXEC, 0644);
            if (lock < 0) {
                throw systemError("无法使用 " + file.string());
            }
            if (::flock(lock, LOCK_EX | LOCK_NB) != 0) {
                ::close(lock);
                return false;
            }
            gLocks.emplace(file, lock);
            return true;
        }

        constexpr int StopSignals[]{SIGINT, SIGTERM, SIGHUP};

        std::array<int, 2> openPipe() {
            std::array<int, 2> ends{};
            if (::pipe(ends.data()) != 0) {
                throw systemError("pipe");
            }
            for (const int end : ends) {
                ::fcntl(end, F_SETFD, FD_CLOEXEC);
            }
            return ends;
        }

    } // namespace

    MacGame::MacGame(const MacLaunchRequest& request, const UserConfig& config) {
        const auto launcher = MCDevTool::MacOS::runtimeApp() / "Contents/MacOS/McdkRuntime";
        if (!fs::is_regular_file(launcher)) {
            throw std::runtime_error(
                "mcdk 旁边没有启动游戏的 McdkRuntime.app，请重新解压完整的发布包：" + launcher.string()
            );
        }
        const auto data   = fs::absolute(MCDevTool::getMinecraftDataPath());
        const auto cache  = data.parent_path() / "cache";
        const auto loader = data / "games/com.netease/mcdk_loader.py";
        const auto player = playerFor(config, *request.multiplayer);
        fs::create_directories(cache);
        prepareData(data, request.library, player.id);
        writeEngineScript("AndroidLoader.py", loader);

        std::vector<std::string> arguments{
            "/usr/bin/sandbox-exec",
            "-p",
            SandboxProfile,
            launcher.string(),
            "--game-dir",
            MCDevTool::MacOS::gameDirectory(request.library).string(),
            "--data-dir",
            data.string(),
            "--cache-dir",
            cache.string(),
        };
        for (const auto& command : startCommands(request, config, player, data, loader)) {
            arguments.push_back("--command");
            arguments.push_back(command.dump());
        }
        if (request.multiplayer->relayPort() != 0) {
            arguments.push_back("--lan"); // 让引擎认为有网络，否则它不肯联机
        }
        if (config.automation.background) {
            arguments.push_back("--background");
        }
        if (config.macosFrameRate != 0) {
            arguments.push_back("--frame-rate");
            arguments.push_back(std::to_string(config.macosFrameRate));
        }
        // 窗口一开始就是要的样子，不等启动之后再改。
        const auto add = [&arguments](const char* name, int pixels) {
            arguments.insert(arguments.end(), {name, std::to_string(pixels)});
        };
        if (const auto& size = config.windowStyle.fixedSize) {
            add("--width", size->width);
            add("--height", size->height);
        }
        if (const auto& position = config.windowStyle.fixedPosition) {
            add("--x", position->x);
            add("--y", position->y);
        }
        // 几个窗口摆在一起时靠标题分辨。
        if (const auto& session = config.automation.sessionName; !session.empty() && session != "default") {
            arguments.insert(arguments.end(), {"--name", session});
        }

        const auto       output = openPipe();
        const auto       error  = openPipe();
        std::vector<int> locks;
        for (const auto& [file, lock] : gLocks) {
            locks.push_back(lock);
        }
        if (config.automation.laneEntryLock >= 0) {
            locks.push_back(config.automation.laneEntryLock);
        }
        // 从这里起，要求停止就是让游戏存档退出，不再是直接结束 mcdk。信号由 wait 接收。
        mEvents = ::kqueue();
        for (const int signal : StopSignals) {
            if (std::signal(signal, [](int) {}) == SIG_IGN) {
                std::signal(signal, SIG_IGN); // 启动时就要求忽略的（nohup）不管
                continue;
            }
            struct kevent change{};
            EV_SET(&change, signal, EVFILT_SIGNAL, EV_ADD, 0, 0, nullptr);
            ::kevent(mEvents, &change, 1, nullptr, 0, nullptr);
        }
        try {
            // SIGPIPE 沿用 mcdk 的忽略：mcdk 被强杀后游戏写日志会失败，不能因此退出，要等看护进程通知它存档。
            mPid = spawnProcess(
                arguments,
                {
                    .environment = request.environment,
                    .directory   = data,
                    .output      = output[1],
                    .error       = error[1],
                    .inherited   = locks,
                }
            );
        } catch (...) {
            for (const int descriptor : {output[0], output[1], error[0], error[1]}) ::close(descriptor);
            throw;
        }
        for (const int descriptor : {output[1], error[1]}) ::close(descriptor);
        for (const auto& [file, lock] : std::exchange(gLocks, {})) ::close(lock); // 只留给游戏，它一退出就放开
        mOutput = output[0];
        mError  = error[0];
        startWatchdog();
    }

    MacGame::~MacGame() {
        for (const int descriptor : {mOutput, mError, mWatchdog, mEvents}) {
            if (descriptor >= 0) ::close(descriptor);
        }
    }

    void MacGame::startWatchdog() {
        std::array<int, 2> ends{-1, -1};
        try {
            ends = openPipe();
            spawnProcess({currentExecutablePath().string(), "__watchdog", std::to_string(mPid)}, {.input = ends[0]});
            mWatchdog = std::exchange(ends[1], -1);
        } catch (const std::exception& exception) {
            printColoredAtomic(
                std::string("[MCDK] 看护进程没有启动，mcdk 异常退出时游戏可能残留：") + exception.what(),
                ConsoleColor::Yellow
            );
        }
        for (const int end : ends) ::close(end);
    }

    std::uint32_t MacGame::wait(const std::function<void()>& beforeStop) {
        using Clock = std::chrono::steady_clock;
        std::optional<Clock::time_point> asked;

        struct kevent change{};
        EV_SET(&change, mPid, EVFILT_PROC, EV_ADD, NOTE_EXIT, 0, nullptr);
        bool running = ::kevent(mEvents, &change, 1, nullptr, 0, nullptr) == 0; // 已经退出时登记不上
        while (running) {
            struct kevent event{};
            if (::kevent(mEvents, nullptr, 0, &event, 1, nullptr) != 1) {
                continue; // 被信号打断，下一次就会取到它
            }
            if (event.filter == EVFILT_PROC) {
                running = false;
            } else if (!asked) {
                asked = Clock::now();
                printColoredAtomic("[MCDK] 正在保存存档并退出游戏...", ConsoleColor::DarkGray);
                beforeStop();
                ::kill(mPid, SIGTERM);
            } else if (Clock::now() - *asked > std::chrono::seconds(3)) {
                // 关终端时系统会接连发几个信号，隔了几秒的才是用户又要求了一次。
                printColoredAtomic("[MCDK] 强制结束游戏，最近的改动可能没有保存", ConsoleColor::Yellow);
                ::kill(mPid, SIGKILL);
            }
        }

        int status = 0;
        while (::waitpid(mPid, &status, 0) < 0 && errno == EINTR) {}
        for (const int signal : StopSignals) { // 游戏没了，再要求停止就是结束 mcdk
            if (std::signal(signal, SIG_DFL) == SIG_IGN) std::signal(signal, SIG_IGN);
        }
        if (mWatchdog >= 0) {
            (void)::write(mWatchdog, "q", 1); // 游戏已经退出，看护进程不必再动手
        }
        return WIFEXITED(status) ? static_cast<std::uint32_t>(WEXITSTATUS(status))
                                 : 128u + static_cast<std::uint32_t>(WTERMSIG(status));
    }

    namespace {
        // 反复调用 WorldReload.advance，直到它返回 True。
        void advanceUntilOpen(MCDevTool::MacOS::LauncherControl& control) {
            // 编号固定，启动器里最多只有一个这样的请求：先撤掉上一次的，它可能还在等，也可能只是结果没人取走。
            // 正在执行的那一瞬间撤不掉，稍等再试。
            const Json previous{{"request_id", "mcdk-world-reopen"}};
            for (int attempt = 0; attempt < 20; ++attempt) {
                const auto state = control.call("cancel", previous, std::chrono::seconds(1));
                if (!state || state->value("state", "") != "running") break;
                std::this_thread::sleep_for(std::chrono::milliseconds(50));
            }
            (void)control.call("release", previous, std::chrono::seconds(1));
            const auto answer = control.call(
                "submit",
                {
                    {"request_id", previous["request_id"]},
                    {"condition",
                     pythonCall(
                         "__builtin__",
                         "eval",
                         Json::array({"__import__('sys')._mcdk_world_reload.advance()"})
                     )},
                    {"command", pythonCall("__builtin__", "eval", Json::array({"True"}))},
                    {"queue_timeout_ms", 300000},
                },
                std::chrono::seconds(5)
            );
            if (!answer) {
                printColoredAtomic("[MCDK] 启动器没有接受打开存档的请求：" + answer.error().message, ConsoleColor::Red);
            }
        }
    } // namespace

    void scheduleWorldReopen(int gamePid) {
        if (auto control = MCDevTool::MacOS::LauncherControl::connect(gamePid)) {
            advanceUntilOpen(*control);
        } else {
            printColoredAtomic("[MCDK] 无法重新打开存档：" + control.error().message, ConsoleColor::Red);
        }
    }

    void rejoinHost(int gamePid) {
        printColoredAtomic("[MCDK] 被主机断开，主机可以加入时会自动再进去", ConsoleColor::Yellow);
        auto       control = MCDevTool::MacOS::LauncherControl::connect(gamePid);
        const auto kicked  = control ? control->callPython(
                                          "__builtin__",
                                          "eval",
                                          Json::array({"__import__('sys')._mcdk_world_reload.kicked()"}),
                                          std::chrono::seconds(10)
                                      )
                                     : std::unexpected(control.error());
        if (kicked) {
            advanceUntilOpen(*control);
        } else {
            printColoredAtomic("[MCDK] 无法重新加入：" + kicked.error().message, ConsoleColor::Red);
        }
    }

    int runWatchdog(int gamePid) {
        for (const int signal : {SIGINT, SIGTERM, SIGHUP}) {
            ::signal(signal, SIG_IGN);
        }
        char    byte  = 0;
        ssize_t count = 0;
        do {
            count = ::read(0, &byte, 1);
        } while (count < 0 && errno == EINTR);
        if (count == 0 && gamePid > 1) {
            ::kill(gamePid, SIGTERM);
        }
        return 0;
    }

    bool claimDataDirectory() { return claim(fs::absolute(MCDevTool::getMinecraftDataPath()) / "launcher.lock"); }

    void claimWorld(UserConfig& config, const std::string& session) {
        auto&      world = config.world;
        const auto free  = [&world] {
            return claim(fs::absolute(MCDevTool::getMinecraftWorldsPath()) / (world.folderName + ".lock"));
        };
        if (free()) {
            return;
        }
        world.folderName += "__" + session;
        world.name       += "__" + session;
        if (!free()) {
            throw std::runtime_error("存档 " + world.folderName + " 正开着，请给这个工程换一个 world_folder_name");
        }
        printColoredAtomic("[MCDK] 同名的存档正开着，这个游戏改用 " + world.folderName, ConsoleColor::Yellow);
    }

} // namespace mcdk::detail

void mcdk::requireFreeDataDirectory() {
    if (!detail::claimDataDirectory()) {
        throw std::runtime_error(
            "数据目录正被另一个游戏使用：" + MCDevTool::getMinecraftDataPath().string()
            + "。先关掉那个游戏，或用 mcdk run --session <名字> 单独开一个"
        );
    }
}
