#include "mcdevtool/launcher_control.h"

#include "mcdevtool/env.h"

#include <algorithm>
#include <array>
#include <cerrno>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <optional>
#include <thread>
#include <utility>

#include <fcntl.h>
#include <poll.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <unistd.h>

namespace MCDevTool::MacOS {
    namespace fs = std::filesystem;
    using Json   = nlohmann::json;
    using Clock  = std::chrono::steady_clock;
    using Kind   = ControlError::Kind;

    namespace {
        constexpr int  ControlProtocol = 1;
        constexpr auto PythonPoll      = std::chrono::milliseconds(20);

        std::unexpected<ControlError> fail(Kind kind, std::string message) {
            return std::unexpected(ControlError{kind, {}, std::move(message)});
        }

        std::string text(const Json& object, const char* key) {
            const auto found = object.find(key);
            return found != object.end() && found->is_string() ? found->get<std::string>() : std::string{};
        }

        // pid 写下的控制文件里的 socket 路径。
        std::optional<fs::path> controlSocket(int pid) {
            const auto  file = getMinecraftDataPath() / "python-control.json";
            struct stat info{};
            // 能借这个通道在游戏里执行代码，所以只认自己的、别人改不了的文件。
            if (::lstat(file.c_str(), &info) != 0 || !S_ISREG(info.st_mode) || info.st_uid != ::getuid()
                || (info.st_mode & (S_IRWXG | S_IRWXO)) != 0) {
                return std::nullopt;
            }
            std::ifstream input(file, std::ios::binary);
            const auto    control = Json::parse(input, nullptr, false);
            if (!control.is_object() || control.value("protocol", Json{}) != ControlProtocol
                || control.value("pid", Json{}) != pid) {
                return std::nullopt;
            }
            const auto socket = text(control, "socket");
            return socket.empty() ? std::nullopt : std::optional<fs::path>{socket};
        }

        // 等到 socket 可读或可写；到时间返回 false。对端关闭也算就绪，由随后的读写发现。
        bool waitReady(int socket, short events, Clock::time_point deadline) {
            while (true) {
                const auto left = std::chrono::duration_cast<std::chrono::milliseconds>(deadline - Clock::now());
                if (left.count() <= 0) {
                    return false;
                }
                pollfd    entry{socket, events, 0};
                const int ready = ::poll(&entry, 1, static_cast<int>(std::min<long long>(left.count(), 60000)));
                if (ready > 0 || (ready < 0 && errno != EINTR)) {
                    return true;
                }
            }
        }

        bool shouldRetry() { return errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR; }
    } // namespace

    std::string randomRequestId() {
        constexpr char          digits[] = "0123456789abcdef";
        std::array<uint8_t, 16> bytes{};
        std::string             id;
        ::arc4random_buf(bytes.data(), bytes.size());
        for (const auto byte : bytes) {
            id += digits[byte >> 4];
            id += digits[byte & 15];
        }
        return id;
    }

    LauncherControl::LauncherControl(int socket, fs::path directory) noexcept
    : mSocket(socket),
      mDirectory(std::move(directory)) {}

    LauncherControl::~LauncherControl() {
        if (mSocket >= 0) {
            ::close(mSocket);
        }
    }

    LauncherControl::LauncherControl(LauncherControl&& other) noexcept
    : mSocket(std::exchange(other.mSocket, -1)),
      mDirectory(std::move(other.mDirectory)),
      mReceived(std::move(other.mReceived)),
      mLastId(other.mLastId) {}

    LauncherControl& LauncherControl::operator=(LauncherControl&& other) noexcept {
        std::swap(mSocket, other.mSocket);
        std::swap(mDirectory, other.mDirectory);
        std::swap(mReceived, other.mReceived);
        std::swap(mLastId, other.mLastId);
        return *this;
    }

