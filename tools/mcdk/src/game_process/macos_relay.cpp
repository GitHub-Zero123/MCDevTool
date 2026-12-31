#include "macos_relay.hpp"

#include <algorithm>
#include <cctype>
#include <cerrno>
#include <string_view>
#include <system_error>
#include <unordered_map>
#include <utility>

#include <CommonCrypto/CommonDigest.h>
#include <arpa/inet.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <poll.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <unistd.h>

#include <base64.hpp>
#include <nlohmann/json.hpp>

namespace mcdk::detail {
    namespace {
        using Json = nlohmann::json;

        constexpr std::size_t MaxHeader  = 16 * 1024;
        constexpr std::size_t MaxMessage = 1024 * 1024;

        enum Opcode : unsigned char { Continuation = 0, Text = 1, Close = 8, Ping = 9, Pong = 10 };

        sockaddr_in loopback(std::uint16_t port) {
            sockaddr_in address{};
            address.sin_family      = AF_INET;
            address.sin_port        = htons(port);
            address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
            return address;
        }

        void appendFrame(std::string& output, Opcode opcode, std::string_view payload) {
            output            += static_cast<char>(0x80 | opcode);
            const auto length  = payload.size();
            if (length < 126) {
                output += static_cast<char>(length);
            } else {
                const int bytes  = length < 65536 ? 2 : 8;
                output          += static_cast<char>(bytes == 2 ? 126 : 127);
                for (int shift = (bytes - 1) * 8; shift >= 0; shift -= 8) {
                    output += static_cast<char>(static_cast<std::uint64_t>(length) >> shift);
                }
            }
            output += payload;
        }

        std::string acceptKey(const std::string& key) {
            const auto                                       text = key + "258EAFA5-E914-47DA-95CA-C5AB0DC85B11";
            std::array<unsigned char, CC_SHA1_DIGEST_LENGTH> digest{};
            CC_SHA1(text.data(), static_cast<CC_LONG>(text.size()), digest.data());
            return base64::encode(reinterpret_cast<const char*>(digest.data()), digest.size());
        }

        std::string httpAnswer(std::string_view status, const std::string& body) {
            return "HTTP/1.1 " + std::string(status) + "\r\nContent-Type: application/json\r\nContent-Length: "
                 + std::to_string(body.size()) + "\r\nConnection: close\r\n\r\n" + body;
        }

        std::string_view trimmed(std::string_view text) {
            while (!text.empty() && text.front() == ' ') text.remove_prefix(1);
            while (!text.empty() && (text.back() == ' ' || text.back() == '\r')) text.remove_suffix(1);
            return text;
        }
    } // namespace

    struct SignalRelay::Client {
        int         socket = -1;
        std::string id; // 引擎的网络编号，握手后才有
        bool        host    = false;
        bool        open    = false;
        bool        closing = false; // 把 output 发完就关闭
        std::string input;
        std::string output;
        std::string message; // 分片消息的前半部分

        explicit Client(int descriptor) : socket(descriptor) {}
        Client(const Client&)            = delete;
        Client& operator=(const Client&) = delete;
        ~Client() { ::close(socket); }
    };

    SignalRelay::SignalRelay(std::function<Json()> describe) : mDescribe(std::move(describe)) {
        mListener         = ::socket(AF_INET, SOCK_STREAM, 0);
        auto      address = loopback(0);
        socklen_t length  = sizeof(address);
        if (mListener < 0 || ::fcntl(mListener, F_SETFD, FD_CLOEXEC) != 0
            || ::bind(mListener, reinterpret_cast<const sockaddr*>(&address), length) != 0
            || ::listen(mListener, 16) != 0
            || ::getsockname(mListener, reinterpret_cast<sockaddr*>(&address), &length) != 0
            || ::pipe(mWake.data()) != 0) {
            const std::system_error error(errno, std::generic_category(), "无法启动联机中转");
            if (mListener >= 0) ::close(mListener);
            throw error;
        }
        for (const int end : mWake) ::fcntl(end, F_SETFD, FD_CLOEXEC);
        ::fcntl(mListener, F_SETFL, O_NONBLOCK);
        mPort   = ntohs(address.sin_port);
        mThread = std::thread([this] { serve(); });
    }

    SignalRelay::~SignalRelay() {
        ::close(mWake[1]);
        mThread.join();
        ::close(mWake[0]);
        ::close(mListener);
    }

