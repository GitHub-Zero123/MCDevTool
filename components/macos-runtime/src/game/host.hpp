#pragma once

#include <functional>
#include <string>
#include <string_view>

#include <nlohmann/json.hpp>

struct ANativeWindow;
struct GameActivityKeyEvent;
struct GameActivityMotionEvent;

namespace runtime {
    // 窗口这一侧（platform/、control/）替引擎做的事。引擎通过 Java 方法提出，可能在任何线程上调用，
    // 实现不许等待主线程：主线程那时可能正等着引擎。
    class Host {
    public:
        virtual ~Host() = default;

        struct Metrics {
            int    width  = 0; // 画面大小，像素
            int    height = 0;
            double scale  = 1; // 每点几个像素
        };
        [[nodiscard]] virtual Metrics metrics() const = 0;

        virtual void lockPointer(bool locked) = 0; // 进入世界时锁定指针，打开界面时放开

        // 文字输入。引擎打开一个文本框，之后每次改动由 Game::setText 整段告诉引擎。
        // 长度和位置都按 Java 的 char（UTF-16 的单位）计。maximum 是最多几个字，0 表示不限。
        virtual void                      openTextField(std::string text, int maximum, bool multiline) = 0;
        virtual void                      closeTextField()                                             = 0;
        virtual void                      replaceText(std::string text) = 0; // 引擎改了内容
        virtual void                      select(int start, int end)    = 0; // 两头相同是移动光标，负数表示末尾
        [[nodiscard]] virtual std::string fieldText() const             = 0;
        [[nodiscard]] virtual int         caret() const                 = 0;
        // 没有打开文本框时，引擎用它问一个按键事件对应哪个字符；没有就返回 0。
        [[nodiscard]] virtual int typedCharacter(int androidKeyCode) = 0;

        virtual void setClipboard(std::string text) = 0;

        // 引擎发来的运行状态（MainActivity.setRuntimeMsg），一段 JSON 文本。
        virtual void runtimeMessage(std::string_view json) = 0;
        // 游戏自己要退出（Activity.finish）。
        virtual void gameFinished() = 0;
        // 引擎的主线程上，每帧一次，在两帧之间（MainActivity.tick）。引擎还在启动时就有了。
        virtual void tick() = 0;
    };

    // 游戏这一侧（jni/、android/、game/）。除了注明的，都只能在主线程上调用；
    // 主线程相当于安卓的界面线程，引擎的游戏线程由引擎自己创建。
    class Game {
    public:
        // 库已经装好、构造函数已经运行之后调用：JNI_OnLoad，创建 GameActivity，走到 onStart。
        // 引擎这时就会问 host.metrics()。启动不了时抛 std::runtime_error。
        static void  start(Host& host);
        static Game& instance();
        virtual ~Game() = default;

        virtual void windowCreated(ANativeWindow* window) = 0; // 引擎从这时开始画
        virtual void windowResized(int width, int height) = 0; // 像素

        // 输入，坐标是画面像素。
        virtual void motion(const GameActivityMotionEvent& event)      = 0;
        virtual void key(const GameActivityKeyEvent& event, bool down) = 0;
        virtual void returnKey()                                       = 0; // 单行文本框里按了回车
        // 文本框的全部内容和选中的范围。光标在 end，往回选时 start 在它后面。
        virtual void setText(std::string_view text, int start, int end) = 0;
        // 引擎自己改了文本框以后，要不要也用 setText 说一遍。
        [[nodiscard]] virtual bool echoesText() const = 0;

        // 让引擎执行一个 Python 函数，command 的格式见 PROTOCOL.md 的 submit。answer 是引擎的回答，
        // 在引擎的线程上收到；引擎拒绝时是 {"code": 非 0, "error": "..."}。
        virtual void callPython(const nlohmann::json& command, std::function<void(nlohmann::json)> answer) = 0;
    };
} // namespace runtime
