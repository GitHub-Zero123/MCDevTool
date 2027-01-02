// macOS 平台层里不需要游戏就能验证的部分：路径换算、引擎日志整理、环境变量、会话记录。
#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <mutex>
#include <optional>
#include <sstream>
#include <string>
#include <thread>
#include <vector>

#include <arpa/inet.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <sys/file.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <unistd.h>

#include <mcdevtool/env.h>
#include <mcdevtool/macos.h>
#include <mcdevtool/reload.h>
#include <mcdk/config.hpp>
#include <mcdk/game_environment.hpp>
#include <mcdk/lane.hpp>
#include <mcdk/macos_paths.hpp>
#include <mcdk/session_file.hpp>
#include <mcdk/world_project.hpp>

#include <nlohmann/json.hpp>

#include "../tools/mcdk/src/game_process/macos_game.hpp"
#include "../tools/mcdk/src/game_process/macos_log.hpp"
#include "../tools/mcdk/src/game_process/macos_relay.hpp"
#include "../tools/mcdk/src/macos_games.hpp"

namespace fs = std::filesystem;

namespace {
    int failures = 0;

    void check(bool condition, const std::string& what) {
        if (!condition) {
            ++failures;
            std::cerr << "FAILED: " << what << '\n';
        }
    }

    struct Lines {
        std::vector<std::string> output;
        std::vector<std::string> traceback;
    };

    template <class Feed>
    Lines filter(bool onlyMod, Feed&& feed) {
        Lines                         lines;
        mcdk::detail::EngineLogFilter log(
            [&lines](std::string line) { lines.output.push_back(std::move(line)); },
            [&lines](std::string line) { lines.traceback.push_back(std::move(line)); },
            onlyMod,
            {}
        );
        feed(log);
        log.finish();
        return lines;
    }

    void testPaths(const fs::path& root) {
        const auto project = root / "work" / "arrisMain";
        fs::create_directories(project);
        fs::create_directories(root / "work" / "arrisJei");
        fs::create_directories(root / "shared" / "AddOn" / "库");
        fs::current_path(project);

        check(
            mcdk::isWindowsPath("d:\\a\\b") && mcdk::isWindowsPath("D:/a") && !mcdk::isWindowsPath("./d:/a"),
            "识别 Windows 路径"
        );
        check(mcdk::localizePath("./") == fs::path("."), "相对路径保持原样");
        check(mcdk::localizePath("..\\arrisJei") == fs::path("../arrisJei"), "相对路径统一分隔符");
        const auto real = fs::canonical(root);
        check(mcdk::localizePath("d:\\MC\\Cpp\\AddOn\\arrisJei") == real / "work/arrisJei", "找到相邻目录");
        check(mcdk::localizePath("D:/x/shared/AddOn/库") == real / "shared/AddOn/库", "在更上层按末几级匹配");
        check(!fs::exists(mcdk::localizePath("D:/没有/这个")), "找不到时不瞎猜");
    }

    void testLog() {
        const auto mixed = filter(true, [](auto& log) {
            log.addOutput("22:38:03 Info  [MinecraftPE] [-----NativeJSCall-----] [Python] 不是模组的输出");
            log.addOutput("[Python] hello");
            log.addOutput("22:38:03 Error [GameScript] EngineScript:");
            log.addOutput("Traceback (most recent call last):");
            log.addOutput("  File \"mod/client/ui/uiManager.py\", line 339, in create_ui");
            log.addOutput("AttributeError: x");
            log.addOutput(": DefaultPyErr");
            log.addOutput("22:38:04 Error [GameScript] EngineScript:");
            log.addOutput("  File \"mod/common/system/eventBus.py\", line 300, in Post");
            log.addOutput("  File \"/work/bp/myMod/Server.py\", line 7, in onTick");
            log.addOutput("KeyError: 1");
            log.addOutput(": DefaultPyErr");
            log.addOutput("22:38:05 Info  [Minecraft] something");
        });
        check(mixed.output == std::vector<std::string>{"[Python] hello"}, "只保留模组自己的输出");
        check(
            mixed.traceback.size() == 4 && mixed.traceback.front() == "[Python] EngineScript:"
                && mixed.traceback.back() == "[Python] KeyError: 1",
            "引擎自己的异常略去，牵涉模组的保留完整堆栈"
        );

        const auto traceback = filter(true, [](auto& log) {
            log.addError("[Python] Traceback (most recent call last):");
            log.addError("[Python]   File \"mod/common/baseApp.py\", line 179, in RegisterSystem");
            log.addError("[Python] AttributeError: engine");
            log.addError("[Python] Traceback (most recent call last):");
            log.addError("[Python]   File \"/work/bp/myMod/Client.py\", line 1");
            log.addError("[Python]     def x(:");
            log.addError("[Python] SyntaxError: invalid syntax");
            log.addError("[Python] 直接写到标准错误的一行");
        });
        check(traceback.traceback.size() == 5, "标准错误里的堆栈同样按来源取舍");

        const auto unfinished = filter(true, [](auto& log) {
            log.addOutput("22:38:04 Error [GameScript] Exception exceptions.TypeError raised.");
            log.addOutput("\t\t error : filename = myMod/Server.py: name = Post linenum = 288");
        });
        check(unfinished.traceback.size() == 2, "游戏退出时没写完的异常不丢");

        const auto all = filter(false, [](auto& log) {
            log.addOutput("22:38:05 Debug [JNIVM] noise");
            log.addOutput("22:38:05 Warn  [Minecraft] pack problem");
        });
        check(all.output.size() == 1, "没有调试模组时输出引擎的提示");

        const auto failed = filter(true, [](auto& log) {
            log.addOutput("22:38:05 Info  [Launcher] Loaded Minecraft library");
            log.addOutput("22:38:05 Error [DeveloperCompat] unsupported engine");
        });
        check(failed.output.empty() && failed.traceback.size() == 1, "启动器自己的错误总是显示");
    }

