#pragma once

#include <string>
#include <unordered_map>

namespace runtime {
    // 一个安卓系统库提供给引擎的函数和变量：名字 → 地址。
    using Symbols = std::unordered_map<std::string, void*>;

    template <class T>
    void* address(T* function) {
        return reinterpret_cast<void*>(function);
    }

    Symbols bionicSymbols();  // libc、libm、libdl、libstdc++ 合在一起            bionic/
    Symbols logSymbols();     // liblog                                          bionic/
    Symbols zlibSymbols();    // libz，没有库导入它的函数，是空的                bionic/
    Symbols androidSymbols(); // libandroid                                      android/
    Symbols eglSymbols();     // libEGL                                          platform/graphics
    Symbols glesSymbols();    // libGLESv2、libGLESv3                            platform/graphics
    Symbols audioSymbols();   // libaaudio，FMOD 用 dlopen 打开它                platform/audio
} // namespace runtime
