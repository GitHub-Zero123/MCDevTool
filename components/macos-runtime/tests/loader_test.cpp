// 装载器，用现做的小库检查：重定位、查符号的顺序、构造函数、页的权限、代码的改写、崩溃报告。要在 Apple 芯片上运行。
// 会崩溃的几项在子进程里做，系统照常为每个子进程写一份崩溃日志。
#include <array>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <iostream>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

#include <sys/wait.h>
#include <unistd.h>

#include "../src/loader/loader.hpp"
#include "test_library.hpp"

namespace fs = std::filesystem;
using runtime::address;
using runtime::Loader;
using runtime::Module;

namespace {
    int              failures = 0;
    std::vector<int> constructed;

    void check(bool condition, const std::string& what) {
        if (!condition) {
            ++failures;
            std::cerr << "FAILED: " << what << '\n';
        }
    }

    void record(int number) { constructed.push_back(number); }
    int  replacement() { return 43; }

    std::uint32_t returning(int value) { return 0x52800000 | static_cast<std::uint32_t>(value) << 5; } // MOV W0, 值

    std::uint32_t call(std::uint64_t place, std::uint64_t target) {
        return 0x94000000 | (static_cast<std::uint32_t>((target - place) / 4) & 0x03ffffff);
    }

    void addJump(TestLibrary& library, const std::string& name, const std::string& target) {
        library.function(name, TestLibrary::jumpThrough(library.nextFunction(), library.slot(target)));
    }
    void addConstructor(TestLibrary& library, int number) {
        auto words = TestLibrary::jumpThrough(library.nextFunction() + 4, library.slot("record"));
        words.insert(words.begin(), returning(number));
        library.constructor(library.function("constructor", words));
    }

    // 用 x18 的函数。向量寄存器全都提到过的，x18 会改放到内存里。
    void addX18(TestLibrary& library, const std::string& suffix, bool useAllVectors) {
        std::vector<std::uint32_t> prefix;
        for (std::uint32_t vector = 16; useAllVectors && vector < 32; ++vector)
            prefix.push_back(0x6f00e400 | vector); // MOVI
        const auto add = [&](const std::string& name, std::vector<std::uint32_t> words) {
            words.insert(words.begin(), prefix.begin(), prefix.end());
            library.function(name + suffix, words);
        };
        // 数到参数那么大：x18 一直有用，被系统清掉一次结果就不对。
        add("count",
            {
                0xaa1f03f2, // mov  x18, xzr
                0x91000652, // add  x18, x18, #1
                0xf1000400, // subs x0, x0, #1
                0x54ffffc1, // b.ne -2
                0xaa1203e0, // mov  x0, x18
                TestLibrary::Return,
            });
        // 参数不为 0 时返回 ((参数 & ~0xffff0000) | 0x12340000) + 参数 * 8。
        add("mix",
            {
                0xd10043ff, // sub  sp, sp, #16
                0xaa0003f2, // mov  x18, x0
                0xf2a24692, // movk x18, #0x1234, lsl #16
                0x8b000e52, // add  x18, x18, x0, lsl #3
                0xa90003f2, // stp  x18, x0, [sp]
                0xa9404be1, // ldp  x1, x18, [sp]
                0xb4000092, // cbz  x18, +4
                0x10000092, // adr  x18, +4
                0xd61f0240, // br   x18
                0xd2800001, // mov  x1, #0，跳过
                0xd2800001, // mov  x1, #0，参数是 0 时到这里
                0x910043ff, // add  sp, sp, #16
                0xaa0103e0, // mov  x0, x1
                TestLibrary::Return,
            });
    }

