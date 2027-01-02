#include "network.hpp"

#include <algorithm>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <string>
#include <string_view>
#include <utility>

#include <arpa/inet.h>
#include <fcntl.h>
#include <ifaddrs.h>
#include <net/if.h>
#include <netdb.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>

#include "abi.hpp"
#include "topics.hpp"
#include "translate.hpp"

namespace runtime::bionic {
    namespace {
        constexpr int AndroidInet6 = 10;

        int hostFamily(int family) { return family == AndroidInet6 ? AF_INET6 : family; }
        int androidFamily(int family) { return family == AF_INET6 ? AndroidInet6 : family; }

        // sockaddr 只有开头两个字节不同：安卓是 16 位的地址族，苹果是长度和 8 位的地址族。
        class HostAddress {
        public:
            HostAddress(const void* android, socklen_t length) {
                std::uint16_t family;
                if (android == nullptr || length < sizeof(family)) {
                    return;
                }
                std::memcpy(&family, android, sizeof(family));
                // 苹果要求长度正好，Linux 允许更长
                const std::size_t exact = family == AF_INET      ? sizeof(sockaddr_in)
                                        : family == AndroidInet6 ? sizeof(sockaddr_in6)
                                                                 : sizeof(sockaddr_un);
                mLength                 = std::min<socklen_t>(length, exact);
                std::memcpy(&mStorage, android, mLength);
                mStorage.ss_len    = static_cast<std::uint8_t>(mLength);
                mStorage.ss_family = static_cast<sa_family_t>(hostFamily(family));
            }

            [[nodiscard]] const sockaddr* get() const {
                return mLength == 0 ? nullptr : reinterpret_cast<const sockaddr*>(&mStorage);
            }
            [[nodiscard]] socklen_t length() const { return mLength; }

        private:
            sockaddr_storage mStorage{};
            socklen_t        mLength = 0;
        };

        // 按安卓的样子写到 out；length 进来是容量，出去是地址真正的长度。
        void writeAddress(const sockaddr* host, socklen_t hostLength, void* out, socklen_t* length) {
            sockaddr_storage storage{};
            std::memcpy(&storage, host, std::min<std::size_t>(hostLength, sizeof(storage)));
            const auto family = static_cast<std::uint16_t>(androidFamily(host->sa_family));
            std::memcpy(&storage, &family, sizeof(family));
            std::memcpy(out, &storage, std::min(*length, hostLength));
            *length = hostLength;
        }

        // 会填一个地址的系统函数：accept、getsockname……
        template <class Call>
        auto receiveAddress(void* address, socklen_t* length, Call call) {
            sockaddr_storage host{};
            socklen_t        size   = sizeof(host);
            const auto       result = checked(call(reinterpret_cast<sockaddr*>(&host), &size));
            if (result >= 0 && address != nullptr && length != nullptr) {
                writeAddress(reinterpret_cast<const sockaddr*>(&host), size, address, length);
            }
            return result;
        }

