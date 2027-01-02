#include "input.hpp"

#include <algorithm>
#include <chrono>
#include <iterator>
#include <utility>

#include <android/game_activity_events.h>

#include "../game/host.hpp"
#include "../python_call.hpp"
#include "main_thread.hpp"
#include "window.hpp"

namespace runtime {
    namespace {
        constexpr int Enter       = 13;
        constexpr int F11         = 122;
        constexpr int MouseFinger = 10; // 控制通道用 0 到 9；引擎最多分得清 12 个
        // 引擎每帧看一次。
        constexpr auto SwitchDelay   = std::chrono::milliseconds(150); // 收到 Option 之后过几帧才切换
        constexpr auto ShortestTouch = std::chrono::milliseconds(100); // 两帧之内就抬起的点击它会漏掉
        constexpr auto MouseDelay    = std::chrono::milliseconds(100); // 摸过之后见到鼠标，过几帧才换过来
        constexpr auto AskInterval   = std::chrono::milliseconds(500);

        std::int64_t nanoseconds() {
            return std::chrono::steady_clock::now().time_since_epoch() / std::chrono::nanoseconds(1);
        }

        bool isAlt(int code) { return (code & ~RightSide) == 18; }

        int metaState(int mods) {
            return ((mods & Shift) != 0 ? AMETA_SHIFT_ON : 0) | ((mods & Ctrl) != 0 ? AMETA_CTRL_ON : 0)
                 | ((mods & Command) != 0 ? AMETA_META_ON : 0) | ((mods & Option) != 0 ? AMETA_ALT_ON : 0);
        }

        GameActivityMotionEvent motionEvent(int source, int action) {
            GameActivityMotionEvent event{};
            event.source     = source;
            event.action     = action;
            event.eventTime  = nanoseconds();
            event.downTime   = event.eventTime;
            event.precisionX = 1;
            event.precisionY = 1;
            return event;
        }

        void addPointer(GameActivityMotionEvent& event, int id, int tool, double x, double y) {
            auto& pointer                            = event.pointers[event.pointerCount++];
            pointer.id                               = id;
            pointer.toolType                         = tool;
            pointer.axisValues[AMOTION_EVENT_AXIS_X] = static_cast<float>(x);
            pointer.axisValues[AMOTION_EVENT_AXIS_Y] = static_cast<float>(y);
            pointer.rawX                             = static_cast<float>(x);
            pointer.rawY                             = static_cast<float>(y);
        }
    } // namespace

    void Input::engineReady() {
        mReady = true;
        // 它一开始停在触摸上，那时 3.10 里按 T 打开的聊天框不接键盘。鼠标要真的动过它才换。
        const auto metrics = mWindow->metrics();
        move(metrics.width / 2.0, metrics.height / 2.0);
    }

    bool Input::showMouse() {
        if (mFinger) return true;
        if (!mMouseKnown) look(0, 0);
        return std::chrono::steady_clock::now() - mMouseSince >= MouseDelay;
    }

    void Input::move(double x, double y) {
        mPointer = mTold = {x, y};
        if (!mFinger) {
            // 按着键移动时也用 HOVER_MOVE：引擎把没有按键的 ACTION_MOVE 当成触控板滚动。
            sendMouse(AINPUT_SOURCE_MOUSE, AMOTION_EVENT_ACTION_HOVER_MOVE, mPointer);
        } else if (mFingerDown) {
            touch(MouseFinger, TouchPhase::Move, x, y);
        }
    }

    void Input::look(double dx, double dy) {
        // 摸过之后一上来就转视角的话，引擎要过很久才换回鼠标。
        if (!mMouseKnown && (dx != 0 || dy != 0)) look(0, 0);
        sendMouse(AINPUT_SOURCE_MOUSE_RELATIVE, AMOTION_EVENT_ACTION_HOVER_MOVE, {dx, dy});
    }

