#pragma once

#include <optional>
#include <set>
#include <string_view>

#include "input.hpp"

namespace runtime {
    // 用户自己的键盘和鼠标，由 window.mm 从系统的事件里取出来。窗口没有焦点时只剩抬起有用；
    // 失去焦点时松开的只是用户按着的，控制通道按着的不动。都在主线程上。
    class UserInput {
    public:
        explicit UserInput(Input& input) : mInput(input) {}

        // position 是 Mac 的键位；按住不放时系统会重复报告。
        void keyDown(int position, int mods, std::string_view typed);
        void keyUp(int position, int mods);
        // 系统只说修饰键有变化，按下还是抬起要和之前比。mods 是变化之后的。
        void modifierChanged(int position, int mods);

        // 位置是画面像素，位移是系统算过加速的点数。
        void moved(double x, double y, double dx, double dy);
        void button(int number, bool down);
        // 滚轮每动一下是一个事件；触控板给的是连续的距离，began 表示手指刚放上去。
        void scrolled(double distance, bool continuous, bool began);

        void               focusChanged(bool focused);
        [[nodiscard]] bool focused() const { return mFocused; }

    private:
        void releaseKeys();

        Input&                      mInput;
        std::set<int>               mKeys;    // 用户按着的，Windows 键码
        std::set<int>               mButtons; // 用户按着的
        double                      mScrolled = 0;
        std::optional<Input::Point> mUntold; // 移到了这里，还没有告诉引擎
        bool                        mFocused = false;
    };
} // namespace runtime
