#pragma once

#include <cstddef>
#include <cstdint>
#include <functional>
#include <span>
#include <string_view>
#include <vector>

#include "../symbols.hpp"

namespace runtime {
    // 摆进内存的一个 arm64 ELF 库：动态段、符号、重定位、函数表。只读写给它的那块内存，不调用系统接口，
    // 所以在哪台机器上都能拿真正的库来验证。节表可能被打乱，只认程序头和动态段。
    class ElfImage {
    public:
        struct Segment { // Elf64_Phdr
            enum Type : std::uint32_t { Load = 1, Dynamic = 2, Unwind = 0x6474e550, ReadOnly = 0x6474e552 };
            enum Flag : std::uint32_t { Execute = 1, Write = 2 };

            std::uint32_t type;
            std::uint32_t flags;
            std::uint64_t offset;
            std::uint64_t address;
            std::uint64_t physicalAddress;
            std::uint64_t fileSize;
            std::uint64_t memorySize;
            std::uint64_t alignment;
        };

        struct Symbol { // Elf64_Sym
            std::uint32_t name;
            std::uint8_t  info;
            std::uint8_t  other;
            std::uint16_t section; // 0 表示要别的库提供
            std::uint64_t value;
            std::uint64_t size;
        };

        // 要查的名字。一个名字要在好几个库里找，散列只算一次。
        struct Name {
            explicit Name(std::string_view name);

            std::string_view text;
            std::uint32_t    gnuHash  = 5381;
            std::uint32_t    sysvHash = 0;
        };

        // 一次装载里查符号的顺序，这次装载的库都一样，与安卓的链接器相同：先看 interposed；带 DT_SYMBOLIC 的库再看
        // 自己；然后是 libraries，根库在前，其余按依赖关系广度优先；最后是系统库。顺序不能随便：3.10 的 PlayFab
        // 带着并导出了一整份 libc++，引擎用的是它还是 libc++_shared，就由这个顺序决定。
        struct Scope {
            const Symbols&                                  interposed;
            std::vector<const ElfImage*>                    libraries;
            std::vector<const Symbols*>                     system;
            std::function<std::uintptr_t(const char* name)> missingFunction; // 谁都没有的函数用什么代替
        };

        // fileStart 是文件的开头，要包含程序头。不是 arm64 的动态库时抛异常。
        [[nodiscard]] static std::vector<Segment> readSegments(std::span<const std::byte> fileStart);
        [[nodiscard]] static std::size_t          sizeInMemory(std::span<const Segment> segments);

        // base 处已经按 segments 摆好内容，其余是零。
        ElfImage(std::byte* base, std::vector<Segment> segments);

        [[nodiscard]] std::byte*                        base() const { return mBase; }
        [[nodiscard]] std::size_t                       size() const { return mSize; }
        [[nodiscard]] std::span<const Segment>          segments() const { return mSegments; }
        [[nodiscard]] std::span<const std::string_view> needed() const { return mNeeded; }

        [[nodiscard]] const Symbol* find(const Name& name) const; // 导出的符号，没有时为空
        // address 落在哪个导出的符号里。引擎的函数大多没有导出，离得最近的那个往往毫不相干，不能拿来充数。
        [[nodiscard]] const Symbol*    containing(std::uintptr_t address) const;
        [[nodiscard]] std::string_view nameOf(const Symbol& symbol) const { return mStrings + symbol.name; }
        [[nodiscard]] std::uintptr_t   addressOf(const Symbol& symbol) const {
            return reinterpret_cast<std::uintptr_t>(mBase + symbol.value);
        }

        void                                      relocate(const Scope& scope) const;
        [[nodiscard]] std::vector<std::uintptr_t> initializers() const; // 构造函数，重定位之后才有

        // 调用别的库的函数 name 时，从哪里取它的地址；没有这样的调用时为空。
        [[nodiscard]] const std::uintptr_t* importSlot(std::string_view name) const;

        // address 所在的函数，来自展开异常用的表；表里没有时为空。
        [[nodiscard]] std::span<std::uint32_t> functionAt(std::uintptr_t address) const;
        // 可执行段里放代码的部分。引擎的这一段前面三分之一是只读数据。
        [[nodiscard]] std::span<std::uint32_t> code() const;
        // 那些只读数据里的常量，不算符号、重定位和展开异常用的表。只在它们像引擎那样排在代码前面时才有。
        [[nodiscard]] std::string_view constants() const;

    private:
        struct Relocation { // Elf64_Rela
            std::uint64_t offset;
            std::uint64_t info;
            std::int64_t  addend;
        };
        struct Function { // .eh_frame_hdr 里的一项，两个数都相对于表头，按 start 排好序
            std::int32_t start;
            std::int32_t record;
        };

        template <class T>
        [[nodiscard]] T* at(std::uint64_t address) const {
            return reinterpret_cast<T*>(mBase + address);
        }
        void                         readDynamic(const Segment& segment);
        void                         readFunctions(const Segment& segment);
        [[nodiscard]] std::size_t    countSymbols() const;
        [[nodiscard]] std::uintptr_t resolve(const Symbol& symbol, const Scope& scope) const;

        std::byte*                      mBase;
        std::vector<Segment>            mSegments;
        std::size_t                     mSize;
        std::vector<std::string_view>   mNeeded;
        std::span<const Symbol>         mSymbols;
        const char*                     mStrings  = nullptr;
        const std::uint32_t*            mGnuHash  = nullptr;
        const std::uint32_t*            mSysvHash = nullptr;
        bool                            mSymbolic = false;
        std::span<const Relocation>     mRelocations;
        std::span<const Relocation>     mCallRelocations;
        std::uint64_t                   mInitializer = 0;
        std::span<const std::uintptr_t> mInitializers;
        std::byte*                      mFunctionTable = nullptr;
        std::span<const Function>       mFunctions;
    };
} // namespace runtime
