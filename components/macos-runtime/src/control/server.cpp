#include "server.hpp"

#include <array>
#include <cerrno>
#include <cstring>
#include <system_error>

#include <fcntl.h>
#include <poll.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>

#include "../log.hpp"

namespace runtime {
    namespace fs = std::filesystem;

    namespace {
        constexpr std::size_t MaxLine = 1024 * 1024;

        std::system_error systemError(const std::string& what) { return {errno, std::generic_category(), what}; }

        // 先写临时文件再改名，读的人不会看到半截内容。
        void writePrivate(const fs::path& path, const std::string& text) {
            auto temporary  = path;
            temporary      += "." + std::to_string(::getpid());
            ::unlink(temporary.c_str());
            const int  file    = ::open(temporary.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0600);
            const bool written = file >= 0 && ::write(file, text.data(), text.size()) == std::ssize(text);
            ::close(file);
            if (!written || ::rename(temporary.c_str(), path.c_str()) != 0) {
                throw systemError("无法写入 " + path.string());
            }
        }

        bool wouldBlock() { return errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR; }
    } // namespace

    Json failure(std::string_view code, std::string_view message) {
        return {{"state", "failed"}, {"code", code}, {"message", message}};
    }

    Server::Server(Loop& loop, const fs::path& dataDirectory)
    : mLoop(loop),
      mMetadata(dataDirectory / "python-control.json") {
        std::string folder = "/tmp/mcdk-runtime-XXXXXX";
        if (::mkdtemp(folder.data()) == nullptr) {
            throw systemError("无法新建 " + folder);
        }
        mDirectory       = folder;
        const auto  path = mDirectory / "control.sock";
        sockaddr_un address{};
        address.sun_family = AF_UNIX;
        std::strcpy(address.sun_path, path.c_str());
        mListener = ::socket(AF_UNIX, SOCK_STREAM, 0);
        if (mListener < 0 || ::fcntl(mListener, F_SETFD, FD_CLOEXEC) != 0
            || ::fcntl(mListener, F_SETFL, O_NONBLOCK) != 0
            || ::bind(mListener, reinterpret_cast<const sockaddr*>(&address), sizeof(address)) != 0
            || ::listen(mListener, 16) != 0) {
            throw systemError("无法打开控制通道 " + path.string());
        }
    }

    void Server::start(Handler handler) {
        mHandler = std::move(handler);
        mLoop.post([this] { mLoop.watch(mListener, {[] { return POLLIN; }, [this](short) { accept(); }}); });
        writePrivate(
            mMetadata,
            Json{{"protocol", 1}, {"pid", ::getpid()}, {"socket", (mDirectory / "control.sock").string()}}.dump()
        );
    }

    void Server::close() {
        while (!mClients.empty()) drop(mClients.begin()->first);
        mLoop.unwatch(mListener);
        ::close(mListener);
        std::error_code ignored;
        fs::remove(mMetadata, ignored);
        fs::remove_all(mDirectory, ignored);
    }

    void Server::accept() {
        const int socket = ::accept(mListener, nullptr, nullptr);
        if (socket < 0) return;
        ::fcntl(socket, F_SETFD, FD_CLOEXEC);
        ::fcntl(socket, F_SETFL, O_NONBLOCK);
        const int id = ++mLastClient;
        mClients.emplace(id, Client{socket, {}, {}});
        const auto events = [this, id] {
            return static_cast<short>(mClients.at(id).output.empty() ? POLLIN : POLLIN | POLLOUT);
        };
        mLoop.watch(socket, {events, [this, id](short ready) { serve(id, ready); }});
    }

    void Server::serve(int id, short events) {
        auto& client = mClients.at(id);
        if ((events & POLLOUT) != 0) {
            const auto count = ::write(client.socket, client.output.data(), client.output.size());
            if (count < 0 && !wouldBlock()) return drop(id);
            if (count > 0) client.output.erase(0, static_cast<std::size_t>(count));
        }
        if ((events & ~POLLOUT) == 0) return;

        std::array<char, 64 * 1024> buffer{};
        const auto                  count = ::read(client.socket, buffer.data(), buffer.size());
        if (count == 0 || (count < 0 && !wouldBlock())) return drop(id);
        if (count > 0) client.input.append(buffer.data(), static_cast<std::size_t>(count));
        std::size_t start = 0;
        for (std::size_t end = 0; (end = client.input.find('\n', start)) != std::string::npos; start = end + 1) {
            handle(id, client.input.substr(start, end - start));
        }
        client.input.erase(0, start);
        if (client.input.size() > MaxLine) drop(id);
    }

    void Server::handle(int id, const std::string& line) {
        const auto request = Json::parse(line, nullptr, false);
        const auto number  = request.is_object() ? request.value("id", Json{}) : Json{};
        const auto refuse  = [&](std::string_view message) {
            send(id, {{"id", number}, {"error", {{"code", -32600}, {"message", message}}}});
        };
        const auto method = request.is_object() ? request.value("method", Json{}) : Json{};
        if (!method.is_string()) return refuse("Each line must be an object with id, method and params");

        const Reply reply = [this, id, number](Json result) {
            mLoop.post([this, id, answer = Json{{"id", number}, {"result", std::move(result)}}] { send(id, answer); });
        };
        try {
            if (!mHandler.request(id, method, request.value("params", Json::object()), reply)) {
                refuse("Unknown method " + method.get<std::string>());
            }
        } catch (const std::exception& error) {
            refuse(error.what());
        }
    }

    void Server::send(int id, const Json& answer) {
        const auto found = mClients.find(id);
        if (found == mClients.end()) return;
        // 引擎交来的字符串不一定是合法的 UTF-8。
        found->second.output += answer.dump(-1, ' ', false, Json::error_handler_t::replace) + '\n';
    }

    void Server::drop(int id) {
        const auto client = mClients.extract(id);
        mLoop.unwatch(client.mapped().socket);
        ::close(client.mapped().socket);
        mHandler.disconnected(id);
    }
} // namespace runtime
