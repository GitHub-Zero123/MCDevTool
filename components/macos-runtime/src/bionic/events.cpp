#include "events.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <cstdint>
#include <cstring>
#include <mutex>
#include <vector>

#include <fcntl.h>
#include <poll.h>
#include <sys/event.h>
#include <sys/select.h>
#include <unistd.h>

#include "abi.hpp"
#include "topics.hpp"
#include "translate.hpp"

namespace runtime::bionic {
    namespace {
        // 引擎拿到的是一个管道的读端。计数不为 0 时管道里恰好有一个字节，所以 poll 和 kqueue 都看得到它可读。
        struct Counter {
            std::mutex       mutex;
            std::uint64_t    value     = 0;
            bool             semaphore = false; // 每次读走 1，而不是全部
            std::atomic<int> input     = -1;    // 管道的写端，-1 表示已经关闭
        };
        // 下标是描述符。关闭后留着给下一个用，别的线程这时还拿着它也没有关系。
        std::array<std::atomic<Counter*>, FD_SETSIZE> counters;

        Counter* findCounter(int descriptor) {
            Counter* const counter = static_cast<unsigned>(descriptor) < counters.size()
                                       ? counters[descriptor].load(std::memory_order_acquire)
                                       : nullptr;
            return counter != nullptr && counter->input >= 0 ? counter : nullptr;
        }

        constexpr int CounterSemaphore = 1;
        constexpr int CounterNonBlock  = 0x800;
        constexpr int CloseOnExec      = 0x80000;

        int createCounter(unsigned value, int flags) {
            int ends[2];
            if (::pipe(ends) != 0) {
                return checked(-1);
            }
            if (ends[0] >= static_cast<int>(counters.size())) {
                ::close(ends[0]);
                ::close(ends[1]);
                return fail(EMFILE);
            }
            ::fcntl(ends[1], F_SETFD, FD_CLOEXEC);
            if ((flags & CloseOnExec) != 0) {
                ::fcntl(ends[0], F_SETFD, FD_CLOEXEC);
            }
            if ((flags & CounterNonBlock) != 0) {
                ::fcntl(ends[0], F_SETFL, O_NONBLOCK);
            }
            auto& slot = counters[ends[0]];
            if (slot == nullptr) {
                slot = new Counter;
            }
            Counter* const counter      = slot;
            counter->value              = 0;
            counter->semaphore          = (flags & CounterSemaphore) != 0;
            counter->input              = ends[1];
            const std::uint64_t initial = value;
            writeCounter(ends[0], &initial, sizeof(initial));
            return ends[0];
        }

        // epoll 用到的事件；边沿触发在 kqueue 里叫 EV_CLEAR。
        enum : std::uint32_t {
            In            = 1,
            Priority      = 2,
            Out           = 4,
            Error         = 8,
            HangUp        = 0x10,
            ReadHangUp    = 0x2000,
            EdgeTriggered = 0x80000000,
        };
        constexpr int Delete = 2; // EPOLL_CTL_DEL

        int createQueue(int) { return checked(::kqueue()); }

        // epoll 的一项对应 kqueue 的两项，一读一写；引擎附带的数据直接存在里面。
        // 修改和添加不加区分：引擎里两处用法（asio、WebRTC）都是修改失败再添加，或者反过来。
        // Priority（带外数据）是 asio 顺手带上的，没有谁真的发，不理会。
        int controlQueue(int queue, int operation, int descriptor, const EpollEvent* event) {
            constexpr std::uint32_t known  = In | Priority | Out | Error | HangUp | ReadHangUp | EdgeTriggered;
            const std::uint32_t     events = operation == Delete ? 0 : event->events;
            if ((events & ~known) != 0) {
                return fail(EINVAL);
            }
            const auto    data = operation == Delete ? nullptr : reinterpret_cast<void*>(event->data);
            const auto    add  = EV_ADD | EV_RECEIPT | ((events & EdgeTriggered) != 0 ? EV_CLEAR : 0);
            const auto    drop = EV_DELETE | EV_RECEIPT;
            struct kevent changes[2];
            struct kevent results[2];
            EV_SET(&changes[0], descriptor, EVFILT_READ, (events & In) != 0 ? add : drop, 0, 0, data);
            EV_SET(&changes[1], descriptor, EVFILT_WRITE, (events & Out) != 0 ? add : drop, 0, 0, data);
            if (::kevent(queue, changes, 2, results, 2, nullptr) < 0) {
                return checked(-1);
            }
            int missing = 0;
            for (const auto& result : results) {
                const bool dropped = (changes[&result - results].flags & EV_DELETE) != 0;
                if (dropped && result.data == ENOENT) {
                    ++missing; // 本来就没有
                } else if (result.data != 0) {
                    return fail(static_cast<int>(result.data));
                }
            }
            return operation == Delete && missing == 2 ? fail(ENOENT) : 0;
        }

