// 像引擎那样调用 bionic/ 里的函数：安卓的数据布局、安卓的调用约定、安卓的常数。
// 只和 src/bionic/*.cpp 一起编译；日志、参数和装载器用这里的替身。
#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <chrono>
#include <cmath>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <functional>
#include <iostream>
#include <limits>
#include <span>
#include <stdexcept>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include <arpa/inet.h>
#include <dlfcn.h>
#include <netdb.h>
#include <poll.h>
#include <pthread.h>
#include <sys/resource.h>
#include <sys/uio.h>
#include <time.h>
#include <unistd.h>

#include "../src/bionic/abi.hpp"
#include "../src/bionic/bionic.hpp"
#include "../src/bionic/network.hpp"
#include "../src/bionic/quad.hpp"
#include "../src/loader/loader.hpp"
#include "../src/log.hpp"
#include "../src/options.hpp"
#include "../src/symbols.hpp"

namespace fs = std::filesystem;
using namespace std::chrono_literals;
using namespace runtime;
using Clock = std::chrono::steady_clock;

namespace {
    int failures = 0;

    void check(bool condition, const std::string& what) {
        if (!condition) {
            ++failures;
            std::cerr << "FAILED: " << what << '\n';
        }
    }

    struct Record {
        LogLevel    level;
        std::string tag;
        std::string text;
    };
    std::vector<Record> records;

    Options testOptions;

    // 一个假的安卓库：映像是几个字节，导出一个符号。
    class FakeModule : public Module {
    public:
        explicit FakeModule(std::string name) : mName(std::move(name)), mPath("/game/lib/arm64-v8a/" + mName) {
            mHeader.type       = bionic::ProgramHeader::Load;
            mHeader.flags      = 5;
            mHeader.memorySize = sizeof(mImage);
        }

        const std::string&         name() const override { return mName; }
        const std::string&         path() const override { return mPath; }
        std::uintptr_t             base() const override { return reinterpret_cast<std::uintptr_t>(mImage); }
        std::span<const std::byte> image() const override { return mImage; }
        std::span<const std::byte> programHeaders() const override { return std::as_bytes(std::span(&mHeader, 1)); }
        void*                      symbol(std::string_view symbol) const override {
            return symbol == "exported" ? const_cast<std::byte*>(mImage + 16) : nullptr;
        }
        Nearest nearest(std::uintptr_t address) const override { // 符号占 8 个字节
            return address - (base() + 16) < 8 ? Nearest{"exported", base() + 16} : Nearest{};
        }

    private:
        std::string           mName;
        std::string           mPath;
        std::byte             mImage[64]{};
        bionic::ProgramHeader mHeader{};
    };
    FakeModule engine("libengine.so");

    const Symbols& symbols() {
        static const Symbols all = [] {
            auto table = bionicSymbols();
            table.merge(logSymbols());
            return table;
        }();
        return all;
    }

    // 变参函数按固定参数的类型去调用：参数全在寄存器里（放不下时每个占栈上 8 字节），正是安卓代码的样子。
    template <class Signature>
    Signature* android(const char* name) {
        const auto found = symbols().find(name);
        if (found == symbols().end()) {
            std::cerr << "没有函数 " << name << '\n';
            std::exit(1);
        }
        return reinterpret_cast<Signature*>(found->second);
    }

    template <class R = int, class... Args>
    R call(const char* name, Args... args) {
        return android<R(Args...)>(name)(args...);
    }

    int* errnoAddress() { return call<int*>("__errno"); }

    double seconds(Clock::duration time) { return std::chrono::duration<double>(time).count(); }

    timespec after(int androidClock, std::chrono::milliseconds delay) {
        timespec now;
        call("clock_gettime", androidClock, &now);
        const auto total = now.tv_sec * 1'000'000'000 + now.tv_nsec + delay.count() * 1'000'000;
        return {total / 1'000'000'000, total % 1'000'000'000};
    }

    void testErrno() {
        const auto open = android<int(const char*, int, int)>("open");
        *errnoAddress() = 0;
        check(open("/nonexistent/file", 0, 0) == -1 && *errnoAddress() == 2, "打不开的文件：ENOENT");
        check(
            open(testOptions.dataDirectory.c_str(), 0x40 | 1, 0644) == -1 && *errnoAddress() == 21,
            "写一个目录：EISDIR"
        );

        // 编译器只问一次地址，所以错误码必须在调用返回时就在那里
        int* const saved = errnoAddress();
        *saved           = 0;
        const auto big   = call<long>("strtol", "99999999999999999999", nullptr, 10);
        check(big == std::numeric_limits<long>::max() && *saved == 34, "strtol 溢出：ERANGE");
        *saved = 0;
        check(call<double>("strtod", "1e999", nullptr) == HUGE_VAL && *saved == 34, "strtod 溢出");
        *saved = 0;
        call<long>("strtol", "12", nullptr, 10);
        check(*saved == 0, "成功时 errno 不动");

        const auto text = android<const char*(int)>("strerror");
        check(text(110) == std::string(std::strerror(ETIMEDOUT)), "strerror 认安卓的编号");
        char buffer[64];
        call("strerror_r", 11, buffer, sizeof(buffer));
        check(buffer == std::string(std::strerror(EAGAIN)), "strerror_r");

        std::thread([&] { check(errnoAddress() != saved, "每个线程有自己的 errno"); }).join();
    }

    std::string quadDigits(QuadBits value, const char* format) {
        char buffer[128];
        call("snprintf", buffer, sizeof(buffer), format, value);
        return buffer;
    }

    void testPrint() {
        char       buffer[512];
        const auto print = [&]<class... Args>(const std::string& expected, const char* format, Args... args) {
            std::memset(buffer, '#', sizeof(buffer));
            const int size = android<int(char*, std::size_t, const char*, Args...)>("snprintf")(
                buffer,
                sizeof(buffer),
                format,
                args...
            );
            check(
                buffer == expected && size == static_cast<int>(expected.size()),
                std::string(format) + " → " + buffer
            );
        };
        print("plain 100%", "plain 100%%");
        print("7 -8 text 1.50 x", "%d %d %s %.2f %c", 7, -8, "text", 1.5, 'x');
        print("ff 0XFF 377 1a", "%x %#X %o %hhx", 255, 255, 255, 0x11a);
        print("-9223372036854775807 18446744073709551615", "%ld %llu", -9223372036854775807L, ~0UL);
        print("[   ab][ab   ][abc]", "[%5s][%-5s][%.3s]", "ab", "ab", "abcdef");
        print("[   42][42   ][0.333]", "[%*d][%-*d][%.*f]", 5, 42, 5, 42, 3, 1.0 / 3);
        print("[42   ]", "[%*d]", -5, 42);
        print("b a b", "%2$s %1$s %2$s", "a", "b");
        print("[  1.25]", "[%2$*1$.2f]", 6, 1.25);
        // 通用寄存器和浮点寄存器各自用完，之后都在栈上
        print("1 2 3 4 5 6 7 8 9", "%ld %ld %ld %ld %ld %ld %ld %ld %ld", 1L, 2L, 3L, 4L, 5L, 6L, 7L, 8L, 9L);
        print("1 2 3 4 5 6 7 8 9", "%g %g %g %g %g %g %g %g %g", 1.0, 2.0, 3.0, 4.0, 5.0, 6.0, 7.0, 8.0, 9.0);
        print("中文 é [中] 🎮", "%ls %lc [%.4ls] %S", L"中文", L'é', L"中文", L"🎮");
        print("(null)", "%ls", static_cast<const wchar_t*>(nullptr));

        *errnoAddress() = 11;
        print(std::string(std::strerror(EAGAIN)) + " 5", "%m %d", 5);

        int  first  = 0;
        long second = 0;
        print("abc中 end 9", "abc%n%ls%ln end %d", &first, L"中", &second, 9);
        check(first == 3 && second == 6, "%n 写出已经输出的字节数");

        check(quadDigits(bionic::toQuad(3.25), "%.3Lf") == "3.250", "%Lf");
        check(quadDigits(bionic::toQuad(-1e300), "%Lg") == "-1e+300", "%Lg");

        const auto counted = android<int(char*, std::size_t, const char*, int)>("snprintf");
        check(counted(buffer, 4, "%d", 1234567) == 7 && std::string(buffer) == "123", "放不下时返回需要的长度");
        call("sprintf", buffer, "%d%s", 5, "five");
        check(std::string(buffer) == "5five", "sprintf");

        char* made = nullptr;
        // va_list 版本：安卓的 va_list 是 32 字节的结构，按引用传递
        struct {
            const void* stack;
            const void* general;
            const void* vector;
            int         generalOffset;
            int         vectorOffset;
        } list{};
        const std::uint64_t stack[]{42, reinterpret_cast<std::uint64_t>("spill"), std::bit_cast<std::uint64_t>(0.5)};
        list.stack = stack;
        call("vasprintf", &made, "%d %s %.1f", &list);
        check(made != nullptr && std::string(made) == "42 spill 0.5", "vasprintf");
        std::free(made);

        wchar_t wide[32];
        call("swprintf", wide, 32UL, L"中%d %.2f", 3, 0.25);
        check(wide == std::wstring(L"中3 0.25"), "swprintf");
        call("swprintf", wide, 32UL, L"%ls %d", L"文", 4);
        check(wide == std::wstring(L"文 4"), "swprintf 的 %ls");
    }