        // 引擎用到的，加上同类的几个；其余的返回 ENOPROTOOPT。
        struct Option {
            int androidLevel;
            int androidName;
            int level;
            int name;
        };
        constexpr int    AndroidSocket = 1; // SOL_SOCKET
        constexpr Option Options[]{
            {AndroidSocket, 2, SOL_SOCKET, SO_REUSEADDR},
            {AndroidSocket, 3, SOL_SOCKET, SO_TYPE},
            {AndroidSocket, 4, SOL_SOCKET, SO_ERROR},
            {AndroidSocket, 6, SOL_SOCKET, SO_BROADCAST},
            {AndroidSocket, 7, SOL_SOCKET, SO_SNDBUF},
            {AndroidSocket, 8, SOL_SOCKET, SO_RCVBUF},
            {AndroidSocket, 9, SOL_SOCKET, SO_KEEPALIVE},
            {AndroidSocket, 13, SOL_SOCKET, SO_LINGER_SEC},
            {AndroidSocket, 15, SOL_SOCKET, SO_REUSEPORT},
            {AndroidSocket, 20, SOL_SOCKET, SO_RCVTIMEO},
            {AndroidSocket, 21, SOL_SOCKET, SO_SNDTIMEO},
            {AndroidSocket, 29, SOL_SOCKET, SO_TIMESTAMP},
            {IPPROTO_IP, 1, IPPROTO_IP, IP_TOS},
            {IPPROTO_IP, 2, IPPROTO_IP, IP_TTL},
            {IPPROTO_IP, 3, IPPROTO_IP, IP_HDRINCL},
            {IPPROTO_IP, 13, IPPROTO_IP, IP_RECVTOS},
            {IPPROTO_IP, 32, IPPROTO_IP, IP_MULTICAST_IF},
            {IPPROTO_IP, 33, IPPROTO_IP, IP_MULTICAST_TTL},
            {IPPROTO_IP, 34, IPPROTO_IP, IP_MULTICAST_LOOP},
            {IPPROTO_IP, 35, IPPROTO_IP, IP_ADD_MEMBERSHIP},
            {IPPROTO_IP, 36, IPPROTO_IP, IP_DROP_MEMBERSHIP},
            {IPPROTO_IPV6, 16, IPPROTO_IPV6, IPV6_UNICAST_HOPS},
            {IPPROTO_IPV6, 17, IPPROTO_IPV6, IPV6_MULTICAST_IF},
            {IPPROTO_IPV6, 18, IPPROTO_IPV6, IPV6_MULTICAST_HOPS},
            {IPPROTO_IPV6, 19, IPPROTO_IPV6, IPV6_MULTICAST_LOOP},
            {IPPROTO_IPV6, 20, IPPROTO_IPV6, IPV6_JOIN_GROUP},
            {IPPROTO_IPV6, 21, IPPROTO_IPV6, IPV6_LEAVE_GROUP},
            {IPPROTO_IPV6, 26, IPPROTO_IPV6, IPV6_V6ONLY},
            {IPPROTO_IPV6, 66, IPPROTO_IPV6, IPV6_RECVTCLASS},
            {IPPROTO_IPV6, 67, IPPROTO_IPV6, IPV6_TCLASS},
            {IPPROTO_TCP, 1, IPPROTO_TCP, TCP_NODELAY},
            {IPPROTO_TCP, 4, IPPROTO_TCP, TCP_KEEPALIVE},
            {IPPROTO_TCP, 5, IPPROTO_TCP, TCP_KEEPINTVL},
            {IPPROTO_TCP, 6, IPPROTO_TCP, TCP_KEEPCNT},
        };

        const Option* findOption(int level, int name) {
            const auto* const found = std::ranges::find_if(Options, [&](const Option& option) {
                return option.androidLevel == level && option.androidName == name;
            });
            return found == std::end(Options) ? nullptr : found;
        }

        int setOption(int socket, int level, int name, const void* value, socklen_t length) {
            const Option* const option = findOption(level, name);
            if (option == nullptr) {
                return fail(ENOPROTOOPT);
            }
            if (option->level == SOL_SOCKET && option->name == SO_REUSEADDR) {
                // Linux 允许几个 UDP 套接字借它绑定同一个端口，苹果上这是 SO_REUSEPORT
                int       type = 0;
                socklen_t size = sizeof(type);
                ::getsockopt(socket, SOL_SOCKET, SO_TYPE, &type, &size);
                if (type == SOCK_DGRAM) {
                    ::setsockopt(socket, SOL_SOCKET, SO_REUSEPORT, value, length);
                }
            }
            return checked(::setsockopt(socket, option->level, option->name, value, length));
        }

        // 对方的进程、用户和组（SO_PEERCRED）。苹果要分两次问。
        int peerIdentity(int socket, void* value, socklen_t* length) {
            struct {
                pid_t process;
                uid_t user;
                gid_t group;
            } peer;
            socklen_t size = sizeof(peer.process);
            if (::getsockopt(socket, SOL_LOCAL, LOCAL_PEERPID, &peer.process, &size) != 0
                || ::getpeereid(socket, &peer.user, &peer.group) != 0) {
                return checked(-1);
            }
            *length = std::min<socklen_t>(*length, sizeof(peer));
            std::memcpy(value, &peer, *length);
            return 0;
        }

