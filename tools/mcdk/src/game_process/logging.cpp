#include "logging.hpp"

#include <algorithm>
#include <chrono>
#include <cstddef>
#include <limits>
#include <utility>
#include <vector>

#include <mcdk/console_output.hpp>
#include <mcdk/log_buffer.hpp>
#include <mcdk/log_classifier.hpp>
#include <mcdk/plugin_host/events.hpp>

#ifndef _WIN32
#include <cerrno>
#include <poll.h>
#include <unistd.h>
#endif

namespace {
    // 发射 mcdk.log.line / mcdk.log.error。
    // 这是整套事件里频率最高的两个，直接串在日志读取线程上，所以
    [[nodiscard]] inline bool emitLogLine(
        mcdk::plugin_host::EventId id,
        std::uint32_t              channel,
        const std::string&         line
    ) {
        return MCDK_EMIT_VETOABLE(id, [&] {
            mcdk_ev_log_line payload{};
            payload.struct_size  = static_cast<std::uint32_t>(sizeof(payload));
            payload.channel      = channel;
            payload.timestamp_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                                       std::chrono::system_clock::now().time_since_epoch()
            )
                                       .count();
            payload.text.ptr = line.data();
            payload.text.len = line.size();
            return payload;
        });
    }

    constexpr std::uint32_t kLogChannelStdout = 0;
    constexpr std::uint32_t kLogChannelStderr = 1;

    template<typename ProcessLine>
    void processBufferAppend(
        std::string& lineBuffer,
        const char* buffer,
        std::size_t length,
        bool filterPython,
        ProcessLine&& processLine
    ) {
        lineBuffer.append(buffer, length);

        std::size_t consumed = 0;
        std::size_t position = 0;
        while ((position = lineBuffer.find('\n', consumed)) != std::string::npos) {
            std::size_t lineEnd = position;
            if (lineEnd != consumed && lineBuffer[lineEnd - 1] == '\r') {
                --lineEnd;
            }
            const std::string_view line(lineBuffer.data() + consumed, lineEnd - consumed);
            consumed = position + 1;
            if (filterPython && line.find("[Python] ") == std::string::npos) {
                continue;
            }
            processLine(std::string(line));
        }
        if (consumed != 0) {
            lineBuffer.erase(0, consumed);
        }
    }

#ifdef _WIN32
    void readPipeThread(
        HANDLE pipe,
        bool filterPython,
        const mcdk::detail::LineHandler& processLine,
        const std::atomic<bool>&
    ) {
        constexpr DWORD bufferSize = 4096;
        std::string lineBuffer;
        std::vector<char> buffer(bufferSize);

        while (true) {
            DWORD bytesRead = 0;
            const BOOL ok = ReadFile(pipe, buffer.data(), bufferSize, &bytesRead, nullptr);
            if (!ok) {
                const DWORD error = GetLastError();
                if (error == ERROR_BROKEN_PIPE) {
                    if (!lineBuffer.empty()) {
                        std::string lastLine = lineBuffer;
                        if (!lastLine.empty() && lastLine.back() == '\r') {
                            lastLine.pop_back();
                        }
                        if (!(filterPython && lastLine.find("[Python] ") == std::string::npos)) {
                            processLine(std::move(lastLine));
                        }
                        lineBuffer.clear();
                    }
                    break;
                }
                break;
            }

            if (bytesRead == 0) {
                if (!lineBuffer.empty()) {
                    std::string lastLine = lineBuffer;
                    if (!lastLine.empty() && lastLine.back() == '\r') {
                        lastLine.pop_back();
                    }
                    if (!(filterPython && lastLine.find("[Python] ") == std::string::npos)) {
                        processLine(std::move(lastLine));
                    }
                    lineBuffer.clear();
                }
                break;
            }

            processBufferAppend(lineBuffer, buffer.data(), bytesRead, filterPython, processLine);
        }
    }