    void testScan() {
        int        number = 0;
        double     real   = 0;
        char       word[16]{};
        int        consumed = 0;
        QuadBits   quad{};
        const auto scan = android<int(const char*, const char*, int*, double*, char*, int*)>("sscanf");
        check(
            scan("12 skip 2.5 word]", "%d %*s %lf %15[a-z]%n", &number, &real, word, &consumed) == 3 && number == 12
                && real == 2.5 && std::string(word) == "word" && consumed == 16,
            "sscanf"
        );
        check(
            call("sscanf", "0.1 7", "%Lf %d", &quad, &number) == 2 && bionic::fromQuad(quad) == 0.1 && number == 7,
            "sscanf %Lf 写 16 字节"
        );
        quad = bionic::toQuad(5);
        call("sscanf", "none", "%Lf", &quad);
        check(bionic::fromQuad(quad) == 5, "没有读到时不写");
        wchar_t wide[8]{};
        check(
            call("sscanf", "中文 7", "%ls %d", wide, &number) == 2 && wide == std::wstring(L"中文"),
            "sscanf %ls 按 UTF-8"
        );
        unsigned long from = 0, to = 0;
        call("sscanf", "7f00-8000 r", "%lx-%lx", &from, &to);
        check(from == 0x7f00 && to == 0x8000, "/proc/self/maps 的一行");
    }