    void testEnvironment() {
        ::setenv("MCDEV_HOST_TOKEN", "secret", 1);
        ::setenv("MCDK_TEST_VALUE", "outer", 1);
        mcdk::GameEnvironmentBuilder builder;
        builder.set(L"MCDEV_LOG_PROTOCOL", L"0").setUtf8(L"MCDK_TEST_VALUE", "中文");
        bool token = false, value = false, protocol = false;
        for (const auto& entry : std::move(builder).build()) {
            token    = token || entry.starts_with("MCDEV_HOST_TOKEN=");
            value    = value || entry == "MCDK_TEST_VALUE=中文";
            protocol = protocol || entry == "MCDEV_LOG_PROTOCOL=0";
        }
        check(!token && value && protocol, "MCDEV_* 不外泄，显式设置的变量生效");
    }

    void write(const fs::path& path, const std::string& text) {
        fs::create_directories(path.parent_path());
        std::ofstream(path, std::ios::binary) << text;
    }

    void testLane(const fs::path& base) {
        namespace lane      = mcdk::lane;
        const auto real     = base / "real";
        const auto data     = real / "MinecraftPE_Netease";
        const auto settings = fs::path("games/com.netease/minecraftpe/options.txt");
        write(data / settings, "real options");
        write(data / "minecraftWorlds/w1/level.dat", "real world");
        write(data / "games/com.netease/behavior_packs/p/manifest.json", "{}");

        const auto worlds = base / "worlds";
        lane::prepare(real, worlds, lane::Level::Worlds);
        const auto mine = worlds / "MinecraftPE_Netease";
        check(fs::is_regular_file(mine / settings) && !MCDevTool::isLink(mine / settings), "设置复制一份");
        check(fs::is_empty(mine / "minecraftWorlds") && !MCDevTool::isLink(mine / "minecraftWorlds"), "存档独享");
        check(fs::is_empty(mine / "games/com.netease/behavior_packs"), "包目录独享");
        write(mine / settings, "lane options");
        write(mine / "minecraftWorlds/mine/level.dat", "lane world");
        lane::prepare(real, worlds, lane::Level::Worlds);
        std::string text;
        std::getline(std::ifstream(mine / settings), text);
        check(text == "lane options" && fs::exists(mine / "minecraftWorlds/mine/level.dat"), "再次准备不动已有数据");
        bool refused = false;
        try {
            lane::prepare(real, worlds, lane::Level::Full);
        } catch (const std::exception&) {
            refused = true;
        }
        check(refused, "级别不能悄悄改变");

        const auto addons = base / "addons";
        lane::prepare(real, addons, lane::Level::Addons);
        check(
            MCDevTool::isLink(addons / "MinecraftPE_Netease/minecraftWorlds")
                && fs::exists(addons / "MinecraftPE_Netease/minecraftWorlds/w1/level.dat"),
            "addons 级别共享存档"
        );
        lane::remove(addons);
        lane::remove(worlds);
        check(!fs::exists(addons) && fs::exists(data / "minecraftWorlds/w1/level.dat"), "删除时不碰共享的真实存档");

        // 英文路径直接用；含中文时经由入口链接，被占用的槽位和真实目录都要跳过。
        const auto entries = base / "entries";
        const auto plain   = base / "plain";
        const auto chinese = base / "工程";
        fs::create_directories(plain);
        fs::create_directories(chinese);
        write(entries / "0/user.txt", "keep");
        check(lane::EntrySlot(entries, plain).path() == plain, "英文路径不需要入口");
        {
            const lane::EntrySlot first(entries, chinese);
            const lane::EntrySlot second(entries, chinese);
            check(first.path() == entries / "1" && second.path() == entries / "2", "各占一个空闲槽位");
            check(fs::equivalent(first.path(), chinese), "入口指向 Lane");
            lane::sweepEntries(entries);
            check(MCDevTool::isLink(entries / "1"), "使用中的入口不清理");
        }
        lane::sweepEntries(entries);
        check(
            !fs::exists(entries / "1") && !fs::exists(entries / "2") && fs::exists(entries / "0/user.txt"),
            "空闲入口清掉，真实目录保留"
        );
    }

