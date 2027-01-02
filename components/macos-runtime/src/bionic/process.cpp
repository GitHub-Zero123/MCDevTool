#include <algorithm>
#include <array>
#include <atomic>
#include <csignal>
#include <cstdlib>
#include <cstring>
#include <vector>

#include <crt_externs.h>
#include <mach/mach.h>
#include <pthread.h>
#include <pwd.h>
#include <sys/random.h>
#include <sys/uio.h>
#include <sys/wait.h>
#include <unistd.h>

#include "../log.hpp"
#include "abi.hpp"
#include "threads.hpp"
#include "topics.hpp"
#include "translate.hpp"
#include "varargs.hpp"
#include "waiting.hpp"

namespace runtime::bionic {
    namespace {
        // setjmp：安卓的 jmp_buf 是 32 个 long，存下调用者指望不变的寄存器。
        [[gnu::naked]] int setJump(long*) {
            asm("stp x19, x20, [x0]\n"
                "stp x21, x22, [x0, #16]\n"
                "stp x23, x24, [x0, #32]\n"
                "stp x25, x26, [x0, #48]\n"
                "stp x27, x28, [x0, #64]\n"
                "stp x29, x30, [x0, #80]\n"
                "mov x9, sp\n"
                "str x9, [x0, #96]\n"
                "stp d8, d9, [x0, #112]\n"
                "stp d10, d11, [x0, #128]\n"
                "stp d12, d13, [x0, #144]\n"
                "stp d14, d15, [x0, #160]\n"
                "mov w0, #0\n"
                "ret");
        }
        [[gnu::naked, noreturn]] void longJump(long*, int) {
            asm("ldp x19, x20, [x0]\n"
                "ldp x21, x22, [x0, #16]\n"
                "ldp x23, x24, [x0, #32]\n"
                "ldp x25, x26, [x0, #48]\n"
                "ldp x27, x28, [x0, #64]\n"
                "ldp x29, x30, [x0, #80]\n"
                "ldr x9, [x0, #96]\n"
                "mov sp, x9\n"
                "ldp d8, d9, [x0, #112]\n"
                "ldp d10, d11, [x0, #128]\n"
                "ldp d12, d13, [x0, #144]\n"
                "ldp d14, d15, [x0, #160]\n"
                "cmp w1, #0\n"
                "csinc w0, w1, wzr, ne\n" // 0 要变成 1
                "ret");
        }

        // 信号由本程序自己处理：崩溃写进日志，SIGTERM 正常退出。引擎里的几个崩溃上报库只以为自己装上了，
        // 登记的内容记着给它们读回去，但不生效。
        constexpr int SignalCount = 65;
        constexpr int BrokenPipe  = 13;

        SignalAction& signalAction(int signal) {
            static std::array<SignalAction, SignalCount> actions = [] {
                std::array<SignalAction, SignalCount> initial{};
                initial[BrokenPipe].handler = reinterpret_cast<void*>(SIG_IGN); // 安卓应用启动时就忽略它
                return initial;
            }();
            return actions[signal];
        }

        int setSignalAction(int signal, const SignalAction* action, SignalAction* previous) {
            if (signal < 1 || signal >= SignalCount) {
                return fail(EINVAL);
            }
            auto&      current = signalAction(signal);
            const auto old     = current;
            if (action != nullptr) {
                current = *action;
            }
            if (previous != nullptr) {
                *previous = old;
            }
            return 0;
        }

        void* setSignalHandler(int signal, void* handler) {
            const SignalAction action{.flags = 0, .handler = handler, .mask = 0, .restorer = nullptr};
            SignalAction       previous;
            return setSignalAction(signal, &action, &previous) == 0 ? previous.handler
                                                                    : reinterpret_cast<void*>(SIG_ERR);
        }

        int sendSignal(pid_t process, int signal) {
            // 编号从 SIGBUS 起有出入，引擎只发 SIGTERM、SIGKILL 这些相同的
            constexpr int Changed[]{7, 10, 12, 16, 17, 18, 19, 20, 23, 29, 30, 31};
            return std::ranges::count(Changed, signal) != 0 ? fail(EINVAL) : checked(::kill(process, signal));
        }

