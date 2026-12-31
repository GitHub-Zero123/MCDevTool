#pragma once

#include <atomic>
#include <filesystem>
#include <map>
#include <string>

#include "../platform/graphics.hpp"
#include "server.hpp"

namespace runtime {
    // 控制通道的 screenshot：下一帧画完时把画面读出来，存成 screenshot-<编号>.rgba，放在 socket 的目录里。
    class Screenshots {
    public:
        Screenshots(Loop& loop, std::filesystem::path directory) : mLoop(loop), mDirectory(std::move(directory)) {}

        // 循环线程。
        Json request(const Json& params);
        // 渲染线程，画完一帧、还没有交给系统的时候。有人要画面时才读，写文件不在这里。
        void frame();

    private:
        struct Shot {
            std::string  state = "queued"; // queued、completed、failed
            std::string  code;             // 失败的原因
            int          width = 0, height = 0;
            std::int64_t time = 0;
        };

        Json                                capture(const std::string& id);
        void                                store(const Frame& frame, std::int64_t time);
        void                                forget(const std::string& id);
        [[nodiscard]] Json                  describe(const std::string& id) const;
        [[nodiscard]] std::filesystem::path file(const std::string& id) const;

        Loop&                       mLoop;
        std::filesystem::path       mDirectory;
        std::map<std::string, Shot> mShots;
        std::string                 mCurrent; // 正在等画面的那一个，没有时为空
        std::atomic<bool>           mWanted{false};
    };
} // namespace runtime
