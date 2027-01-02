#include "macos_log.hpp"

#include <algorithm>
#include <array>
#include <cctype>
#include <utility>

namespace mcdk::detail {
    namespace {
        constexpr std::string_view PythonPrefix = "[Python] ";
        constexpr std::string_view ExceptionEnd = ": DefaultPyErr";
        constexpr std::uintmax_t   MaxRawSize   = 64 << 20;

        struct EngineLine {
            std::string_view level;
            std::string_view tag;
            std::string_view text;
        };

        // “22:38:03 Error [GameScript] ……”
        std::optional<EngineLine> parseEngineLine(std::string_view line) {
            constexpr std::string_view shape = "dd:dd:dd ";
            if (line.size() < shape.size()) {
                return std::nullopt;
            }
            for (std::size_t index = 0; index < shape.size(); ++index) {
                const bool digit = std::isdigit(static_cast<unsigned char>(line[index])) != 0;
                if (shape[index] == 'd' ? !digit : line[index] != shape[index]) {
                    return std::nullopt;
                }
            }
            line.remove_prefix(shape.size());
            const auto open  = line.find('[');
            const auto close = line.find("] ", open);
            if (open == std::string_view::npos || close == std::string_view::npos) {
                return std::nullopt;
            }
            auto level = line.substr(0, open);
            level      = level.substr(0, level.find(' '));
            return EngineLine{level, line.substr(open + 1, close - open - 1), line.substr(close + 2)};
        }

        // 脚本路径：File "a/b.py" 或 filename = a/b.py: name = …
        std::optional<std::string_view> scriptPath(std::string_view line) {
            for (const auto& [prefix, suffix] :
                 {std::pair{std::string_view{"File \""}, std::string_view{"\""}},
                  std::pair{std::string_view{"filename = "}, std::string_view{": name"}}}) {
                const auto begin = line.find(prefix);
                if (begin == std::string_view::npos) {
                    continue;
                }
                const auto start = begin + prefix.size();
                const auto end   = line.find(suffix, start);
                if (end != std::string_view::npos) {
                    return line.substr(start, end - start);
                }
            }
            return std::nullopt;
        }

        // 引擎把启动器代 mcdk 调用的每个 Python 函数都记两行，与模组无关。
        bool isBridgeRecord(std::string_view line) {
            return line.find("] [INFO] RN Call: ") != std::string_view::npos
                || line.find("] [INFO] RN Return: ") != std::string_view::npos;
        }
    } // namespace

    bool exceptionInvolvesMod(const std::vector<std::string>& lines) {
        constexpr std::array
             engineFolders{"mod", "framework", "server", "client", "common", "gui_2d", "launcher", "patch"};
        bool anyPath = false;
        for (const auto& line : lines) {
            const auto path = scriptPath(line);
            if (!path) {
                continue;
            }
            anyPath           = true;
            const auto folder = path->substr(0, path->find_first_of("/."));
            if (std::ranges::find(engineFolders, folder) == engineFolders.end()) {
                return true;
            }
        }
        return !anyPath;
    }

    EngineLogFilter::EngineLogFilter(
        LineHandler                  output,
        LineHandler                  traceback,
        bool                         onlyMod,
        const std::filesystem::path& rawLog
    )
    : mOutput(std::move(output)),
      mTraceback(std::move(traceback)),
      mOnlyMod(onlyMod) {
        if (!rawLog.empty()) {
            std::error_code ignored;
            auto            previous  = rawLog;
            previous                 += ".1";
            std::filesystem::create_directories(rawLog.parent_path(), ignored);
            std::filesystem::rename(rawLog, previous, ignored); // 上一局的留着
            mRaw.emplace(rawLog, MaxRawSize);
        }
    }

    void EngineLogFilter::writeRaw(const std::string& line) {
        std::lock_guard lock(mRawMutex);
        if (mRaw) {
            mRaw->write(line + '\n');
        }
    }

    void EngineLogFilter::addError(std::string line) {
        writeRaw(line);
        if (!line.starts_with(PythonPrefix)) {
            if (!mOnlyMod) {
                mTraceback(std::move(line));
            }
            return;
        }
        const auto text = std::string_view(line).substr(PythonPrefix.size());
        if (text.starts_with("Traceback (most recent call last):")) {
            flushTraceback();
            mTracebackLines.push_back(std::move(line));
        } else if (!mTracebackLines.empty()) {
            // 缩进的是堆栈，第一个顶格的行是异常本身，到此为止。
            const bool last = !text.empty() && text.front() != ' ' && text.front() != '\t';
            mTracebackLines.push_back(std::move(line));
            if (last) {
                flushTraceback();
            }
        } else {
            mTraceback(std::move(line));
        }
    }

    void EngineLogFilter::flushTraceback() {
        auto lines = std::exchange(mTracebackLines, {});
        if (!lines.empty() && exceptionInvolvesMod(lines)) {
            for (auto& line : lines) {
                mTraceback(std::move(line));
            }
        }
    }

    void EngineLogFilter::addOutput(std::string line) {
        writeRaw(line);
        if (line.starts_with(PythonPrefix)) {
            flushException();
            if (!isBridgeRecord(line)) {
                mOutput(std::move(line));
            }
            return;
        }
        if (const auto engine = parseEngineLine(line)) {
            flushException();
            if (engine->tag == "GameScript") {
                mCollecting = true;
                mException.emplace_back(engine->text);
                return;
            }
            if (engine->tag == "GameRuntime") {
                const bool disconnected =
                    engine->text.find("\"top_screen\":\"disconnect_screen") != std::string_view::npos;
                if (!std::exchange(mDisconnected, disconnected) && disconnected && mOnDisconnected) {
                    mOnDisconnected();
                }
            }
            if (engine->level == "Error" && (engine->tag == "Launcher" || engine->tag == "DeveloperCompat")) {
                mTraceback(std::move(line)); // 启动器自己的错误，多半是游戏没能启动的原因
            } else if (!mOnlyMod && engine->level != "Trace" && engine->level != "Debug") {
                mOutput(std::move(line));
            }
            return;
        }
        if (!mCollecting) {
            return;
        }
        if (line.find(ExceptionEnd) == std::string::npos) {
            mException.push_back(std::move(line));
        } else {
            flushException();
        }
    }

    void EngineLogFilter::flushException() {
        mCollecting = false;
        auto lines  = std::exchange(mException, {});
        if (lines.empty() || !exceptionInvolvesMod(lines)) {
            return;
        }
        for (auto& line : lines) {
            if (!line.empty()) {
                mTraceback(std::string(PythonPrefix) + std::move(line));
            }
        }
    }

    void EngineLogFilter::finish() {
        flushException();
        flushTraceback();
    }

} // namespace mcdk::detail