    void SignalRelay::serve() {
        std::vector<pollfd> watched;
        while (true) {
            watched.assign({{mWake[0], POLLIN, 0}, {mListener, POLLIN, 0}});
            for (const auto& client : mClients) {
                const auto events = static_cast<short>(POLLIN | (client->output.empty() ? 0 : POLLOUT));
                watched.push_back({client->socket, events, 0});
            }
            if (::poll(watched.data(), static_cast<nfds_t>(watched.size()), -1) < 0) {
                if (errno == EINTR) continue;
                return;
            }
            if (watched[0].revents != 0) {
                return; // 析构关掉了另一端
            }
            // receive 可能往别的连接的 output 里写，但不会增删连接，下标在这一轮里有效。
            std::vector<bool> finished(mClients.size(), false);
            for (std::size_t index = 0; index < mClients.size(); ++index) {
                if ((watched[index + 2].revents & (POLLIN | POLLHUP | POLLERR)) != 0) {
                    try {
                        finished[index] = !receive(*mClients[index]);
                    } catch (const std::exception&) {
                        finished[index] = true; // 内容不合格式，只断开它，中转不能跟着停
                    }
                }
            }
            for (std::size_t index = 0; index < mClients.size(); ++index) {
                auto& client = *mClients[index];
                if (!finished[index] && !client.output.empty()) {
                    const auto count = ::send(client.socket, client.output.data(), client.output.size(), 0);
                    if (count > 0) {
                        client.output.erase(0, static_cast<std::size_t>(count));
                    } else if (count < 0 && errno != EAGAIN && errno != EINTR) {
                        finished[index] = true;
                    }
                }
                finished[index] = finished[index] || (client.closing && client.output.empty());
            }
            std::size_t index = 0;
            std::erase_if(mClients, [&](const auto&) { return finished[index++]; });

            if ((watched[1].revents & POLLIN) != 0) {
                const int socket = ::accept(mListener, nullptr, nullptr);
                if (socket >= 0) {
                    ::fcntl(socket, F_SETFD, FD_CLOEXEC);
                    ::fcntl(socket, F_SETFL, O_NONBLOCK);
                    const int on = 1;
                    ::setsockopt(socket, SOL_SOCKET, SO_NOSIGPIPE, &on, sizeof(on));
                    mClients.push_back(std::make_unique<Client>(socket));
                }
            }
        }
    }

    bool SignalRelay::receive(Client& client) {
        char buffer[16 * 1024];
        while (true) {
            const auto count = ::recv(client.socket, buffer, sizeof(buffer), 0);
            if (count > 0) {
                client.input.append(buffer, static_cast<std::size_t>(count));
                if (client.input.size() > MaxMessage + MaxHeader) return false;
                continue;
            }
            if (count < 0 && errno == EINTR) continue;
            if (count < 0 && errno == EAGAIN) break;
            return false; // 对方断开
        }
        if (client.closing) return true;
        return client.open ? readFrames(client) : handshake(client);
    }

    bool SignalRelay::handshake(Client& client) {
        const auto end = client.input.find("\r\n\r\n");
        if (end == std::string::npos) {
            return client.input.size() <= MaxHeader;
        }
        const auto head = client.input.substr(0, end);
        client.input.erase(0, end + 4);

        std::unordered_map<std::string, std::string> fields;
        std::string                                  target;
        for (std::size_t start = 0; start < head.size();) {
            const auto stop = std::min(head.find("\r\n", start), head.size());
            const auto line = std::string_view(head).substr(start, stop - start);
            if (start == 0) {
                const auto first  = line.find(' ');
                const auto second = line.find(' ', first + 1);
                if (first == std::string_view::npos || second == std::string_view::npos) return false;
                target = line.substr(first + 1, second - first - 1);
            } else if (const auto colon = line.find(':'); colon != std::string_view::npos) {
                std::string name(line.substr(0, colon));
                std::ranges::transform(name, name.begin(), [](unsigned char c) {
                    return static_cast<char>(std::tolower(c));
                });
                fields[name] = trimmed(line.substr(colon + 1));
            }
            start = stop + 2;
        }

        if (fields.contains("origin")) {
            return false; // 引擎不带 Origin，带着的是浏览器里的网页
        }

        const auto key = fields.find("sec-websocket-key");
        if (key == fields.end()) {
            client.output  += target == "/host" ? hostAnswer() : httpAnswer("404 Not Found", "{}");
            client.closing  = true;
            return true;
        }

        // 引擎连接的地址是 /<网络编号>/<uid>/<seed>/<ticket>。
        std::vector<std::string> parts;
        for (std::size_t start = 1; start <= target.size();) {
            const auto stop = std::min(target.find('/', start), target.size());
            parts.push_back(target.substr(start, stop - start));
            start = stop + 1;
        }
        if (parts.size() < 3 || parts[0].empty()) return false;
        client.id   = parts[0];
        client.host = parts[2] == HostSeed;
        client.open = true;

        client.output += "HTTP/1.1 101 Switching Protocols\r\nUpgrade: websocket\r\nConnection: Upgrade\r\n"
                         "Sec-WebSocket-Accept: "
                       + acceptKey(key->second) + "\r\n";
        if (const auto protocol = fields.find("sec-websocket-protocol"); protocol != fields.end()) {
            const auto first  = std::string_view(protocol->second).substr(0, protocol->second.find(','));
            client.output    += "Sec-WebSocket-Protocol: " + std::string(trimmed(first)) + "\r\n";
        }
        client.output += "\r\n";
        // 引擎要先收到中继服务器列表才会开始连接。两个客户端在同一台机器上，用不着中继。
        const Json servers{{"ExpirationInSeconds", 604800}, {"TurnAuthServers", Json::array()}};
        appendFrame(client.output, Text, Json{{"Type", 2}, {"From", "Server"}, {"Message", servers.dump()}}.dump());
        return readFrames(client);
    }

