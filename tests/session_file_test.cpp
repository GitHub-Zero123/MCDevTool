#include <mcdk/session_file.hpp>

#include <algorithm>
#include <cstdlib>
#include <exception>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

#include <nlohmann/json.hpp>

#define NOMINMAX
#define WIN32_LEAN_AND_MEAN
#include <winsock2.h>
#include <ws2tcpip.h>

#include <windows.h>

namespace {
    namespace fs = std::filesystem;

    void require(bool condition, const char* message) {
        if (!condition) {
            throw std::runtime_error(message);
        }
    }

    mcdk::SessionRecord makeRecord(const char* name) {
        return {
            .name            = name,
            .state           = "process_started",
            .mcdkPid         = GetCurrentProcessId(),
            .mcdkStartTime   = mcdk::currentProcessStartTime(),
            .gamePid         = 1234,
            .worldFolderName = "世界__a",
            .mcpHost         = "127.0.0.1",
            .mcpPort         = 19140,
            .lane            = "worlds",
            .laneRoot        = "D:/项目/.mcdev/lanes/a",
        };
    }

    void testNames() {
        require(mcdk::isValidSessionName("smoke-1_A"), "plain name");
        for (const auto* name : {"", "a b", "a/b", "..", "a.b", "中文"}) {
            require(!mcdk::isValidSessionName(name), name);
        }
    }

    void testRoundTrip(const fs::path& project) {
        const auto path = mcdk::sessionRecordPath(project, "a");
        mcdk::writeSessionRecord(path, makeRecord("a"));
        require(fs::is_regular_file(mcdk::sessionsDirectory(project) / ".gitignore"), "sessions dir is ignored");

        const auto record = mcdk::readSessionRecord(path);
        require(record.has_value(), "record is readable");
        require(record->worldFolderName == "世界__a", "utf-8 survives");
        require(record->mcpPort == 19140 && record->lane == "worlds" && !record->exitCode, "fields survive");
        require(record->laneRoot == "D:/项目/.mcdev/lanes/a", "lane root survives");
        require(!mcdk::readSessionRecord(project / "missing.json"), "missing record");

        std::ofstream(project / "broken.json", std::ios::binary) << "{ nope";
        require(!mcdk::readSessionRecord(project / "broken.json"), "broken record");
    }

    void testLiveness() {
        auto record = makeRecord("a");
        require(mcdk::isSessionAlive(record), "own process is alive");
        require(mcdk::effectiveSessionState(record) == "process_started", "live state is kept");

        // pid 被别的进程复用时，启动时间对不上。
        record.mcdkStartTime += 1;
        require(!mcdk::isSessionAlive(record), "reused pid is not alive");
        require(mcdk::effectiveSessionState(record) == mcdk::SessionStateLost, "dead session is lost");

        record.state = mcdk::SessionStateExited;
        require(mcdk::effectiveSessionState(record) == mcdk::SessionStateExited, "exited stays exited");
    }

    void testWriter(const fs::path& project) {
        const auto path = mcdk::sessionRecordPath(project, "writer");
        std::error_code ignored;
        fs::remove(path, ignored);

        mcdk::SessionRecordWriter writer(path, makeRecord("writer"));
        writer.setState("game_ready");
        writer.clearMcpPort();
        require(!fs::exists(path), "nothing is written before start");

        writer.start(4321, "process_started");
        require(mcdk::readSessionRecord(path)->gamePid == 4321, "start writes the game pid");
        require(mcdk::readSessionRecord(path)->mcpPort == 0, "a port that belongs to someone else is not recorded");

        writer.setState("game_ready");
        require(mcdk::readSessionRecord(path)->state == "game_ready", "state update");

        writer.finish(mcdk::SessionStopExitCode);
        const auto record = mcdk::readSessionRecord(path);
        require(record->state == mcdk::SessionStateExited, "finish state");
        require(record->exitCode == mcdk::SessionStopExitCode, "finish exit code");
        require(mcdk::sessionRecordToJson(*record)["stopped"] == true, "stop is distinguishable");
    }