#else
    void readPipeThread(
        int                              pipe,
        bool                             filterPython,
        const mcdk::detail::LineHandler& processLine,
        const std::atomic<bool>&         stop
    ) {
        std::string       lineBuffer;
        std::vector<char> buffer(16 * 1024);
        while (!stop.load()) {
            pollfd    waiting{pipe, POLLIN, 0};
            const int ready = ::poll(&waiting, 1, 1000); // 平时靠数据和关闭唤醒，超时只为出错时能停下
            if (ready == 0 || (ready < 0 && errno == EINTR)) {
                continue;
            }
            const auto count = ::read(pipe, buffer.data(), buffer.size());
            if (count < 0 && errno == EINTR) {
                continue;
            }
            if (count <= 0) {
                break;
            }
            processBufferAppend(lineBuffer, buffer.data(), static_cast<std::size_t>(count), filterPython, processLine);
        }
        if (!lineBuffer.empty() && !(filterPython && lineBuffer.find("[Python] ") == std::string::npos)) {
            processLine(std::move(lineBuffer));
        }
    }
#endif
}

namespace mcdk::detail {

    GameLogHandlers createGameLogHandlers(
        bool needLogBuffer,
        const std::shared_ptr<LogBuffer>& logBuffer,
        const std::shared_ptr<LogBuffer>& errorBuffer
    ) {
        GameLogHandlers handlers;
        handlers.output = [needLogBuffer, logBuffer](std::string line) {
            if (line.find(" [INFO][Engine] ") != std::string::npos) {
                // 引擎噪声，mcdk 自己都不处理，也就不发事件。
                return;
            }
            const bool muted = emitLogLine(mcdk::plugin_host::EventId::LogLine, kLogChannelStdout, line);
            const auto show  = [muted](const std::string& text, ConsoleColor color) {
                if (!muted) {
                    printColoredAtomic(text, color);
                }
            };
            switch (classifyLogLine(line)) {
            case LogLineKind::Developer:
                show(line, ConsoleColor::DarkGray);
                return;
            case LogLineKind::Success:
                show(line, ConsoleColor::Green);
                return;
            case LogLineKind::Error:
                show(line, ConsoleColor::Red);
                return;
            case LogLineKind::Warn:
                show(line, ConsoleColor::Yellow);
                return;
            case LogLineKind::Debug:
                show(line, ConsoleColor::Cyan);
                return;
            case LogLineKind::Plain:
                break;
            }
            show(line, ConsoleColor::Default);
            if (needLogBuffer) {
                logBuffer->add(std::move(line));
            }
        };

        handlers.traceback = [needLogBuffer, logBuffer, errorBuffer](std::string line) {
            constexpr std::string_view filePrefix = "File \"";
            constexpr std::string_view lineMarker = "\", line ";
            std::size_t searchFrom = 0;
            while (true) {
                const auto prefix = line.find(filePrefix, searchFrom);
                if (prefix == std::string::npos) {
                    break;
                }
                const auto pathStart = prefix + filePrefix.size();
                const auto pathEnd   = line.find(lineMarker, pathStart);
                if (pathEnd == std::string::npos) {
                    break;
                }

                const auto pathLength   = pathEnd - pathStart;
                const bool hasBackslash = line.find('\\', pathStart) < pathEnd;
                const bool hasSlash     = line.find('/', pathStart) < pathEnd;
                if (hasBackslash) {
                    std::replace(
                        line.begin() + static_cast<std::ptrdiff_t>(pathStart),
                        line.begin() + static_cast<std::ptrdiff_t>(pathEnd),
                        '\\',
                        '/'
                    );
                } else if (!hasSlash
                           && (pathLength < 3 || line.compare(pathEnd - 3, 3, ".py") != 0)) {
                    std::replace(
                        line.begin() + static_cast<std::ptrdiff_t>(pathStart),
                        line.begin() + static_cast<std::ptrdiff_t>(pathEnd),
                        '.',
                        '/'
                    );
                    line.insert(pathEnd, ".py");
                    searchFrom = pathEnd + 3 + lineMarker.size();
                    continue;
                }
                searchFrom = pathEnd + lineMarker.size();
            }

            // 在路径重写之后发射：插件看到的应该跟控制台、LogBuffer 一致。
            if (!emitLogLine(mcdk::plugin_host::EventId::LogError, kLogChannelStderr, line)) {
                printColoredAtomic(line, ConsoleColor::Red);
            }
            if (needLogBuffer) {
                logBuffer->add(line);
                errorBuffer->add(std::move(line));
            }
        };
        return handlers;
    }