    bool SignalRelay::readFrames(Client& client) {
        auto&       input = client.input;
        std::size_t start = 0;
        bool        alive = true;
        while (alive) {
            const auto* bytes     = reinterpret_cast<const unsigned char*>(input.data()) + start;
            const auto  available = input.size() - start;
            if (available < 2) break;
            const bool    final  = (bytes[0] & 0x80) != 0;
            const auto    opcode = static_cast<Opcode>(bytes[0] & 0x0F);
            const bool    masked = (bytes[1] & 0x80) != 0;
            std::uint64_t length = bytes[1] & 0x7F;
            std::size_t   header = 2;
            if (length >= 126) {
                const std::size_t extra = length == 126 ? 2 : 8;
                if (available < header + extra) break;
                length = 0;
                for (std::size_t i = 0; i < extra; ++i) length = (length << 8) | bytes[header + i];
                header += extra;
            }
            if (length > MaxMessage) return false;
            const auto* mask = bytes + header;
            if (masked) header += 4;
            if (available < header + length) break;

            std::string payload(reinterpret_cast<const char*>(bytes) + header, static_cast<std::size_t>(length));
            if (masked) {
                for (std::size_t i = 0; i < payload.size(); ++i) {
                    payload[i] = static_cast<char>(static_cast<unsigned char>(payload[i]) ^ mask[i & 3]);
                }
            }
            start += header + static_cast<std::size_t>(length);

            if (opcode == Close) {
                appendFrame(client.output, Close, payload);
                client.closing = true;
                alive          = false;
            } else if (opcode == Ping) {
                appendFrame(client.output, Pong, payload);
            } else if (opcode != Pong) {
                client.message += payload;
                if (client.message.size() > MaxMessage) return false;
                if (final) {
                    deliver(client, std::exchange(client.message, {}));
                }
            }
        }
        input.erase(0, start);
        return true;
    }

    void SignalRelay::deliver(Client& sender, const std::string& text) {
        const auto message = Json::parse(text, nullptr, false);
        if (!message.is_object() || message.value("Type", 0) != 1 || !message.contains("To")) {
            return; // 其余类型是发给大厅服务的，本机用不着
        }
        const auto& to     = message["To"];
        const auto  target = to.is_string() ? to.get<std::string>() : to.dump();
        // 重新登录时旧连接可能还没断，取最后一个。
        const auto found = std::ranges::find_if(mClients.rbegin(), mClients.rend(), [&](const auto& client) {
            return client->open && !client->closing && client->id == target;
        });
        if (found != mClients.rend()) {
            const Json forwarded{{"Type", 1}, {"From", sender.id}, {"Message", message.value("Message", Json(""))}};
            appendFrame((*found)->output, Text, forwarded.dump());
        } else {
            // 照大厅服务的格式说明对方不在，引擎马上就放弃，否则要等 15 秒。
            const Json reason{{"Code", 1}, {"Message", "Player not found"}};
            const Json refused{
                {"Type", 0},
                {"From", "Server"},
                {"MessageId", message.value("MessageId", Json())},
                {"Message", reason.dump()},
            };
            appendFrame(sender.output, Text, refused.dump());
        }
    }

    std::string SignalRelay::hostAnswer() const {
        const auto host        = std::ranges::find_if(mClients.rbegin(), mClients.rend(), [](const auto& client) {
            return client->open && !client->closing && client->host;
        });
        auto       description = mDescribe();
        if (host == mClients.rend() || description.empty()) {
            return httpAnswer("503 Service Unavailable", R"({"error":"not_ready"})");
        }
        description["id"] = (*host)->id;
        return httpAnswer("200 OK", description.dump());
    }

    RelayAnswer queryRelayHost(std::uint16_t port, RelayHost& host) {
        const int     socket = ::socket(AF_INET, SOCK_STREAM, 0);
        const timeval limit{3, 0};
        ::setsockopt(socket, SOL_SOCKET, SO_RCVTIMEO, &limit, sizeof(limit));
        const auto        address = loopback(port);
        const std::string request = "GET /host HTTP/1.1\r\nHost: 127.0.0.1\r\n\r\n";
        std::string       answer;
        if (::connect(socket, reinterpret_cast<const sockaddr*>(&address), sizeof(address)) != 0
            || ::send(socket, request.data(), request.size(), 0) != static_cast<ssize_t>(request.size())) {
            ::close(socket);
            return RelayAnswer::Unreachable;
        }
        char buffer[4096];
        for (ssize_t count = 0; (count = ::recv(socket, buffer, sizeof(buffer), 0)) > 0;) {
            answer.append(buffer, static_cast<std::size_t>(count));
        }
        ::close(socket);
        const auto body = answer.find("\r\n\r\n");
        const auto json = body == std::string::npos ? Json() : Json::parse(answer.substr(body + 4), nullptr, false);
        if (!json.is_object()) {
            return RelayAnswer::Unreachable;
        }
        if (!json.contains("id")) {
            return RelayAnswer::NotReady;
        }
        host = {json.value("player", ""), json.value("world", "")};
        return RelayAnswer::Ready;
    }

} // namespace mcdk::detail