    void testList(const fs::path& project) {
        mcdk::writeSessionRecord(mcdk::sessionRecordPath(project, "b"), makeRecord("b"));
        std::ofstream(mcdk::sessionsDirectory(project) / "b.log", std::ios::binary) << "log";
        const auto records = mcdk::listSessionRecords(project);
        require(records.size() == 3, "only records are listed");
        require(records[0].name == "a" && records[1].name == "b", "records are sorted");
        require(mcdk::listSessionRecords(project / "none").empty(), "no sessions directory");
    }

    // 运行中的会话占着名字，已经结束的让出来。
    void testReservedNames(const fs::path& project) {
        const auto reserve = [&project] { return mcdk::reserveSessionName(project, "editor", "{}"); };
        require(reserve() == "editor" && reserve() == "editor-2" && reserve() == "editor-3", "names are unique");
        const auto path   = mcdk::sessionRecordPath(project, "editor-2");
        auto       record = mcdk::readSessionRecord(path).value_or(mcdk::SessionRecord{});
        require(record.gamePid == 0 && mcdk::isSessionAlive(record), "the name is taken at once");
        record.mcdkStartTime += 1;
        mcdk::writeSessionRecord(path, record);
        require(reserve() == "editor-2", "a dead session gives its name back");
    }

    void testPortAllocation() {
        const int port = mcdk::allocateLocalPort("localhost");
        require(port > 0 && port <= 65535, "allocated port");
        require(mcdk::isLocalPortFree(port), "allocated port is free");
        require(mcdk::localConnectAddress("0.0.0.0") == "127.0.0.1", "0.0.0.0 cannot be connected to");
        require(mcdk::localConnectAddress("localhost") == "localhost", "other addresses stay as they are");

        WSADATA data{};
        require(WSAStartup(MAKEWORD(2, 2), &data) == 0, "winsock");
        for (const std::string host : {"127.0.0.1", "0.0.0.0", "::1", "::"}) {
            const int        family = host.contains(':') ? AF_INET6 : AF_INET;
            sockaddr_storage address{};
            auto&            v4     = reinterpret_cast<sockaddr_in&>(address);
            auto&            v6     = reinterpret_cast<sockaddr_in6&>(address);
            int              length = family == AF_INET ? sizeof(v4) : sizeof(v6);
            address.ss_family       = static_cast<ADDRESS_FAMILY>(family);
            inet_pton(family, host.c_str(), family == AF_INET ? static_cast<void*>(&v4.sin_addr) : &v6.sin6_addr);
            // 只占住不监听：在全部地址上监听会弹出防火墙提示。
            const SOCKET taken = ::socket(family, SOCK_STREAM, IPPROTO_TCP);
            if (::bind(taken, reinterpret_cast<const sockaddr*>(&address), length) != 0) {
                closesocket(taken);
                continue; // 没有 IPv6
            }
            ::getsockname(taken, reinterpret_cast<sockaddr*>(&address), &length);
            const auto used = ntohs(family == AF_INET ? v4.sin_port : v6.sin6_port);
            require(!mcdk::isLocalPortFree(used), "a port taken on any local address counts");
            closesocket(taken);
            require(mcdk::isLocalPortFree(used), "free again after closing");
        }
        WSACleanup();
    }
} // namespace

int main() {
    const auto project = fs::temp_directory_path() / fs::u8path("mcdk_会话_测试");
    try {
        fs::remove_all(project);
        fs::create_directories(project);
        testNames();
        testRoundTrip(project);
        testLiveness();
        testWriter(project);
        testList(project);
        testReservedNames(project);
        testPortAllocation();
        fs::remove_all(project);
    } catch (const std::exception& exception) {
        std::cerr << "FAILED: " << exception.what() << '\n';
        return EXIT_FAILURE;
    }
    std::cout << "session file tests passed\n";
    return EXIT_SUCCESS;
}
