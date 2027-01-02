#include "format.hpp"

#include <algorithm>
#include <bit>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string_view>

#include "quad.hpp"
#include "translate.hpp"

namespace runtime::bionic {
    namespace {
        enum class Kind : std::uint64_t { Int, Long, Double, Quad };

        constexpr std::uint64_t Unread = 0x7ff8'dead'beef'0001; // scanf 没有读到时还是它，读不出这样的 NaN

        // 格式串里的一个转换，如 %-*.3ls。参数的序号从 0 起，-1 表示没有。
        struct Conversion {
            const char*      begin     = nullptr;
            const char*      end       = nullptr;
            const char*      flagsEnd  = nullptr; // begin 到这里是 %、序号和标志
            int              width     = -1;      // 写成 * 时，宽度、精度取自这个参数
            int              precision = -1;
            int              value     = -1;
            std::string_view length; // hh、h、l、ll、L……
            char             type       = '\0';
            bool             suppressed = false; // scanf 的 %*d
        };

        // 依次取出转换，给它们的参数编号。
        class Parser {
        public:
            explicit Parser(const char* format) : mCursor(format) {}

            bool next(Conversion& conversion, bool scan) {
                while ((mCursor = std::strchr(mCursor, '%')) != nullptr && mCursor[1] == '%') {
                    mCursor += 2;
                }
                if (mCursor == nullptr || mCursor[1] == '\0') {
                    return false;
                }
                conversion       = {};
                conversion.begin = mCursor++;
                const int fixed  = position();
                if (scan) {
                    conversion.suppressed  = *mCursor == '*';
                    mCursor               += conversion.suppressed;
                } else {
                    mCursor += std::strspn(mCursor, "-+ #0'");
                }
                conversion.flagsEnd = mCursor;
                number(conversion.width);
                if (*mCursor == '.') {
                    ++mCursor;
                    number(conversion.precision);
                }
                const char* const length  = mCursor;
                mCursor                  += std::strspn(mCursor, "hljztqL");
                conversion.length         = {length, mCursor};
                conversion.type           = *mCursor;
                if (conversion.type == '\0') {
                    return false;
                }
                ++mCursor;
                if (scan && conversion.type == '[') { // 开头的 ] 是集合里的字符
                    mCursor += *mCursor == '^';
                    mCursor += *mCursor == ']';
                    mCursor += std::strcspn(mCursor, "]");
                    mCursor += *mCursor == ']';
                }
                conversion.end = mCursor;
                if (!conversion.suppressed && conversion.type != 'm') {
                    conversion.value = fixed > 0 ? fixed - 1 : mNext++;
                }
                return true;
            }

        private:
            // “3$” 里的 3；不是这种写法时返回 0，不前进。
            int position() {
                const auto digits = std::strspn(mCursor, "0123456789");
                if (digits == 0 || mCursor[digits] != '$') {
                    return 0;
                }
                const int value  = std::atoi(mCursor);
                mCursor         += digits + 1;
                return value;
            }

            // 宽度或精度：* 时把参数的序号写进 argument。
            void number(int& argument) {
                if (*mCursor == '*') {
                    ++mCursor;
                    const int fixed = position();
                    argument        = fixed > 0 ? fixed - 1 : mNext++;
                } else {
                    mCursor += std::strspn(mCursor, "0123456789");
                }
            }

            const char* mCursor;
            int         mNext = 0;
        };

        Kind kindOf(const Conversion& conversion) {
            if (std::strchr("aAeEfFgG", conversion.type) != nullptr) {
                return conversion.length == "L" ? Kind::Quad : Kind::Double;
            }
            if (std::strchr("spnS", conversion.type) != nullptr) {
                return Kind::Long;
            }
            return conversion.length.empty() || conversion.length.front() == 'h' || conversion.type == 'c' ? Kind::Int
                                                                                                           : Kind::Long;
        }