        int getOption(int socket, int level, int name, void* value, socklen_t* length) {
            constexpr int PeerIdentity = 17;
            if (level == AndroidSocket && name == PeerIdentity) {
                return peerIdentity(socket, value, length);
            }
            const Option* const option = findOption(level, name);
            if (option == nullptr) {
                return fail(ENOPROTOOPT);
            }
            const int result = checked(::getsockopt(socket, option->level, option->name, value, length));
            if (result == 0 && option->level == SOL_SOCKET && option->name == SO_ERROR) {
                auto& error = *static_cast<int*>(value);
                error       = androidError(error);
            }
            return result;
        }

        // 安卓可以把这两个和套接字的类型写在一起。
        constexpr int NonBlock  = 0x800;
        constexpr int CloseExec = 0x80000;

        // 对方已经关闭时，写入只返回错误、不发 SIGPIPE。安卓代码靠每次发送带的 MSG_NOSIGNAL，这里一次设好。
        int prepared(int socket, int type = 0) {
            constexpr int enabled = 1;
            if (socket >= 0) {
                ::setsockopt(socket, SOL_SOCKET, SO_NOSIGPIPE, &enabled, sizeof(enabled));
            }
            if (socket >= 0 && (type & NonBlock) != 0) {
                ::fcntl(socket, F_SETFL, O_NONBLOCK);
            }
            if (socket >= 0 && (type & CloseExec) != 0) {
                ::fcntl(socket, F_SETFD, FD_CLOEXEC);
            }
            return socket;
        }

        int createSocket(int family, int type, int protocol) {
            if (family != AF_UNIX && family != AF_INET && family != AndroidInet6) {
                return fail(EAFNOSUPPORT);
            }
            return prepared(checked(::socket(hostFamily(family), type & ~(NonBlock | CloseExec), protocol)), type);
        }

        int createPair(int family, int type, int protocol, int* sockets) {
            const int result = checked(::socketpair(family, type & ~(NonBlock | CloseExec), protocol, sockets));
            if (result == 0) {
                prepared(sockets[0], type);
                prepared(sockets[1], type);
            }
            return result;
        }

        int bindSocket(int socket, const void* address, socklen_t length) {
            const HostAddress host(address, length);
            return checked(::bind(socket, host.get(), host.length()));
        }
        int connectSocket(int socket, const void* address, socklen_t length) {
            const HostAddress host(address, length);
            return checked(::connect(socket, host.get(), host.length()));
        }

        int acceptSocket(int socket, void* address, socklen_t* length) {
            const int accepted = prepared(receiveAddress(address, length, [&](sockaddr* host, socklen_t* size) {
                return ::accept(socket, host, size);
            }));
            if (accepted >= 0) {
                ::fcntl(accepted, F_SETFL, 0); // 苹果的新连接沿用监听套接字的非阻塞，Linux 的不会
            }
            return accepted;
        }

        template <int (*Function)(int, sockaddr*, socklen_t*)>
        int addressOf(int socket, void* address, socklen_t* length) {
            return receiveAddress(address, length, [&](sockaddr* host, socklen_t* size) {
                return Function(socket, host, size);
            });
        }

        // 没有列出的 MSG_NOSIGNAL（0x4000）见 prepared。
        constexpr Flag MessageFlags[]{
            {0x1, MSG_OOB},
            {0x2, MSG_PEEK},
            {0x4, MSG_DONTROUTE},
            {0x8, MSG_CTRUNC},
            {0x20, MSG_TRUNC},
            {0x40, MSG_DONTWAIT},
            {0x100, MSG_WAITALL},
        };

