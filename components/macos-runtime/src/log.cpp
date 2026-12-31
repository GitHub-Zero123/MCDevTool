#include "log.hpp"

#include <array>
#include <cerrno>
#include <cstdlib>
#include <ctime>
#include <mutex>

#include <unistd.h>

namespace runtime {
    void log(LogLevel level, std::string_view tag, std::string_view text) {
        constexpr std::array<std::string_view, 5> names{"Trace", "Debug", "Info", "Warn", "Error"};
        while (text.ends_with('\n')) text.remove_suffix(1); // 引擎的有些日志自带换行

        const auto now = std::time(nullptr);
        std::tm    local{};
        ::localtime_r(&now, &local);
        const auto line = std::format(
            "{:02}:{:02}:{:02} {} [{}] {}\n",
            local.tm_hour,
            local.tm_min,
            local.tm_sec,
            names[static_cast<std::size_t>(level)],
            tag,
            text
        );

        // 管道只保证很短的内容不被别的线程插进来，长的要自己排队。
        static std::mutex     mutex;
        const std::lock_guard lock(mutex);
        for (std::string_view rest = line; !rest.empty();) {
            const auto count = ::write(STDOUT_FILENO, rest.data(), rest.size());
            if (count > 0) {
                rest.remove_prefix(static_cast<std::size_t>(count));
            } else if (errno != EINTR) {
                return;
            }
        }
    }

    void fatal(std::string_view tag, std::string_view text) {
        // mcdk 只把这个标签的错误给用户看。
        log(LogLevel::Error, "Launcher", std::format("{}: {}", tag, text));
        std::_Exit(1); // 引擎的全局对象析构时会卡住
    }
} // namespace runtime
