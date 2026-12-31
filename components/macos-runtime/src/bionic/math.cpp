#include <cfenv>

#include "topics.hpp"
#include "translate.hpp"

// 声明在 math.h 里，但严格的标准模式下看不到
extern "C" void __sincos(double angle, double* sine, double* cosine);
extern "C" void __sincosf(float angle, float* sine, float* cosine);

namespace runtime::bionic {
    namespace {
        // 0 就近、1 向上、2 向下、3 向零；苹果的常数是同一个数在控制寄存器里的位置。
        int setRounding(int mode) {
            constexpr int Shift = 22;
            static_assert(FE_UPWARD == 1 << Shift && FE_DOWNWARD == 2 << Shift && FE_TOWARDZERO == 3 << Shift);
            return std::fesetround(mode << Shift);
        }
    } // namespace

    Symbols mathSymbols() {
        Symbols table{
            {"fesetround", address(setRounding)},
            {"sincos", address(::__sincos)},
            {"sincosf", address(::__sincosf)},
        };
        direct(
            table,
            "acos acosf acosh asin asinf asinh atan atan2 atan2f atanf atanh cbrt cbrtf ceil copysign cos cosf cosh "
            "exp exp2 exp2f expf expm1 fabs floor fmod fmodf frexp frexpf hypot hypotf ilogbf ldexp ldexpf log log10 "
            "log10f log1p log2 log2f logf modf modff nan nextafter nextafterf pow powf scalbn sin sinf sinh sqrt sqrtf "
            "tan tanf tanh trunc"
        );
        return table;
    }
} // namespace runtime::bionic