    void testWorld(const fs::path& root) {
        const auto read = [](const fs::path& path) {
            std::ifstream input(path, std::ios::binary);
            return std::string{std::istreambuf_iterator(input), {}};
        };
        const auto source = root / "map", world = root / "world";
        write(source / "level.dat", "level");
        write(source / "db/CURRENT", "MANIFEST-000002\n");
        write(source / "db/000003.log", "log");
        write(source / "db/000005.ldb", "\x80\x1d\x30\x01table");
        fs::permissions(source / "db/CURRENT", fs::perms::owner_read);
        check(mcdk::deployWorldSource(source, world, true), "部署地图");
        mcdk::encodeWorldDatabase(world);
        mcdk::encodeWorldDatabase(world); // 第二次不再动
        // 取自安卓引擎存的 CURRENT
        check(
            read(world / "db/CURRENT")
                == "\x80\x1d\x30\x01\x75\x79\x7d\x7b\x7f\x7d\x66\x65\x15\x08\x03\x02\x09\x08\x07\x3b",
            "PC 存的数据库换成安卓引擎认的写法"
        );
        check(read(world / "db/000003.log") == "log", "日志不用换");
        check(read(world / "db/000005.ldb") == "\x80\x1d\x30\x01table", "已经是这种写法的不动");
        check(read(source / "db/CURRENT") == "MANIFEST-000002\n", "源地图不变");
    }

    void testSession(const fs::path& root) {
        mcdk::SessionRecord record{
            .name          = "t",
            .mcdkPid       = static_cast<std::uint32_t>(::getpid()),
            .mcdkStartTime = mcdk::currentProcessStartTime()
        };
        check(record.mcdkStartTime != 0 && mcdk::isSessionAlive(record), "认得自己");
        ++record.mcdkStartTime;
        check(!mcdk::isSessionAlive(record), "进程号被复用时不误认");
        check(!mcdk::takeSessionStopRequest(root, "t"), "没有停止记号");
        mcdk::requestSessionStop(root, "t");
        check(mcdk::takeSessionStopRequest(root, "t") && !mcdk::takeSessionStopRequest(root, "t"), "停止记号只用一次");
        const int port = mcdk::allocateLocalPort("localhost");
        check(port > 0 && mcdk::isLocalPortFree(port), "能分到空闲端口");
        for (const int family : {AF_INET, AF_INET6}) {
            const int        listener = ::socket(family, SOCK_STREAM, 0);
            sockaddr_storage address{};
            address.ss_family = static_cast<sa_family_t>(family);
            socklen_t length  = family == AF_INET ? sizeof(sockaddr_in) : sizeof(sockaddr_in6);
            if (family == AF_INET) {
                reinterpret_cast<sockaddr_in&>(address).sin_addr.s_addr = htonl(INADDR_LOOPBACK);
            } else {
                reinterpret_cast<sockaddr_in6&>(address).sin6_addr = in6addr_loopback;
            }
            const bool ready = ::bind(listener, reinterpret_cast<const sockaddr*>(&address), length) == 0
                            && ::listen(listener, 1) == 0
                            && ::getsockname(listener, reinterpret_cast<sockaddr*>(&address), &length) == 0;
            const int used = ntohs(
                family == AF_INET ? reinterpret_cast<const sockaddr_in&>(address).sin_port
                                  : reinterpret_cast<const sockaddr_in6&>(address).sin6_port
            );
            check(ready && !mcdk::isLocalPortFree(used), "IPv4、IPv6 上有一个在监听就不算空闲");
            ::close(listener);
            check(mcdk::isLocalPortFree(used), "关掉之后又空闲了");
        }
    }

