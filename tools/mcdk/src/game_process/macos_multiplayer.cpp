#include "macos_multiplayer.hpp"

#include "macos_game.hpp"

#include <chrono>
#include <fstream>
#include <stdexcept>
#include <string>
#include <system_error>
#include <thread>
#include <utility>

#include <mcdevtool/env.h>
#include <mcdevtool/macos.h>
#include <nlohmann/json.hpp>

#include <mcdk/cli.hpp>
#include <mcdk/console_output.hpp>
#include <mcdk/env.hpp>

namespace mcdk::detail {
    namespace fs = std::filesystem;

    namespace {
        fs::path portFile(const fs::path& appData) { return appData / "multiplayer.json"; }

        RelayHost waitForHost(std::uint16_t port) {
            const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(120);
            RelayHost  host;
            bool       told = false;
            while (true) {
                switch (queryRelayHost(port, host)) {
                case RelayAnswer::Ready:
                    return host;
                case RelayAnswer::Unreachable:
                    throw std::runtime_error("要加入的游戏已经不在运行");
                case RelayAnswer::NotReady:
                    break;
                }
                if (std::chrono::steady_clock::now() > deadline) {
                    throw std::runtime_error("等了 120 秒，要加入的游戏还没有打开存档");
                }
                if (!std::exchange(told, true)) {
                    printColoredAtomic("[MCDK] 等主机打开存档...", ConsoleColor::DarkGray);
                }
                std::this_thread::sleep_for(std::chrono::milliseconds(200));
            }
        }

        // 这个工程里另一个从编辑器启动的游戏的中转端口，没有时为 0。
        // 它也许正在退出，也许还没打开存档，等到分得清再回答。
        std::uint16_t findHost(const std::string& self) {
            const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
            bool       told     = false;
            while (true) {
                bool          running = false;
                std::uint16_t opening = 0;
                for (const auto& record : listSessionRecords(fs::current_path())) {
                    if (record.name == self || !startedByEditor(record) || !isSessionAlive(record)) {
                        continue;
                    }
                    running         = true;
                    const auto port = hostRelayPort(record);
                    RelayHost  host;
                    const auto answer = port == 0 ? RelayAnswer::Unreachable : queryRelayHost(port, host);
                    if (answer == RelayAnswer::Ready) {
                        return port;
                    }
                    if (answer == RelayAnswer::NotReady) {
                        opening = port;
                    }
                }
                if (!running || std::chrono::steady_clock::now() > deadline) {
                    return opening;
                }
                if (!std::exchange(told, true)) {
                    printColoredAtomic("[MCDK] 已有一个游戏，等它打开存档或退出...", ConsoleColor::DarkGray);
                }
                std::this_thread::sleep_for(std::chrono::milliseconds(200));
            }
        }
    } // namespace

    Multiplayer::Multiplayer(const UserConfig& config, std::function<int()> opened) {
        if (config.multiplayer.joinPort != 0) {
            mRelayPort = config.multiplayer.joinPort;
            mHost      = waitForHost(mRelayPort);
            printColoredAtomic("[MCDK] 加入 " + mHost->player + " 的存档：" + mHost->world, ConsoleColor::Cyan);
            return;
        }
        mRelay = std::make_unique<SignalRelay>(
            [opened = std::move(opened), player = config.player.name, world = config.world.name] {
                const int times = opened();
                return times > 0 ? nlohmann::json{{"player", player}, {"world", world}, {"opened", times}}
                                 : nlohmann::json::object();
            }
        );
        mRelayPort = mRelay->port();
        mPortFile  = portFile(MCDevTool::getAppDataPath());
        std::ofstream(mPortFile, std::ios::trunc) << nlohmann::json{{"port", mRelayPort}};
    }

    Multiplayer::~Multiplayer() {
        // 游戏一退出，下一个就可能已经启动并写下了它的端口。
        if (!mPortFile.empty() && hostRelayPort(mPortFile.parent_path()) == mRelayPort) {
            std::error_code ignored;
            fs::remove(mPortFile, ignored);
        }
    }

    std::uint16_t hostRelayPort(const fs::path& appData) {
        std::ifstream input(portFile(appData));
        const auto    json = nlohmann::json::parse(input, nullptr, false);
        return json.is_object() ? json.value("port", std::uint16_t{0}) : std::uint16_t{0};
    }

    std::uint16_t hostRelayPort(const SessionRecord& record) {
        // 游戏启动之后记录才写全，在那之前不知道它的数据目录在哪里。
        if (record.gamePid == 0) {
            return 0;
        }
        return hostRelayPort(record.laneRoot.empty() ? MCDevTool::MacOS::homeDirectory() : fs::path(record.laneRoot));
    }

    void prepareBesideOthers(UserConfig& config, std::optional<lane::EntrySlot>& laneEntry) {
        auto&      automation = config.automation;
        const auto session    = automation.sessionName.empty() ? std::string("default") : automation.sessionName;
        if (getEnvIsSubprocessMode()) {
            config.multiplayer.joinPort = findHost(session);
            config.multiplayer.guestTag = session.substr(session.rfind('-') + 1); // default-2 → 2
        }
        const bool joins = config.multiplayer.joinPort != 0;
        if (joins || !claimDataDirectory()) {
            automation.laneLevel = lane::Level::Addons;
            automation.laneRoot  = lane::defaultRoot(fs::current_path(), session);
            cli::enterLane(config, automation.laneRoot.parent_path(), laneEntry);
        }
        if (joins) {
            return;
        }
        if (laneEntry) {
            printColoredAtomic("[MCDK] 另一个游戏正开着，这个游戏有自己的包目录，存档照旧", ConsoleColor::Cyan);
        }
        claimWorld(config, session);
    }

} // namespace mcdk::detail
