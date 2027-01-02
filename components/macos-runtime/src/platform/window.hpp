#pragma once

#include <array>
#include <functional>
#include <memory>
#include <optional>
#include <string>

#include "../game/host.hpp"
#include "native_window.hpp"

namespace runtime {
    class Input;

    // 窗口在哪里、什么样子。单位是点，原点在主显示器左上角。
    struct Placement {
        struct Area {
            int x = 0, y = 0, width = 0, height = 0;
        };
        Area                frame; // 位置是外框的左上角，大小是内容区，不含标题栏
        int                 titleBar   = 0;
        bool                topmost    = false;
        bool                fullscreen = false;
        std::optional<Area> display; // 所在显示器的可用区域，没有亮着的显示器时为空
    };

    // 要改的几样，没有给出的不变。
    struct WindowChange {
        std::optional<int>                x, y, width, height;
        std::optional<bool>               topmost, minimized, decorated, dockIcon;
        std::optional<std::string>        title;
        std::optional<double>             opacity;
        std::optional<std::array<int, 3>> titleBarColor;
        bool                              activate = false; // 只有它会让窗口得到焦点
    };

    // 游戏窗口。Cocoa 的实现在 window.mm，测试里用假的。
    class Window {
    public:
        virtual ~Window() = default;

        // 任何线程。
        [[nodiscard]] virtual Host::Metrics metrics() const                = 0;
        [[nodiscard]] virtual bool          focused() const                = 0;
        [[nodiscard]] virtual bool          minimized() const              = 0;
        virtual void                        setClipboard(std::string text) = 0;

        // 主线程。
        [[nodiscard]] virtual ANativeWindow* native()                           = 0;
        [[nodiscard]] virtual Placement      placement()                        = 0;
        virtual void                         change(const WindowChange& change) = 0;
        [[nodiscard]] virtual std::string    clipboard()                        = 0;
        virtual void                         updateCursor()                     = 0; // Input::pointerLocked 变了
    };

    // 主线程：建好并显示窗口。用户要关窗口或退出程序时调用 closing，窗口自己不关。
    std::unique_ptr<Window> createWindow(Input& input, std::function<void()> closing);
    // 主线程：处理窗口事件和 onMainThread 交来的任务，不返回。
    [[noreturn]] void runMainLoop();
    // 渲染线程，交换之前：layer（ANativeWindow::layer）的下一块画布准备好了没有。
    bool nextDrawableReady(void* layer);
    // 任何线程：每秒最多几帧，0 表示不限。
    [[nodiscard]] int frameLimit();
} // namespace runtime
