#pragma once

#include <concepts>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <type_traits>

namespace runtime {
    // 安卓的 long double 是 128 位浮点数，和向量一样用 q 寄存器传递。这里只是那 16 个字节，换算在 bionic/quad.hpp。
    using QuadBits = std::uint64_t __attribute__((vector_size(16)));

    // 安卓（AAPCS64）的 va_list：参数先取自存下来的通用寄存器或浮点寄存器，用完之后取自栈。
    // 32 字节的结构按引用传递，所以给安卓代码调用的函数直接把它声明成普通的值参数。
    class AndroidVaList {
    public:
        // T 是整数、枚举、指针、浮点数或 QuadBits。变参里的 float 总是提升成 double，短整数提升成 int。
        template <class T>
        [[nodiscard]] T next() {
            if constexpr (std::same_as<T, float>) {
                return static_cast<float>(next<double>());
            } else if constexpr (std::same_as<T, double> || std::same_as<T, QuadBits>) {
                return load<T>(mVectorTop, mVectorOffset, 16);
            } else {
                static_assert(std::integral<T> || std::is_enum_v<T> || std::is_pointer_v<T>);
                return load<T>(mGeneralTop, mGeneralOffset, 8);
            }
        }

    private:
        template <class T>
        T load(const std::byte* top, int& offset, int registerSize) {
            const std::byte* source;
            if (offset < 0) {
                source  = top + offset;
                offset += registerSize;
            } else {
                constexpr std::uintptr_t size  = sizeof(T) > 8 ? 16 : 8; // 栈上的参数按自己的大小对齐
                const auto               start = (reinterpret_cast<std::uintptr_t>(mStack) + size - 1) & ~(size - 1);
                source                         = reinterpret_cast<const std::byte*>(start);
                mStack                         = source + size;
            }
            T value;
            std::memcpy(&value, source, sizeof(T));
            return value;
        }

        const std::byte* mStack;
        const std::byte* mGeneralTop;
        const std::byte* mVectorTop;
        int              mGeneralOffset; // 负数：下一个参数在 mGeneralTop 之前多少字节；0 起表示在栈上
        int              mVectorOffset;
    };
    static_assert(sizeof(AndroidVaList) == 32 && std::is_trivially_copyable_v<AndroidVaList>);

    // 给安卓代码调用的变参函数的入口。安卓的变参和普通参数一样走寄存器，苹果的编译器写不出这样的函数，
    // 所以在这里存下全部参数寄存器，做成 AndroidVaList，再调用 Function(前 Fixed 个参数..., AndroidVaList)。
    // Fixed 只数用通用寄存器传的参数。返回值原样留在 x0 或 d0 里。
    template <auto Function, int Fixed>
    [[gnu::naked]] void variadicEntry() {
        asm("stp x29, x30, [sp, #-16]!\n"
            "mov x29, sp\n"
            "sub sp, sp, #224\n" // sp：va_list 32，通用寄存器 64，浮点寄存器 128
            "stp x0, x1, [sp, #32]\n"
            "stp x2, x3, [sp, #48]\n"
            "stp x4, x5, [sp, #64]\n"
            "stp x6, x7, [sp, #80]\n"
            "stp q0, q1, [sp, #96]\n"
            "stp q2, q3, [sp, #128]\n"
            "stp q4, q5, [sp, #160]\n"
            "stp q6, q7, [sp, #192]\n"
            "add x9, x29, #16\n"
            "add x10, sp, #96\n"
            "stp x9, x10, [sp]\n"
            "mov w9, %w1\n"
            "mov w10, #-128\n"
            "str x29, [sp, #16]\n"
            "stp w9, w10, [sp, #24]\n"
            "mov x%c2, sp\n"
            "bl %0\n"
            "mov sp, x29\n"
            "ldp x29, x30, [sp], #16\n"
            "ret"
            :
            : "S"(Function), "i"((Fixed - 8) * 8), "i"(Fixed));
    }
} // namespace runtime
