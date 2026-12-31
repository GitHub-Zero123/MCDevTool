#pragma once

#include <sys/types.h>

#ifdef __APPLE__
typedef off_t off64_t; // 苹果的 off_t 本来就是 64 位
#endif