        std::uint64_t load(Kind kind, AndroidVaList& arguments) {
            switch (kind) {
            case Kind::Int:
                return static_cast<std::uint64_t>(arguments.next<int>());
            case Kind::Long:
                return arguments.next<std::uint64_t>();
            case Kind::Double:
                return std::bit_cast<std::uint64_t>(arguments.next<double>());
            case Kind::Quad:
                return std::bit_cast<std::uint64_t>(fromQuad(arguments.next<QuadBits>()));
            }
        }
    } // namespace

    PrintArguments::PrintArguments(const char* format, AndroidVaList arguments) : mFormat(format) {
        mSlots.reserve(8);
        const auto note = [&](int index, Kind kind) { // 先记下每个参数的种类，带序号的格式不按顺序出现
            if (index >= 0) {
                mSlots.resize(std::max(mSlots.size(), static_cast<std::size_t>(index) + 1));
                mSlots[index] = static_cast<std::uint64_t>(kind);
            }
        };
        bool       special = false;
        Parser     parser(format);
        Conversion conversion;
        while (parser.next(conversion, false)) {
            note(conversion.width, Kind::Int);
            note(conversion.precision, Kind::Int);
            note(conversion.value, kindOf(conversion));
            special = special || conversion.type == 'm' || conversion.type == 'n';
        }
        for (auto& slot : mSlots) {
            slot = load(static_cast<Kind>(slot), arguments);
        }
        if (special) {
            rewrite();
        }
    }

    // 系统的 printf 不认 %m，见到可写内存里的 %n 就终止程序。%n 换成什么也不输出的 %.0s，参数个数不变。
    void PrintArguments::rewrite() {
        const char* copied = mFormat;
        Parser      parser(mFormat);
        Conversion  conversion;
        while (parser.next(conversion, false)) {
            if (conversion.type != 'm' && conversion.type != 'n') {
                continue;
            }
            mRewritten.append(copied, conversion.begin);
            copied = conversion.end;
            if (conversion.type == 'm') {
                for (const char* text = std::strerror(hostError(*androidErrno())); *text != '\0'; ++text) {
                    mRewritten.append(*text == '%' ? 2 : 1, *text);
                }
                continue;
            }
            const std::int64_t count = ::vsnprintf_l(nullptr, 0, unicode(), mRewritten.c_str(), list());
            const auto         size  = conversion.length == "hh" ? 1
                                     : conversion.length == "h"  ? 2
                                     : conversion.length.empty() ? 4
                                                                 : 8;
            std::memcpy(reinterpret_cast<void*>(mSlots[conversion.value]), &count, size);
            mRewritten.append(conversion.begin, conversion.flagsEnd).append(".0s");
        }
        mRewritten += copied;
    }

    ScanArguments::ScanArguments(const char* format, AndroidVaList arguments) {
        // 参数全是指针，只有 long double 的要换成自己的 double
        Parser     parser(format);
        Conversion conversion;
        while (parser.next(conversion, true)) {
            if (conversion.value < 0) {
                continue;
            }
            const auto index = static_cast<std::size_t>(conversion.value);
            while (mSlots.size() <= index) {
                mSlots.push_back(arguments.next<std::uint64_t>());
            }
            if (kindOf(conversion) == Kind::Quad) {
                mQuads.emplace_back(Unread, reinterpret_cast<QuadBits*>(mSlots[index]));
                mSlots[index] = reinterpret_cast<std::uint64_t>(&mQuads.back().first);
            }
        }
    }

    ScanArguments::~ScanArguments() {
        for (const auto& [bits, target] : mQuads) {
            if (bits != Unread) {
                *target = toQuad(std::bit_cast<double>(bits));
            }
        }
    }

    std::string formatted(const char* format, AndroidVaList arguments) {
        PrintArguments print(format, arguments);
        std::string    text(1024, '\0');
        const int  size = std::max(::vsnprintf_l(text.data(), text.size(), unicode(), print.format(), print.list()), 0);
        const bool fits = static_cast<std::size_t>(size) < text.size();
        text.resize(size);
        if (!fits) {
            ::vsnprintf_l(text.data(), text.size() + 1, unicode(), print.format(), print.list());
        }
        return text;
    }
} // namespace runtime::bionic
