#include "user_input.hpp"

#include <cmath>
#include <utility>

namespace runtime {
    namespace {
        constexpr int    CapsLock    = 20;
        constexpr double NotchLength = 30; // 触控板上滑过这么多点算滚轮的一格

        int modifierOf(int code) {
            switch (code & ~RightSide) {
            case 16:
                return Shift;
            case 17:
                return Ctrl;
            case 18:
                return Option;
            default:
                return 0;
            }
        }
    } // namespace

    void UserInput::keyDown(int position, int mods, std::string_view typed) {
        if (!mFocused) return;
        const auto* const key = keyForMac(position);
        if (key == nullptr) { // 小键盘的等号、欧洲键盘多出来的那个键，只能打字
            if (mInput.listening() && !typed.empty()) mInput.type(typed);
            return;
        }
        mKeys.insert(key->code);
        mInput.key(key->code, true, mods, typed);
    }

    void UserInput::keyUp(int position, int mods) {
        const auto* const key = keyForMac(position);
        if (key != nullptr && mKeys.erase(key->code) != 0) mInput.key(key->code, false, mods);
    }

    void UserInput::modifierChanged(int position, int mods) {
        // Command 按着的时候系统不报告别的键抬起，先都松开。
        if ((mods & Command) != 0) releaseKeys();
        const auto* const key = keyForMac(position);
        if (key == nullptr) return;
        if (key->code == CapsLock) { // 每次开关只报告一次
            keyDown(position, mods, {});
            keyUp(position, mods);
        } else if (!mKeys.contains(key->code) && (mods & modifierOf(key->code)) != 0) {
            keyDown(position, mods, {});
        } else {
            keyUp(position, mods);
        }
    }

    void UserInput::moved(double x, double y, double dx, double dy) {
        mUntold.reset();
        if (!mFocused || mInput.reserved) return;
        if (mInput.pointerLocked()) {
            if (dx != 0 || dy != 0) mInput.look(dx, dy);
        } else if (mInput.awaitsText()) {
            mUntold = {x, y}; // 按下鼠标时再说
        } else {
            mInput.move(x, y);
        }
    }

    void UserInput::button(int number, bool down) {
        if (down ? !mFocused || !mButtons.insert(number).second : mButtons.erase(number) == 0) return;
        if (const auto at = std::exchange(mUntold, std::nullopt)) mInput.move(at->x, at->y);
        mInput.button(number, down);
    }

    void UserInput::scrolled(double distance, bool continuous, bool began) {
        if (!mFocused || mInput.reserved || distance == 0) return;
        // 引擎每个事件算一格，不看大小。
        if (!continuous) return mInput.wheel(distance > 0);
        mScrolled = (began ? 0 : mScrolled) + distance / NotchLength;
        for (; std::abs(mScrolled) >= 1; mScrolled -= std::copysign(1, mScrolled)) mInput.wheel(mScrolled > 0);
    }

    void UserInput::focusChanged(bool focused) {
        mFocused = focused;
        if (focused) return;
        releaseKeys();
        for (const int number : std::exchange(mButtons, {})) mInput.button(number, false);
    }

    void UserInput::releaseKeys() {
        for (const int code : std::exchange(mKeys, {})) mInput.key(code, false, 0);
    }
} // namespace runtime