    PipeReaderThreads::~PipeReaderThreads() {
        cancelAndJoin(mStdout);
        cancelAndJoin(mStderr);
    }

    void PipeReaderThreads::start(
        PipeHandle stdoutPipe,
        PipeHandle stderrPipe,
        bool filterPython,
        const LineHandler& stdoutCallback,
        const LineHandler& stderrCallback
    ) {
        mStdout = std::thread(readPipeThread, stdoutPipe, filterPython, stdoutCallback, std::cref(mStop));
        mStderr = std::thread(readPipeThread, stderrPipe, filterPython, stderrCallback, std::cref(mStop));
    }

    void PipeReaderThreads::join() {
        if (mStdout.joinable()) {
            mStdout.join();
        }
        if (mStderr.joinable()) {
            mStderr.join();
        }
    }

    void PipeReaderThreads::cancelAndJoin(std::thread& thread) noexcept {
        if (!thread.joinable()) {
            return;
        }
#ifdef _WIN32
        CancelSynchronousIo(thread.native_handle());
#else
        mStop = true;
#endif
        try {
            thread.join();
        } catch (...) {
            thread.detach();
        }
    }

    SafaiaLogReceiver::SafaiaLogReceiver(std::uint32_t processId)
        : mService(mRuntime, createOptions(processId)) {
        mService.setLogHandler([this](const MCDevLink::LogEvent& event) {
            auto& stream = mStreams[event.sessionId];
            processBufferAppend(
                stream.buffer,
                event.message.data(),
                event.message.size(),
                false,
                [this, &stream](std::string line) {
                    dispatchLine(stream, std::move(line));
                }
            );
        });
        mService.setSessionHandler([this](const MCDevLink::SessionEvent& event) {
            if (event.state == MCDevLink::SessionState::disconnected) {
                flush(event.sessionId);
            }
        });
        mService.setDiagnosticHandler([](const MCDevLink::DiagnosticEvent& event) {
            if (event.level == MCDevLink::DiagnosticLevel::info) {
                return;
            }
            const auto color = event.level == MCDevLink::DiagnosticLevel::warning
                                 ? ConsoleColor::Yellow
                                 : ConsoleColor::Red;
            printColoredAtomic(event.message, color);
        });
    }

    void SafaiaLogReceiver::setLineHandlers(LineHandler outputHandler, LineHandler tracebackHandler) {
        mOutputHandler    = std::move(outputHandler);
        mTracebackHandler = std::move(tracebackHandler);
    }

    std::error_code SafaiaLogReceiver::start() {
        return mService.start();
    }

    MCDevLink::Endpoint SafaiaLogReceiver::localEndpoint() const {
        return mService.localEndpoint();
    }

    void SafaiaLogReceiver::poll() {
        drain();
    }

    void SafaiaLogReceiver::stop() {
        mService.stop();
        drain();
        flushAll();
    }

    MCDevLink::Protocol::SafaiaOptions SafaiaLogReceiver::createOptions(std::uint32_t processId) {
        MCDevLink::Protocol::SafaiaOptions options;
        options.targetProcessId = processId;
        return options;
    }

    void SafaiaLogReceiver::drain() {
        constexpr auto maxTimeBudget = std::chrono::duration_cast<std::chrono::microseconds>(
            std::chrono::steady_clock::duration::max()
        );
        constexpr MCDevLink::PollOptions batchOptions{
            .maxEvents = std::numeric_limits<std::size_t>::max(),
            .timeBudget = maxTimeBudget,
        };
        while (true) {
            const auto result = mRuntime.poll(batchOptions);
            if (!result.eventLimitReached && !result.timeLimitReached) {
                return;
            }
        }
    }