    void Input::button(int number, bool down) {
        if (mFinger) {
            if (number != 1 || down == mFingerDown) return;
            // 在触控板上轻点时，按下和抬起几乎同时到。
            if (!down && std::chrono::steady_clock::now() - mFingerSince < ShortestTouch) {
                onMainThread([this] { pressFinger(false); }, ShortestTouch);
            } else {
                pressFinger(down);
            }
            return;
        }
        const int bit = 1 << (number - 1);
        mButtons      = down ? mButtons | bit : mButtons & ~bit;
        sendMouse(
            AINPUT_SOURCE_MOUSE,
            down ? AMOTION_EVENT_ACTION_BUTTON_PRESS : AMOTION_EVENT_ACTION_BUTTON_RELEASE,
            mPointer
        );
    }

    void Input::pressFinger(bool down) {
        if (down == mFingerDown) return;
        mFingerDown  = down;
        mFingerSince = std::chrono::steady_clock::now();
        touch(MouseFinger, down ? TouchPhase::Start : TouchPhase::End, mPointer.x, mPointer.y);
    }

    void Input::wheel(bool up) {
        if (!mFinger) sendMouse(AINPUT_SOURCE_MOUSE, AMOTION_EVENT_ACTION_SCROLL, mPointer, up ? 1.0F : -1.0F);
    }

    // 引擎靠前后两个事件里 buttonState 的差别得知哪个键按下或松开，所以每个事件都要带上它。
    void Input::sendMouse(int source, int action, Point point, float scroll) {
        if (!std::exchange(mMouseKnown, true)) mMouseSince = std::chrono::steady_clock::now();
        auto event        = motionEvent(source, action);
        event.buttonState = mButtons;
        addPointer(event, 0, AMOTION_EVENT_TOOL_TYPE_MOUSE, point.x, point.y);
        event.pointers[0].axisValues[AMOTION_EVENT_AXIS_VSCROLL] = scroll;
        Game::instance().motion(event);
    }

    void Input::touch(int id, TouchPhase phase, double x, double y) {
        mMouseKnown = false;
        auto found  = std::ranges::find(mTouches, id, &Touch::id);
        if (phase == TouchPhase::Start && found == mTouches.end()) {
            if (mTouches.size() == GAMEACTIVITY_MAX_NUM_POINTERS_IN_MOTION_EVENT) return; // 事件里放不下更多手指
            found = mTouches.insert(found, {id});
        }
        if (found == mTouches.end()) return;
        found->x = x;
        found->y = y;

        const bool only   = mTouches.size() == 1;
        const int  index  = static_cast<int>(found - mTouches.begin()) << AMOTION_EVENT_ACTION_POINTER_INDEX_SHIFT;
        int        action = AMOTION_EVENT_ACTION_MOVE;
        if (phase == TouchPhase::Start) {
            action = only ? AMOTION_EVENT_ACTION_DOWN : AMOTION_EVENT_ACTION_POINTER_DOWN | index;
        } else if (phase == TouchPhase::End) {
            action = only ? AMOTION_EVENT_ACTION_UP : AMOTION_EVENT_ACTION_POINTER_UP | index;
        }
        auto event = motionEvent(AINPUT_SOURCE_TOUCHSCREEN, action);
        for (const auto& touch : mTouches) {
            addPointer(event, touch.id, AMOTION_EVENT_TOOL_TYPE_FINGER, touch.x, touch.y);
            event.pointers[event.pointerCount - 1].axisValues[AMOTION_EVENT_AXIS_PRESSURE] = 1;
        }
        if (phase == TouchPhase::End) mTouches.erase(found);
        Game::instance().motion(event);
    }

