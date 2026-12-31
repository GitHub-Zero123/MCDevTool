#pragma once

#include <string>
#include <string_view>
#include <type_traits>

#include "../loader/loader.hpp"
#include "../log.hpp"
#include "environment.hpp"

namespace runtime::java {
    inline constexpr std::string_view EngineLibrary = "libminecraftpe.so";
    inline constexpr std::string_view HttpLibrary   = "libHttpClient.Android.so";

    // 传给本地方法的参数：字符串和对象变成局部引用，其余原样。
    template <class T>
    auto toNative(Environment& env, const T& value) {
        if constexpr (std::is_convertible_v<T, std::string_view>) {
            return env.local(string(value));
        } else if constexpr (std::is_convertible_v<T, Ref>) {
            return env.local(value);
        } else if constexpr (std::is_same_v<T, bool>) {
            return static_cast<jboolean>(value);
        } else {
            return value;
        }
    }

    // 库里导出的 Java 本地方法，method 如 “com_mojang_minecraftpe_MainActivity_nativeResize”。没有时为空。
    inline void* findNative(std::string_view library, std::string_view method) {
        const auto* module = loader().find(library);
        return module != nullptr ? module->symbol("Java_" + std::string(method)) : nullptr;
    }

    template <class... A>
    void callNative(std::string_view library, std::string_view method, const Ref& self, const A&... arguments) {
        auto* function = findNative(library, method);
        if (function == nullptr) {
            logWarn("JNI", "这个版本的引擎没有 {}", method);
            return;
        }
        const LocalFrame frame;
        auto&            env = frame.environment;
        using Call           = void (*)(JNIEnv*, jobject, decltype(toNative(env, arguments))...);
        reinterpret_cast<Call>(function)(&env, env.local(self), toNative(env, arguments)...);
    }
} // namespace runtime::java