        std::uint32_t epollEvents(const struct kevent& event) {
            std::uint32_t events = event.filter == EVFILT_READ ? In : Out;
            if ((event.flags & EV_EOF) != 0) { // 对方关了；出错时 fflags 是错误码
                events |= event.filter == EVFILT_READ ? ReadHangUp : HangUp;
                events |= event.fflags != 0 ? Error | HangUp : 0;
            }
            return events;
        }

        int waitQueue(int queue, EpollEvent* events, int maximum, int milliseconds) {
            if (maximum <= 0) {
                return fail(EINVAL);
            }
            std::array<struct kevent, 128> found; // 引擎每次最多要 128 个
            const timespec                 timeout{milliseconds / 1000, milliseconds % 1000 * 1'000'000L};
            const int                      count = checked(
                ::kevent(
                    queue,
                    nullptr,
                    0,
                    found.data(),
                    std::min<int>(maximum, found.size()),
                    milliseconds < 0 ? nullptr : &timeout
                )
            );
            int used = 0;
            for (int index = 0; index < count; ++index) {
                // 同一个描述符的读和写合成一项
                const auto same = std::find_if(found.begin(), found.begin() + used, [&](const auto& earlier) {
                    return earlier.ident == found[index].ident;
                });
                if (same != found.begin() + used) {
                    events[same - found.begin()].events |= epollEvents(found[index]);
                } else {
                    events[used]  = {epollEvents(found[index]), reinterpret_cast<std::uint64_t>(found[index].udata)};
                    found[used++] = found[index];
                }
            }
            return count < 0 ? count : used;
        }

        int pollAll(pollfd* descriptors, nfds_t count, int milliseconds) {
            // 两边不同的只有 POLLWRNORM：在苹果上它就是 POLLOUT，而它在安卓的那一位在苹果上是 POLLWRBAND
            constexpr short     WriteNormal = 0x100;
            constexpr short     Common      = 0xff;
            std::vector<pollfd> host(descriptors, descriptors + count);
            for (auto& entry : host) {
                entry.events = (entry.events & Common) | ((entry.events & WriteNormal) != 0 ? POLLOUT : 0);
            }
            const int ready = checked(::poll(host.data(), count, milliseconds));
            for (nfds_t index = 0; index < count; ++index) {
                descriptors[index].revents = host[index].revents;
            }
            return ready;
        }

        // 带检查的 FD_SET 一族；出界的描述符在安卓上会终止程序。
        std::uint32_t& word(int descriptor, void* set) {
            if (descriptor < 0 || descriptor >= FD_SETSIZE) {
                std::abort();
            }
            return static_cast<std::uint32_t*>(set)[descriptor / 32];
        }
        void setDescriptor(int descriptor, void* set, std::size_t) { word(descriptor, set) |= 1u << descriptor % 32; }
        void clearDescriptor(int descriptor, void* set, std::size_t) {
            word(descriptor, set) &= ~(1u << descriptor % 32);
        }
        int hasDescriptor(int descriptor, void* set, std::size_t) {
            return (word(descriptor, set) >> descriptor % 32 & 1) != 0;
        }
    } // namespace

    bool isCounter(int descriptor) { return findCounter(descriptor) != nullptr; }

    ssize_t readCounter(int descriptor, void* buffer, std::size_t size) {
        Counter* const counter = findCounter(descriptor);
        char           token;
        if (counter == nullptr || size < sizeof(counter->value)) {
            return fail(EINVAL);
        }
        if (::read(descriptor, &token, 1) != 1) { // 计数为 0：等到有值，或者立即返回 EAGAIN
            return checked(-1);
        }
        const std::lock_guard lock(counter->mutex);
        const auto            taken  = counter->semaphore ? 1 : counter->value;
        counter->value              -= taken;
        if (counter->value != 0) {
            ::write(counter->input, &token, 1);
        }
        std::memcpy(buffer, &taken, sizeof(taken));
        return sizeof(taken);
    }

    ssize_t writeCounter(int descriptor, const void* buffer, std::size_t size) {
        Counter* const counter = findCounter(descriptor);
        std::uint64_t  added;
        if (counter == nullptr || size < sizeof(added)) {
            return fail(EINVAL);
        }
        std::memcpy(&added, buffer, sizeof(added));
        const std::lock_guard lock(counter->mutex);
        if (counter->value == 0 && added != 0) {
            ::write(counter->input, "", 1);
        }
        counter->value += added;
        return sizeof(added);
    }

    void closeCounter(int descriptor) {
        if (Counter* const counter = findCounter(descriptor)) {
            ::close(counter->input.exchange(-1));
        }
    }

    Symbols eventSymbols() {
        return {
            {"__FD_CLR_chk", address(clearDescriptor)},
            {"__FD_ISSET_chk", address(hasDescriptor)},
            {"__FD_SET_chk", address(setDescriptor)},
            {"epoll_create", address(createQueue)},
            {"epoll_create1", address(createQueue)},
            {"epoll_ctl", address(controlQueue)},
            {"epoll_wait", address(waitQueue)},
            {"eventfd", address(createCounter)},
            {"poll", address(pollAll)},
            {"select", adapted<::select>()},
        };
    }
} // namespace runtime::bionic
