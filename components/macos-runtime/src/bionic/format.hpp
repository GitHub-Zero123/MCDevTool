#pragma once

#include <cstdarg>
#include <cstdint>
#include <deque>
#include <string>
#include <utility>
#include <vector>

#include "varargs.hpp"

// 把安卓的变参交给苹果的 printf 和 scanf。苹果的 va_list 只是一个指针，指向一个个 8 字节的参数，
// 所以照格式串把参数逐个取出来排好就行，格式本身仍由系统处理。
namespace runtime::bionic {
    class PrintArguments {
    public:
        PrintArguments(const char* format, AndroidVaList arguments);

        [[nodiscard]] const char* format() const { return mRewritten.empty() ? mFormat : mRewritten.c_str(); }
        [[nodiscard]] va_list     list() { return reinterpret_cast<va_list>(mSlots.data()); }

    private:
        void rewrite();

        const char*                mFormat;
        std::string                mRewritten; // 用到系统不支持的转换（%m、%n）时才有
        std::vector<std::uint64_t> mSlots;
    };

    class ScanArguments {
    public:
        ScanArguments(const char* format, AndroidVaList arguments);
        ~ScanArguments(); // 读到的 long double 在这时写回

        [[nodiscard]] va_list list() { return reinterpret_cast<va_list>(mSlots.data()); }

    private:
        std::vector<std::uint64_t>                      mSlots;
        std::deque<std::pair<std::uint64_t, QuadBits*>> mQuads;
    };

    std::string formatted(const char* format, AndroidVaList arguments);
} // namespace runtime::bionic