    void Input::key(int code, bool down, int mods, std::string_view typed) {
        const auto* const key = keyForCode(code);
        if (key == nullptr) return;
        if (!down) {
            // 被文本框用掉的键，引擎没见过它按下，也不该见到它抬起。
            if (mDown.erase(code) != 0) sendKey(key->android, false, mods);
            return;
        }
        // 按住不放时的重复：引擎不要，也不该变成刚刚打开的文本框里的字。
        if (mDown.contains(code) || edit(code, mods, typed)) return;
        if (code == F11) return switchFinger();
        if ((mods & Command) != 0) return; // 系统的快捷键，引擎不认识 Command
        mDown.insert(code);
        {
            const std::lock_guard lock(mMutex);
            mTyped[static_cast<std::size_t>(key->android)] = typed.size() == 1 ? typed.front() : '\0';
        }
        sendKey(key->android, true, mods);
        // 引擎自己切换“鼠标当手指”，不通知任何人。
        if (isAlt(code)) onMainThread([this] { askFinger(); }, SwitchDelay);
    }

    void Input::sendKey(int androidKeyCode, bool down, int mods) {
        GameActivityKeyEvent event{};
        event.source      = AINPUT_SOURCE_KEYBOARD;
        event.action      = down ? AKEY_EVENT_ACTION_DOWN : AKEY_EVENT_ACTION_UP;
        event.eventTime   = nanoseconds();
        event.downTime    = event.eventTime;
        event.metaState   = metaState(mods);
        event.modifiers   = event.metaState;
        event.keyCode     = androidKeyCode;
        event.unicodeChar = typedCharacter(androidKeyCode);
        Game::instance().key(event, down);
    }

    void Input::offer(char character, bool down) {
        {
            const std::lock_guard lock(mMutex);
            mTyped[AKEYCODE_UNKNOWN] = character;
        }
        sendKey(AKEYCODE_UNKNOWN, down, 0);
    }

    void Input::type(std::string_view utf8) {
        mComposing = false;
        if (!fieldOpen()) {
            if (onText) onText(std::string(utf8));
            return;
        }
        {
            const std::lock_guard lock(mMutex);
            mField.insert(utf8);
        }
        tellField();
    }

    void Input::compose(std::string_view utf8) {
        const bool begins = !std::exchange(mComposing, !utf8.empty());
        if (!fieldOpen()) {
            if (begins && !utf8.empty() && onText) onText({});
            return;
        }
        {
            const std::lock_guard lock(mMutex);
            mField.compose(utf8);
        }
        tellField();
    }

    // 文本框开着时键盘归它。返回 true 表示这个键到此为止。
    bool Input::edit(int code, int mods, std::string_view typed) {
        if (!fieldOpen()) return false;
        const bool  shortcut = (mods & (Command | Ctrl)) != 0;
        const auto  pasted   = shortcut && code == 'V' ? mWindow->clipboard() : std::string{};
        std::string copied;
        bool        entered = false;
        {
            const std::lock_guard lock(mMutex);
            if (shortcut && code == 'V') {
                if (!pasted.empty()) mField.insert(pasted);
            } else if (shortcut && code == 'A') {
                mField.selectAll();
            } else if (shortcut && (code == 'C' || code == 'X')) {
                copied = mField.selection();
                if (code == 'X') mField.insert({});
            } else if (mField.key(code, mods)) {
                // 文本框自己处理了
            } else if (code == Enter) {
                entered = true;
            } else if (!typed.empty() && !shortcut) {
                mField.insert(typed);
            } else if (!isAlt(code)) {
                return false; // Option 在这里是按词移动用的，不能让引擎拿去切换触屏
            }
        }
        if (!copied.empty()) mWindow->setClipboard(copied);
        if (entered) Game::instance().returnKey();
        tellField();
        return true;
    }

    // 把文本框的现状告诉引擎，没有变化时不说。known 表示它已经知道了，记下来就行。
    void Input::tellField(bool known) {
        std::string text;
        int         start = 0;
        int         end   = 0;
        {
            const std::lock_guard lock(mMutex);
            if (!mField.isOpen() || mToldField == mField.revision()) return;
            mToldField = mField.revision();
            if (known) return;
            text  = mField.text();
            start = mField.anchor();
            end   = mField.caret();
        }
        Game::instance().setText(text, start, end);
    }

