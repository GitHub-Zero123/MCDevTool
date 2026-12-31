#include "loader.hpp"

#include "a64.hpp"
#include "memory.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <csignal>
#include <ctime>
#include <format>
#include <iterator>
#include <span>
#include <string>
#include <string_view>
#include <utility>

#include <dlfcn.h>
#include <pthread.h>
#include <pthread/introspection.h>
#include <sys/mman.h>
#include <sys/ucontext.h>
#include <unistd.h>

// 从信号处理函数里走到的代码不分配内存、不加锁：崩溃的线程可能正拿着堆或日志的锁。
// std::format_to_n 往固定的缓冲区里写整数和字符串，满足这一点；log() 和 std::string 不满足。
namespace runtime {
    extern Loader* gLoader; // loader.cpp；程序刚启动时还是空的

    namespace {
        constexpr std::array Signals{SIGSEGV, SIGBUS, SIGILL, SIGABRT, SIGTRAP};
        constexpr int        MaxFrames = 64;

        long                         gZoneOffset = 0; // 本地时间比 UTC 早几秒；localtime 会加锁，所以先算好
        std::atomic<pthread_t>       gReporting{nullptr};
        pthread_introspection_hook_t gPreviousHook = nullptr;

        using Buffer = std::array<char, 512>;

        template <class... Args>
        std::string_view write(Buffer& buffer, std::format_string<Args...> format, Args&&... args) {
            auto* const end =
                std::format_to_n(buffer.data(), std::ssize(buffer), format, std::forward<Args>(args)...).out;
            return {buffer.data(), end};
        }

        template <class... Args>
        void print(std::string_view tag, std::format_string<Args...> format, Args&&... args) {
            std::array<char, 1024> line;
            char* const            limit  = line.data() + line.size() - 1; // 留一个给换行
            const auto             now    = ::time(nullptr) + gZoneOffset;
            const auto             hour   = now / 3600 % 24;
            const auto             minute = now / 60 % 60;
            char*                  end    = line.data();
            end = std::format_to_n(end, limit - end, "{:02}:{:02}:{:02} Error [{}] ", hour, minute, now % 60, tag).out;
            end = std::format_to_n(end, limit - end, format, std::forward<Args>(args)...).out;
            *end++ = '\n';
            (void)::write(STDOUT_FILENO, line.data(), static_cast<std::size_t>(end - line.data()));
        }

        // 适配代码（code_patches.hpp）放在映像后面，结尾跳回它代替的那条指令之后。换算成那条指令的位置，
        // 不然对着反汇编找不到。
        std::uintptr_t replacedInstruction(std::uintptr_t address, std::span<const std::byte> image) {
            const auto* const place = reinterpret_cast<const std::uint32_t*>(address & ~std::uintptr_t{3});
            const auto* const leave = std::find_if(place, place + 10, a64::isJump);
            const auto after = reinterpret_cast<std::uintptr_t>(leave == place + 10 ? place : a64::branchTarget(leave));
            const auto start = reinterpret_cast<std::uintptr_t>(image.data());
            return after > start && after - start < image.size() ? after - sizeof(*place) : 0;
        }

        std::string_view describe(Buffer& buffer, std::uintptr_t address) {
            const auto* pointer = reinterpret_cast<const void*>(address);
            if (const auto* module = gLoader == nullptr ? nullptr : gLoader->containing(pointer)) {
                const char* note = "";
                if (address - module->base() >= module->image().size()) {
                    if (const auto original = replacedInstruction(address, module->image())) {
                        address = original;
                        note    = "，在适配代码里";
                    }
                }
                const auto& name   = module->name();
                const auto  offset = address - module->base();
                const auto  symbol = module->nearest(address);
                if (symbol.name.empty()) return write(buffer, "{}+{:#x}{}", name, offset, note);
                return write(
                    buffer,
                    "{}+{:#x} ({}+{:#x}){}",
                    name,
                    offset,
                    symbol.name,
                    address - symbol.address,
                    note
                );
            }
            Dl_info info{};
            if (::dladdr(pointer, &info) == 0) return write(buffer, "{:#x}", address);
            std::string_view file = info.dli_fname;
            file.remove_prefix(file.rfind('/') + 1);
            const auto offset = address - reinterpret_cast<std::uintptr_t>(info.dli_fbase);
            if (info.dli_sname == nullptr) return write(buffer, "{}+{:#x}", file, offset);
            const auto distance = address - reinterpret_cast<std::uintptr_t>(info.dli_saddr);
            return write(buffer, "{}+{:#x} ({}+{:#x})", file, offset, info.dli_sname, distance);
        }

        const char* nameOf(int signal) {
            switch (signal) {
            case SIGSEGV:
                return "SIGSEGV";
            case SIGBUS:
                return "SIGBUS";
            case SIGILL:
                return "SIGILL";
            case SIGABRT:
                return "SIGABRT";
            default:
                return "SIGTRAP";
            }
        }

