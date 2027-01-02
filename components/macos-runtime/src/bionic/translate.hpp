#pragma once

#include <cerrno>
#include <concepts>
#include <cstdio>
#include <string_view>
#include <type_traits>

#include <xlocale.h>

#include "../symbols.hpp"

// 安卓和苹果之间换算错误码和标志位，以及把系统函数包成安卓代码能用的样子。
namespace runtime::bionic {
    int        translateError(int hostError);
    inline int androidError(int hostError) { return hostError == 0 ? 0 : translateError(hostError); }
    int        hostError(int androidError);
    int*       androidErrno(); // 安卓的 __errno()：每个线程自己的一个整数

    // 参数是苹果的错误码。
    inline int fail(int error) {
        *androidErrno() = androidError(error);
        return -1;
    }

    // 系统函数失败时返回负数或空指针。
    template <class T>
    bool failed(T result) {
        if constexpr (std::is_pointer_v<T>) {
            return result == nullptr;
        } else {
            return result < 0;
        }
    }
    // 失败时换算 errno，结果原样返回。
    template <class T>
    T checked(T result) {
        if (failed(result)) {
            fail(errno);
        }
        return result;
    }

    FILE*    hostFile(FILE* file); // 见 stdio.cpp：安卓代码可能传来 __sF 里的地址
    locale_t unicode();            // 见 locale.cpp：安卓的多字节字符总是 UTF-8，苹果的“C”区域只认 ASCII

    template <class T>
    T hostArgument(T value) {
        if constexpr (std::same_as<T, FILE*>) {
            return hostFile(value);
        } else {
            return value;
        }
    }

    // 安卓的头文件说 __errno() 是常函数，编译器因此只问一次地址、之后一直用它（strtol 前后就是这样），
    // 所以错误码要在系统函数返回之后马上换算好，等下一次 __errno() 就晚了。
    template <auto Function>
    struct Adapter;
    template <class R, class... A, R (*Function)(A...)>
    struct Adapter<Function> {
        static R call(A... arguments) {
            struct Keeper {
                Keeper() { errno = 0; }
                ~Keeper() {
                    if (errno != 0) {
                        fail(errno);
                    }
                }
            } keeper;
            return Function(hostArgument(arguments)...);
        }
    };
    // 含义相同，但会设置 errno 或者收 FILE* 的系统函数。
    template <auto Function>
    void* adapted() {
        return address(Adapter<Function>::call);
    }

    // 直接返回错误码的系统函数（pthread_…）。
    template <auto Function>
    struct ErrorAdapter;
    template <class... A, int (*Function)(A...)>
    struct ErrorAdapter<Function> {
        static int call(A... arguments) { return androidError(Function(arguments...)); }
    };
    template <auto Function>
    void* errorAdapted() {
        return address(ErrorAdapter<Function>::call);
    }

    // 参数、数据和含义都相同，也不涉及 errno 的函数：直接用系统的。名字用空格隔开。
    void direct(Symbols& table, std::string_view names);

    struct Flag {
        int android;
        int host;
    };
    template <std::size_t N>
    int hostFlags(const Flag (&table)[N], int flags) {
        int result = 0;
        for (const auto& [android, host] : table) {
            result |= (flags & android) == android ? host : 0;
        }
        return result;
    }
    template <std::size_t N>
    int androidFlags(const Flag (&table)[N], int flags) {
        int result = 0;
        for (const auto& [android, host] : table) {
            result |= (flags & host) == host ? android : 0;
        }
        return result;
    }
} // namespace runtime::bionic
