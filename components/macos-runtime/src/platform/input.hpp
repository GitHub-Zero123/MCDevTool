#pragma once

#include <array>
#include <atomic>
#include <chrono>
#include <functional>
#include <mutex>
#include <set>
#include <string>
#include <string_view>
#include <vector>

#include "keys.hpp"
#include "text_field.hpp"

struct GameActivityMotionEvent;

namespace runtime {
    class Window;

    // 把键盘、鼠标、触摸变成安卓的事件交给引擎。用户的输入（user_input）和控制通道的
    // （control/input_channel）都走这里。坐标是画面像素，原点在左上角。
    class Input {
    public:
        enum class TouchPhase { Start, Move, End };
        struct Point {
            double x = 0, y = 0;
        };

        // 窗口建好时自己登记，剪贴板和光标要经过它。
        void attach(Window& window) { mWindow = &window; }

        // 以下在主线程上。

        // 引擎可以执行 Python 了。在这之前问它话它会崩溃，给它的输入它也不看。
        void engineReady();
        void move(double x, double y);
        void look(double dx, double dy);    // 指针锁定时的移动
        void button(int number, bool down); // 1 左，2 右，3 中；在指针的位置
        void wheel(bool up);                // 一格
        void touch(int id, TouchPhase phase, double x, double y);
        // code 是 Windows 键码，mods 是按着的修饰键，typed 是这个键打出的字。
        void key(int code, bool down, int mods, std::string_view typed = {});
        // 输入法交出的文字，和还在拼的文字（空的表示不拼了）。没有文本框时交给 onText。
        void type(std::string_view utf8);
        void compose(std::string_view utf8);
        // 聊天等界面打开后没有文本框，要等第一个字符。递一个字符给它，不算按了哪个键。
        void offer(char character, bool down);
        // 引擎停在触摸上时让它见到鼠标，过几帧它换过来之后返回 true。鼠标正被当作手指时不用换。
        bool showMouse();

        [[nodiscard]] Point pointer() const { return mPointer; }
        [[nodiscard]] bool  pointerLocked() const { return mLocked && !mFinger; }
        [[nodiscard]] bool  touching() const { return mFinger || !mMouseKnown; }
        // 引擎知道鼠标在这里，锁定时不论在哪里。摸过之后换回鼠标时，它会漏掉第一次按下。
        [[nodiscard]] bool pointerAt(Point at) const {
            return mMouseKnown && (pointerLocked() || (at.x == mTold.x && at.y == mTold.y));
        }
        // 聊天界面开着，第一个字会叫出文本框。这时鼠标动一下，引擎就不等它了。关上时先锁定指针，过一会儿才没有。
        [[nodiscard]] bool awaitsText() const { return mChat && !mLocked && !fieldOpen(); }
        [[nodiscard]] bool listening() const { return awaitsText() || fieldOpen(); } // 现在打字有没有地方去

        std::atomic<bool> reserved{false}; // 控制通道在用指针，用户自己的先不送
        // 没有文本框，要先把它叫出来，再送进这些字（可以为空）。
        std::function<void(std::string)> onText;

        // 以下在任何线程上，大多是引擎提出的，见 Host。
        void                      lockPointer(bool locked);
        void                      openTextField(std::string_view text, int maximum, bool multiline);
        void                      closeTextField();
        void                      replaceText(std::string_view text);
        void                      select(int start, int end);
        [[nodiscard]] bool        fieldOpen() const;
        [[nodiscard]] std::string fieldText() const;
        [[nodiscard]] int         caret() const;
        [[nodiscard]] int         typedCharacter(int androidKeyCode) const;
        void                      topScreen(std::string_view name); // 循环线程：最上面是哪个界面

    private:
        struct Touch {
            int    id = 0;
            double x = 0, y = 0;
        };

        void sendMouse(int source, int action, Point point, float scroll = 0);
        void sendKey(int androidKeyCode, bool down, int mods);
        void pressFinger(bool down);
        bool edit(int code, int mods, std::string_view typed);
        void tellField(bool known = false);
        void fieldChanged();
        void switchFinger();
        void askFinger();
        void setFinger(bool finger);

        Window*                               mWindow = nullptr;
        Point                                 mPointer;
        Point                                 mTold;        // 最近一次告诉引擎的位置
        int                                   mButtons = 0; // 按着的鼠标键，AMOTION_EVENT_BUTTON_*
        std::vector<Touch>                    mTouches;
        std::set<int>                         mDown;               // 引擎知道按着的键
        bool                                  mReady      = false; // 见 engineReady
        bool                                  mFinger     = false; // 引擎把鼠标当手指用
        bool                                  mFingerDown = false;
        bool                                  mAskAgain   = false; // 过一会儿再问它是不是还这样
        bool                                  mMouseKnown = false; // 刚启动时它等的是触摸
        bool                                  mComposing  = false;
        unsigned                              mToldField  = 0; // 引擎知道的是哪一版文本框
        std::chrono::steady_clock::time_point mFingerSince;
        std::chrono::steady_clock::time_point mMouseSince; // mMouseKnown 从什么时候起
        std::atomic<bool>                     mLocked{false};
        std::atomic<bool>                     mChat{false};
        std::string                           mScreen; // 循环线程

        mutable std::mutex    mMutex; // 保护下面两个。拿着它时不许调用引擎和窗口
        TextField             mField;
        std::array<char, 320> mTyped{}; // 每个键最近一次按下时打出的字符
    };
} // namespace runtime