        int sendThreadSignal(pthread_t, int) { return 0; } // 反正没有处理函数，只会终止程序

        int signalMask(int, const std::uint64_t*, std::uint64_t* previous) {
            if (previous != nullptr) {
                *previous = 0;
            }
            return 0;
        }

        int emptySignals(std::uint64_t* set) {
            *set = 0;
            return 0;
        }
        int fillSignals(std::uint64_t* set) {
            *set = ~0ull;
            return 0;
        }
        int addSignal(std::uint64_t* set, int signal) {
            *set |= 1ull << (signal - 1);
            return 0;
        }

        int firstRealtimeSignal() { return 41; } // 32 到 40 安卓自己用
        int lastRealtimeSignal() { return 64; }

        // 引擎的全局对象在退出时析构会卡死（还有线程在用），所以不登记，直接结束。
        int               atExit(void (*)(void*), void*, void*) { return 0; }
        void              finalize(void*) {}
        [[noreturn]] void exitProcess(int status) {
            logWarn("Runtime", "引擎调用了 exit({})", status);
            std::fflush(nullptr);
            ::_exit(status);
        }

        int executeList(const char* path, const char* first, AndroidVaList rest) {
            std::vector<char*> arguments{const_cast<char*>(first)};
            while (arguments.back() != nullptr) {
                arguments.push_back(rest.next<char*>());
            }
            return checked(::execv(path, arguments.data()));
        }

        int processControl(int option, unsigned long argument) {
            constexpr int         SetName    = 15;
            constexpr int         GetName    = 16;
            constexpr int         NameMemory = 0x53564d41; // PR_SET_VMA：给一段内存起名，只是给调试看的
            constexpr std::size_t NameSize   = 16;
            switch (option) {
            case SetName:
                return pthread_setname_np(reinterpret_cast<const char*>(argument));
            case GetName:
                return pthread_getname_np(pthread_self(), reinterpret_cast<char*>(argument), NameSize);
            case NameMemory:
                return 0;
            default:
                return fail(EINVAL);
            }
        }

        // libunwind 用它试探一个地址能不能读，读不到要返回错误而不是崩溃。
        long readMemory(const iovec* local, const iovec* remote) {
            vm_size_t  got    = 0;
            const auto result = vm_read_overwrite(
                mach_task_self(),
                reinterpret_cast<vm_address_t>(remote->iov_base),
                std::min(local->iov_len, remote->iov_len),
                reinterpret_cast<vm_address_t>(local->iov_base),
                &got
            );
            return result == KERN_SUCCESS ? static_cast<long>(got) : fail(EFAULT);
        }