    // 存一份完整日志，太大时换新的，只留一份旧的。
    void testRawLog(const fs::path& root) {
        const auto path   = root / "logs" / "engine.log";
        const auto ignore = [](std::string) {};
        {
            mcdk::detail::EngineLogFilter log(ignore, ignore, true, path);
            log.addOutput("上一次");
        }
        mcdk::detail::EngineLogFilter log(ignore, ignore, true, path);
        const auto                    firstLine = [](const fs::path& file) {
            std::string line;
            std::getline(std::ifstream(file), line);
            return line;
        };
        check(firstLine(path.string() + ".1") == "上一次" && fs::file_size(path) == 0, "上一次的日志留着");
        const std::string block(1 << 20, 'x');
        for (int count = 0; count < 63; ++count) log.addOutput(block);
        log.addOutput("换新之前");
        log.addOutput(block);
        check(
            fs::file_size(path.string() + ".1") > (63u << 20) && fs::file_size(path) == block.size() + 1,
            "写满 64 MB 换一份"
        );
    }

    // 监视的目录是链接时，回调给出的仍是调用方写的路径。
    void testWatchLinks(const fs::path& root) {
        const auto real = root / "真实/bp";
        const auto link = root / "链接";
        fs::create_directories(real / "scripts");
        fs::create_directory_symlink(real, link);
        std::mutex            mutex;
        std::vector<fs::path> changed;
        std::atomic<bool>     stop    = false;
        auto                  watcher = MCDevTool::HotReload::watchAndReloadPyFiles(
            std::vector<fs::path>{link},
            [&](const fs::path& path) {
                const std::scoped_lock lock(mutex);
                changed.push_back(path);
            },
            &stop
        );
        std::this_thread::sleep_for(std::chrono::milliseconds(300));
        std::ofstream(real / "scripts/main.py") << "x = 1\n";
        for (int attempt = 0; attempt < 60; ++attempt) {
            std::this_thread::sleep_for(std::chrono::milliseconds(50));
            const std::scoped_lock lock(mutex);
            if (!changed.empty()) break;
        }
        stop = true;
        stop.notify_all();
        if (watcher) watcher->join();
        check(!changed.empty() && changed.front() == link / "scripts/main.py", "经链接监视的文件，路径不变样");
    }

    // 数据目录和存档占住以后，别的 mcdk 就占不到了。
    void testLocks(const fs::path& root) {
        MCDevTool::setAppDataPathOverride(root / "data");
        check(mcdk::detail::claimDataDirectory() && mcdk::detail::claimDataDirectory(), "空着的数据目录能占住");
        const int other = ::open((MCDevTool::getMinecraftDataPath() / "launcher.lock").c_str(), O_RDWR);
        check(other >= 0 && ::flock(other, LOCK_EX | LOCK_NB) != 0, "占住之后别人拿不到");
        ::close(other);

        mcdk::UserConfig config;
        config.world.folderName = "空着的";
        config.world.name       = "存档";
        mcdk::detail::claimWorld(config, "default-2");
        check(config.world.folderName == "空着的" && config.world.name == "存档", "空着的存档照常打开");
        const int open = ::open((MCDevTool::getMinecraftWorldsPath() / "开着的.lock").c_str(), O_RDWR | O_CREAT, 0644);
        check(open >= 0 && ::flock(open, LOCK_EX | LOCK_NB) == 0, "另一个游戏开着的存档");
        config.world.folderName = "开着的";
        mcdk::detail::claimWorld(config, "default-2");
        check(
            config.world.folderName == "开着的__default-2" && config.world.name == "存档__default-2",
            "同一个存档不会开两次，改用带会话名的"
        );
        ::close(open);
        MCDevTool::setAppDataPathOverride({});
    }

