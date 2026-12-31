#pragma once

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "../symbols.hpp"

namespace runtime {
    // 装进内存的一个安卓库，或者由本程序提供的一个系统库（那时没有映像，只有符号）。
    class Module {
    public:
        virtual ~Module() = default;

        [[nodiscard]] virtual const std::string&         name() const           = 0; // “libfmod.so”
        [[nodiscard]] virtual const std::string&         path() const           = 0; // 系统库没有路径，为空
        [[nodiscard]] virtual std::uintptr_t             base() const           = 0; // 系统库为 0
        [[nodiscard]] virtual std::span<const std::byte> image() const          = 0; // 从 base 开始的整个映像
        [[nodiscard]] virtual std::span<const std::byte> programHeaders() const = 0; // Elf64_Phdr 数组
        [[nodiscard]] virtual void*                      symbol(std::string_view symbol) const = 0; // 没有时为空
        // address 所在的导出符号；没有时 name 为空。dladdr 和崩溃报告用。
        struct Nearest {
            std::string_view name;
            std::uintptr_t   address = 0;
        };
        [[nodiscard]] virtual Nearest nearest(std::uintptr_t address) const = 0;
    };

    // 装载安卓的 arm64 库。启动阶段在一个线程上使用；装完之后查询可以在任何线程上进行。
    class Loader {
    public:
        // 在 libraryDirectory 里找库。
        explicit Loader(std::filesystem::path libraryDirectory);
        ~Loader();

        // 登记一个由本程序提供的系统库，名字如 “libc.so”。
        void provide(std::string name, Symbols symbols);
        // 之后装载的库里，这些符号一律解析到给出的地址，即使库自己导出了同名的函数。
        // 引擎调用自己导出的函数也经过重定位，所以这样能换掉其中一个。
        void interpose(Symbols symbols);

        // 装载一个库和它依赖的全部库：映射、重定位、改写指令（见 code_patches.hpp），设好页面权限。
        // 构造函数还没有运行。失败抛 std::runtime_error，说明是哪个库、缺哪个符号。
        Module& load(std::string_view name);
        // 按依赖顺序运行还没运行过的构造函数。
        void initialize();

        [[nodiscard]] Module*              find(std::string_view name) const; // 已装载的，名字或路径都行
        [[nodiscard]] Module*              containing(const void* address) const;
        [[nodiscard]] std::vector<Module*> modules() const; // 按装载顺序，含系统库

    private:
        struct Impl;
        std::unique_ptr<Impl> mImpl;
    };

    // main 创建的那一个。
    Loader& loader();

    // “libminecraftpe.so+0x1234 (符号+0x10)”，给日志和崩溃报告用。
    std::string describeAddress(const void* address);
    // 引擎崩溃时把信号、出错地址和调用栈写进日志，再按系统的默认方式结束。
    void installCrashReporter();
} // namespace runtime
