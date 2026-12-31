#include "../log.hpp"

#include <cstdlib>
#include <string>
#include <string_view>

#include "format.hpp"
#include "topics.hpp"
#include "varargs.hpp"

namespace runtime {
    namespace {
        using bionic::formatted;

        // 安卓的级别：2 VERBOSE、3 DEBUG、4 INFO、5 WARN、6 ERROR、7 FATAL。
        void write(int priority, const char* tag, std::string_view text) {
            const auto level = priority <= 2 ? LogLevel::Trace
                             : priority == 3 ? LogLevel::Debug
                             : priority == 4 ? LogLevel::Info
                             : priority == 5 ? LogLevel::Warn
                                             : LogLevel::Error;
            while (text.ends_with('\n')) {
                text.remove_suffix(1);
            }
            log(level, tag == nullptr ? "" : tag, text);
        }

        int writeText(int priority, const char* tag, const char* text) {
            write(priority, tag, text == nullptr ? "" : text);
            return 1;
        }
        int writeTextTo(int, int priority, const char* tag, const char* text) { return writeText(priority, tag, text); }

        int print(int priority, const char* tag, const char* format, AndroidVaList arguments) {
            write(priority, tag, formatted(format, arguments));
            return 1;
        }

        [[noreturn]] void
        failAssertion(const char* condition, const char* tag, const char* format, AndroidVaList arguments) {
            log(LogLevel::Error,
                tag == nullptr ? "" : tag,
                format != nullptr ? formatted(format, arguments) : "Assertion failed: " + std::string(condition));
            std::abort();
        }
    } // namespace

    Symbols logSymbols() {
        return {
            {"__android_log_assert", address(variadicEntry<failAssertion, 3>)},
            {"__android_log_buf_write", address(writeTextTo)}, // 第一个参数是哪个缓冲区
            {"__android_log_print", address(variadicEntry<print, 3>)},
            {"__android_log_vprint", address(print)},
            {"__android_log_write", address(writeText)},
        };
    }
} // namespace runtime

namespace runtime::bionic {
    namespace {
        // syslog 只有 C++ 运行库在终止程序之前用，内容是没有接住的异常；同一句话它还会交给 android_set_abort_message。
        void ignore() {}
        void writeSystemLog(int, const char* format, AndroidVaList arguments) {
            log(LogLevel::Error, "Engine", formatted(format, arguments));
        }

        [[noreturn]] void failCheck(const char* file, int line, const char* function, const char* expression) {
            logError("Engine", "{}:{}: {}: assertion \"{}\" failed", file, line, function, expression);
            std::abort();
        }
    } // namespace

    Symbols diagnosticSymbols() {
        return {
            {"__assert2", address(failCheck)},
            {"android_set_abort_message", address(ignore)},
            {"closelog", address(ignore)},
            {"openlog", address(ignore)},
            {"syslog", address(variadicEntry<writeSystemLog, 2>)},
        };
    }
} // namespace runtime::bionic