    bool SafaiaLogReceiver::startsTraceback(std::string_view line) {
        return line.find("Traceback (most recent call last):") != std::string_view::npos;
    }

    bool SafaiaLogReceiver::isTracebackChainSeparator(std::string_view line) {
        return line == "During handling of the above exception, another exception occurred:"
            || line == "The above exception was the direct cause of the following exception:";
    }

    bool SafaiaLogReceiver::isIdentifierStart(char value) {
        return (value >= 'A' && value <= 'Z') || (value >= 'a' && value <= 'z') || value == '_';
    }

    bool SafaiaLogReceiver::isIdentifierContinuation(char value) {
        return isIdentifierStart(value) || (value >= '0' && value <= '9');
    }

    bool SafaiaLogReceiver::isQualifiedIdentifier(std::string_view value) {
        bool atSegmentStart = true;
        for (const char current : value) {
            if (atSegmentStart) {
                if (!isIdentifierStart(current)) {
                    return false;
                }
                atSegmentStart = false;
            } else if (current == '.') {
                atSegmentStart = true;
            } else if (!isIdentifierContinuation(current)) {
                return false;
            }
        }
        return !value.empty() && !atSegmentStart;
    }

    bool SafaiaLogReceiver::hasKnownExceptionSuffix(std::string_view name) {
        constexpr std::string_view suffixes[] = {
            "Error",
            "Exception",
            "Interrupt",
            "Exit",
            "StopIteration",
        };
        for (const auto suffix : suffixes) {
            if (name.ends_with(suffix)) {
                return true;
            }
        }
        return false;
    }

    bool SafaiaLogReceiver::isExceptionTerminator(std::string_view line) {
        if (line.empty() || !isIdentifierStart(line.front())) {
            return false;
        }
        const auto colon = line.find(':');
        const auto name  = line.substr(0, colon);
        if (!isQualifiedIdentifier(name)) {
            return false;
        }
        const auto classSeparator = name.rfind('.');
        const auto className = name.substr(classSeparator == std::string_view::npos ? 0 : classSeparator + 1);
        if (hasKnownExceptionSuffix(className)) {
            return true;
        }
        return colon != std::string_view::npos
            && !className.empty()
            && className.front() >= 'A'
            && className.front() <= 'Z';
    }

    bool SafaiaLogReceiver::isIndentedTracebackLine(std::string_view line) {
        return !line.empty() && (line.front() == ' ' || line.front() == '\t');
    }

    bool SafaiaLogReceiver::startsMidTraceback(std::string_view line) {
        while (!line.empty() && (line.front() == ' ' || line.front() == '\t')) {
            line.remove_prefix(1);
        }
        return line.starts_with("File \"");
    }

    void SafaiaLogReceiver::dispatchLine(StreamState& stream, std::string line) {
        const bool header         = startsTraceback(line);
        const bool chainSeparator = isTracebackChainSeparator(line);
        if (header) {
            stream.tracebackActive = true;
        } else if (!stream.tracebackActive && startsMidTraceback(line)) {
            stream.tracebackActive = true;
        }

        const bool terminator = stream.tracebackActive && isExceptionTerminator(line);
        const bool tracebackLine = header || terminator || chainSeparator
                                || (stream.tracebackActive && isIndentedTracebackLine(line));
        auto& handler = tracebackLine ? mTracebackHandler : mOutputHandler;
        if (handler) {
            handler(std::move(line));
        }
        if (terminator) {
            stream.tracebackActive = false;
        }
    }

    void SafaiaLogReceiver::flush(MCDevLink::SessionId sessionId) {
        const auto found = mStreams.find(sessionId);
        if (found == mStreams.end()) {
            return;
        }
        if (!found->second.buffer.empty()) {
            auto line = std::move(found->second.buffer);
            if (!line.empty() && line.back() == '\r') {
                line.pop_back();
            }
            dispatchLine(found->second, std::move(line));
        }
        mStreams.erase(found);
    }

    void SafaiaLogReceiver::flushAll() {
        while (!mStreams.empty()) {
            flush(mStreams.begin()->first);
        }
    }

} // namespace mcdk::detail
