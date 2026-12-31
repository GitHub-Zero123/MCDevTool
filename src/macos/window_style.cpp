// 窗口样式与界面重载的 macOS 实现，都由启动器代劳。
#include "mcdevtool/style.h"

#include "mcdevtool/launcher_control.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <iostream>
#include <stdexcept>
#include <string>

namespace MCDevTool::Style {
    namespace {
        using Json = nlohmann::json;
        using MacOS::ControlError;
        using MacOS::LauncherControl;

        constexpr auto AnswerTimeout = std::chrono::seconds(8);
        constexpr auto ReloadTimeout = std::chrono::seconds(15);

        void addPosition(const StyleConfig& config, const Json& window, Json& change) {
            const double scale  = window.value("scale", 1.0);
            const int    width  = window.value("width", 0);
            const int    height = window.value("height", 0) + window.value("title_bar", 0);
            const auto   area   = window.value("display", Json{}); // 可用区域，不含菜单栏和程序坞
            const bool   known  = area.is_object();
            const int    left   = known ? area.value("x", 0) : 0;
            const int    top    = known ? area.value("y", 0) : 0;

            if (config.lockCorner && known) { // 优先级高于 fixed_position
                const auto corner = *config.lockCorner;
                const bool right  = corner == WindowCorner::TopRight || corner == WindowCorner::BottomRight;
                const bool bottom = corner == WindowCorner::BottomLeft || corner == WindowCorner::BottomRight;
                change["x"]       = left + (right ? std::max(0, area.value("width", 0) - width) : 0);
                change["y"]       = top + (bottom ? std::max(0, area.value("height", 0) - height) : 0);
            } else if (config.fixedPosition) {
                const int x = static_cast<int>(std::lround(config.fixedPosition->x / scale));
                const int y = static_cast<int>(std::lround(config.fixedPosition->y / scale));
                change["x"] = x;
                change["y"] = y >= 0 && y < top ? top : y; // 标题栏不能藏到菜单栏底下
            }
        }
    } // namespace

    bool applyStyleToMinecraftWindow(int pid, const StyleConfig& config) {
        Json change{{"op", "set"}};
        if (config.alwaysOnTop) change["topmost"] = true;
        if (config.hideTitleBar) change["decorated"] = false;
        if (config.hideTaskbarIcon) change["dock_icon"] = false;
        if (config.windowOpacity) change["opacity"] = *config.windowOpacity / 255.0;
        if (const auto& color = config.titleBarColor) {
            change["title_bar_color"] = {color->red, color->green, color->blue};
        }
        const bool moves = config.fixedPosition || config.lockCorner;
        if (change.size() == 1 && !config.fixedSize && !moves) {
            return true;
        }

        auto control = LauncherControl::connect(pid);
        auto window  = control.and_then([](LauncherControl& connected) {
            return connected.call("window", {{"op", "state"}}, AnswerTimeout);
        });
        if (!window) {
            return false; // 游戏或窗口还没启动好，稍后再试
        }
        if (const auto& size = config.fixedSize) {
            // 配置里是游戏画面的物理像素，与 Windows 一致，截图正好是这个大小；启动器按点计算。
            const double scale = window->value("scale", 1.0);
            change["width"]    = std::lround(size->width / scale);
            change["height"]   = std::lround(size->height / scale);
        }
        window = control->call("window", change, AnswerTimeout);
        if (window && moves) { // 位置要按改过之后的大小来算
            change = {{"op", "set"}};
            addPosition(config, *window, change);
            window = control->call("window", change, AnswerTimeout);
        }
        if (!window && window.error().kind == ControlError::Kind::Rejected) {
            throw std::runtime_error(window.error().message); // 再试也一样
        }
        return window.has_value();
    }

    // 安卓引擎不认 Ctrl+R，由启动器直接调用引擎里同一个重载函数。
    // 返回时新定义已经就绪：在那之前打开的界面是半成品，少控件，也没有模组加的面板。
    bool triggerMinecraftUiReloadShortcut(int pid) {
        auto       control  = LauncherControl::connect(pid);
        const auto reloaded = control.and_then([](LauncherControl& connected) {
            return connected.call("reload_ui", Json::object(), ReloadTimeout);
        });
        if (!reloaded) {
            std::cerr << "[MCDK] 界面重载没有执行：" + reloaded.error().message + "\n";
        }
        return reloaded.has_value();
    }
} // namespace MCDevTool::Style