    // 一个最小的 WebSocket 客户端，行为和引擎里的一样：先握手，发出的帧带掩码。
    class Peer {
    public:
        Peer(std::uint16_t port, const std::string& path) : mSocket(::socket(AF_INET, SOCK_STREAM, 0)) {
            const timeval limit{2, 0};
            ::setsockopt(mSocket, SOL_SOCKET, SO_RCVTIMEO, &limit, sizeof(limit));
            sockaddr_in address{};
            address.sin_family      = AF_INET;
            address.sin_port        = htons(port);
            address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
            if (::connect(mSocket, reinterpret_cast<const sockaddr*>(&address), sizeof(address)) == 0) {
                send(
                    "GET " + path
                    + " HTTP/1.1\r\nHost: x\r\nUpgrade: websocket\r\nConnection: Upgrade\r\n"
                      "Sec-WebSocket-Key: dGhlIHNhbXBsZSBub25jZQ==\r\nSec-WebSocket-Version: 13\r\n\r\n"
                );
                while (mInput.find("\r\n\r\n") == std::string::npos && more()) {}
                head = mInput.substr(0, mInput.find("\r\n\r\n"));
                mInput.erase(0, head.size() + 4);
            }
        }
        Peer(const Peer&)            = delete;
        Peer& operator=(const Peer&) = delete;
        ~Peer() { ::close(mSocket); }

        // pieces 大于 1 时拆成多个分片，每个字节单独发送，检验拼接。
        void text(const std::string& payload, std::size_t pieces = 1) {
            const auto size = payload.size() / pieces + 1;
            for (std::size_t start = 0, index = 0; start < payload.size(); start += size, ++index) {
                const auto  part = payload.substr(start, size);
                const bool  last = start + size >= payload.size();
                std::string frame{static_cast<char>((last ? 0x80 : 0) | (index == 0 ? 1 : 0))};
                if (part.size() < 126) {
                    frame += static_cast<char>(0x80 | part.size());
                } else {
                    frame += static_cast<char>(0x80 | 126);
                    frame += static_cast<char>(part.size() >> 8);
                    frame += static_cast<char>(part.size());
                }
                const std::string mask  = "\x11\x22\x33\x44";
                frame                  += mask;
                for (std::size_t i = 0; i < part.size(); ++i) frame += static_cast<char>(part[i] ^ mask[i % 4]);
                if (pieces == 1) {
                    send(frame);
                } else {
                    for (const char byte : frame) send({&byte, 1});
                }
            }
        }

        nlohmann::json next() {
            while (true) {
                if (mInput.size() >= 2) {
                    std::size_t length = static_cast<unsigned char>(mInput[1]);
                    std::size_t header = 2;
                    if (length == 126 && mInput.size() >= 4) {
                        length = static_cast<unsigned char>(mInput[2]) * 256u + static_cast<unsigned char>(mInput[3]);
                        header = 4;
                    }
                    if (length != 126 && mInput.size() >= header + length) {
                        const auto payload = mInput.substr(header, length);
                        mInput.erase(0, header + length);
                        return nlohmann::json::parse(payload, nullptr, false);
                    }
                }
                if (!more()) return {};
            }
        }

        std::string head;

    private:
        void send(std::string_view bytes) { (void)::send(mSocket, bytes.data(), bytes.size(), 0); }
        bool more() {
            char       buffer[4096];
            const auto count = ::recv(mSocket, buffer, sizeof(buffer), 0);
            if (count > 0) mInput.append(buffer, static_cast<std::size_t>(count));
            return count > 0;
        }

        int         mSocket;
        std::string mInput;
    };

    void testRelay() {
        std::atomic<bool>         opened = false;
        mcdk::detail::SignalRelay relay([&opened] {
            return opened ? nlohmann::json{{"player", "主机"}, {"world", "测试"}} : nlohmann::json::object();
        });
        mcdk::detail::RelayHost   host;
        using mcdk::detail::RelayAnswer;
        check(queryRelayHost(relay.port(), host) == RelayAnswer::NotReady, "没有主机时如实说明");
        check(queryRelayHost(1, host) == RelayAnswer::Unreachable, "端口上没有中转");

        Peer first(relay.port(), "/111/1001/host/local");
        check(first.head.find("s3pPLMBiTxaQ9kYGzzhZRbK+xOo=") != std::string::npos, "握手应答与标准里的例子一致");
        const auto servers = first.next();
        check(
            servers.value("Type", 0) == 2 && servers.value("Message", "").find("TurnAuthServers") != std::string::npos,
            "连上后先收到服务器列表"
        );
        check(queryRelayHost(relay.port(), host) == RelayAnswer::NotReady, "主机没打开存档时还不能加入");

        opened = true;
        check(
            queryRelayHost(relay.port(), host) == RelayAnswer::Ready && host.player == "主机" && host.world == "测试",
            "能问到主机"
        );

        Peer second(relay.port(), "/222/1002/guest/local");
        second.next();
        second.text(R"({"Type":1,"To":111,"Message":"OFFER"})");
        const auto offer = first.next();
        check(offer.value("From", "") == "222" && offer.value("Message", "") == "OFFER", "编号写成数字也能送到");
        const std::string large(40000, 'x');
        first.text(nlohmann::json{{"Type", 1}, {"To", "222"}, {"Message", large}}.dump(), 3);
        const auto reply = second.next();
        check(reply.value("From", "") == "111" && reply.value("Message", "") == large, "大消息和分片能拼回来");
        second.text(R"({"Type":1,"To":18293697732008839333,"Message":"x","MessageId":"m1"})");
        const auto refused = second.next();
        check(refused.value("Type", -1) == 0 && refused.value("MessageId", "") == "m1", "对方不在时马上告知");
        second.text("不是 JSON");
        second.text(R"({"Type":1,"To":"111","Message":"还在"})");
        check(first.next().value("Message", "") == "还在", "收件人不存在、内容不对都不影响后面的消息");

        second.text(R"({"Type":"1","To":"111"})");
        check(second.next().is_null(), "字段类型不对的连接被断开");
        Peer third(relay.port(), "/333/1003/guest/local");
        third.next();
        third.text(R"({"Type":1,"To":"111","Message":"第三个"})");
        check(first.next().value("Message", "") == "第三个", "断开一个不影响别的连接");
    }