        ssize_t sendData(int socket, const void* data, std::size_t size, int flags) {
            return checked(::send(socket, data, size, hostFlags(MessageFlags, flags)));
        }
        ssize_t receiveData(int socket, void* data, std::size_t size, int flags) {
            return checked(::recv(socket, data, size, hostFlags(MessageFlags, flags)));
        }

        ssize_t
        sendTo(int socket, const void* data, std::size_t size, int flags, const void* address, socklen_t length) {
            const HostAddress host(address, length);
            return checked(::sendto(socket, data, size, hostFlags(MessageFlags, flags), host.get(), host.length()));
        }
        ssize_t receiveFrom(int socket, void* data, std::size_t size, int flags, void* address, socklen_t* length) {
            return receiveAddress(address, length, [&](sockaddr* host, socklen_t* hostSize) {
                return ::recvfrom(socket, data, size, hostFlags(MessageFlags, flags), host, hostSize);
            });
        }

        ssize_t sendMessage(int socket, const MessageHeader* message, int flags) {
            if (message->controlLength != 0) {
                return fail(EINVAL); // 引擎发送时从不带附加数据
            }
            const HostAddress address(message->name, message->nameLength);
            msghdr            host{};
            host.msg_name    = const_cast<sockaddr*>(address.get());
            host.msg_namelen = address.length();
            host.msg_iov     = static_cast<iovec*>(message->vectors);
            host.msg_iovlen  = static_cast<int>(message->vectorCount);
            return checked(::sendmsg(socket, &host, hostFlags(MessageFlags, flags)));
        }

        constexpr std::size_t aligned(std::size_t size) { return (size + 7) & ~std::size_t{7}; }

        // WebRTC 从附加数据里读收到的时刻和服务类型（TOS）。改写成安卓的样子，放不下的丢掉。
        void copyControl(const msghdr& host, MessageHeader* message) {
            auto* const       out      = static_cast<std::byte*>(message->control);
            const std::size_t capacity = std::exchange(message->controlLength, 0);
            const auto        append   = [&](int level, int type, const void* data, std::size_t size) {
                const ControlHeader header{sizeof(ControlHeader) + size, level, type};
                const auto          offset = message->controlLength;
                if (offset + aligned(header.length) > capacity) {
                    message->flags |= androidFlags(MessageFlags, MSG_CTRUNC);
                    return;
                }
                std::memcpy(out + offset, &header, sizeof(header));
                std::memcpy(out + offset + sizeof(header), data, size);
                message->controlLength = offset + aligned(header.length);
            };
            for (auto* item = CMSG_FIRSTHDR(&host); item != nullptr; item = CMSG_NXTHDR(&host, item)) {
                const auto* const data = CMSG_DATA(item);
                if (item->cmsg_level == SOL_SOCKET && item->cmsg_type == SCM_TIMESTAMP) {
                    timeval time;
                    std::memcpy(&time, data, sizeof(time));
                    const TimeValue android{time.tv_sec, time.tv_usec};
                    append(AndroidSocket, 29, &android, sizeof(android));
                } else if (item->cmsg_level == IPPROTO_IP && item->cmsg_type == IP_RECVTOS) {
                    append(IPPROTO_IP, 1, data, 1); // IP_TOS
                } else if (item->cmsg_level == IPPROTO_IPV6 && item->cmsg_type == IPV6_TCLASS) {
                    append(IPPROTO_IPV6, 67, data, sizeof(int));
                }
            }
        }

        ssize_t receiveMessage(int socket, MessageHeader* message, int flags) {
            std::byte control[256];
            msghdr    host{};
            host.msg_iov        = static_cast<iovec*>(message->vectors);
            host.msg_iovlen     = static_cast<int>(message->vectorCount);
            host.msg_control    = message->controlLength == 0 ? nullptr : control;
            host.msg_controllen = message->controlLength == 0 ? 0 : sizeof(control);
            return receiveAddress(message->name, &message->nameLength, [&](sockaddr* address, socklen_t* size) {
                host.msg_name       = address;
                host.msg_namelen    = *size;
                const auto received = ::recvmsg(socket, &host, hostFlags(MessageFlags, flags));
                if (received >= 0) {
                    *size          = host.msg_namelen;
                    message->flags = androidFlags(MessageFlags, host.msg_flags);
                    copyControl(host, message);
                }
                return received;
            });
        }