    // 引擎自己改了文本框。
    void Input::fieldChanged() {
        onMainThread([this] { tellField(!Game::instance().echoesText()); });
    }

    void Input::switchFinger() {
        if (!mReady) return;
        const auto expression = "(lambda gui: gui.simulate_touch_with_mouse(0 if gui.is_touch_with_mouse() else 1))"
                                "(__import__('gui'))";
        Game::instance().callPython(pythonExpression(expression), [](const auto&) {});
        onMainThread([this] { askFinger(); }, SwitchDelay);
    }

    // 引擎切换“鼠标当手指”时不通知任何人，脚本也能切换。
    void Input::askFinger() {
        if (!mReady) return;
        const auto answered = [this](const nlohmann::json& answer) {
            onMainThread([this, finger = answer.value("ret", nlohmann::json{})] {
                if (finger.is_boolean()) setFinger(finger.get<bool>());
                // 脚本关掉它时没有别的动静，所以开着的时候隔一会儿问一次。
                if (!mFinger || std::exchange(mAskAgain, true)) return;
                onMainThread(
                    [this] {
                        mAskAgain = false;
                        askFinger();
                    },
                    AskInterval
                );
            });
        };
        Game::instance().callPython(pythonExpression("bool(__import__('gui').is_touch_with_mouse())"), answered);
    }

    void Input::setFinger(bool finger) {
        if (finger == mFinger) return;
        // 先松开按着的，换过去以后就没有人松开它们了。
        pressFinger(false);
        if (mButtons != 0) {
            mButtons = 0;
            sendMouse(AINPUT_SOURCE_MOUSE, AMOTION_EVENT_ACTION_BUTTON_RELEASE, mPointer);
        }
        mFinger = finger;
        showMouse(); // 摸过之后，引擎见到鼠标才会锁定指针
        mWindow->updateCursor();
    }

    void Input::lockPointer(bool locked) {
        if (mLocked.exchange(locked) == locked) return;
        onMainThread([this] {
            if (pointerLocked()) {
                // 界面打开时指针从画面中间开始。那时也不必告诉引擎，见 awaitsText。
                const auto metrics = mWindow->metrics();
                mPointer           = {metrics.width / 2.0, metrics.height / 2.0};
            }
            mWindow->updateCursor();
            askFinger(); // 可能是切换引起的
        });
    }

    void Input::openTextField(std::string_view text, int maximum, bool multiline) {
        {
            const std::lock_guard lock(mMutex);
            mField.open(text, maximum, multiline);
        }
        fieldChanged();
    }

    void Input::closeTextField() {
        const std::lock_guard lock(mMutex);
        mField.close();
    }

    void Input::replaceText(std::string_view text) {
        {
            const std::lock_guard lock(mMutex);
            mField.replace(text);
        }
        fieldChanged();
    }

    void Input::select(int start, int end) {
        {
            const std::lock_guard lock(mMutex);
            mField.select(start, end);
        }
        fieldChanged();
    }

    bool Input::fieldOpen() const {
        const std::lock_guard lock(mMutex);
        return mField.isOpen();
    }

    std::string Input::fieldText() const {
        const std::lock_guard lock(mMutex);
        return mField.text();
    }

    int Input::caret() const {
        const std::lock_guard lock(mMutex);
        return mField.caret();
    }

    int Input::typedCharacter(int androidKeyCode) const {
        const std::lock_guard lock(mMutex);
        return androidKeyCode >= 0 && androidKeyCode < std::ssize(mTyped) ? mTyped[androidKeyCode] : 0;
    }

    void Input::topScreen(std::string_view name) {
        if (name == mScreen) return;
        mScreen = name;
        mChat   = name.contains("chat_screen");
        onMainThread([this] { askFinger(); }); // 界面开着时脚本切换的，指针没有变化
    }
} // namespace runtime