    // APK 用系统的 tar 现造一个，清单里的文字和真的一样是 UTF-16。
    fs::path makeApk(const fs::path& root, const std::string& package, const std::string& version) {
        const auto  source = root / "apk";
        const auto  apk    = root / "手机 测试版.apk";
        std::string manifest;
        for (const char character : package + "|" + version) manifest += {character, '\0'};
        write(source / "AndroidManifest.xml", manifest);
        write(source / "assets/a.txt", "asset");
        write(source / "lib/arm64-v8a/libminecraftpe.so", "library");
        write(source / "classes.dex", "unused");
        const auto command = "/usr/bin/tar --format zip -cf '" + apk.string() + "' -C '" + source.string() + "' .";
        check(std::system(command.c_str()) == 0, "造出 APK");
        return apk;
    }

    void testImport(const fs::path& root) {
        ::setenv("MCDK_HOME", (root / "home").c_str(), 1);
        const auto games = MCDevTool::MacOS::gamesDirectory();
        const auto apk   = makeApk(root, "com.netease.mctest", "3.10.100.301421");

        std::istringstream dropped("'" + apk.string() + "' \n");
        auto* const        keyboard = std::cin.rdbuf(dropped.rdbuf());
        const auto         library  = mcdk::askForGame();
        std::cin.rdbuf(keyboard);
        check(
            library == games / "3.10.100.301421/lib/arm64-v8a/libminecraftpe.so" && fs::is_regular_file(library),
            "拖进来的 APK 导入成功"
        );
        check(
            fs::exists(games / "3.10.100.301421/assets/a.txt") && !fs::exists(games / "3.10.100.301421/classes.dex"),
            "只取需要的部分"
        );
        check(mcdk::importGame(apk) == library, "已经导入过的直接返回");

        (void)mcdk::importGame(makeApk(root, "com.netease.mctest", "3.9.100.1"));
        const auto found = MCDevTool::MacOS::gameLibraries();
        check(found.size() == 2 && found.front() == library, "新版本排在前面");

        const auto refuses = [](const fs::path& file) {
            try {
                (void)mcdk::importGame(file);
                return false;
            } catch (const std::exception&) {
                return true;
            }
        };
        check(refuses(makeApk(root, "com.netease.x19", "3.10.100.1")), "不是测试版的 APK 拒绝导入");
        check(refuses(root / "没有这个文件.apk"), "文件不存在");
        check(std::distance(fs::directory_iterator(games), {}) == 2, "失败后不留临时目录");
        ::unsetenv("MCDK_HOME");
    }
} // namespace

int main() {
    const auto root = fs::temp_directory_path() / ("mcdk-macos-test-" + std::to_string(::getpid()));
    fs::create_directories(root);
    testPaths(root);
    testLog();
    testEnvironment();
    testLane(root / "lane");
    testWorld(root / "world");
    testSession(root);
    testRelay();
    testRawLog(root);
    testWatchLinks(root);
    testLocks(root);
    testImport(root / "import");
    fs::current_path("/");
    fs::remove_all(root);
    std::cout << (failures == 0 ? "all passed\n" : "some checks failed\n");
    return failures == 0 ? 0 : 1;
}
