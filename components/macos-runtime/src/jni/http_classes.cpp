#include "classes.hpp"

#include <array>
#include <atomic>
#include <cerrno>
#include <charconv>
#include <chrono>
#include <cstdint>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

#include <arpa/inet.h>
#include <netinet/in.h>
#include <stdlib.h>
#include <sys/socket.h>
#include <unistd.h>

#include "native_call.hpp"
#include "object.hpp"

// 沙箱只放行本机，所以普通的 HTTP 请求一律失败。WebSocket 要真的能用：引擎的联机信令走它，
// 两个客户端联机时另一头是 mcdk 在 127.0.0.1 上的中转。
namespace runtime::java {
    namespace {
        enum Opcode : std::uint8_t { Continuation = 0, Text = 1, Binary = 2, Close = 8, Ping = 9, Pong = 10 };

        constexpr std::size_t MaxHeader  = 16 << 10;
        constexpr std::size_t MaxMessage = 16 << 20;
        constexpr int         Failed     = -1;

        // 一条连接，发送的一方和接收的线程共用，最后一个放手的关掉它。
        class Connection {
        public:
            ~Connection() { ::close(mSocket); }

            bool open(const std::string& host, std::uint16_t port) {
                sockaddr_in address{};
                address.sin_family = AF_INET;
                address.sin_port   = htons(port);
                const int on       = 1;
                return ::inet_pton(AF_INET, host == "localhost" ? "127.0.0.1" : host.c_str(), &address.sin_addr) == 1
                    && ::setsockopt(mSocket, SOL_SOCKET, SO_NOSIGPIPE, &on, sizeof(on)) == 0
                    && ::connect(mSocket, reinterpret_cast<const sockaddr*>(&address), sizeof(address)) == 0;
            }

            bool write(std::string_view data) {
                const std::lock_guard lock(mWriting);
                while (!data.empty()) {
                    const auto count = ::send(mSocket, data.data(), data.size(), 0);
                    if (count < 0 && errno == EINTR) continue;
                    if (count <= 0) return false;
                    data.remove_prefix(static_cast<std::size_t>(count));
                }
                return true;
            }

            bool read(void* target, std::size_t size) {
                auto* bytes = static_cast<char*>(target);
                while (size > 0) {
                    const auto count = ::recv(mSocket, bytes, size, 0);
                    if (count < 0 && errno == EINTR) continue;
                    if (count <= 0) return false;
                    bytes += count;
                    size  -= static_cast<std::size_t>(count);
                }
                return true;
            }

            bool send(Opcode opcode, std::string_view payload) {
                std::string frame{static_cast<char>(0x80 | opcode)};
                const auto  length  = payload.size();
                const int   extra   = length < 126 ? 0 : length < 65536 ? 2 : 8;
                frame              += static_cast<char>(0x80 | (extra == 0 ? length : extra == 2 ? 126 : 127));
                for (int shift = (extra - 1) * 8; shift >= 0; shift -= 8) {
                    frame += static_cast<char>(static_cast<std::uint64_t>(length) >> shift);
                }
                std::array<char, 4> mask{}; // 客户端发出的内容必须盖上随机的掩码
                ::arc4random_buf(mask.data(), mask.size());
                frame.append(mask.data(), mask.size());
                for (std::size_t at = 0; at < length; ++at) frame += static_cast<char>(payload[at] ^ mask[at % 4]);
                return write(frame);
            }

            void shutdown() { ::shutdown(mSocket, SHUT_RDWR); } // 让接收的线程醒过来结束

            std::atomic<int> closing{0}; // 我们这边要求关闭时给的代码

        private:
            const int  mSocket = ::socket(AF_INET, SOCK_STREAM, 0);
            std::mutex mWriting;
        };

        struct Address {
            std::string   host;
            std::uint16_t port = 80;
            std::string   path = "/";
        };