    void testQuad() {
        for (const double value :
             {0.0, -0.0, 1.0, -2.5, 0.1, 1e308, 5e-324, 2.2250738585072014e-308, HUGE_VAL, -HUGE_VAL}) {
            const double back = bionic::fromQuad(bionic::toQuad(value));
            check(std::memcmp(&back, &value, sizeof(value)) == 0, "long double 往返 " + std::to_string(value));
        }
        check(std::isnan(bionic::fromQuad(bionic::toQuad(NAN))), "NaN");
        const auto bits = bionic::toQuad(1.0);
        check(bits[0] == 0 && bits[1] == 0x3fff'0000'0000'0000, "1.0 的四倍精度编码");
        // 恰好在两个 double 中间：取偶数；略多一点：进位
        check(bionic::fromQuad({0x0800'0000'0000'0000, 0x3fff'0000'0000'0000}) == 1.0, "舍入到偶数");
        check(bionic::fromQuad({0x0800'0000'0000'0001, 0x3fff'0000'0000'0000}) > 1.0, "超过一半进位");
        check(std::isinf(bionic::fromQuad({0, 0x43ff'0000'0000'0000})), "太大变成无穷");

        char*      end    = nullptr;
        const auto parsed = call<QuadBits>("strtold", "2.75rest", &end);
        check(bionic::fromQuad(parsed) == 2.75 && std::string(end) == "rest", "strtold 在 q0 里返回");
        const auto wide = call<QuadBits>("wcstold", L"-8", nullptr);
        check(bionic::fromQuad(wide) == -8, "wcstold");
    }

    void testWide() {
        const auto decode = android<std::size_t(wchar_t*, const char*, std::size_t, void*)>("mbrtowc");
        const auto encode = android<std::size_t(char*, wchar_t, void*)>("wcrtomb");
        long       state  = 0; // 安卓的 mbstate_t 只有 8 字节
        wchar_t    out    = 0;
        const char text[] = "\xe4\xb8\xad"; // 中
        check(decode(&out, text, 1, &state) == static_cast<std::size_t>(-2), "半个字符");
        check(decode(&out, text + 1, 2, &state) == 2 && out == L'中' && state == 0, "补上另外半个");
        check(decode(&out, "\xf0\x9f\x8e\xae", 4, &state) == 4 && out == L'🎮', "四字节的字符");
        *errnoAddress() = 0;
        for (const char* const bad :
             {"\xc0\x80", "\xe0\x80\xaf", "\xed\xa0\x80", "\xff", "\x80", "\xe4x", "\xf4\x90\x80\x80"}) {
            state = 0;
            check(decode(&out, bad, std::strlen(bad), &state) == static_cast<std::size_t>(-1), "不合法的 UTF-8");
        }
        check(*errnoAddress() == 84, "EILSEQ");
        check(decode(&out, "", 1, &state) == 0 && out == 0, "结束符");

        char bytes[8]{};
        check(encode(bytes, L'é', &state) == 2 && std::string(bytes) == "é", "wcrtomb");
        check(encode(bytes, 0xd800, &state) == static_cast<std::size_t>(-1), "代理项编不了码");

        wchar_t     wide[8]{};
        const char* source = "a中";
        check(
            call<std::size_t>("mbsrtowcs", wide, &source, 8UL, &state) == 2 && source == nullptr
                && wide == std::wstring(L"a中"),
            "mbsrtowcs"
        );
        const wchar_t* back = L"中b";
        char           narrow[8]{};
        check(
            call<std::size_t>("wcsnrtombs", narrow, &back, 3UL, 3UL, &state) == 3 && std::string(narrow) == "中"
                && *back == L'b',
            "wcsnrtombs 不切开字符"
        );
        void* const locale = call<void*>("newlocale", 0x1fbf, "C", nullptr);
        check(locale != nullptr, "newlocale");
        check(call<void*>("newlocale", 0x1fbf, "zh_CN.GBK", nullptr) == nullptr, "没有的区域");
        check(call("iswalpha_l", L'é', locale) != 0, "iswalpha_l 按 Unicode");
        check(call<wint_t>("towupper_l", L'é', locale) == L'É', "towupper_l");
        check(std::string(call<const char*>("setlocale", 6, nullptr)) == "C.UTF-8", "setlocale");
        check(call<std::size_t>("__ctype_get_mb_cur_max") == 4, "一个字符最多 4 字节");
        void* const global = call<void*>("uselocale", locale);
        check(global == reinterpret_cast<void*>(-1) && call<std::size_t>("__ctype_get_mb_cur_max") == 1, "uselocale");
        call<void*>("uselocale", global);
        check(
            static_cast<unsigned char>(call<lconv*>("localeconv")->int_n_sign_posn) == 255,
            "localeconv 没有规定的是 255"
        );
    }

    void testCharacterTypes() {
        const auto* const types = *static_cast<const char* const*>(symbols().at("_ctype_")) + 1;
        for (int byte = EOF; byte < 256; ++byte) {
            const bool ascii = byte >= 0 && byte < 0x80;
            check(((types[byte] & 7) != 0) == (ascii && std::isalnum(byte)), "头文件里的 isalnum");
            check(((types[byte] & 0x10) != 0) == (ascii && std::ispunct(byte)), "头文件里的 ispunct");
        }
    }

    // 返回 d8：调用者指望它不变，longjmp 要把它恢复成 setjmp 时的 1.5。
    [[gnu::noinline]] double jumpThrough(int value) {
        long         environment[32];
        volatile int visited = 0;
        const auto   set     = android<int(long*)>("setjmp"); // 要在这个函数里直接调用，跳回来时它还没有返回
        const auto   jump    = android<void(long*, int)>("longjmp");
        asm volatile("fmov d8, #1.5" ::: "d8");
        const int result = set(environment);
        double    kept;
        asm volatile("fmov %d0, d8" : "=w"(kept));
        visited = visited + 1;
        if (visited == 1) {
            check(result == 0, "setjmp 第一次返回 0");
            asm volatile("fmov d8, #3.0" ::: "d8");
            jump(environment, value);
        }
        check(result == (value == 0 ? 1 : value) && visited == 2, "longjmp 带回的值");
        return kept;
    }

    void testMutex() {
        const auto lock    = android<int(int*)>("pthread_mutex_lock");
        const auto tryLock = android<int(int*)>("pthread_mutex_trylock");
        const auto unlock  = android<int(int*)>("pthread_mutex_unlock");
        const auto destroy = android<int(int*)>("pthread_mutex_destroy");
        // 只有 4 字节对齐，两种位置都试
        for (const int shift : {0, 1}) {
            alignas(8) int memory[12]{};
            int* const     plain = memory + shift;
            check(lock(plain) == 0 && tryLock(plain) == 16 && unlock(plain) == 0, "静态初始化的锁");
            check(destroy(plain) == 0, "销毁");
            check(memory[shift == 0 ? 11 : 0] == 0, "没有写到 40 字节以外");

            alignas(8) int recursiveMemory[12]{};
            int* const     recursive = recursiveMemory + shift;
            recursive[0]             = 1 << 14; // PTHREAD_RECURSIVE_MUTEX_INITIALIZER_NP
            check(lock(recursive) == 0 && lock(recursive) == 0 && unlock(recursive) == 0, "静态初始化的可重入锁");
            int other = 0;
            std::thread([&] { other = tryLock(recursive); }).join();
            check(other == 16, "还锁着一层，别的线程拿不到");
            check(unlock(recursive) == 0 && destroy(recursive) == 0, "放开最后一层");
        }
        long attributes = 0;
        int  checking[10];
        call("pthread_mutexattr_init", &attributes);
        call("pthread_mutexattr_settype", &attributes, 2);
        std::memset(checking, 0xaa, sizeof(checking)); // 初始化之前的内容不算数
        call("pthread_mutex_init", checking, &attributes);
        check(lock(checking) == 0 && lock(checking) == 35, "查错的锁：重复加锁是 EDEADLK");
        int foreign = 0;
        std::thread([&] { foreign = unlock(checking); }).join();
        check(foreign == 1, "别的线程放不开：EPERM");
        check(destroy(checking) == 16, "锁着时不能销毁：EBUSY");
        check(unlock(checking) == 0 && destroy(checking) == 0, "放开后可以");

        // 许多线程同时第一次使用
        for (int round = 0; round < 50; ++round) {
            int                      shared[10]{};
            int                      count = 0;
            std::vector<std::thread> threads;
            std::atomic<bool>        go = false;
            for (int index = 0; index < 4; ++index) {
                threads.emplace_back([&] {
                    while (!go) {}
                    for (int turn = 0; turn < 100; ++turn) {
                        lock(shared);
                        ++count;
                        unlock(shared);
                    }
                });
            }
            go = true;
            for (auto& thread : threads) thread.join();
            check(count == 400, "同时第一次使用一把锁");
            destroy(shared);
        }
    }

    // 等待时间准不准，等的时候占不占处理器。
    void checkWait(const std::string& what, const std::function<int()>& wait, int expected = 110) {
        const auto cpu   = std::clock();
        const auto start = Clock::now();
        const int  error = wait();
        const auto spent = seconds(Clock::now() - start);
        const auto busy  = static_cast<double>(std::clock() - cpu) / CLOCKS_PER_SEC;
        check(error == expected, what + "：返回 " + std::to_string(error));
        check(spent > 0.099 && spent < 0.2, what + "：等了 " + std::to_string(spent) + " 秒");
        check(busy < 0.02, what + "：等待时占用处理器 " + std::to_string(busy) + " 秒");
    }

    void testCondition() {
        const auto lock      = android<int(int*)>("pthread_mutex_lock");
        const auto unlock    = android<int(int*)>("pthread_mutex_unlock");
        const auto timedWait = android<int(int*, int*, const timespec*)>("pthread_cond_timedwait");
        const auto signal    = android<int(int*)>("pthread_cond_signal");
        int        mutex[10]{};
        int        real[12]{}; // 静态初始化的按日历时间
        int        steady[12];
        long       attributes = 0;
        call("pthread_condattr_init", &attributes);
        check(call("pthread_condattr_setclock", &attributes, 1) == 0, "条件变量用单调时钟");
        check(call("pthread_condattr_setclock", &attributes, 3) == 22, "别的时钟不行");
        call("pthread_cond_init", steady, &attributes);
        check(signal(real) == 0, "没有线程等过也能通知");

        lock(mutex);
        checkWait("日历时间", [&] {
            const auto end = after(0, 100ms);
            return timedWait(real, mutex, &end);
        });
        checkWait("单调时间", [&] {
            const auto end = after(1, 100ms);
            return timedWait(steady, mutex, &end);
        });
        for (int* const condition : {real, steady}) {
            const auto past  = after(condition == real ? 0 : 1, -1s);
            const auto start = Clock::now();
            check(timedWait(condition, mutex, &past) == 110 && Clock::now() - start < 50ms, "已经过去的时刻马上返回");
        }
        const timespec wrong{0, 2'000'000'000};
        check(timedWait(real, mutex, &wrong) == 22, "纳秒数不合法：EINVAL");

        // 过期的等待也要放开锁：另一个线程等着它
        std::atomic<bool> entered = false;
        std::thread       other([&] {
            lock(mutex);
            entered = true;
            unlock(mutex);
        });
        const auto        past  = after(1, -1s);
        const auto        limit = Clock::now() + 5s;
        while (!entered && Clock::now() < limit) timedWait(steady, mutex, &past);
        check(entered, "过期的等待也放开一次锁");
        unlock(mutex);
        other.join();

        bool        ready = false;
        std::thread waiter([&] {
            lock(mutex);
            const auto end   = after(1, 5s);
            int        error = 0;
            while (!ready && error == 0) error = timedWait(steady, mutex, &end);
            check(error == 0 && ready, "等到通知");
            unlock(mutex);
        });
        std::this_thread::sleep_for(20ms);
        lock(mutex);
        ready = true;
        signal(steady);
        unlock(mutex);
        waiter.join();
        check(call("pthread_cond_destroy", steady) == 0, "销毁条件变量");
    }

    void testOnceAndSemaphores() {
        static std::atomic<int>  runs  = 0;
        int                      state = 0;
        std::vector<std::thread> threads;
        for (int index = 0; index < 8; ++index) {
            threads.emplace_back([&] {
                call(
                    "pthread_once",
                    &state,
                    +[] {
                        std::this_thread::sleep_for(20ms);
                        ++runs;
                    }
                );
                check(runs == 1, "pthread_once 返回时已经做完");
            });
        }
        for (auto& thread : threads) thread.join();
        check(runs == 1, "pthread_once 只运行一次");

        int        semaphore[4]{};
        const auto wait = android<int(int*)>("sem_wait");
        const auto post = android<int(int*)>("sem_post");
        call("sem_init", semaphore, 0, 2);
        check(wait(semaphore) == 0 && wait(semaphore) == 0, "初值 2 可以拿两次");
        check(call("sem_trywait", semaphore) == -1 && *errnoAddress() == 11, "没有了：EAGAIN");
        checkWait("sem_timedwait", [&] {
            const auto end = after(0, 100ms);
            return call("sem_timedwait", semaphore, &end) == -1 ? *errnoAddress() : 0;
        });
        std::atomic<int> taken = 0;
        threads.clear();
        for (int index = 0; index < 4; ++index) {
            threads.emplace_back([&] {
                for (int turn = 0; turn < 500; ++turn) {
                    wait(semaphore);
                    ++taken;
                }
            });
        }
        for (int turn = 0; turn < 2000; ++turn) post(semaphore);
        for (auto& thread : threads) thread.join();
        check(taken == 2000 && call("sem_trywait", semaphore) == -1, "放了多少拿了多少");

        int lock[14]{};
        check(call("pthread_rwlock_rdlock", lock) == 0, "读锁");
        check(call("pthread_rwlock_tryrdlock", lock) == 0, "两个读者");
        std::thread([&] { check(call("pthread_rwlock_trywrlock", lock) == 16, "有读者时写者进不来"); }).join();
        call("pthread_rwlock_unlock", lock);
        call("pthread_rwlock_unlock", lock);
        check(call("pthread_rwlock_wrlock", lock) == 0, "写锁");
        call("pthread_rwlock_unlock", lock);
        check(call("pthread_rwlock_destroy", lock) == 0, "销毁读写锁");
    }

    void testThreads() {
        struct Seen {
            int          id      = 0;
            bool         inside  = false;
            std::size_t  size    = 0;
            int          threads = 0;
            char         name[16]{};
            std::string  comm;
            static void* run(void* pointer) {
                auto& seen = *static_cast<Seen*>(pointer);
                seen.id    = call("gettid");
                bionic::ThreadAttributes attributes;
                void*                    stack = nullptr;
                call("pthread_getattr_np", pthread_self(), &attributes);
                call("pthread_attr_getstack", &attributes, &stack, &seen.size);
                const auto here =
                    reinterpret_cast<std::uintptr_t>(&attributes) - reinterpret_cast<std::uintptr_t>(stack);
                seen.inside = here < seen.size;
                call("prctl", 15, "engine thread");
                call("prctl", 16, seen.name);
                const auto path = "/proc/self/task/" + std::to_string(seen.id) + "/comm";
                if (FILE* const file = call<FILE*>("fopen", path.c_str(), "r")) {
                    char line[64]{};
                    call<char*>("fgets", line, sizeof(line), file);
                    call("fclose", file);
                    seen.comm = line;
                }
                return pointer;
            }
        } seen;
        bionic::ThreadAttributes attributes;
        call("pthread_attr_init", &attributes);
        check(call("pthread_attr_setstacksize", &attributes, 100UL) == 22, "栈太小：EINVAL");
        check(call("pthread_attr_setstacksize", &attributes, 3'000'001UL) == 0, "不是整页也行");
        pthread_t  thread{};
        void*      result = nullptr;
        const auto create = android<int(pthread_t*, const void*, void* (*)(void*), void*)>("pthread_create");
        check(create(&thread, &attributes, Seen::run, &seen) == 0, "pthread_create");
        check(call("pthread_join", thread, &result) == 0 && result == &seen, "pthread_join");
        check(seen.inside && seen.size >= 3'000'001, "栈的范围");
        check(seen.id > 0 && seen.id != getpid() && call("gettid") == getpid(), "线程号");
        check(std::string(seen.name) == "engine thread" && seen.comm == "engine thread\n", "线程名");

        int        key     = 0;
        static int cleaned = 0;
        check(call("pthread_key_create", &key, +[](void*) { ++cleaned; }) == 0, "建立键");
        std::thread([&] {
            call("pthread_setspecific", key, &key);
            check(call<void*>("pthread_getspecific", key) == &key, "取回键的值");
            call("__cxa_thread_atexit_impl", +[](void*) { cleaned += 10; }, nullptr, nullptr);
        }).join();
        check(cleaned == 11, "线程结束时清理");
        call("pthread_key_delete", key);

        std::uint64_t cores[16]{};
        call("sched_getaffinity", 0, sizeof(cores), cores);
        const long count = call<long>("sysconf", 97);
        check(count >= 4 && count <= 8 && std::popcount(cores[0]) == count && cores[1] == 0, "核心数和可用的核心一致");
    }

    void testEvents() {
        using bionic::EpollEvent;
        const auto control = android<int(int, int, int, const EpollEvent*)>("epoll_ctl");
        const auto wait    = android<int(int, EpollEvent*, int, int)>("epoll_wait");
        const auto read    = android<ssize_t(int, void*, std::size_t)>("read");
        const auto write   = android<ssize_t(int, const void*, std::size_t)>("write");
        const auto close   = android<int(int)>("close");
        const int  queue   = call("epoll_create1", 0x80000);
        const int  counter = call("eventfd", 0, 0x80800);
        check(queue >= 0 && counter >= 0, "epoll_create1、eventfd");

        std::uint64_t value = 0;
        check(read(counter, &value, 8) == -1 && *errnoAddress() == 11, "空的 eventfd：EAGAIN");
        EpollEvent       events[8]{};
        const EpollEvent edge{0x80000009, 0x1234'5678'9abc}; // asio 用的：EPOLLIN | EPOLLERR | EPOLLET
        check(control(queue, 1, counter, &edge) == 0 && wait(queue, events, 8, 0) == 0, "还没有事件");
        checkWait("epoll_wait", [&] { return wait(queue, events, 8, 100); }, 0);

        const std::uint64_t three = 3, four = 4;
        write(counter, &three, 8);
        write(counter, &four, 8);
        check(
            wait(queue, events, 8, 1000) == 1 && events[0].data == edge.data && events[0].events == 1,
            "eventfd 可读"
        );
        check(wait(queue, events, 8, 0) == 0, "边沿触发只报一次");
        check(
            control(queue, 3, counter, &edge) == 0 && wait(queue, events, 8, 1000) == 1,
            "重新登记后再报一次，asio 靠它唤醒自己"
        );
        check(read(counter, &value, 8) == 8 && value == 7, "读出累计的数");
        pollfd entry{counter, POLLIN, 0};
        check(call("poll", &entry, 1UL, 0) == 0, "读完就不再可读");
        check(
            control(queue, 2, counter, nullptr) == 0 && control(queue, 2, counter, nullptr) == -1
                && *errnoAddress() == 2,
            "删除"
        );
        close(counter);

        const int semaphore = call("eventfd", 2, 1);
        check(
            read(semaphore, &value, 8) == 8 && value == 1 && read(semaphore, &value, 8) == 8 && value == 1,
            "EFD_SEMAPHORE"
        );
        entry.fd = semaphore;
        check(call("poll", &entry, 1UL, 0) == 0, "读完就不再可读");
        close(semaphore);

        // 套接字：读和写合成一项，对方关闭时有提示
        int pair[2];
        call("socketpair", 1, 1 | 0x800 | 0x80000, 0, pair);
        check(
            (call("fcntl", pair[1], 3, 0L) & 0x800) != 0 && call("fcntl", pair[1], 1, 0L) == 1,
            "socketpair 的 SOCK_NONBLOCK 和 SOCK_CLOEXEC"
        );
        unsigned peer[3]{};
        unsigned peerSize = sizeof(peer);
        check(
            call("getsockopt", pair[0], 1, 17, peer, &peerSize) == 0 && peer[0] == static_cast<unsigned>(getpid())
                && peer[1] == getuid() && peer[2] == getgid(),
            "SO_PEERCRED"
        );
        const EpollEvent both{0x5, 77};
        control(queue, 1, pair[0], &both);
        check(wait(queue, events, 8, 1000) == 1 && events[0].events == 4 && events[0].data == 77, "可写");
        write(pair[1], "x", 1);
        check(wait(queue, events, 8, 1000) == 1 && events[0].events == 5, "又可读又可写");
        const EpollEvent onlyRead{0x1, 78};
        control(queue, 3, pair[0], &onlyRead);
        check(wait(queue, events, 8, 1000) == 1 && events[0].events == 1 && events[0].data == 78, "改成只听可读");
        read(pair[0], &value, 1);
        close(pair[1]);
        check(wait(queue, events, 8, 1000) == 1 && (events[0].events & 0x2001) == 0x2001, "对方关闭");
        check(
            call<ssize_t>("send", pair[0], "x", 1UL, 0x4000) == -1 && *errnoAddress() == 32,
            "写给关掉的对方：EPIPE，没有信号"
        );
        close(pair[0]);
        check(wait(queue, events, 8, 0) == 0, "关掉的描述符自动离开");
        close(queue);

        int ends[2];
        call("pipe", ends);
        pollfd output{ends[1], 0x100, 0}; // 安卓的 POLLWRNORM
        check(call("poll", &output, 1UL, 0) == 1 && (output.revents & 4) != 0, "poll 可写");
        check(call("fcntl", ends[0], 4, 0x800L) == 0, "设为非阻塞");
        check((call("fcntl", ends[0], 3, 0L) & 0x800) != 0, "读回 O_NONBLOCK");
        close(ends[0]);
        close(ends[1]);

        unsigned long set[16]{};
        call<void>("__FD_SET_chk", 65, set, sizeof(set));
        check(set[1] == 2 && call("__FD_ISSET_chk", 65, set, sizeof(set)) == 1, "FD_SET");
    }

    void testAddresses() {
        addrinfo*  found = nullptr;
        addrinfo   hints{};
        const auto lookUp  = android<int(const char*, const char*, const addrinfo*, addrinfo**)>("getaddrinfo");
        const auto release = android<void(addrinfo*)>("freeaddrinfo");
        hints.ai_family    = 10;
        hints.ai_socktype  = SOCK_DGRAM;
        check(
            lookUp("::1", "19132", &hints, &found) == 0 && found->ai_family == 10 && found->ai_addrlen == 28,
            "IPv6 地址"
        );
        const auto* const bytes = reinterpret_cast<const std::uint8_t*>(found->ai_addr);
        check(bytes[0] == 10 && bytes[1] == 0 && bytes[2] == 19132 >> 8 && bytes[23] == 1, "安卓的 sockaddr_in6");
        release(found);
        hints = {};
        check(lookUp("localhost", nullptr, &hints, &found) == 0 && found->ai_family == AF_INET, "localhost");
        release(found);
        const auto start = Clock::now();
        check(
            lookUp("example.com", "80", &hints, &found) == 8 && Clock::now() - start < 1s,
            "域名立即失败：EAI_NONAME"
        );
        check(call<hostent*>("gethostbyname", "example.com") == nullptr, "gethostbyname 也是");
        const hostent* const local = call<hostent*>("gethostbyname", "127.0.0.1");
        check(local != nullptr && local->h_length == 4 && local->h_addr_list[0][0] == 127, "gethostbyname 数字地址");

        char text[64];
        check(call<const char*>("inet_ntop", 10, bytes, nullptr, 0) == nullptr, "放不下");
        in6_addr parsed{};
        check(call("inet_pton", 10, "fe80::1", &parsed) == 1, "inet_pton 认 AF_INET6 = 10");
        call<const char*>("inet_ntop", 10, &parsed, text, sizeof(text));
        check(std::string(text) == "fe80::1", "inet_ntop");

        // WebRTC 列出接口：回环看着像普通网卡
        bionic::WebRtcInterface* list        = nullptr;
        const auto               interposers = bionicInterposers();
        reinterpret_cast<int (*)(bionic::WebRtcInterface**)>(interposers.at("_ZN3rtc10getifaddrsEPP7ifaddrs"))(&list);
        bool loopback = false;
        while (list != nullptr) {
            const auto* const address = static_cast<const std::uint8_t*>(list->address);
            const auto* const mask    = static_cast<const std::uint8_t*>(list->netmask);
            loopback                  = loopback
                    || (address[0] == 2 && address[1] == 0 && address[4] == 127 && std::string(list->name) == "wlan0"
                        && (list->flags & 0x49) == 0x41 && mask[0] == 2 && mask[4] == 255 && mask[7] == 0);
            auto* const next = list->next;
            // 引擎用 delete 逐块释放
            std::free(list->name);
            std::free(list->address);
            std::free(list->netmask);
            std::free(std::exchange(list, next));
        }
        check(loopback, "回环接口");

        bionic::InterfaceRequest requests[32]{};
        bionic::InterfaceList    interfaces{sizeof(requests), requests};
        const int                socket  = call("socket", 2, 2, 0);
        const auto               control = android<int(int, int, void*)>("ioctl");
        check(control(socket, 0x8912, &interfaces) == 0 && interfaces.length >= 40, "SIOCGIFCONF");
        for (int index = 0; index < interfaces.length / 40; ++index) {
            const auto* const address = reinterpret_cast<const std::uint8_t*>(requests[index].address);
            if (address[4] == 127) {
                check(address[0] == 2 && address[1] == 0, "接口地址是安卓的样子");
                check(
                    control(socket, 0x891b, &requests[index]) == 0 && address[4] == 255 && address[5] == 0,
                    "SIOCGIFNETMASK"
                );
            }
        }
        check(control(socket, 0x8906, text) == -1 && *errnoAddress() == 25, "没有的 ioctl：ENOTTY");
        call("close", socket);
        check(call("socket", 16, 3, 0) == -1 && *errnoAddress() == 97, "netlink：EAFNOSUPPORT");
    }

    void testSockets(int family) {
        const std::string what    = family == 2 ? "IPv4 " : "IPv6 ";
        const auto        create  = android<int(int, int, int)>("socket");
        const auto        bind    = android<int(int, const void*, unsigned)>("bind");
        const auto        connect = android<int(int, const void*, unsigned)>("connect");
        const auto        close   = android<int(int)>("close");
        const auto        option  = android<int(int, int, int, const void*, unsigned)>("setsockopt");
        const auto        query   = android<int(int, int, int, void*, unsigned*)>("getsockopt");
        // 安卓的 sockaddr：16 位的地址族，然后是端口和地址
        struct {
            std::uint16_t family;
            std::uint16_t port;
            std::uint8_t  rest[124];
        } address{}, peer{};
        address.family = static_cast<std::uint16_t>(family);
        if (family == 2) {
            address.rest[0] = 127;
            address.rest[3] = 1;
        } else {
            address.rest[19] = 1;
        }
        unsigned size = sizeof(address); // 比需要的长，Linux 允许

        const int one    = 1;
        const int server = create(family, 2, 0);
        const int client = create(family, 2 | 0x800, 0);
        check(option(server, 1, 2, &one, 4) == 0, what + "SO_REUSEADDR");
        check(option(server, 1, 29, &one, 4) == 0, what + "SO_TIMESTAMP");
        check(option(server, family == 2 ? 0 : 41, family == 2 ? 13 : 66, &one, 4) == 0, what + "要求附带服务类型");
        const int service = 0x2e << 2;
        check(option(client, family == 2 ? 0 : 41, family == 2 ? 1 : 67, &service, 4) == 0, what + "设置服务类型");
        check(option(client, 41, 34, &one, 1) == -1 && *errnoAddress() == 92, what + "没有的选项：ENOPROTOOPT");
        check(bind(server, &address, size) == 0, what + "bind");
        check(call("getsockname", server, &address, &size) == 0, what + "getsockname");
        check(address.family == family && address.port != 0 && size == (family == 2 ? 16u : 28u), what + "得到端口");

        char       data[32]{};
        const auto receiveFrom = android<ssize_t(int, void*, std::size_t, int, void*, unsigned*)>("recvfrom");
        check(
            receiveFrom(client, data, sizeof(data), 0, nullptr, nullptr) == -1 && *errnoAddress() == 11,
            what + "没有数据：EAGAIN"
        );
        check(call<ssize_t>("sendto", client, "ping", 4UL, 0x4000, &address, size) == 4, what + "sendto");

        alignas(8) std::byte  controlData[56]; // WebRTC 正好给这么多
        iovec                 vector{data, sizeof(data)};
        bionic::MessageHeader message{&peer, sizeof(peer), &vector, 1, controlData, sizeof(controlData), 0};
        check(call<ssize_t>("recvmsg", server, &message, 0) == 4 && std::string(data) == "ping", what + "recvmsg");
        check(peer.family == family && peer.port != 0, what + "对方的地址");
        bool       time = false, type = false;
        const auto next = android<bionic::ControlHeader*(void*, void*)>("__cmsg_nxthdr");
        for (auto* item = message.controlLength >= 16 ? reinterpret_cast<bionic::ControlHeader*>(controlData) : nullptr;
             item != nullptr;
             item = next(&message, item)) {
            if (item->level == 1 && item->type == 29) {
                const auto* const stamp = reinterpret_cast<const bionic::TimeValue*>(item + 1);
                time = std::llabs(stamp->seconds - ::time(nullptr)) < 5 && stamp->microseconds < 1'000'000;
            }
            type = type
                || (item->level == (family == 2 ? 0 : 41) && item->type == (family == 2 ? 1 : 67)
                    && *reinterpret_cast<const std::uint8_t*>(item + 1) == service);
        }
        check(time, what + "附带的收到时刻");
        check(type, what + "附带的服务类型");
        check(call<ssize_t>("sendto", server, "pong", 4UL, 0, &peer, message.nameLength) == 4, what + "回信");
        pollfd ready{client, POLLIN, 0};
        call("poll", &ready, 1UL, 1000);
        unsigned peerSize = sizeof(peer);
        check(
            receiveFrom(client, data, sizeof(data), 0, &peer, &peerSize) == 4 && peer.port == address.port,
            what + "收到回信"
        );
        close(client);
        close(server);

        // TCP：非阻塞连接、连接被拒绝
        const int listener = create(family, 1, 0);
        address.port       = 0;
        check(bind(listener, &address, size) == 0 && call("listen", listener, 5) == 0, what + "listen");
        size = sizeof(address);
        call("getsockname", listener, &address, &size);
        call("fcntl", listener, 4, 0x800L);
        const int caller = create(family, 1 | 0x800, 0);
        const int linked = connect(caller, &address, size);
        check(linked == 0 || *errnoAddress() == 115, what + "非阻塞的连接：EINPROGRESS");
        ready = {caller, POLLOUT, 0};
        call("poll", &ready, 1UL, 1000);
        int      error  = -1;
        unsigned length = sizeof(error);
        check(query(caller, 1, 4, &error, &length) == 0 && error == 0, what + "连接成功");
        ready = {listener, POLLIN, 0}; // 连接的一方先知道连上了
        call("poll", &ready, 1UL, 1000);
        peerSize           = sizeof(peer);
        const int accepted = call("accept", listener, &peer, &peerSize);
        check(accepted >= 0 && peer.family == family, what + "accept");
        check((call("fcntl", accepted, 3, 0L) & 0x800) == 0, what + "新连接是阻塞的");
        call<ssize_t>("send", accepted, "hello", 5UL, 0x4000);
        check(call<ssize_t>("recv", caller, data, 5UL, 0x100) == 5 || *errnoAddress() == 11, what + "recv");
        close(accepted);
        close(caller);
        close(listener);

        const int refused = create(family, 1 | 0x800, 0);
        const int failed  = connect(refused, &address, size); // 监听的已经关掉
        error             = failed == -1 ? *errnoAddress() : 0;
        if (error == 115) {
            ready = {refused, POLLOUT, 0};
            call("poll", &ready, 1UL, 1000);
            query(refused, 1, 4, &error, &length);
        }
        check(error == 111, what + "连接被拒绝：ECONNREFUSED，得到 " + std::to_string(error));
        close(refused);
    }

    std::string readAll(const char* path) {
        std::string result;
        const int   file = call("open", path, 0, 0);
        char        buffer[256];
        for (ssize_t size; file >= 0 && (size = call<ssize_t>("read", file, buffer, sizeof(buffer))) > 0;) {
            result.append(buffer, size);
        }
        call("close", file);
        return result;
    }

    // SQLite 用到的：在指定位置读写、给文件的一段加锁。
    void testDatabase(const std::string& path) {
        const auto control = android<int(int, int, bionic::FileLock*)>("fcntl");
        const int  file    = call("open", path.c_str(), 0x40 | 2, 0644);
        char       part[4]{};
        check(call<ssize_t>("pwrite", file, "abcdef", 6UL, 4L) == 6 && call("fsync", file) == 0, "pwrite");
        check(call<ssize_t>("pread", file, part, 3UL, 5L) == 3 && std::string(part) == "bcd", "pread");
        check(call<ssize_t>("__pread64_chk", file, part, 3UL, 100L, ~0UL) == 0, "超出末尾");
        check(call<long>("lseek", file, 0L, 1) == 0, "位置不变");

        constexpr std::int64_t Start = 0x4000'0000;
        bionic::FileLock       lock{.type = 1, .origin = 0, .start = Start, .length = 510, .process = 0}; // F_WRLCK
        check(control(file, 6, &lock) == 0 && lock.type == 1, "F_SETLK");
        check(control(file, 5, &lock) == 0 && lock.type == 2, "自己的锁不挡自己");
        // F_RDLCK：别的进程也可以只读
        const bionic::FileLock shared{.type = 0, .origin = 0, .start = Start + 510, .length = 1, .process = 0};
        lock = shared;
        check(control(file, 6, &lock) == 0, "只读的锁");
        const auto child = call<pid_t>("fork");
        if (child == 0) {
            bionic::FileLock wanted{.type = 0, .origin = 0, .start = Start + 2, .length = 1, .process = 0};
            const bool       refused = control(file, 6, &wanted) == -1 && *errnoAddress() == 11;
            const bool       shown   = control(file, 5, &wanted) == 0 && wanted.type == 1 && wanted.start == Start
                            && wanted.length == 510 && wanted.process == getppid();
            wanted              = shared;
            const bool together = control(file, 6, &wanted) == 0;
            _exit(refused && shown && together ? 0 : 1);
        }
        int status = -1;
        check(call<pid_t>("waitpid", child, &status, 0) == child && status == 0, "别的进程被锁挡住");
        lock = {.type = 3, .origin = 0, .start = Start, .length = 1, .process = 0};
        check(control(file, 6, &lock) == -1 && *errnoAddress() == 22, "没有这种锁");
        call("close", file);
    }

    void testFiles(const fs::path& folder) {
        const auto open  = android<int(const char*, int, int)>("open");
        const auto write = android<ssize_t(int, const void*, std::size_t)>("write");
        const auto close = android<int(int)>("close");
        const auto path  = (folder / "file.txt").string();
        const int file = open(path.c_str(), 0x40 | 0x200 | 0x80000 | 2, 0640); // O_CREAT | O_TRUNC | O_CLOEXEC | O_RDWR
        check(file >= 0 && write(file, "0123456789", 10) == 10, "写文件");
        check((call("fcntl", file, 3, 0L) & 3) == 2, "F_GETFL");
        check(open(path.c_str(), 0x40 | 0x80 | 1, 0640) == -1 && *errnoAddress() == 17, "O_EXCL：EEXIST");
        bionic::Stat stat{};
        check(call("fstat", file, &stat) == 0 && stat.size == 10 && stat.mode == 0100640 && stat.links == 1, "fstat");
        close(file);
        const int more = open(path.c_str(), 1 | 0x400, 0); // O_WRONLY | O_APPEND
        write(more, "ab", 2);
        close(more);
        check(readAll(path.c_str()) == "0123456789ab", "O_APPEND");

        const timespec times[]{{1'000'000'000, 5}, {0, (1 << 30) - 2}}; // 只改访问时间，UTIME_OMIT
        call("stat", path.c_str(), &stat);
        const auto modified = stat.modified.tv_sec;
        check(call("utimensat", -100, path.c_str(), times, 0) == 0, "utimensat");
        call("stat", path.c_str(), &stat);
        check(stat.accessed.tv_sec == 1'000'000'000 && stat.modified.tv_sec == modified, "UTIME_OMIT");
        check(call("utimes", path.c_str(), nullptr) == 0, "utimes");
        call("stat", path.c_str(), &stat);
        check(std::llabs(stat.accessed.tv_sec - ::time(nullptr)) < 5, "utimes 改成现在");
        testDatabase((folder / "cache.sqlite").string());

        // libc++ 的 copy_file
        const int from = open(path.c_str(), 0, 0);
        const int to   = open((folder / "copy.txt").c_str(), 0x40 | 1, 0644);
        check(call<ssize_t>("sendfile", to, from, nullptr, 100UL) == 12, "sendfile 在文件之间复制");
        close(from);
        close(to);
        check(readAll((folder / "copy.txt").c_str()) == "0123456789ab", "复制的内容");

        // libc++ 的 remove_all：openat、fdopendir、unlinkat
        call("mkdir", (folder / "tree").c_str(), 0755);
        std::ofstream(folder / "tree/中文 name") << "x";
        const int                directory = open(folder.c_str(), 0x4000 | 0x80000, 0);
        const int                inner     = call("openat", directory, "tree", 0x4000 | 0x8000, 0);
        void* const              stream    = call<void*>("fdopendir", inner);
        std::vector<std::string> names;
        while (const auto* const entry = call<bionic::DirectoryEntry*>("readdir", stream)) {
            names.emplace_back(entry->name);
            check(entry->type == (names.back().front() == '.' ? 4 : 8), "readdir 的类型");
        }
        check(names.size() == 3 && std::ranges::count(names, "中文 name") == 1, "readdir 的名字");
        check(call("unlinkat", inner, "中文 name", 0) == 0, "unlinkat 删除文件");
        call("closedir", stream);
        check(call("unlinkat", directory, "tree", 0x200) == 0, "unlinkat 删除目录");
        close(directory);
        check(call<void*>("opendir", (folder / "tree").c_str()) == nullptr && *errnoAddress() == 2, "没有的目录");

        // stdio，包括 __sF 里的标准输出
        const auto  stdioPath = (folder / "stdio.txt").string();
        FILE* const append    = call<FILE*>("fopen", path.c_str(), "ae");
        check(call<long>("ftell", append) == 12, "追加时从末尾算起");
        call("fclose", append);
        FILE* const text = call<FILE*>("fopen", stdioPath.c_str(), "w+be");
        call("fprintf", text, "%d %s\n", 5, "five");
        call("fseek", text, 0L, 0);
        int  number = 0;
        char word[8]{};
        check(call("fscanf", text, "%d %7s", &number, word) == 2 && number == 5, "fscanf");
        call("fclose", text);
        FILE* const wide = call<FILE*>("fopen", stdioPath.c_str(), "w+");
        call<wint_t>("fputwc", L'é', wide);
        call<wint_t>("fputwc", L'🎮', wide);
        call<void>("rewind", wide);
        check(call<wint_t>("getwc", wide) == L'é' && call<wint_t>("getwc", wide) == L'🎮', "fputwc 和 getwc");
        call("fclose", wide);
        check(readAll(stdioPath.c_str()) == "é🎮", "文件里是 UTF-8");
        auto* const old = static_cast<std::byte*>(symbols().at("__sF"));
        check(call("fileno", old + 152) == 1 && call("fileno", old + 304) == 2, "__sF");
        check(call("fileno", *static_cast<FILE**>(symbols().at("stdout"))) == 1, "stdout");

        // 相对路径：工作目录里没有时到 assets 里找
        fs::create_directories(testOptions.gameDirectory / "assets/music");
        std::ofstream(testOptions.gameDirectory / "assets/music/song.ogg") << "song";
        check(readAll("music/song.ogg") == "song", "assets 里的文件");
        check(call("stat", "music/song.ogg", &stat) == 0 && stat.size == 4, "stat 也找得到");
        check(readAll("music/none.ogg").empty(), "哪里都没有");
        std::ofstream(testOptions.dataDirectory / "inside.txt") << "data";
        check(readAll("/data/data/com.netease.x19/inside.txt") == "data", "/data/data 就是数据目录");
        check(readAll("/proc/cpuinfo").find("processor\t: 3\n") != std::string::npos, "/proc/cpuinfo");
        check(readAll("/sys/devices/system/cpu/present").starts_with("0-"), "/sys/devices/system/cpu/present");
        check(readAll("/proc/meminfo").starts_with("MemTotal:"), "/proc/meminfo");
        check(readAll("/proc/stat").starts_with("cpu  "), "/proc/stat");
        check(readAll("/proc/self/maps").find("r-xp") != std::string::npos, "/proc/self/maps");
        check(readAll("/proc/self/auxv").empty(), "没有的 /proc 文件");
        check(call<void*>("setmntent", "/proc/mounts", "r") == nullptr, "没有挂载表");

        bionic::StatVfs system{};
        check(call("statvfs", "/", &system) == 0 && system.blocks > 0 && system.maximumName == 255, "statvfs");
    }

    void testSystem() {
        const auto  map      = android<void*(void*, std::size_t, int, int, int, long)>("mmap");
        void* const reserved = map(nullptr, 1 << 20, 0, 0x4022, -1, 0); // V8 先占地址
        check(reserved != reinterpret_cast<void*>(-1), "mmap 保留地址");
        check(call("mprotect", reserved, 1UL << 16, 3) == 0, "提交一段");
        std::memset(reserved, 1, 1 << 16);
        check(call("madvise", reserved, 1UL << 16, 8) == 0, "MADV_FREE");
        check(call("madvise", reserved, 1UL << 16, 14) == -1 && *errnoAddress() == 22, "MADV_HUGEPAGE 没有");

        // libunwind 试探一个地址能不能读
        const auto  system = android<long(long, long, long, long, long)>("syscall");
        long        copy   = 0;
        const long  source = 42;
        const iovec local{&copy, sizeof(copy)}, good{const_cast<long*>(&source), sizeof(source)};
        const iovec bad{static_cast<char*>(reserved) + (1 << 19), sizeof(copy)};
        const auto  read = [&](const iovec& remote) {
            return system(270, getpid(), reinterpret_cast<long>(&local), 1, reinterpret_cast<long>(&remote));
        };
        check(read(good) == sizeof(copy) && copy == 42, "process_vm_readv");
        check(read(bad) == -1 && *errnoAddress() == 14, "读不了的地址：EFAULT");
        const auto probe = [&](const void* address) {
            return system(135, -1, reinterpret_cast<long>(address), 0, 8) == -1 ? *errnoAddress() : 0;
        };
        check(probe(&source) == 22 && probe(bad.iov_base) == 14, "rt_sigprocmask 试探地址");
        call("munmap", reserved, 1UL << 20);

        std::atomic<int> word = 0;
        const timespec   limit{0, 100'000'000};
        checkWait("futex", [&] {
            return system(98, reinterpret_cast<long>(&word), 128, 0, reinterpret_cast<long>(&limit)) == -1
                     ? *errnoAddress()
                     : 0;
        });
        check(
            system(98, reinterpret_cast<long>(&word), 128, 1, 0) == -1 && *errnoAddress() == 11,
            "futex 值已经变了：EAGAIN"
        );
        std::thread sleeper([&] {
            while (word == 0) system(98, reinterpret_cast<long>(&word), 128, 0, 0);
        });
        std::this_thread::sleep_for(20ms);
        word = 1;
        system(98, reinterpret_cast<long>(&word), 129, 1, 0);
        sleeper.join();
        unsigned random[2]{};
        check(system(278, reinterpret_cast<long>(random), 8, 0, 0) == 8 && (random[0] | random[1]) != 0, "getrandom");
        check(system(178, 0, 0, 0, 0) == getpid(), "gettid");
        check(system(241, 0, 0, 0, 0) == -1 && *errnoAddress() == 38, "perf_event_open：ENOSYS");

        timespec steady, uptime;
        call("clock_gettime", 1, &steady);
        ::clock_gettime(CLOCK_UPTIME_RAW, &uptime);
        check(std::llabs(steady.tv_sec - uptime.tv_sec) <= 1, "CLOCK_MONOTONIC 睡眠时不走");
        check(call("clock_gettime", 99, &steady) == -1 && *errnoAddress() == 22, "没有的时钟");
        bionic::TimeValue now{-1, -1};
        call("gettimeofday", &now, nullptr);
        check(
            std::llabs(now.seconds - ::time(nullptr)) <= 1 && now.microseconds >= 0 && now.microseconds < 1'000'000,
            "gettimeofday"
        );

        check(call<long>("sysconf", 39) == 16384, "页的大小");
        check(call<long>("sysconf", 98) * 16384 > 1L << 30, "内存的页数");
        const auto hardware = call<unsigned long>("getauxval", 16UL);
        check((hardware & 1 << 8) != 0 && (hardware & 1 << 11) == 0, "有 LSE，不许读标识寄存器");
        bionic::SystemInfo info{};
        check(
            call("sysinfo", &info) == 0 && info.unit == 1 && info.totalMemory > 1ul << 30 && info.uptime > 0,
            "sysinfo"
        );
        bionic::SystemName name{};
        call("uname", &name);
        check(std::string(name.system) == "Linux" && std::string(name.machine) == "aarch64", "uname");
        check(call<bionic::MallocInfo>("mallinfo").usedBytes > 0, "mallinfo");
        rlimit resource{};
        call("getrlimit", 2, &resource);
        check(resource.rlim_cur == ~0ull, "没有限制是全 1");
        bionic::ResourceUsage usage{};
        call("getrusage", 0, &usage);
        check(usage.user.microseconds < 1'000'000 && usage.counters[0] > 0 && usage.counters[0] < 1 << 30, "getrusage");
        char property[92] = "x";
        check(call("__system_property_get", "ro.arch", property) == 0 && property[0] == '\0', "系统属性");
        bionic::Password  password{};
        bionic::Password* user = nullptr;
        char              names[4096];
        call("getpwuid_r", getuid(), &password, names, sizeof(names), &user);
        check(user == &password && std::string(password.directory).starts_with('/'), "getpwuid_r");
        user = call<bionic::Password*>("getpwuid", getuid());
        check(user != nullptr && user->name == std::string(password.name), "getpwuid");

        float sine = 0, cosine = 0;
        call<void>("sincosf", 0.5f, &sine, &cosine);
        check(sine == std::sin(0.5f) && cosine == std::cos(0.5f), "sincosf");
        call("fesetround", 1);
        const volatile double third = 1.0 / 3;
        const volatile double up    = third + 1.0;
        call("fesetround", 2);
        const volatile double down = third + 1.0;
        call("fesetround", 0);
        check(up > down, "fesetround 向上和向下");
        const auto* const text = "abcabc";
        check(call<const void*>("memrchr", text, 'b', 6UL) == text + 4, "memrchr");
        void* const aligned = call<void*>("memalign", 4096UL, 100UL);
        check(reinterpret_cast<std::uintptr_t>(aligned) % 4096 == 0, "memalign");
        check(call<std::size_t>("malloc_usable_size", aligned) >= 100, "malloc_usable_size");
        call<void>("free", aligned);
    }

    void testSignals() {
        bionic::SignalAction action{}, previous{};
        const auto           set = android<int(int, const void*, void*)>("sigaction");
        check(set(13, nullptr, &previous) == 0 && previous.handler == reinterpret_cast<void*>(1), "SIGPIPE 本来就忽略");
        action.handler = reinterpret_cast<void*>(&failures);
        set(11, &action, nullptr);
        set(11, nullptr, &previous);
        check(previous.handler == action.handler, "登记的处理函数读得回来");
        struct sigaction real{};
        ::sigaction(SIGSEGV, nullptr, &real);
        check(reinterpret_cast<void*>(real.sa_handler) != action.handler, "但没有真的装上");
        check(set(70, &action, nullptr) == -1 && *errnoAddress() == 22, "没有这个信号");
        std::uint64_t signals = 1;
        call("sigemptyset", &signals);
        call("sigaddset", &signals, 11);
        check(signals == 1 << 10, "信号集");
    }

    void testModules() {
        const auto  open    = android<void*(const char*, int)>("dlopen");
        const auto  find    = android<void*(void*, const char*)>("dlsym");
        const auto  text    = android<const char*()>("dlerror");
        void* const library = open("/data/app/lib/arm64/libengine.so", 2);
        check(library != nullptr && text() == nullptr, "已经装载的库");
        void* const symbol = find(library, "exported");
        check(symbol != nullptr && find(nullptr, "exported") == symbol, "dlsym");
        check(
            find(library, "missing") == nullptr && std::string(text()).find("missing") != std::string::npos,
            "找不到的符号"
        );
        check(text() == nullptr, "dlerror 只报一次");
        check(open("libnone.so", 1) == nullptr && text() != nullptr, "没有的库");
        Dl_info info{};
        check(
            call("dladdr", static_cast<char*>(symbol) + 4, &info) != 0 && std::string(info.dli_sname) == "exported"
                && info.dli_saddr == symbol,
            "dladdr"
        );
        check(
            call("dladdr", static_cast<char*>(symbol) + 12, &info) != 0 && info.dli_sname == nullptr
                && info.dli_fbase != nullptr,
            "dladdr：在库里，但不在任何符号里"
        );
        check(call("dladdr", &info, &info) == 0, "不属于任何库的地址");
        int visited = 0;
        call(
            "dl_iterate_phdr",
            +[](bionic::ModuleInfo* module, std::size_t size, void* data) {
                *static_cast<int*>(data) +=
                    module->base == engine.base() && module->programHeaderCount == 1 && size == 64;
                return 0;
            },
            &visited
        );
        check(visited == 1, "dl_iterate_phdr");
    }

    void testLog() {
        records.clear();
        call("__android_log_print", 6, "GameScript", "line %d\n%s\n", 1, "two");
        check(
            records.size() == 1 && records[0].level == LogLevel::Error && records[0].tag == "GameScript"
                && records[0].text == "line 1\ntwo",
            "__android_log_print"
        );
        const std::string big(5000, 'x');
        call("__android_log_print", 4, "t", "%s", big.c_str());
        check(records.back().text == big && records.back().level == LogLevel::Info, "很长的一条");
        call("__android_log_write", 2, nullptr, "text");
        check(records.back().level == LogLevel::Trace && records.back().text == "text", "__android_log_write");
        call<void>("syslog", 2, "%s", "terminating");
        check(records.back().text == "terminating", "syslog");
    }
} // namespace

namespace runtime {
    const Options& options() { return testOptions; }

    void log(LogLevel level, std::string_view tag, std::string_view text) {
        records.push_back({level, std::string(tag), std::string(text)});
    }
    void fatal(std::string_view tag, std::string_view text) {
        std::cerr << tag << ": " << text << '\n';
        std::exit(1);
    }

    struct Loader::Impl {};
    Loader::Loader(fs::path) {}
    Loader::~Loader() = default;
    Module& Loader::load(std::string_view name) { throw std::runtime_error("找不到库 " + std::string(name)); }
    void    Loader::initialize() {}
    Module* Loader::find(std::string_view name) const {
        return name.substr(name.rfind('/') + 1) == engine.name() ? &engine : nullptr;
    }
    Module* Loader::containing(const void* address) const {
        const auto offset = reinterpret_cast<std::uintptr_t>(address) - engine.base();
        return offset < engine.image().size() ? &engine : nullptr;
    }
    std::vector<Module*> Loader::modules() const { return {&engine}; }

    Loader& loader() {
        static Loader instance{fs::path()};
        return instance;
    }
} // namespace runtime

int main() {
    const auto folder = fs::canonical(fs::temp_directory_path()) / ("bionic_test_" + std::to_string(getpid()));
    fs::create_directories(folder / "game");
    fs::create_directories(folder / "data");
    testOptions.gameDirectory = folder / "game";
    testOptions.dataDirectory = folder / "data";
    fs::current_path(folder / "data");

    for (const auto& [name, address] : symbols()) check(address != nullptr, name + " 是空的");
    testErrno();
    testPrint();
    testScan();
    testQuad();
    testWide();
    testCharacterTypes();
    check(jumpThrough(7) == 1.5 && jumpThrough(0) == 1.5, "longjmp 之后浮点寄存器还在");
    testMutex();
    testCondition();
    testOnceAndSemaphores();
    testThreads();
    testEvents();
    testAddresses();
    testSockets(2);
    testSockets(10);
    testFiles(folder);
    testSystem();
    testSignals();
    testModules();
    testLog();

    fs::current_path("/");
    fs::remove_all(folder);
    std::cout << (failures == 0 ? "全部通过" : std::to_string(failures) + " 项失败") << '\n';
    return failures == 0 ? 0 : 1;
}