    // a 依赖 b 和 s，b 依赖 d；e 单独装载，也依赖 b。
    void writeLibraries(const fs::path& directory) {
        TestLibrary a("liba.so", {"libb.so", "libs.so", "libc.so"});
        a.function("answer", {returning(42), TestLibrary::Return});
        addJump(a, "callAnswer", "answer");
        addJump(a, "callShared", "shared");
        addJump(a, "callMissing", "nobodyHasThis");
        auto weak   = TestLibrary::jumpThrough(a.nextFunction(), a.slot("nobodyHasThisEither", true));
        weak.back() = 0xaa1003e0; // mov x0, x16
        weak.push_back(TestLibrary::Return);
        a.function("weak", weak);
        a.function("guard", {0xd53bd048, 0xf9401500, TestLibrary::Return}); // mrs x8, tpidr_el0；ldr x0, [x8, #0x28]
        a.function("systemCall", {0xd2801588, 0xd4000001, TestLibrary::Return}); // mov x8, #172；svc #0
        addX18(a, "", false);
        addX18(a, "InMemory", true);
        // 被调用的函数会改掉所有不必保存的向量寄存器，x18 的值不能放在那里。
        std::vector<std::uint32_t> clear;
        for (std::uint32_t vector = 16; vector < 32; ++vector) clear.push_back(0x6f00e400 | vector); // MOVI
        clear.push_back(TestLibrary::Return);
        const auto clearVectors = a.function("clearVectors", clear);
        a.function(
            "keep",
            {
                0xa9bf7bfd,                               // stp x29, x30, [sp, #-16]!
                0xaa0003f2,                               // mov x18, x0
                call(a.nextFunction() + 8, clearVectors), // bl  clearVectors
                0xaa1203e0,                               // mov x0, x18
                0xa8c17bfd,                               // ldp x29, x30, [sp], #16
                TestLibrary::Return,
            }
        );
        const auto crash = a.function(
            "crash",
            {
                0xa9bf7bfd, // stp x29, x30, [sp, #-16]!
                0x910003fd, // mov x29, sp
                0xd2800208, // mov x8, #0x10
                0xf9000108, // str x8, [x8]
                0xa8c17bfd, // ldp x29, x30, [sp], #16
                TestLibrary::Return,
            }
        );
        a.function(
            "callCrash",
            {0xa9bf7bfd, 0x910003fd, call(a.nextFunction() + 8, crash), 0xa8c17bfd, TestLibrary::Return}
        );
        a.function("recurse", {0xa9b07bfd, 0x910003fd, call(8, 0)}); // stp x29, x30, [sp, #-256]!；bl 自己
        addConstructor(a, 1);
        a.write(directory);

        TestLibrary b("libb.so", {"libd.so", "libc.so"});
        b.function("shared", {returning(2), TestLibrary::Return});
        addConstructor(b, 2);
        b.write(directory);

        TestLibrary s("libs.so", {"libc.so"});
        s.symbolic = true;
        s.gnuHash  = false;
        s.function("shared", {returning(5), TestLibrary::Return});
        addJump(s, "callOwn", "shared");
        addConstructor(s, 5);
        s.write(directory);

        TestLibrary d("libd.so", {"libc.so"});
        d.gnuHash = false;
        d.function("shared", {returning(4), TestLibrary::Return});
        addJump(d, "callOwn", "shared");
        addConstructor(d, 4);
        d.write(directory);

        TestLibrary e("libe.so", {"libb.so", "libc.so"});
        e.function("shared", {returning(3), TestLibrary::Return});
        addConstructor(e, 3);
        e.write(directory);
    }

    template <class Result = int, class... Args>
    Result run(const Module& module, const char* name, Args... args) {
        auto* const function = reinterpret_cast<Result (*)(Args...)>(module.symbol(name));
        check(function != nullptr, std::string("没有函数 ") + name);
        return function != nullptr ? function(args...) : Result{};
    }

    std::uint64_t threadStorage() {
        std::uint64_t value = 0;
        __asm__("mrs %0, tpidrro_el0" : "=r"(value));
        return value;
    }

    // 没有改写过的 count。编译器自己不用 x18，所以不必声明。
    std::uint64_t countUnchanged(std::uint64_t rounds) {
        std::uint64_t result = 0;
        __asm__("mov x18, xzr\n"
                "1: add x18, x18, #1\n"
                "subs %1, %1, #1\n"
                "b.ne 1b\n"
                "mov %0, x18"
                : "=&r"(result), "+r"(rounds)
                :
                : "cc");
        return result;
    }

