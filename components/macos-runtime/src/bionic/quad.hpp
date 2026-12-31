#pragma once

#include "varargs.hpp"

// 安卓的 long double（128 位）与苹果的（就是 double）互换。
namespace runtime::bionic {
    QuadBits toQuad(double value);
    double   fromQuad(QuadBits bits); // 舍入到最近的偶数
} // namespace runtime::bionic
