#include "shutdown.hpp"

#include "../log.hpp"

namespace runtime {
    namespace {
        constexpr auto Interval   = std::chrono::milliseconds(50);
        constexpr auto GuestLimit = std::chrono::seconds(3);
    } // namespace

    void Shutdown::request() {
        if (mAsked) return;
        mAsked = Loop::Clock::now();
        log(LogLevel::Info, "Launcher", worldOpen() ? "正在保存存档并退出" : "正在退出");
        mCommands.stop();
        step();
    }

    void Shutdown::step() {
        // 存档要等引擎保存完、把文件都关上。没有开着存档时最多是在别人那里做客，不值得久等。
        const bool world = worldOpen();
        mSaving          = mSaving || world;
        const bool late  = Loop::Clock::now() - *mAsked > GuestLimit;
        if (!world && (mSaving || late || !mCommands.pythonReady())) return mFinish();
        if (mCommands.pythonReady() && !mAsking && !(mSaving && mLeaving)) leave();
        mLoop.postAt(Loop::Clock::now() + Interval, [this] { step(); });
    }

    // 引擎在一个存档里就让它离开，还在进入就等下一次再问。
    void Shutdown::leave() {
        mAsking = true;
        mCommands.evaluate("__import__('clientlevel').get_level_id()", [this](const Json& level) {
            mAsking           = false;
            const bool inside = !level.is_null() && level != -1 && level != "-1";
            // 做客的已经离开，主机知道了；不离开的话主机要过 17 秒才让他消失。
            if (!inside && !mSaving) return mFinish();
            if (!inside || mLeaving) return;
            mLeaving = true;
            mCommands.evaluate("__import__('minecraft').instance.quit_local_game()", [](const Json&) {});
        });
    }
} // namespace runtime