        void report(int signal, const siginfo_t& info, const __darwin_mcontext64& context) {
            Buffer      buffer;
            const auto& registers = context.__ss;

            char thread[64] = "";
            ::pthread_getname_np(::pthread_self(), thread, sizeof(thread));
            // 异常类别 0x24 是读写数据，第 6 位表示写。
            const bool  data   = context.__es.__esr >> 26 == 0x24;
            const char* action = !data ? "" : (context.__es.__esr & 0x40) != 0 ? "写 " : "读 ";
            print(
                "Launcher", // mcdk 只把这个标签的错误给用户看，其余的进完整的日志
                "游戏崩溃：{} {}{:#x}，线程 {}{}",
                nameOf(signal),
                action,
                reinterpret_cast<std::uintptr_t>(info.si_addr),
                thread[0] != 0 ? thread : "（没有名字）",
                ::pthread_main_np() != 0 ? "，主线程" : ""
            );

            print("Crash", "#0  {}", describe(buffer, registers.__pc));
            // 返回地址往前一条就是调用指令。刚进函数时返回地址还只在 LR 里，没有写进栈帧。
            std::array<std::uintptr_t, 2> frame{}; // 上一层的 FP、返回地址
            const auto                    bytes   = std::as_writable_bytes(std::span(frame));
            auto                          pointer = registers.__fp;
            const bool                    linked  = readMemory(pointer, bytes);
            if (!linked || frame[1] != registers.__lr) print("Crash", "LR  {}", describe(buffer, registers.__lr - 4));
            for (int index = 1; index < MaxFrames && readMemory(pointer, bytes) && frame[1] != 0; ++index) {
                print("Crash", "#{:<2} {}", index, describe(buffer, frame[1] - 4));
                if (frame[0] <= pointer) break; // 栈往低处长，外层的帧地址一定更高
                pointer = frame[0];
            }

            for (int first = 0; first < 28; first += 4) {
                const auto* value = &registers.__x[first];
                print(
                    "Crash",
                    "x{:<2} {:016x} {:016x} {:016x} {:016x}",
                    first,
                    std::uintptr_t{value[0]},
                    std::uintptr_t{value[1]},
                    std::uintptr_t{value[2]},
                    std::uintptr_t{value[3]}
                );
            }
            print(
                "Crash",
                "x28 {:016x} fp {:016x} lr {:016x} sp {:016x}",
                std::uintptr_t{registers.__x[28]},
                std::uintptr_t{registers.__fp},
                std::uintptr_t{registers.__lr},
                std::uintptr_t{registers.__sp}
            );
        }

        void handle(int signal, siginfo_t* info, void* context) {
            pthread_t none = nullptr;
            if (gReporting.compare_exchange_strong(none, ::pthread_self())) {
                std::signal(SIGALRM, SIG_DFL);
                ::alarm(5); // 万一卡在哪个锁上，也要结束，mcdk 在等
                report(signal, *info, *static_cast<ucontext_t*>(context)->uc_mcontext);
            } else if (none != ::pthread_self()) {
                while (true) ::pause(); // 别的线程正在写报告，写完进程就结束
            }
            std::signal(signal, SIG_DFL);
            // 出错的指令返回之后会再执行一遍，这次按系统的默认方式结束。别人发来的信号要重新发。
            if (info->si_code == 0 || info->si_code >= SI_USER) ::raise(signal);
        }

        // 栈溢出时原来的栈上没有地方运行 handle，所以每个线程另备一块，用到时系统才给内存。
        void prepareThread(unsigned int event, pthread_t thread, void* address, std::size_t size) {
            constexpr std::size_t StackSize = SIGSTKSZ;
            if (event == PTHREAD_INTROSPECTION_THREAD_START) {
                void* const memory = ::mmap(nullptr, StackSize, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0);
                const stack_t stack{.ss_sp = memory, .ss_size = StackSize, .ss_flags = 0};
                if (memory != MAP_FAILED) ::sigaltstack(&stack, nullptr);
            } else if (event == PTHREAD_INTROSPECTION_THREAD_TERMINATE) {
                const stack_t none{.ss_sp = nullptr, .ss_size = StackSize, .ss_flags = SS_DISABLE};
                stack_t       stack{};
                if (::sigaltstack(&none, &stack) == 0 && stack.ss_size == StackSize) ::munmap(stack.ss_sp, StackSize);
            }
            if (gPreviousHook != nullptr) gPreviousHook(event, thread, address, size);
        }
    } // namespace

    std::string describeAddress(const void* address) {
        Buffer buffer;
        return std::string(describe(buffer, reinterpret_cast<std::uintptr_t>(address)));
    }

    void installCrashReporter() {
        const auto now   = ::time(nullptr);
        std::tm    local = {};
        ::localtime_r(&now, &local);
        gZoneOffset = local.tm_gmtoff;

        prepareThread(PTHREAD_INTROSPECTION_THREAD_START, ::pthread_self(), nullptr, 0);
        gPreviousHook = ::pthread_introspection_hook_install(prepareThread);

        struct sigaction action = {};
        action.sa_sigaction     = handle;
        action.sa_flags         = SA_SIGINFO | SA_ONSTACK;
        for (const int signal : Signals) ::sigaction(signal, &action, nullptr);
    }
} // namespace runtime
