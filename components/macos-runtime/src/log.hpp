#pragma once

#include <format>
#include <string>
#include <string_view>

namespace runtime {
    enum class LogLevel { Trace, Debug, Info, Warn, Error };

    // 向标准输出写一行 “22:38:03 Error [标签] 内容”。mcdk 按这个格式解析，内容里有换行时逐行原样写。
    // 一次写完，多个线程不会互相插进对方的行里；写失败（管道另一头没了）时忽略。
    void log(LogLevel level, std::string_view tag, std::string_view text);

    template <class... Args>
    void logInfo(std::string_view tag, std::format_string<Args...> format, Args&&... args) {
        log(LogLevel::Info, tag, std::format(format, std::forward<Args>(args)...));
    }
    template <class... Args>
    void logWarn(std::string_view tag, std::format_string<Args...> format, Args&&... args) {
        log(LogLevel::Warn, tag, std::format(format, std::forward<Args>(args)...));
    }
    template <class... Args>
    void logError(std::string_view tag, std::format_string<Args...> format, Args&&... args) {
        log(LogLevel::Error, tag, std::format(format, std::forward<Args>(args)...));
    }

    // 说明原因并结束进程。只用在继续下去没有意义的地方。
    [[noreturn]] void fatal(std::string_view tag, std::string_view text);
} // namespace runtime