    std::expected<LauncherControl, ControlError> LauncherControl::connect(int pid) {
        const auto  path = pid > 0 ? controlSocket(pid) : std::nullopt;
        sockaddr_un address{};
        if (!path || path->native().size() >= sizeof(address.sun_path)) {
            return fail(Kind::NotConnected, "The game has not opened its control channel.");
        }
        address.sun_family = AF_UNIX;
        std::strcpy(address.sun_path, path->c_str());

        LauncherControl control(::socket(AF_UNIX, SOCK_STREAM, 0), path->parent_path());
        const int       enabled = 1;
        pid_t           peer    = 0;
        socklen_t       length  = sizeof(peer);
        if (control.mSocket < 0 || ::fcntl(control.mSocket, F_SETFD, FD_CLOEXEC) != 0
            || ::setsockopt(control.mSocket, SOL_SOCKET, SO_NOSIGPIPE, &enabled, sizeof(enabled)) != 0
            || ::connect(control.mSocket, reinterpret_cast<const sockaddr*>(&address), sizeof(address)) != 0
            || ::getsockopt(control.mSocket, SOL_LOCAL, LOCAL_PEERPID, &peer, &length) != 0 || peer != pid
            || ::fcntl(control.mSocket, F_SETFL, O_NONBLOCK) != 0) {
            return fail(Kind::NotConnected, "The control channel of the game is closed.");
        }
        return control;
    }

    LauncherControl::Result LauncherControl::call(std::string_view method, const Json& params, Milliseconds timeout) {
        const auto deadline = Clock::now() + timeout;
        const auto closed   = [] { return fail(Kind::NotConnected, "The game closed its control channel."); };
        const auto late     = [&] {
            return fail(Kind::Timeout, "The launcher did not answer " + std::string{method} + " in time.");
        };

        const auto id      = ++mLastId;
        const auto request = Json{{"id", id}, {"method", method}, {"params", params}}
                                 .dump(-1, ' ', false, Json::error_handler_t::replace)
                           + "\n";
        for (std::size_t sent = 0; sent < request.size();) {
            const auto count = ::write(mSocket, request.data() + sent, request.size() - sent);
            if (count > 0) {
                sent += static_cast<std::size_t>(count);
            } else if (!shouldRetry()) {
                return closed();
            } else if (!waitReady(mSocket, POLLOUT, deadline)) {
                return late();
            }
        }

        while (true) {
            const auto end = mReceived.find('\n');
            if (end == std::string::npos) {
                std::array<char, 16384> buffer{};
                const auto              count = ::read(mSocket, buffer.data(), buffer.size());
                if (count > 0) {
                    mReceived.append(buffer.data(), static_cast<std::size_t>(count));
                } else if (count == 0 || !shouldRetry()) {
                    return closed();
                } else if (!waitReady(mSocket, POLLIN, deadline)) {
                    return late();
                }
                continue;
            }

            const auto answer = Json::parse(mReceived.substr(0, end), nullptr, false);
            mReceived.erase(0, end + 1);
            if (!answer.is_object() || answer.value("id", Json{}) != id) {
                continue; // 之前超时的请求迟到的回答
            }
            if (const auto error = answer.find("error"); error != answer.end() && error->is_object()) {
                return std::unexpected(ControlError{Kind::Rejected, {}, text(*error, "message")});
            }
            auto result = answer.value("result", Json{});
            if (result.is_object() && result.value("state", Json{}) == "failed") {
                auto message = text(result, "message");
                if (message.empty()) message = text(result, "error");
                if (message.empty()) message = text(result, "code");
                return std::unexpected(ControlError{Kind::Rejected, text(result, "code"), message});
            }
            return result;
        }
    }

    LauncherControl::Result LauncherControl::callPython(
        std::string_view module,
        std::string_view function,
        const Json&      arguments,
        Milliseconds     timeout
    ) {
        const auto deadline = Clock::now() + timeout;
        const Json request{{"request_id", randomRequestId()}};
        Json       submit          = request;
        submit["readiness"]        = "python";
        submit["queue_timeout_ms"] = std::clamp<long long>(timeout.count(), 1, 300000);
        submit["command"]          = {
            {"module_name", module},
            {"func_name", function},
            {"args", arguments},
            {"use_instance", false},
        };

        auto       answer  = call("submit", submit, timeout);
        const auto pending = [&answer] {
            return answer && ((*answer)["state"] == "queued" || (*answer)["state"] == "running");
        };
        while (pending() && Clock::now() < deadline) {
            std::this_thread::sleep_for(PythonPoll);
            answer = call("result", request, timeout);
        }
        if (pending()) {
            // 还没轮到就撤回，免得过一会儿又冒出来执行。
            (void)call("cancel", request, std::chrono::seconds(1));
            return fail(Kind::Timeout, "The game did not run the request in time.");
        }
        (void)call("release", request, std::chrono::seconds(1));
        if (!answer) {
            return answer;
        }
        return answer->value("value", Json{});
    }
} // namespace MCDevTool::MacOS