        long
        futex(const std::atomic<std::uint32_t>* word, int operation, std::uint32_t value, const timespec* timeout) {
            constexpr int Command = 0x7f; // 其余的位说明是否只在本进程内用
            enum { Wait, Wake };
            switch (operation & Command) {
            case Wait: {
                if (word->load() != value) {
                    return fail(EAGAIN);
                }
                const auto limit = timeout == nullptr
                                     ? std::nullopt
                                     : std::optional<std::int64_t>(timeout->tv_sec * 1'000'000'000 + timeout->tv_nsec);
                return waitOn(*word, value, limit) ? 0 : fail(ETIMEDOUT);
            }
            case Wake:
                wake(*word, value > 1);
                return 0; // 叫醒了几个不得而知，引擎也不看
            default:
                return fail(ENOSYS);
            }
        }

        // 新的 libunwind 用一个不存在的操作来试探：地址能读时应该得到 EINVAL。
        long probeSignalMask(const void* mask) {
            std::uint64_t value;
            const iovec   local{&value, sizeof(value)};
            const iovec   remote{const_cast<void*>(mask), sizeof(value)};
            return readMemory(&local, &remote) < 0 ? -1 : fail(EINVAL);
        }

        // 引擎直接发起的系统调用，编号是 arm64 Linux 的。Tracy 还会试 perf_event_open，没有它也能工作。
        long systemCall(long number, long a, long b, long c, long d) {
            constexpr int Affinity = 8; // sched_getaffinity 的系统调用返回写了几个字节
            switch (number) {
            case 98:
                return futex(
                    reinterpret_cast<const std::atomic<std::uint32_t>*>(a),
                    static_cast<int>(b),
                    static_cast<std::uint32_t>(c),
                    reinterpret_cast<const timespec*>(d)
                );
            case 122: // sched_setaffinity
                return 0;
            case 123: { // sched_getaffinity
                std::uint64_t cores = (1ull << coreCount()) - 1;
                std::memcpy(reinterpret_cast<void*>(c), &cores, sizeof(cores));
                return Affinity;
            }
            case 135: // rt_sigprocmask
                return probeSignalMask(reinterpret_cast<const void*>(b));
            case 168: { // getcpu
                std::size_t core = 0;
                pthread_cpu_number_np(&core);
                *reinterpret_cast<unsigned*>(a) = static_cast<unsigned>(core % coreCount());
                return 0;
            }
            case 178:
                return threadId();
            case 270: // process_vm_readv
                return readMemory(reinterpret_cast<const iovec*>(b), reinterpret_cast<const iovec*>(d));
            case 278: // getrandom
                ::arc4random_buf(reinterpret_cast<void*>(a), static_cast<std::size_t>(b));
                return b;
            default:
                return fail(ENOSYS);
            }
        }

        int findUser(uid_t user, Password* password, char* buffer, std::size_t size, Password** found) {
            passwd    host;
            passwd*   result = nullptr;
            const int error  = ::getpwuid_r(user, &host, buffer, size, &result);
            *found           = nullptr;
            if (result != nullptr) {
                *password = {
                    .name        = host.pw_name,
                    .password    = host.pw_passwd,
                    .user        = host.pw_uid,
                    .group       = host.pw_gid,
                    .description = host.pw_gecos,
                    .directory   = host.pw_dir,
                    .shell       = host.pw_shell,
                };
                *found = password;
            }
            return androidError(error);
        }

        Password* userById(uid_t user) {
            thread_local Password password;
            thread_local char     buffer[1024];
            Password*             found = nullptr;
            findUser(user, &password, buffer, sizeof(buffer), &found);
            return found;
        }
    } // namespace

    Symbols processSymbols() {
        Symbols table{
            {"__cxa_atexit", address(atExit)},
            {"__cxa_finalize", address(finalize)},
            {"__errno", address(androidErrno)},
            {"__libc_current_sigrtmax", address(lastRealtimeSignal)},
            {"__libc_current_sigrtmin", address(firstRealtimeSignal)},
            {"__register_atfork", address(::pthread_atfork)}, // 多出来的第四个参数是哪个库登记的，不用管
            {"environ", _NSGetEnviron()},
            {"execl", address(variadicEntry<executeList, 2>)},
            {"exit", address(exitProcess)},
            {"fork", adapted<::fork>()},
            {"getpwuid", address(userById)},
            {"getpwuid_r", address(findUser)},
            {"kill", address(sendSignal)},
            {"longjmp", address(longJump)},
            {"pause", adapted<::pause>()},
            {"prctl", address(processControl)},
            {"pthread_kill", address(sendThreadSignal)},
            {"pthread_sigmask", address(signalMask)},
            {"setjmp", address(setJump)},
            {"sigaction", address(setSignalAction)},
            {"sigaddset", address(addSignal)},
            {"sigemptyset", address(emptySignals)},
            {"sigfillset", address(fillSignals)},
            {"signal", address(setSignalHandler)},
            {"syscall", address(systemCall)},
            {"waitpid", adapted<::waitpid>()},
        };
        direct(
            table,
            "__stack_chk_fail _exit abort getegid getenv geteuid getgid getlogin getpid getppid getuid putenv setenv "
            "unsetenv"
        );
        return table;
    }
} // namespace runtime::bionic