        ControlHeader* nextControl(MessageHeader* message, ControlHeader* item) {
            auto* const next = reinterpret_cast<std::byte*>(item) + aligned(item->length);
            auto* const end  = static_cast<std::byte*>(message->control) + message->controlLength;
            const bool  last = item->length < sizeof(ControlHeader) || next + sizeof(ControlHeader) > end;
            return last ? nullptr : reinterpret_cast<ControlHeader*>(next);
        }

        constexpr Flag LookupFlags[]{
            {0x1, AI_PASSIVE},
            {0x2, AI_CANONNAME},
            {0x8, AI_NUMERICSERV},
        };

        // 沙盒挡住了域名查询，系统会等上几分钟才放弃。所以只认数字地址和 localhost，别的名字立即失败。
        std::string numericHost(const char* name, bool version6) {
            return std::string_view(name) != "localhost" ? name : version6 ? "::1" : "127.0.0.1";
        }

        // addrinfo 的布局两边相同，内容要换，所以连同地址另存一份。
        struct Address {
            addrinfo         info;
            sockaddr_storage storage;
            char             name[INET6_ADDRSTRLEN];
        };

        int lookUp(const char* node, const char* service, const addrinfo* hints, addrinfo** result) {
            addrinfo host{};
            if (hints != nullptr) {
                host.ai_flags    = hostFlags(LookupFlags, hints->ai_flags);
                host.ai_family   = hostFamily(hints->ai_family);
                host.ai_socktype = hints->ai_socktype;
                host.ai_protocol = hints->ai_protocol;
            }
            host.ai_flags           |= AI_NUMERICHOST;
            const std::string name   = numericHost(node == nullptr ? "" : node, host.ai_family == AF_INET6);
            addrinfo*         found  = nullptr;
            const int         error  = ::getaddrinfo(node == nullptr ? nullptr : name.c_str(), service, &host, &found);
            if (error != 0) {
                return error; // EAI_… 两边相同
            }
            const std::unique_ptr<addrinfo, decltype(&::freeaddrinfo)> owner(found, ::freeaddrinfo);
            *result = nullptr;
            for (; found != nullptr; found = found->ai_next) {
                auto* const address = new Address{*found, {}, {}};
                auto&       info    = address->info;
                socklen_t   length  = sizeof(address->storage);
                writeAddress(found->ai_addr, found->ai_addrlen, &address->storage, &length);
                info.ai_family = androidFamily(found->ai_family);
                info.ai_addr   = reinterpret_cast<sockaddr*>(&address->storage);
                info.ai_next   = nullptr;
                if (found->ai_canonname != nullptr) {
                    ::strlcpy(address->name, found->ai_canonname, sizeof(address->name));
                    info.ai_canonname = address->name;
                }
                *result = &info;
                result  = &info.ai_next;
            }
            return 0;
        }

        void freeAddresses(addrinfo* info) {
            while (info != nullptr) {
                delete reinterpret_cast<Address*>(std::exchange(info, info->ai_next));
            }
        }

        int lookUpName(
            const void* address,
            socklen_t   length,
            char*       host,
            socklen_t   hostSize,
            char*       service,
            socklen_t   serviceSize,
            int         flags
        ) {
            if ((flags & NI_NAMEREQD) != 0) {
                return EAI_NONAME;
            }
            const HostAddress value(address, length);
            const int         numeric = flags | NI_NUMERICHOST | NI_NUMERICSERV; // NI_… 两边相同
            return ::getnameinfo(value.get(), value.length(), host, hostSize, service, serviceSize, numeric);
        }

