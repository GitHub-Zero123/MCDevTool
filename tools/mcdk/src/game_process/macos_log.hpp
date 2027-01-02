#pragma once

#ifdef __APPLE__
#include <filesystem>
#include <functional>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include <mcdk/session_log.hpp>

namespace mcdk::detail {

    // 引擎把所有东西都写到标准输出：自己的流水日志、模组的 print、脚本异常。
    // 这里挑出与模组有关的部分，整理成和 Windows 上一样的行；完整内容另存一份供排查。
    class EngineLogFilter {
    public:
        using LineHandler = std::function<void(std::string)>;

        // onlyMod 为 false 时（没有加载调试模组）引擎的提示级以上日志也一并输出。
        EngineLogFilter(LineHandler output, LineHandler traceback, bool onlyMod, const std::filesystem::path& rawLog);

        // 界面变成“已断开”时调用一次。
        void onDisconnected(std::function<void()> handler) { mOnDisconnected = std::move(handler); }

        void addOutput(std::string line);
        void addError(std::string line);
        void finish();

    private:
        void writeRaw(const std::string& line);
        void flushException();
        void flushTraceback();

        LineHandler                 mOutput;
        LineHandler                 mTraceback;
        std::function<void()>       mOnDisconnected;
        bool                        mDisconnected = false;
        bool                        mOnlyMod;
        std::mutex                  mRawMutex;
        std::optional<RotatingFile> mRaw;       // 完整的一份，没有指定路径时不存
        std::vector<std::string>    mException; // 引擎打印的脚本异常，来自标准输出
        bool                        mCollecting = false;
        std::vector<std::string>    mTracebackLines; // Python 自己打印的堆栈，来自标准错误
    };

    // 异常里有没有引擎自带脚本之外的代码。引擎离线启动时自己会抛几个异常，与模组无关。
    [[nodiscard]] bool exceptionInvolvesMod(const std::vector<std::string>& lines);

} // namespace mcdk::detail
#endif
