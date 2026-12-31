#pragma once

#include "../symbols.hpp"

namespace runtime {
    // 引擎自己导出、在这里却行不通的几样东西，换成我们的：交给 Loader::interpose。
    Symbols bionicInterposers();
} // namespace runtime