        hostent* hostByName(const char* name) {
            struct Result {
                hostent     entry;
                in_addr     address;
                char*       addresses[2];
                char*       aliases[1];
                std::string name;
            };
            thread_local Result result{};
            if (::inet_pton(AF_INET, numericHost(name, false).c_str(), &result.address) != 1) {
                h_errno = HOST_NOT_FOUND;
                return nullptr;
            }
            result.name         = name;
            result.addresses[0] = reinterpret_cast<char*>(&result.address);
            result.entry = {result.name.data(), result.aliases, AF_INET, sizeof(result.address), result.addresses};
            return &result.entry;
        }
        hostent* hostByAddress(const void*, socklen_t, int) {
            h_errno = HOST_NOT_FOUND;
            return nullptr;
        }
        int* resolverError() { return &h_errno; }

        const char* addressText(int family, const void* address, char* out, socklen_t size) {
            return checked(::inet_ntop(hostFamily(family), address, out, size));
        }
        int parseAddress(int family, const char* text, void* address) {
            return checked(::inet_pton(hostFamily(family), text, address));
        }

        struct Interfaces {
            Interfaces() { ::getifaddrs(&list); }
            ~Interfaces() { ::freeifaddrs(list); }
            Interfaces(const Interfaces&)            = delete;
            Interfaces& operator=(const Interfaces&) = delete;

            ifaddrs* list = nullptr;
        };

        // 除了组播（苹果是 0x8000），引擎用到的标志两边相同。
        unsigned interfaceFlags(unsigned flags) {
            constexpr unsigned Common           = 0x3ff;
            constexpr unsigned AndroidMulticast = 0x1000;
            return (flags & Common) | ((flags & IFF_MULTICAST) != 0 ? AndroidMulticast : 0);
        }

        // 接口的地址或掩码，写成安卓的样子。苹果的掩码只写到最后一个非 0 字节，地址族也常常不填。
        sockaddr_storage interfaceAddress(const sockaddr* address, int family) {
            sockaddr_storage result{};
            std::memcpy(&result, address, std::min<std::size_t>(address->sa_len, sizeof(result)));
            const auto android = static_cast<std::uint16_t>(androidFamily(family));
            std::memcpy(&result, &android, sizeof(android));
            return result;
        }

        constexpr int ListRequest      = 0x8912; // SIOCGIFCONF
        constexpr int FlagsRequest     = 0x8913; // SIOCGIFFLAGS
        constexpr int AddressRequest   = 0x8915; // SIOCGIFADDR
        constexpr int BroadcastRequest = 0x8919; // SIOCGIFBRDADDR
        constexpr int NetmaskRequest   = 0x891b; // SIOCGIFNETMASK

        void writeInterface(const sockaddr* address, InterfaceRequest* request) {
            const auto value = interfaceAddress(address, AF_INET);
            std::memcpy(request->address, &value, sizeof(request->address));
        }

        int requestInterfaces(InterfaceList* list) {
            const Interfaces  interfaces;
            const std::size_t capacity = list->length / sizeof(InterfaceRequest);
            std::size_t       count    = 0;
            for (const auto* item = interfaces.list; item != nullptr && count < capacity; item = item->ifa_next) {
                if (item->ifa_addr != nullptr && item->ifa_addr->sa_family == AF_INET) {
                    auto& request = list->requests[count++];
                    request       = {};
                    ::strlcpy(request.name, item->ifa_name, sizeof(request.name));
                    writeInterface(item->ifa_addr, &request);
                }
            }
            list->length = static_cast<int>(count * sizeof(InterfaceRequest));
            return 0;
        }

        int requestInterface(int what, InterfaceRequest* request) {
            const Interfaces interfaces;
            for (const auto* item = interfaces.list; item != nullptr; item = item->ifa_next) {
                if (std::string_view(item->ifa_name) != request->name) {
                    continue;
                }
                if (what == FlagsRequest) {
                    request->flags = static_cast<std::int16_t>(interfaceFlags(item->ifa_flags));
                    return 0;
                }
                const auto* const address = what == AddressRequest   ? item->ifa_addr
                                          : what == BroadcastRequest ? item->ifa_broadaddr
                                                                     : item->ifa_netmask;
                if (item->ifa_addr != nullptr && item->ifa_addr->sa_family == AF_INET && address != nullptr) {
                    writeInterface(address, request);
                    return 0;
                }
            }
            return fail(what == FlagsRequest ? ENODEV : EADDRNOTAVAIL);
        }