    void testLoading(Loader& loader) {
        Module& a = loader.load("liba.so");
        check(constructed.empty(), "load 不运行构造函数");
        loader.initialize();
        check(constructed == std::vector{4, 2, 5, 1}, "构造函数先依赖的库后自己");
        check(run(*loader.find("libd.so"), "callOwn") == 2, "几个库都有的符号，用广度优先遇到的第一个");
        check(run(*loader.find("libs.so"), "callOwn") == 5, "DT_SYMBOLIC 的库先用自己的");
        check(run(a, "callShared") == 2, "依赖的库里的符号");
        check(run(a, "answer") == 42 && run(a, "callAnswer") == 43, "替换掉库自己导出的函数");
        check(run<std::uint64_t>(a, "weak") == 0, "谁都没有的弱符号是 0");

        Module& e = loader.load("/anywhere/libe.so");
        loader.initialize();
        check(constructed == std::vector{4, 2, 5, 1, 3}, "已经装好的库不再构造");
        check(run(*loader.find("libd.so"), "callOwn") == 2, "已经装好的库不再重定位");
        check(&loader.load("libe.so") == &e && loader.find("x/liba.so") == &a, "按名字或路径找到装好的库");
        check(loader.find("libz.so") == nullptr, "没有的库");
        std::string order;
        for (const auto* module : loader.modules()) order += module->name() + ' ';
        check(order == "libc.so liba.so libb.so libs.so libd.so libe.so ", "装载顺序：" + order);

        for (const auto& [name, reason] : {std::pair{"libnone.so", "libnone.so"}, std::pair{"libbroken.so", "arm64"}}) {
            std::string message;
            try {
                loader.load(name);
            } catch (const std::runtime_error& error) {
                message = error.what();
            }
            check(message.find(reason) != std::string::npos, std::string("装载失败要说明原因：") + message);
        }

        const auto* const data = a.image().data() + TestLibrary::Data + TestLibrary::Page;
        const auto*       zero = data + TestLibrary::Page;
        check(data[0] == std::byte{0x5a} && zero[-1] == std::byte{0x5a}, "数据段的内容");
        check(
            std::all_of(zero, zero + TestLibrary::Zero, [](std::byte b) { return b == std::byte{}; }),
            "没写在文件里的是零"
        );
    }

    void testAddresses(Loader& loader, const std::string& self) {
        const auto& a      = *loader.find("liba.so");
        const auto  answer = reinterpret_cast<std::uintptr_t>(a.symbol("answer"));
        const auto  at     = [](std::uintptr_t place) { return reinterpret_cast<const void*>(place); };
        check(loader.containing(at(answer)) == &a && loader.containing(&loader) == nullptr, "地址在哪个库里");
        check(a.nearest(answer + 4).name == "answer" && a.nearest(answer + 4).address == answer, "地址在哪个函数里");
        check(a.nearest(a.base() + 8).name.empty(), "不在任何函数里");
        check(runtime::describeAddress(at(answer + 4)) == "liba.so+0x4004 (answer+0x4)", "地址的说明");
        const auto own = runtime::describeAddress(address(replacement));
        check(own.starts_with(fs::path(self).filename().string() + "+0x"), "本程序里的地址：" + own);
    }

    void testPatches(const Module& a) {
        const auto guard = *reinterpret_cast<const std::uint64_t*>(threadStorage() + 0x28);
        check(run<std::uint64_t>(a, "guard") == guard, "安卓的线程指针");
        check(run<long>(a, "systemCall") == -38, "直接的系统调用返回 ENOSYS");
        for (const char* mix : {"mix", "mixInMemory"}) {
            for (const std::uint64_t value : {0ull, 1ull, 0xfedcba9876543210ull}) {
                const auto expected = value == 0 ? 0 : ((value & ~0xffff0000ull) | 0x12340000) + value * 8;
                check(run<std::uint64_t>(a, mix, value) == expected, std::string(mix) + " 的结果");
            }
        }
        check(run<std::uint64_t>(a, "keep", 0x0123456789abcdefull) == 0x0123456789abcdef, "x18 的值跨过函数调用");
        // 线程比核心多得多，系统频繁切换。第三种没有改写过，看这台机器上的 x18 是不是真的会被清掉。
        constexpr std::uint64_t       Rounds = 100'000'000;
        std::vector<std::thread>      threads;
        std::array<std::uint64_t, 48> results{};
        for (std::size_t index = 0; index < results.size(); ++index) {
            threads.emplace_back([&, index] {
                results[index] = index % 3 == 2
                                   ? countUnchanged(Rounds)
                                   : run<std::uint64_t>(a, index % 3 == 0 ? "count" : "countInMemory", Rounds);
            });
        }
        for (auto& thread : threads) thread.join();
        int lost = 0;
        for (std::size_t index = 0; index < results.size(); ++index) {
            if (index % 3 == 2) {
                lost += results[index] == Rounds ? 0 : 1;
            } else {
                check(results[index] == Rounds, "x18 的值在线程切换后还在");
            }
        }
        std::cout << "没有改写的代码，16 个线程里有 " << lost << " 个丢了 x18\n";
    }