        std::optional<Address> parse(std::string_view url) {
            constexpr std::string_view scheme = "ws://";
            if (!url.starts_with(scheme)) {
                return std::nullopt;
            }
            url.remove_prefix(scheme.size());
            Address    address;
            const auto slash = url.find('/');
            if (slash != std::string_view::npos) address.path = url.substr(slash);
            const auto authority = url.substr(0, slash);
            const auto colon     = authority.find(':');
            address.host         = authority.substr(0, colon);
            if (colon != std::string_view::npos) {
                std::from_chars(authority.data() + colon + 1, authority.data() + authority.size(), address.port);
            }
            return address;
        }

        class WebSocket : public Object {
        public:
            using Object::Object;
            ~WebSocket() override {
                if (mConnection) mConnection->shutdown();
            }

            void addHeader(const std::string& name, const std::string& value) {
                mHeaders += name + ": " + value + "\r\n";
            }

            void connect(const std::string& url, const std::string& protocol) {
                if (!protocol.empty()) addHeader("Sec-WebSocket-Protocol", protocol);
                mConnection = std::make_shared<Connection>();
                std::thread(run, mConnection, weak_from_this(), parse(url), mHeaders).detach();
            }

            bool send(Opcode opcode, std::string_view payload) {
                return mConnection && mConnection->send(opcode, payload);
            }

            void disconnect(int code) {
                if (!mConnection) {
                    return;
                }
                mConnection->closing = code;
                const char payload[]{static_cast<char>(code >> 8), static_cast<char>(code)};
                mConnection->send(Close, {payload, sizeof(payload)});
            }

        private:
            using Owner = std::weak_ptr<Object>;

            template <class... A>
            static void notify(const Owner& owner, std::string_view method, const A&... arguments) {
                const auto object = owner.lock();
                if (object) {
                    callNative(
                        HttpLibrary,
                        std::string("com_xbox_httpclient_HttpClientWebSocket_").append(method),
                        object,
                        arguments...
                    );
                }
            }

            // 接收的线程。对象没有人用了，连接就断开，线程随之结束。
            static void
            run(std::shared_ptr<Connection> connection,
                Owner                       owner,
                std::optional<Address>      address,
                std::string                 headers) {
                if (!address || !connection->open(address->host, address->port)) {
                    return notify(owner, "onFailure", Failed);
                }
                const int status = handshake(*connection, *address, headers);
                if (status != 101) {
                    return notify(owner, "onFailure", status);
                }
                notify(owner, "onOpen");
                const int code = receive(*connection, owner);
                notify(owner, code == Failed ? "onFailure" : "onClose", code);
            }

            // 返回 HTTP 的状态码，101 表示成功。
            static int handshake(Connection& connection, const Address& address, const std::string& headers) {
                // 16 个随机字节的 Base64：22 个字符加 “==”，最后那个字符只有两位有用，这里固定为 0。
                constexpr std::string_view digits = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
                std::string                key;
                for (int count = 0; count < 21; ++count) key += digits[::arc4random_uniform(64)];
                key                += "A==";
                const auto request  = "GET " + address.path + " HTTP/1.1\r\nHost: " + address.host + ":"
                                   + std::to_string(address.port)
                                   + "\r\nConnection: Upgrade\r\nUpgrade: websocket\r\nSec-WebSocket-Version: 13\r\n"
                                     "Sec-WebSocket-Key: "
                                   + key + "\r\n" + headers + "\r\n";
                std::string answer;
                if (!connection.write(request)) {
                    return Failed;
                }
                while (!answer.ends_with("\r\n\r\n")) { // 逐个字节读，后面可能紧跟着第一帧
                    char byte = 0;
                    if (answer.size() > MaxHeader || !connection.read(&byte, 1)) return Failed;
                    answer += byte;
                }
                int        status = Failed;
                const auto space  = answer.find(' ');
                if (space != std::string::npos) {
                    std::from_chars(answer.data() + space + 1, answer.data() + answer.size(), status);
                }
                return status;
            }