        int controlDevice(int descriptor, int request, void* argument) {
            switch (request) {
            case 0x5421: // FIONBIO
                return checked(::ioctl(descriptor, FIONBIO, argument));
            case 0x541b: // FIONREAD
                return checked(::ioctl(descriptor, FIONREAD, argument));
            case ListRequest:
                return requestInterfaces(static_cast<InterfaceList*>(argument));
            case FlagsRequest:
            case AddressRequest:
            case BroadcastRequest:
            case NetmaskRequest:
                return requestInterface(request, static_cast<InterfaceRequest*>(argument));
            default:
                return fail(ENOTTY);
            }
        }
    } // namespace

    Symbols networkSymbols() {
        Symbols table{
            {"__cmsg_nxthdr", address(nextControl)},
            {"__get_h_errno", address(resolverError)},
            {"accept", address(acceptSocket)},
            {"bind", address(bindSocket)},
            {"connect", address(connectSocket)},
            {"freeaddrinfo", address(freeAddresses)},
            {"getaddrinfo", address(lookUp)},
            {"gethostbyaddr", address(hostByAddress)},
            {"gethostbyname", address(hostByName)},
            {"getnameinfo", address(lookUpName)},
            {"getpeername", address(addressOf<::getpeername>)},
            {"getsockname", address(addressOf<::getsockname>)},
            {"getsockopt", address(getOption)},
            {"inet_ntop", address(addressText)},
            {"inet_pton", address(parseAddress)},
            {"ioctl", address(controlDevice)},
            {"listen", adapted<::listen>()},
            {"recv", address(receiveData)},
            {"recvfrom", address(receiveFrom)},
            {"recvmsg", address(receiveMessage)},
            {"send", address(sendData)},
            {"sendmsg", address(sendMessage)},
            {"sendto", address(sendTo)},
            {"setsockopt", address(setOption)},
            {"shutdown", adapted<::shutdown>()},
            {"socket", address(createSocket)},
            {"socketpair", address(createPair)},
        };
        direct(
            table,
            "gai_strerror getprotobyname getservbyname getservbyport if_indextoname if_nametoindex inet_addr inet_ntoa"
        );
        return table;
    }

    int listInterfaces(WebRtcInterface** result) {
        const Interfaces interfaces;
        const auto       copy = [](const sockaddr* address, int family) {
            const auto value = interfaceAddress(address, family);
            return std::memcpy(std::malloc(sizeof(value)), &value, sizeof(value));
        };
        *result = nullptr;
        for (const auto* item = interfaces.list; item != nullptr; item = item->ifa_next) {
            const int family = item->ifa_addr == nullptr ? AF_UNSPEC : item->ifa_addr->sa_family;
            if ((family != AF_INET && family != AF_INET6) || item->ifa_netmask == nullptr) {
                continue;
            }
            // WebRTC 从不使用回环接口。可是两个游戏就在同一台机器上，沙盒也只放行回环地址，所以让它看着像无线网卡
            const bool  loopback = (item->ifa_flags & IFF_LOOPBACK) != 0;
            auto* const entry    = static_cast<WebRtcInterface*>(std::malloc(sizeof(WebRtcInterface)));
            entry->next          = nullptr;
            entry->name          = ::strdup(loopback ? "wlan0" : item->ifa_name);
            entry->flags         = interfaceFlags(item->ifa_flags) & ~IFF_LOOPBACK;
            entry->address       = copy(item->ifa_addr, family);
            entry->netmask       = copy(item->ifa_netmask, family);
            *result              = entry;
            result               = &entry->next;
        }
        return 0;
    }
} // namespace runtime::bionic