    struct Child {
        std::string        output;
        int                status = 0;
        [[nodiscard]] bool has(std::string_view text) const { return output.find(text) != std::string::npos; }
        [[nodiscard]] int  signal() const { return WIFSIGNALED(status) ? WTERMSIG(status) : 0; }
    };
    Child runChild(const std::string& self, const std::string& kind, const fs::path& directory) {
        const auto command = "exec '" + self + "' --child " + kind + " '" + directory.string() + "'";
        Child      child;
        std::FILE* pipe = ::popen(command.c_str(), "r");
        char       buffer[4096];
        while (const auto count = std::fread(buffer, 1, sizeof(buffer), pipe)) child.output.append(buffer, count);
        child.status = ::pclose(pipe);
        return child;
    }

    void testCrashes(const std::string& self, const fs::path& directory) {
        const auto null = runChild(self, "null", directory);
        check(
            null.signal() == SIGSEGV && null.has("Error [Launcher] 游戏崩溃：SIGSEGV 写 0x10"),
            "空指针：" + null.output
        );
        check(null.has("#0  liba.so+0x") && null.has("(crash+0xc)"), "出错的指令：" + null.output);
        check(null.has("#1  liba.so+0x") && null.has("(callCrash+0x8)"), "调用它的函数：" + null.output);

        const auto stack = runChild(self, "stack", directory);
        check(stack.signal() != 0 && stack.has("游戏崩溃：SIG") && stack.has("(recurse+0x"), "栈溢出：" + stack.output);

        const auto stopped = runChild(self, "abort", directory);
        check(stopped.signal() == SIGABRT && stopped.has("游戏崩溃：SIGABRT"), "abort：" + stopped.output);

        const auto readOnly = runChild(self, "readonly", directory);
        check(readOnly.signal() != 0 && readOnly.has("游戏崩溃：SIG"), "重定位过的数据不能再改：" + readOnly.output);

        const auto missing = runChild(self, "missing", directory);
        check(missing.has("nobodyHasThis") && WIFEXITED(missing.status), "缺少的函数：" + missing.output);
    }

    void crash(const std::string& kind, const Module& a) {
        if (kind == "null") run(a, "callCrash");
        if (kind == "stack") std::thread([&] { run(a, "recurse"); }).join();
        if (kind == "abort") std::abort();
        if (kind == "missing") run(a, "callMissing");
        if (kind == "readonly") *reinterpret_cast<volatile int*>(a.base() + TestLibrary::Data) = 1;
    }
} // namespace

int main(int argc, char** argv) {
    if (argc == 4) {
        runtime::installCrashReporter();
        Loader loader(argv[3]);
        loader.provide("libc.so", {{"record", address(record)}});
        crash(argv[2], loader.load("liba.so"));
        return 0;
    }
    const auto self      = fs::absolute(argv[0]).string();
    const auto directory = fs::temp_directory_path() / ("loader_test-" + std::to_string(::getpid()));
    fs::create_directories(directory);
    writeLibraries(directory);
    std::ofstream(directory / "libbroken.so") << std::string(8192, 'x');
    {
        Loader loader(directory);
        loader.provide("libc.so", {{"record", address(record)}});
        loader.interpose({{"answer", address(replacement)}});
        testLoading(loader);
        testAddresses(loader, self);
        testPatches(*loader.find("liba.so"));
    }
    testCrashes(self, directory);
    fs::remove_all(directory);
    if (failures == 0) std::cout << "loader_test: 全部通过\n";
    return failures == 0 ? 0 : 1;
}
