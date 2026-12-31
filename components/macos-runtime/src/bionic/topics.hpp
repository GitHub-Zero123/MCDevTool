#pragma once

#include "../symbols.hpp"

// 每个主题一张“名字 → 地址”的表，bionicSymbols() 把它们合在一起。
namespace runtime::bionic {
    Symbols diagnosticSymbols(); // 断言、syslog，见 log.cpp
    Symbols dynamicSymbols();    // dlopen 一族
    Symbols eventSymbols();      // epoll、eventfd、poll、select
    Symbols fileSymbols();
    Symbols localeSymbols(); // 区域设置和宽字符
    Symbols mathSymbols();
    Symbols memorySymbols(); // 内存和字符串
    Symbols networkSymbols();
    Symbols processSymbols(); // 进程、信号、用户
    Symbols stdioSymbols();
    Symbols systemSymbols(); // 系统信息
    Symbols threadSymbols();
    Symbols timeSymbols();
} // namespace runtime::bionic
