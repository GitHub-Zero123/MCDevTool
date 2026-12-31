#include "quad.hpp"

#include <bit>

namespace runtime::bionic {
    namespace {
        using Wide = unsigned __int128;

        // 两种格式都是：符号 1 位、指数、尾数；指数全 1 是无穷大或 NaN，全 0 是 0 或非规格化数。
        constexpr int           Fraction        = 52;
        constexpr int           QuadFraction    = 112;
        constexpr int           Bias            = 1023;
        constexpr int           QuadBias        = 16383;
        constexpr int           MaximumExponent = 0x7ff;
        constexpr int           QuadMaximum     = 0x7fff;
        constexpr int           Narrowing       = QuadFraction - Fraction; // 多出来的尾数位
        constexpr std::uint64_t Hidden          = 1ull << Fraction;        // 规格化数省略的最高位

        QuadBits pack(bool negative, int exponent, Wide fraction) {
            const Wide bits = Wide(negative) << 127 | Wide(exponent) << QuadFraction | fraction;
            return {static_cast<std::uint64_t>(bits), static_cast<std::uint64_t>(bits >> 64)};
        }
    } // namespace

    QuadBits toQuad(double value) {
        const auto bits     = std::bit_cast<std::uint64_t>(value);
        const bool negative = bits >> 63 != 0;
        int        exponent = static_cast<int>(bits >> Fraction) & MaximumExponent;
        auto       fraction = bits & (Hidden - 1);
        if (exponent == MaximumExponent) {
            return pack(negative, QuadMaximum, Wide(fraction) << Narrowing);
        }
        if (exponent == 0) {
            if (fraction == 0) {
                return pack(negative, 0, 0);
            }
            // 非规格化数在四倍精度里是规格化的：左移到最高位就位
            const int shift = std::countl_zero(fraction) - (63 - Fraction);
            fraction        = fraction << shift & (Hidden - 1);
            exponent        = 1 - shift;
        }
        return pack(negative, exponent - Bias + QuadBias, Wide(fraction) << Narrowing);
    }

    double fromQuad(QuadBits quad) {
        const Wide bits     = Wide(quad[1]) << 64 | quad[0];
        const auto sign     = static_cast<std::uint64_t>(bits >> 127) << 63;
        const int  biased   = static_cast<int>(bits >> QuadFraction) & QuadMaximum;
        const Wide fraction = bits & ((Wide(1) << QuadFraction) - 1);
        if (biased == QuadMaximum) {
            const auto quiet = fraction != 0 ? Hidden >> 1 : 0; // NaN 的尾数不能变成 0
            return std::bit_cast<double>(
                sign | std::uint64_t(MaximumExponent) << Fraction | quiet
                | static_cast<std::uint64_t>(fraction >> Narrowing)
            );
        }
        int exponent = biased - QuadBias + Bias;
        if (exponent >= MaximumExponent) {
            return std::bit_cast<double>(sign | std::uint64_t(MaximumExponent) << Fraction);
        }
        int shift = Narrowing;
        if (exponent <= 0) { // 在 double 里是非规格化数，或者小到只剩 0
            shift    += 1 - exponent;
            exponent  = 0;
        }
        if (biased == 0 || shift > QuadFraction + 1) {
            return std::bit_cast<double>(sign);
        }
        const Wide whole  = fraction | Wide(1) << QuadFraction;
        const Wide rest   = whole & ((Wide(1) << shift) - 1);
        const Wide half   = Wide(1) << (shift - 1);
        auto       kept   = static_cast<std::uint64_t>(whole >> shift);
        kept             += rest > half || (rest == half && (kept & 1) != 0) ? 1 : 0;
        // 规格化数的最高位加进指数里；进位时指数自然加一，变成无穷大也是对的
        return std::bit_cast<double>(
            sign | (exponent == 0 ? kept : kept - Hidden + (std::uint64_t(exponent) << Fraction))
        );
    }
} // namespace runtime::bionic