            // 一直收到连接结束。返回关闭的代码；没有正常关闭就断了时是 Failed。
            static int receive(Connection& connection, const Owner& owner) {
                std::string message;
                Opcode      kind = Text;
                while (!owner.expired()) { // 连上之前就没有人用了时，析构函数的 shutdown 没有起作用
                    std::array<std::uint8_t, 2> head{};
                    std::array<std::uint8_t, 8> wide{};
                    if (!connection.read(head.data(), head.size())) break;
                    const auto    opcode = static_cast<Opcode>(head[0] & 0x0F);
                    std::uint64_t length = head[1] & 0x7F;
                    if (length >= 126) {
                        const std::size_t extra = length == 126 ? 2 : 8;
                        if (!connection.read(wide.data(), extra)) break;
                        length = 0;
                        for (std::size_t at = 0; at < extra; ++at) length = length << 8 | wide[at];
                    }
                    if (length > MaxMessage - message.size()) {
                        return Failed;
                    }
                    std::string payload(length, '\0');
                    if (!connection.read(payload.data(), payload.size())) break;

                    if (opcode == Close) {
                        if (connection.closing == 0) connection.send(Close, payload.substr(0, 2));
                        return payload.size() < 2
                                 ? 1005
                                 : static_cast<std::uint8_t>(payload[0]) << 8 | static_cast<std::uint8_t>(payload[1]);
                    }
                    if (opcode == Ping) connection.send(Pong, payload);
                    if (opcode > Binary) continue;
                    if (opcode != Continuation) kind = opcode;
                    message += payload;
                    if ((head[0] & 0x80) == 0) continue; // 后面还有
                    const auto whole = std::exchange(message, {});
                    if (kind == Text) {
                        notify(owner, "onMessage", std::string_view(whole));
                    } else {
                        const Ref buffer = std::make_shared<ByteBuffer>(
                            const_cast<char*>(whole.data()),
                            static_cast<jlong>(whole.size())
                        );
                        notify(owner, "onBinaryMessage", buffer);
                    }
                }
                return connection.closing != 0 ? connection.closing.load() : Failed;
            }

            std::string                 mHeaders;
            std::shared_ptr<Connection> mConnection;
        };
    } // namespace

    void defineHttpClasses() {
        defineClass("com/xbox/httpclient/HttpClientWebSocket")
            .instances<WebSocket>()
            // 引擎从这个字段找回它自己的对象。
            .add(
                "<init>",
                [](WebSocket& self, jlong owner) {
                    self.type().field("owner", "J").write(self, Type<jlong>::to(owner));
                }
            )
            .add("addHeader", [](WebSocket& self, std::string name, std::string value) { self.addHeader(name, value); })
            .add("connect", [](WebSocket& self, std::string url, std::string protocol) { self.connect(url, protocol); })
            .add("sendMessage", [](WebSocket& self, std::string text) { return self.send(Text, text); })
            .add(
                "sendBinaryMessage",
                "(Ljava/nio/ByteBuffer;)Z",
                [](WebSocket& self, Ref content) {
                    const auto* buffer = dynamic_cast<const ByteBuffer*>(content.get());
                    return buffer != nullptr
                        && self.send(
                            Binary,
                            {static_cast<const char*>(buffer->address), static_cast<std::size_t>(buffer->capacity)}
                        );
                }
            )
            .add("disconnect", [](WebSocket& self, int code) { self.disconnect(code); })
            .ignore({"setPingInterval(J)V"});

        defineClass("com/xbox/httpclient/HttpClientRequest")
            .add(
                "doRequestAsync",
                [](Object& self, jlong call) {
                    std::thread([self = self.shared_from_this(), call] {
                        // 引擎收到失败时会放掉这次请求，等发起请求的函数先返回。
                        std::this_thread::sleep_for(std::chrono::milliseconds(20));
                        constexpr auto failed = "com_xbox_httpclient_HttpClientRequest_OnRequestFailed";
                        callNative(HttpLibrary, failed, self, call, "java.io.IOException", "", "", true);
                    }).detach();
                }
            )
            .ignore(
                {"<init>(Landroid/content/Context;)V",
                 "setHttpUrl(Ljava/lang/String;)V",
                 "setHttpHeader(Ljava/lang/String;Ljava/lang/String;)V",
                 "setHttpMethodAndBody(Ljava/lang/String;JLjava/lang/String;J)V"}
            );
        defineClass("com/xbox/httpclient/NetworkObserver")
            .ignore({"Initialize(Landroid/content/Context;)V", "Cleanup(Landroid/content/Context;)V"});
    }
} // namespace runtime::java
