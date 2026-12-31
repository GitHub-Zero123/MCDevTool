// 控制通道、输入和结束游戏，不需要游戏和窗口：引擎、窗口、主线程都用这里的替身。
// 替身引擎按真引擎的规则理解事件，例如靠前后两个事件的 buttonState 得知哪个鼠标键变了。
#include <algorithm>
#include <atomic>
#include <chrono>
#include <csignal>
#include <cstring>
#include <filesystem>
#include <format>
#include <fstream>
#include <functional>
#include <initializer_list>
#include <iostream>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <set>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include <android/game_activity_events.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <unistd.h>

#include "../src/control/control.hpp"
#include "../src/game/engine.hpp"
#include "../src/options.hpp"
#include "../src/platform/burst_buffer.hpp"
#include "../src/platform/drawable_supply.hpp"
#include "../src/platform/main_thread.hpp"
#include "../src/platform/user_input.hpp"

namespace fs = std::filesystem;
using namespace std::chrono_literals;
using namespace runtime;
using Clock = std::chrono::steady_clock;
using Calls = std::vector<std::string>;

namespace {
    int failures = 0;
    int checks   = 0;

    void check(bool condition, const std::string& what) {
        ++checks;
        if (!condition) {
            ++failures;
            std::cerr << "FAILED: " << what << '\n';
        }
    }

    std::string joined(const Calls& calls) {
        std::string text;
        for (const auto& call : calls) text += (text.empty() ? "" : " | ") + call;
        return text.empty() ? "（没有）" : text;
    }

    // ---- 替身

    // 主线程的事件循环：任务攒着，由 turn 运行。
    std::mutex                                              taskMutex;
    std::multimap<Clock::time_point, std::function<void()>> tasks;

    void turn() {
        while (true) {
            std::function<void()> task;
            {
                const std::lock_guard lock(taskMutex);
                if (tasks.empty() || tasks.begin()->first > Clock::now()) return;
                task = std::move(tasks.begin()->second);
                tasks.erase(tasks.begin());
            }
            task();
        }
    }

    std::atomic<bool> worldIsOpen{false};

    class FakeWindow : public Window {
    public:
        Host::Metrics  metrics() const override { return {1000, 500, 2}; }
        bool           focused() const override { return hasFocus; }
        bool           minimized() const override { return isMinimized; }
        void           setClipboard(std::string text) override { board = std::move(text); }
        ANativeWindow* native() override { return nullptr; }
        Placement      placement() override { return place; }
        std::string    clipboard() override { return board; }
        void           updateCursor() override {}
        void           change(const WindowChange& wanted) override {
            last = wanted;
            if (wanted.x) place.frame.x = *wanted.x;
            if (wanted.width) place.frame.width = *wanted.width;
            if (wanted.decorated) place.titleBar = *wanted.decorated ? 28 : 0;
            if (wanted.minimized) isMinimized = *wanted.minimized;
            if (wanted.activate) hasFocus = true;
        }

        std::atomic<bool> hasFocus{false};
        std::atomic<bool> isMinimized{false};
        std::string       board;
        WindowChange      last;
        Placement         place{{40, 60, 720, 480}, 28, false, false, Placement::Area{0, 33, 1470, 849}};
    };

    std::string pointText(const float* axes) { return std::format("{:g},{:g}", axes[0], axes[1]); }

    int windowsCode(int androidKeyCode) {
        for (int code = 1; code < 512; ++code) {
            const auto* key = keyForCode(code);
            if (key != nullptr && key->android == androidKeyCode) return code;
        }
        return 0;
    }

    // 引擎：记下它理解到的事，按测试的安排作出反应。
    class FakeGame : public Game {
    public:
        void windowCreated(ANativeWindow*) override {}
        void windowResized(int, int) override {}
        void returnKey() override { calls.push_back("return"); }

        void motion(const GameActivityMotionEvent& event) override {
            const int action = event.action & AMOTION_EVENT_ACTION_MASK;
            if (event.source == AINPUT_SOURCE_TOUCHSCREEN) return touch(event, action);
            const auto& axes = event.pointers[0].axisValues;
            for (const int button : {1, 2, 3}) {
                const int bit = 1 << (button - 1);
                if (((event.buttonState ^ mButtons) & bit) == 0) continue;
                const bool on = (event.buttonState & bit) != 0;
                press("button " + std::to_string(button), on);
                calls.push_back((on ? "press " : "release ") + std::to_string(button) + " at " + pointText(axes));
            }
            mButtons = event.buttonState;
            if (action == AMOTION_EVENT_ACTION_SCROLL) {
                calls.push_back(axes[AMOTION_EVENT_AXIS_VSCROLL] > 0 ? "wheel up" : "wheel down");
            } else if (action == AMOTION_EVENT_ACTION_HOVER_MOVE) {
                calls.push_back((event.source == AINPUT_SOURCE_MOUSE ? "move " : "look ") + pointText(axes));
            } else if (action == AMOTION_EVENT_ACTION_MOVE) {
                calls.push_back("scroll by dragging"); // 引擎这样理解没有按键的 ACTION_MOVE
            }
        }

        void key(const GameActivityKeyEvent& event, bool isDown) override {
            const char typed = static_cast<char>(input->typedCharacter(event.keyCode));
            if (isDown && listening && typed != 0) offered = typed;
            if (event.keyCode == AKEYCODE_UNKNOWN) {
                if (isDown) calls.push_back(std::string("offer '") + typed + "'");
                return;
            }
            const auto name = "key " + std::to_string(windowsCode(event.keyCode));
            press(name, isDown);
            const bool shifted = (event.metaState & AMETA_SHIFT_ON) != 0;
            calls.push_back(name + (isDown ? " down" : " up") + (shifted ? " with shift" : ""));
        }

        void setText(std::string_view text, int start, int end) override {
            told = std::string(text) + "@" + (start == end ? "" : std::to_string(start) + "-") + std::to_string(end);
        }
        bool echoesText() const override { return echoes; }

        void callPython(const Json& command, std::function<void(Json)> answer) override {
            const bool evaluates  = command["module_name"] == "__builtin__" && command["func_name"] == "eval";
            const auto expression = evaluates ? command["args"][0].get<std::string>() : command.dump();
            asked.push_back(expression);
            if (hangs) return;
            // 引擎在自己的线程上回答。
            std::thread([answer = std::move(answer), value = python(expression)] { answer(value); }).detach();
        }

        // 两轮之间引擎做的事：在等第一个字符的界面收到它，过几帧打开文本框。
        void live() {
            if (offered == 0 || openAfter-- > 0) return;
            input->openTextField(std::string(1, std::exchange(offered, 0)), 0, false);
        }

        Calls take() { return std::exchange(calls, {}); }

        Input*                                  input = nullptr;
        Calls                                   calls;
        std::set<std::string>                   down;             // 引擎以为按着的
        std::string                             told;             // 告诉引擎的文字@光标，选中一段时是“文字@起点-光标”
        bool                                    echoes    = true; // 3.10 是这样，3.11 不要
        bool                                    listening = false;
        int                                     openAfter = 0; // 收到第一个字符后过几轮打开文本框
        char                                    offered   = 0;
        bool                                    hangs     = false; // 不再回答 Python 调用
        Calls                                   asked;
        std::function<Json(const std::string&)> python = [](const std::string&) { return Json{{"ret", nullptr}}; };

    private:
        void press(const std::string& what, bool isDown) {
            if (isDown) {
                down.insert(what);
            } else {
                down.erase(what);
            }
        }

        void touch(const GameActivityMotionEvent& event, int action) {
            const auto& finger = event.pointers[event.action >> AMOTION_EVENT_ACTION_POINTER_INDEX_SHIFT];
            const auto  name   = "touch " + std::to_string(finger.id);
            const bool  only   = action == AMOTION_EVENT_ACTION_DOWN || action == AMOTION_EVENT_ACTION_UP;
            const bool  starts = action == AMOTION_EVENT_ACTION_DOWN || action == AMOTION_EVENT_ACTION_POINTER_DOWN;
            if (action == AMOTION_EVENT_ACTION_MOVE) {
                std::string at;
                for (std::uint32_t index = 0; index < event.pointerCount; ++index) {
                    at += " " + std::to_string(event.pointers[index].id) + ":"
                        + pointText(event.pointers[index].axisValues);
                }
                calls.push_back("touches" + at);
                return;
            }
            check(only == (event.pointerCount == 1), "第一个和最后一个手指用单独的动作，其余的带编号");
            press(name, starts);
            calls.push_back(name + (starts ? " start " : " end ") + pointText(finger.axisValues));
        }

        int mButtons = 0;
    };

    FakeGame* game = nullptr;

    std::atomic<unsigned long long> drawnFrames{0};

    // 一局“游戏”：输入和窗口都接好，主线程由测试一轮一轮地走。
    struct Session {
        FakeGame            engine;
        FakeWindow          window;
        std::optional<Loop> running{std::in_place};
        Loop&               loop = *running;
        Input               input;
        InputChannel        channel{loop, input, window};
        WindowChannel       windows{loop, window};

        Session() {
            game         = &engine;
            engine.input = &input;
            input.attach(window);
            input.onText = [this](std::string text) { channel.type(std::move(text)); };
        }
        ~Session() { running.reset(); } // 先停下循环线程，它还可能在用别的成员

        void passes(int count, std::chrono::milliseconds pause = 1ms) {
            for (int index = 0; index < count; ++index) {
                turn();
                ++drawnFrames;
                channel.pass();
                windows.pass();
                engine.live();
                std::this_thread::sleep_for(pause);
            }
        }
    };

    // 发给控制通道的一个请求。
    struct Call {
        std::mutex        mutex;
        Json              answer;
        std::atomic<bool> done{false};
    };
    using Pending = std::shared_ptr<Call>;

    Reply receiver(const Pending& call) {
        return [call](Json answer) {
            const std::lock_guard lock(call->mutex);
            call->answer = std::move(answer);
            call->done   = true;
        };
    }

    // 在循环线程上运行并等它结束。
    void onLoop(Loop& loop, const std::function<void()>& task) {
        std::atomic<bool> done{false};
        loop.post([&] {
            task();
            done = true;
        });
        while (!done) std::this_thread::yield();
    }

    Pending ask(Session& session, const Json& params, int client = 1) {
        const auto call = std::make_shared<Call>();
        onLoop(session.loop, [&] { session.channel.request(client, params, receiver(call)); });
        return call;
    }

    Pending send(Session& session, const Json& events, Json options = Json::object(), int client = 1) {
        options["op"]     = "send";
        options["events"] = events;
        return ask(session, options, client);
    }

    const Json& finish(Session& session, const Pending& call, int limit = 5000) {
        for (int count = 0; !call->done && count < limit; ++count) session.passes(1);
        check(call->done, "请求得到了回答");
        return call->answer;
    }

    Json state(Session& session) {
        session.passes(1);
        return ask(session, {{"op", "state"}})->answer;
    }

    void expectCalls(const Calls& wanted, const std::string& what) {
        const auto calls = game->take();
        check(calls == wanted, what + "：得到 " + joined(calls));
    }

    Json list(std::initializer_list<Json> items) {
        auto all = Json::array(); // Json{one} 在不同的编译器上意思不同
        for (const auto& item : items) all.push_back(item);
        return all;
    }
    Json key(int code, bool down) { return {{"t", "key"}, {"code", code}, {"down", down}}; }
    Json wait(int ms) { return {{"t", "wait"}, {"ms", ms}}; }
    Json move(double x, double y) { return {{"t", "move"}, {"x", x}, {"y", y}}; }
    Json look(double dx, double dy) { return {{"t", "look"}, {"dx", dx}, {"dy", dy}}; }
    Json button(int number, bool down) { return {{"t", "button"}, {"button", number}, {"down", down}}; }
    Json typed(const std::string& text) { return {{"t", "text"}, {"s", text}}; }
    Json touch(int id, const char* phase, double x, double y) {
        return {{"t", "touch"}, {"id", id}, {"phase", phase}, {"x", x}, {"y", y}};
    }
    bool until(const std::function<bool()>& condition, std::chrono::milliseconds limit = 3s) {
        const auto end = Clock::now() + limit;
        while (!condition()) {
            if (Clock::now() > end) return false;
            turn();
            std::this_thread::sleep_for(1ms);
        }
        return true;
    }

    // ---- 控制通道的 input

    void order() {
        Session session;
        check(ask(session, {{"op", "state"}})->answer["code"] == "window_not_ready", "窗口没有走过一轮时还没准备好");
        check(send(session, list({key('A', true)}))->answer["code"] == "window_not_ready", "这时也不接受事件");
        session.passes(1);
        auto press      = button(1, true);
        press["x"]      = 10;
        press["y"]      = 20;
        auto       call = send(session, list({press, move(30, 40), button(1, false)}));
        const auto each = [&](const Calls& wanted, const std::string& what) {
            session.passes(1);
            expectCalls(wanted, what);
        };
        each({"move 10,20"}, "指针先到");
        check(session.input.reserved, "批次进行时用户的指针不送");
        each({"press 1 at 10,20"}, "下一轮再按");
        each({"move 30,40"}, "按着移动");
        each({"release 1 at 30,40"}, "松开");
        check(!call->done, "最后一个事件之后再等一轮才回答");
        const auto& answer = finish(session, call);
        check(
            answer["state"] == "completed" && answer["delivered"] == 3 && answer["held"]["buttons"].empty(),
            "三个都送到了"
        );
        session.passes(1);
        check(!session.input.reserved, "结束之后还给用户");

        finish(session, send(session, list({{{"t", "wheel"}, {"dx", 0}, {"dy", -2.5}}})));
        expectCalls({"wheel down", "wheel down", "wheel down"}, "滚轮每格一个事件，不足一格算一格");

        auto shortcut    = key('B', true);
        shortcut["mods"] = 1;
        finish(
            session,
            send(
                session,
                list(
                    {key(16, true),
                     key('A', true),
                     key('A', true),
                     key('A', false),
                     key(16, false),
                     shortcut,
                     key('B', false)}
                )
            )
        );
        expectCalls(
            {"key 16 down with shift",
             "key 65 down with shift",
             "key 65 up with shift",
             "key 16 up",
             "key 66 down with shift",
             "key 66 up"},
            "修饰键算进后面的键，按住时的重复引擎不要"
        );

        const auto begin = Clock::now();
        finish(session, send(session, list({key('A', true), wait(120), key('A', false)})));
        check(Clock::now() - begin >= 120ms, "中间停了 0.12 秒");
        expectCalls({"key 65 down", "key 65 up"}, "停顿不产生事件");

        const auto now = state(session);
        check(
            now["width"] == 1000 && now["height"] == 500 && now["scale"] == 2 && now["pointer"]["x"] == 30
                && now["mode"] == "mouse" && now["queued"] == 0 && now["foreground"] == false,
            "状态 " + now.dump()
        );
    }

    // 触摸之后，引擎要先看见鼠标移动才认第一次按下，指针已经在那里也一样。
    void changingOver() {
        Session session;
        session.passes(1);
        check(state(session)["mode"] == "touch", "一开始是触屏");
        finish(session, send(session, list({move(30, 40)})));
        game->take();
        const auto tapped = send(
            session,
            list(
                {touch(0, "start", 7, 8),
                 touch(0, "end", 7, 8),
                 button(1, true),
                 button(1, false),
                 button(1, true),
                 button(1, false)}
            )
        );
        session.passes(3);
        check(game->down.contains("touch 0"), "太短的触摸引擎会漏掉，按下之后至少画三帧才抬起");
        finish(session, tapped);
        expectCalls(
            {"touch 0 start 7,8",
             "touch 0 end 7,8",
             "move 30,40",
             "press 1 at 30,40",
             "release 1 at 30,40",
             "press 1 at 30,40",
             "release 1 at 30,40"},
            "触摸之后换回鼠标"
        );
        session.input.lockPointer(true);
        session.passes(1);
        game->take();
        finish(
            session,
            send(session, list({touch(0, "start", 7, 8), touch(0, "end", 7, 8), button(1, true), button(1, false)}))
        );
        expectCalls(
            {"touch 0 start 7,8", "touch 0 end 7,8", "look 0,0", "press 1 at 500,250", "release 1 at 500,250"},
            "指针锁定时换回鼠标，指针算在画面中间"
        );

        // 引擎停在触摸上时，按键打开的聊天框不接键盘。
        finish(session, send(session, list({touch(0, "start", 7, 8), touch(0, "end", 7, 8)})));
        game->take();
        finish(session, send(session, list({key('T', true), key('T', false)})));
        expectCalls({"key 84 down", "key 84 up"}, "只按键时不换");
        game->listening = true;
        const auto chat = send(session, list({key('T', true), key('T', false), typed("a")}));
        session.passes(5);
        expectCalls({"look 0,0"}, "接着要打字的，先让引擎见到鼠标，等它换过来");
        check(finish(session, chat)["state"] == "completed", "然后才按");
        check(game->calls.size() >= 2 && game->calls[0] == "key 84 down", "键在后面：" + joined(game->take()));
    }

    void waiting() {
        Session session;
        session.passes(1);
        auto call = send(session, list({look(5, -5)}));
        session.passes(20);
        check(game->calls.empty() && !call->done, "指针还没锁定时 look 等着");
        session.input.lockPointer(true);
        check(finish(session, call)["state"] == "completed", "锁定之后送出");
        expectCalls({"look 0,0", "look 5,-5"}, "引擎第一次见到鼠标时先不动，再转");

        call               = send(session, list({key('A', true), move(1, 1), key('B', true)}), {{"settle_ms", 50}});
        const auto refused = finish(session, call);
        check(
            refused["code"] == "pointer_locked" && refused["delivered"] == 1 && refused["index"] == 1,
            "锁定时不认坐标：" + refused.dump()
        );
        check(refused["released"]["keys"] == Json::array({'A'}), "说明松开了什么");
        session.passes(3);
        expectCalls({"key 65 down", "key 65 up"}, "失败的批次按下的都松开，后面的不再送");
        finish(session, send(session, list({button(1, true), button(1, false)})));
        expectCalls({"press 1 at 500,250", "release 1 at 500,250"}, "不带坐标的点击在锁定时可以用");
        session.input.lockPointer(false);
        session.passes(1);
        expectCalls({}, "放开时不替用户移动鼠标，不然聊天框就不接第一个字了");
        finish(session, send(session, list({button(1, true), button(1, false)})));
        expectCalls({"move 500,250", "press 1 at 500,250", "release 1 at 500,250"}, "要按下时才说，指针从画面中间开始");

        check(finish(session, send(session, list({move(1001, 1)})))["code"] == "out_of_frame", "画面以外");
    }

    void text() {
        Session session;
        session.passes(1);
        session.input.openTextField("", 0, false);
        finish(session, send(session, list({typed("a\nb\b")})));
        check(session.input.fieldText() == "a", "换行是回车，退格删掉一个：" + session.input.fieldText());
        expectCalls({"return"}, "文本框用掉的键引擎看不到");
        check(game->told == "a@1", "引擎得到最后的内容");

        // 等第一个字符的界面，例如聊天。
        session.input.closeTextField();
        game->listening = true;
        game->openAfter = 3;
        finish(session, send(session, list({typed("/help")})));
        check(session.input.fieldText() == "/help", "第一个字符只算一次：" + session.input.fieldText());
        expectCalls({"offer '/'"}, "用正文的第一个字符叫出文本框");
        session.input.closeTextField();
        finish(session, send(session, list({typed("你好")})));
        check(session.input.fieldText() == "你好", "不是 ASCII 的用空格叫出来，再删掉：" + session.input.fieldText());
        expectCalls({"offer ' '"}, "用空格叫出文本框");

        session.input.closeTextField();
        game->listening = false;
        auto call       = send(session, list({typed("abc")}));
        session.passes(10);
        session.input.openTextField("", 0, false);
        finish(session, call);
        check(session.input.fieldText() == "abc" && game->take().empty(), "点击已经打开了文本框时不用叫");

        session.input.closeTextField();
        const auto refused = finish(session, send(session, list({typed("abc")}), {{"settle_ms", 150}}));
        check(refused["code"] == "no_text_field", "没有文本框：" + refused.dump());
        expectCalls({"offer 'a'"}, "只试一次");

        // 按键和真键盘一样能打字。
        session.input.openTextField("", 0, false);
        auto capital    = key('B', true);
        capital["mods"] = 1;
        finish(
            session,
            send(
                session,
                list({key('A', true), key('A', false), capital, key('B', false), key(191, true), key(191, false)})
            )
        );
        check(session.input.fieldText() == "aB/", "按键打出的字：" + session.input.fieldText());
        check(game->take().empty(), "引擎看不到这些键");
    }

    void holding() {
        Session session;
        session.passes(1);
        finish(session, send(session, list({key('A', true)}), {{"hold_ms", 100}}));
        check(game->down.contains("key 65"), "批次结束后还按着");
        session.passes(20);
        check(game->down.contains("key 65"), "租期之内");
        session.passes(30, 5ms);
        check(game->down.empty(), "租期过了就松开");

        finish(session, send(session, list({key('A', true), touch(0, "start", 5, 6)}), {{"hold", "connection"}}, 1));
        finish(session, send(session, list({key('B', true)}), {{"hold", "connection"}}, 2));
        onLoop(session.loop, [&] { session.channel.disconnected(1); });
        session.passes(5);
        check(game->down == std::set<std::string>{"key 66"}, "连接断开只松开它自己的");
        auto call = send(session, list({key('C', true), wait(1000), key('D', true)}), {{"hold", "connection"}}, 2);
        session.passes(5);
        onLoop(session.loop, [&] { session.channel.disconnected(2); });
        session.passes(5);
        check(game->down.empty() && state(session)["queued"] == 0, "批次中途断开，剩下的不送");

        finish(session, send(session, list({key('A', true)})));
        call              = send(session, list({key('B', true), button(2, true), wait(5000), key('C', true)}));
        const auto queued = send(session, list({key('D', true)}));
        session.passes(5);
        const auto released = finish(session, ask(session, {{"op", "release_all"}}));
        check(
            released["released"]["keys"] == Json::array({'A', 'B'})
                && released["released"]["buttons"] == Json::array({2}) && released["cancelled"] == 2,
            "全部松开：" + released.dump()
        );
        check(until([&] { return call->done && queued->done; }), "取消的批次都有回答");
        check(call->answer["code"] == "cancelled" && call->answer["delivered"] == 2, "进行到一半的");
        check(queued->answer["code"] == "cancelled" && queued->answer["delivered"] == 0, "还没轮到的");
        check(game->down.empty(), "什么都没有按着");

        check(
            finish(session, send(session, list({touch(3, "end", 1, 1)})))["code"] == "touch_state",
            "没有按下的手指不能抬起"
        );
        finish(
            session,
            send(session, list({touch(0, "start", 1, 1), touch(1, "start", 2, 2), touch(0, "move", 3, 3)}))
        );
        game->take();
        const auto twice = finish(session, send(session, list({touch(1, "start", 1, 1)})));
        check(twice["code"] == "touch_state", "也不能按两次");
        session.passes(3);
        finish(session, ask(session, {{"op", "release_all"}}));
        expectCalls({"touch 1 end 2,2", "touch 0 end 3,3"}, "抬起时在最后的位置，后按下的先抬");
    }

    void stalled() {
        Session session;
        session.passes(1);
        auto call = send(session, list({key('A', true), key('A', false)}), {{"timeout_ms", 200}});
        check(until([&] { return call->done.load(); }), "主线程不动时也有回答"); // until 不走 pass
        check(call->answer["code"] == "window_thread_timeout" && call->answer["delivered"] == 0, "说明是窗口没有响应");
        session.passes(5);
        check(game->take().empty(), "答过之后不再送");

        call = send(session, list({key('A', true), wait(1), key('B', true)}), {{"timeout_ms", 200}});
        session.passes(1);
        check(game->down.contains("key 65"), "送了一个之后停住");
        until([&] { return call->done.load(); });
        session.passes(5);
        check(call->answer["delivered"] == 1 && game->down.empty(), "恢复之后松开按着的");
        game->take();

        const auto first  = send(session, list({wait(600)}));
        const auto second = send(session, list({key('A', true)}), {{"timeout_ms", 200}});
        check(finish(session, second)["code"] == "busy" && !first->done, "排在长批次后面没有轮到");
        check(finish(session, first)["state"] == "completed" && game->take().empty(), "长批次不受影响");
    }

    void limits() {
        Session session;
        session.passes(1);
        const auto refused = [&](const Json& params, int index = -1) {
            const auto call = ask(session, params);
            check(until([&] { return call->done.load(); }), "立刻回答");
            const auto& answer = call->answer;
            return answer["code"] == "invalid_request" && !answer["message"].get<std::string>().empty()
                && (index < 0 ? !answer.contains("index") : answer["index"] == index);
        };
        const auto events = [&](std::initializer_list<Json> items) {
            return Json{{"op", "send"}, {"events", list(items)}};
        };
        const auto with = [](Json event, const char* name, const Json& value) {
            event[name] = value;
            return event;
        };
        check(
            refused(nullptr) && refused(Json::object()) && refused({{"op", "jump"}})
                && refused({{"op", "state"}, {"x", 1}}),
            "op"
        );
        check(refused(events({})) && refused({{"op", "send"}}) && refused({{"op", "send"}, {"events", "x"}}), "events");
        check(refused(events({key('A', true), key(7, true)}), 1), "不认识的键");
        check(refused(events({key('A', true), {{"t", "key"}, {"code", 'A'}}}), 1), "缺少字段");
        check(
            refused(events({{{"t", "move"}, {"x", 1}}}), 0) && refused(events({with(move(1, 1), "x", "1")}), 0),
            "坐标不全、不是数"
        );
        check(refused(events({move(1e9, 1)}), 0) && refused(events({button(4, true)}), 0), "超出范围");
        check(
            refused(events({with(button(1, true), "x", 5)}), 0) && refused(events({with(look(1, 1), "dz", 1)}), 0),
            "多出来的字段"
        );
        check(
            refused(events({typed("")}), 0) && refused(events({typed(std::string(4097, 'a'))}), 0)
                && refused(events({typed("a\tb")}), 0),
            "文字"
        );
        check(
            refused(events({touch(0, "down", 1, 1)}), 0) && refused(events({touch(10, "start", 1, 1)}), 0)
                && refused(events({wait(10001)}), 0),
            "触摸和停顿"
        );
        auto many = Json::array();
        for (int index = 0; index < 257; ++index) many.push_back(wait(0));
        check(refused({{"op", "send"}, {"events", many}}), "最多 256 个");
        check(
            refused(events({wait(10000), wait(10000), wait(10000), wait(10000), wait(10000), wait(10000), wait(1)})),
            "停顿合计 60 秒"
        );
        check(
            refused(with(events({key('A', true)}), "hold", "forever"))
                && refused(with(events({key('A', true)}), "timeout_ms", 5)),
            "选项"
        );
        check(game->take().empty() && state(session)["queued"] == 0, "写错的请求什么都不送");

        std::vector<Pending> calls;
        for (int index = 0; index < 17; ++index)
            calls.push_back(send(session, list({key('A', true), key('A', false)})));
        until([&] { return calls.back()->done.load(); });
        check(calls.back()->answer["code"] == "busy" && !calls.front()->done, "最多排 16 个");
        for (const auto& call : calls) finish(session, call);
        check(game->take().size() == 32, "排上的都送了");
    }

    // ---- 用户自己的输入，和引擎的反应

    constexpr int MacA = 0x00, MacB = 0x0B, MacW = 0x0D, MacShift = 0x38, MacCommand = 0x37, MacOption = 0x3A,
                  MacCaps = 0x39, MacBackspace = 0x33, MacReturn = 0x24, MacLeft = 0x7B, MacF11 = 0x67;

    void user() {
        Session   session;
        UserInput user(session.input);
        user.moved(5, 5, 1, 1);
        user.keyDown(MacA, 0, "a");
        user.scrolled(1, false, false);
        check(game->take().empty(), "窗口没有焦点时不送");
        user.focusChanged(true);
        user.moved(5, 6, 1, 1);
        user.button(1, true);
        user.moved(7, 8, 2, 2);
        user.button(1, false);
        user.button(2, false);
        expectCalls({"move 5,6", "press 1 at 5,6", "move 7,8", "release 1 at 7,8"}, "按着拖动，没按过的不会松开");

        user.keyDown(MacW, 0, "w");
        user.keyDown(MacW, 0, "w");
        user.keyUp(MacW, 0);
        user.modifierChanged(MacShift, Shift);
        user.keyDown(MacA, Shift, "A");
        user.modifierChanged(MacShift, 0);
        user.keyUp(MacA, 0);
        user.modifierChanged(MacCaps, 0);
        expectCalls(
            {"key 87 down",
             "key 87 up",
             "key 16 down with shift",
             "key 65 down with shift",
             "key 16 up",
             "key 65 up",
             "key 20 down",
             "key 20 up"},
            "键盘"
        );

        user.keyDown(MacW, 0, "w");
        user.modifierChanged(MacCommand, Command);
        expectCalls({"key 87 down", "key 87 up"}, "按下 Command 时先都松开，之后系统不报告抬起");
        user.keyDown(MacA, Command, {});
        user.modifierChanged(MacCommand, 0);
        user.keyUp(MacA, 0);
        check(game->take().empty(), "Command 的组合引擎看不到");

        user.scrolled(0.1, false, false);
        user.scrolled(-9, false, false);
        expectCalls({"wheel up", "wheel down"}, "滚轮每动一下算一格");
        user.scrolled(20, true, true);
        user.scrolled(20, true, false);
        user.scrolled(50, true, false);
        user.scrolled(-29, true, true);
        expectCalls({"wheel up", "wheel up", "wheel up"}, "触控板攒够一格才算，手指重新放上去从头算");

        session.input.reserved = true;
        user.moved(1, 1, 1, 1);
        user.scrolled(1, false, false);
        session.input.reserved = false;
        check(game->take().empty(), "控制通道在用指针时不送");

        user.keyDown(MacW, 0, "w");
        user.button(1, true);
        session.passes(1);
        finish(session, send(session, list({key('S', true)})));
        user.focusChanged(false);
        check(game->down == std::set<std::string>{"key 83"}, "失去焦点只松开用户按着的");

        user.focusChanged(true);
        session.input.lockPointer(true);
        session.passes(1);
        game->take();
        user.moved(1, 2, 3, 4);
        user.moved(1, 2, 0, 0);
        expectCalls({"look 3,4"}, "锁定之后只送位移");
    }

    void typing() {
        Session   session;
        UserInput user(session.input);
        user.focusChanged(true);
        const auto press = [&](int position, int mods = 0, std::string_view characters = {}) {
            user.keyDown(position, mods, characters);
            user.keyUp(position, mods);
        };
        user.keyDown(MacB, 0, "b");
        session.input.openTextField("", 0, false); // 这个键打开了文本框
        user.keyDown(MacB, 0, "b");
        user.keyUp(MacB, 0);
        turn();
        expectCalls({"key 66 down", "key 66 up"}, "打开文本框的那个键引擎能看到抬起");
        check(session.input.fieldText().empty(), "它的重复不会变成字");

        press(MacA, 0, "a");
        press(MacB, 0, "b");
        press(MacBackspace);
        check(session.input.fieldText() == "a", "退格恰好删一个");
        user.keyDown(MacBackspace, 0, {});
        user.keyDown(MacBackspace, 0, {});
        user.keyUp(MacBackspace, 0);
        check(session.input.fieldText().empty() && game->told == "@0", "按住退格会重复");
        press(MacReturn);
        expectCalls({"return"}, "回车只说一次");
        press(0x35); // Esc
        press(0x7E); // 上
        expectCalls({"key 27 down", "key 27 up", "key 38 down", "key 38 up"}, "文本框不用的键照样给引擎");
        user.modifierChanged(MacOption, Option);
        press(MacLeft, Option);
        user.modifierChanged(MacOption, 0);
        check(game->take().empty(), "文本框里的 Option 不给引擎");
        press(0x51, 0, "=");
        check(session.input.fieldText() == "=" && game->take().empty(), "引擎不认识的键也能打字");
        press(MacBackspace);

        session.window.board = "粘贴的";
        press(0x09, Command);
        check(session.input.fieldText() == "粘贴的" && game->told == "粘贴的@3", "粘贴");
        press(MacA, Command);
        session.window.board.clear();
        press(0x09, Command);
        check(session.input.fieldText() == "粘贴的", "剪贴板空着时粘贴什么也不做");
        press(0x08, Command);
        press(0x07, Ctrl);
        check(session.window.board == "粘贴的" && session.input.fieldText().empty(), "全选、复制、剪切");

        // 引擎改内容、移动光标；自己不说话时引擎也会得到现状。
        session.input.replaceText("引擎");
        turn();
        check(game->told == "引擎@2", "引擎换掉的内容再告诉它一遍，和安卓一样");
        session.input.select(1, 1);
        turn();
        check(session.input.caret() == 1 && game->told == "引擎@1", "移动光标");
        session.input.openTextField("引擎", 0, false);
        check(session.input.caret() == 1, "同一个文本框再打开一次，光标不动");
        session.input.closeTextField();
        press(MacA, 0, "a");
        expectCalls({"key 65 down", "key 65 up"}, "关上之后又是普通的键");
        check(session.input.typedCharacter(AKEYCODE_A) == 'a', "没有文本框时记住打出的字符");
        press(MacA, Ctrl, {});
        check(session.input.typedCharacter(AKEYCODE_A) == 0, "组合键不打字");
        press(0x51, 0, "=");
        check(!session.channel.busy(), "没有地方打字时，引擎不认识的键什么也不做");
    }

    // 3.11 的引擎：在界面上用鼠标选中一段，之后打的字换掉它。
    void selecting() {
        Session   session;
        UserInput user(session.input);
        user.focusChanged(true);
        game->echoes     = false;
        const auto press = [&](int position, int mods = 0, std::string_view characters = {}) {
            user.keyDown(position, mods, characters);
            user.keyUp(position, mods);
        };
        session.input.openTextField("hello world", 0, false);
        session.input.select(6, 11);
        turn();
        check(game->told.empty(), "引擎自己改的不说回去");
        press(MacB, 0, "b");
        check(game->told == "hello b@7", "打字换掉选中的");
        session.input.select(0, 5);
        press(MacBackspace); // 比记下引擎的改动还早
        check(game->told == " b@0", "退格去掉选中的");
        game->told.clear();
        turn();
        check(game->told.empty(), "说过的不再说");
        session.input.replaceText("一二三");
        session.input.select(1, 2);
        turn();
        session.input.type("丁");
        check(game->told == "一丁三@2", "输入法的字也换掉选中的");
        press(MacLeft, Shift);
        check(game->told == "一丁三@2-1", "用户用键盘选中的，引擎也知道");
        press(0x07, Command);
        check(game->told == "一三@1" && session.window.board == "丁", "剪切");
    }

    // 中文输入法。
    void composing() {
        Session session;
        session.passes(1);
        session.input.openTextField("a", 0, false);
        session.input.compose("ni");
        check(session.input.fieldText() == "ani" && game->told == "ani@3", "拼写显示在文本框里");
        session.input.type("你");
        check(session.input.fieldText() == "a你" && game->told == "a你@2", "定下来的字换掉拼写");
        session.input.closeTextField();

        check(!session.input.listening(), "没有文本框、不在聊天界面时不用输入法");
        session.input.topScreen("netease_chat.netease_chat_screen");
        check(session.input.listening(), "聊天界面没有文本框也用");
        session.input.lockPointer(true);
        check(!session.input.listening(), "正在关上的聊天界面不用，W 又是走路了");
        session.input.lockPointer(false);
        UserInput user(session.input);
        user.focusChanged(true);
        user.moved(10, 20, 1, 1);
        user.moved(30, 40, 1, 1);
        expectCalls({}, "聊天框等着第一个字时，鼠标动了先不说");
        user.button(1, true);
        user.button(1, false);
        expectCalls({"move 30,40", "press 1 at 30,40", "release 1 at 30,40"}, "按下时才说");
        game->listening = true;
        session.input.compose("h");
        session.input.compose("ha");
        check(
            until([&] {
                session.passes(1);
                return session.input.fieldOpen() && session.input.fieldText().empty();
            }),
            "开始拼写时先把文本框叫出来，里面是空的"
        );
        session.input.compose("hao");
        check(session.input.fieldText() == "hao", "接着拼写");
        session.passes(3);
        game->take();
        user.moved(50, 60, 1, 1);
        expectCalls({"move 50,60"}, "有了文本框，鼠标照常动");
        session.input.type("好");
        check(session.input.fieldText() == "好", "聊天的第一个字也能用输入法");
        session.input.closeTextField();
        session.input.type("世界");
        check(
            until([&] {
                session.passes(1);
                return session.input.fieldText() == "世界";
            }),
            "直接交出来的字也一样"
        );

        session.input.compose("hao");
        session.input.closeTextField();
        session.input.compose({}); // 窗口让输入法丢掉了拼到一半的字
        session.input.compose("ni");
        check(session.channel.busy(), "文本框在拼写时关上，下一次拼写照样会叫出文本框");
    }

    // 引擎把鼠标当手指用。
    void finger() {
        Session           session;
        std::atomic<bool> simulated{false};
        session.engine.python = [&](const std::string& expression) {
            if (expression.find("simulate_touch_with_mouse") != std::string::npos) simulated = !simulated;
            return Json{{"ret", expression.starts_with("bool(") ? Json(simulated.load()) : Json{}}};
        };
        UserInput user(session.input);
        user.focusChanged(true);
        session.passes(1);
        const auto touching = [&](bool wanted) {
            return until([&] {
                session.passes(1);
                return state(session)["mode"] == (wanted ? "touch" : "mouse");
            });
        };
        const auto pressOption = [&] {
            user.modifierChanged(MacOption, Option);
            simulated = !simulated; // 引擎收到这个键就切换，不告诉任何人
            user.modifierChanged(MacOption, 0);
        };
        session.input.lockPointer(true);
        session.passes(1);
        check(touching(true) && game->take().empty(), "引擎刚启动时等的是触摸，这时还不能给它输入");
        session.input.engineReady();
        expectCalls({"move 500,250"}, "一能用就让它见到鼠标");
        check(touching(false), "所以一开始是鼠标");
        pressOption();
        check(touching(true) && state(session)["pointer_locked"] == false, "按 Option 之后问出来是触屏，指针不再锁定");
        game->take();
        user.moved(100, 100, 1, 1);
        user.button(1, true);
        user.moved(150, 100, 50, 0);
        user.button(2, true);
        user.button(2, false);
        user.scrolled(1, false, false);
        std::this_thread::sleep_for(120ms);
        user.button(1, false);
        expectCalls(
            {"touch 10 start 100,100", "touches 10:150,100", "touch 10 end 150,100"},
            "左键是手指，没有悬停、右键和滚轮"
        );
        user.button(1, true);
        user.button(1, false);
        expectCalls({"touch 10 start 150,100"}, "触控板轻点太快时先不抬");
        check(until([] { return !game->down.contains("touch 10"); }), "过一会儿再抬");
        game->take();

        finish(session, send(session, list({move(10, 10), button(1, true)})));
        check(game->down.contains("touch 10"), "控制通道的左键也是手指");
        pressOption();
        check(touching(false) && !game->down.contains("touch 10"), "换回鼠标时手指抬起来");
        finish(session, send(session, list({button(1, false), look(100, 0)})));
        check(state(session)["pointer_locked"] == true && game->down.empty(), "接着能转视角，没有留下按着的");

        // 脚本切换时引擎会放开指针。
        simulated = true;
        session.input.lockPointer(false);
        check(touching(true), "引擎放开指针时也去问");
        simulated = false;
        session.input.lockPointer(true);
        check(touching(false), "锁定指针时也去问");

        // 摸过之后引擎停在触摸上，脚本关掉它时没有任何动静；界面开着时打开也没有。
        simulated = true;
        session.input.topScreen("inventory_screen");
        check(touching(true), "换了界面也去问");
        finish(session, send(session, list({move(10, 10), button(1, true), button(1, false)})));
        until([] { return !game->down.contains("touch 10"); });
        game->take();
        simulated = false;
        check(touching(false), "开着的时候隔一会儿问一次");
        expectCalls({"look 0,0"}, "让引擎见到鼠标，它才会锁定指针");
        user.keyDown(MacF11, 0, {});
        user.keyUp(MacF11, 0);
        check(touching(true), "F11 打开");
        user.keyDown(MacF11, 0, {});
        user.keyUp(MacF11, 0);
        check(touching(false), "F11 关上");
        const auto calls = game->take();
        check(
            std::ranges::none_of(calls, [](const auto& call) { return call.starts_with("key"); }),
            "F11 不给引擎：" + joined(calls)
        );
    }

    // ---- 控制通道的 window

    void windows() {
        Session    session;
        const auto request = [&](const Json& params) {
            const auto call = std::make_shared<Call>();
            onLoop(session.loop, [&] { session.windows.request(params, receiver(call)); });
            return finish(session, call);
        };
        const auto now = request({{"op", "state"}});
        check(
            now["x"] == 40 && now["width"] == 720 && now["title_bar"] == 28 && now["scale"] == 2
                && now["topmost"] == false && now["background"] == false
                && now["display"] == Json{{"x", 0}, {"y", 33}, {"width", 1470}, {"height", 849}},
            "状态 " + now.dump()
        );
        const auto begin   = Clock::now();
        const auto changed = request(
            {{"op", "set"},
             {"width", 960},
             {"x", 5},
             {"title", "会话 a"},
             {"topmost", true},
             {"opacity", 0.5},
             {"title_bar_color", {1, 2, 3}},
             {"dock_icon", false}}
        );
        check(changed["width"] == 960 && changed["x"] == 5 && Clock::now() - begin >= 100ms, "改完等它生效再回答");
        const auto& last = session.window.last;
        check(
            last.title == "会话 a" && last.topmost == true && last.opacity == 0.5
                && last.titleBarColor == std::array{1, 2, 3} && last.dockIcon == false && !last.height
                && !last.decorated && !last.activate,
            "没有给的不改"
        );
        check(request({{"op", "set"}, {"minimized", true}})["minimized"] == true, "收进程序坞");
        check(request({{"op", "set"}, {"activate", true}})["foreground"] == true, "得到焦点");
        session.window.place.display.reset();
        session.window.place.fullscreen = true;
        check(request({{"op", "state"}})["display"].is_null(), "没有显示器");
        check(request({{"op", "set"}, {"width", 500}})["code"] == "fullscreen", "全屏时没有大小可改");
        for (const auto& params : {
                 Json{{"op", "set"}, {"width", 10}},
                 Json{{"op", "set"}, {"size", 10}},
                 Json{{"op", "state"}, {"x", 1}},
                 Json{{"op", "set"}, {"title_bar_color", {1, 2}}},
                 Json{{"op", "set"}, {"title_bar_color", {1, 2, 256}}},
                 Json{{"op", "set"}, {"activate", true}, {"minimized", true}},
                 Json{{"op", "set"}, {"title", ""}},
                 Json{{"op", "close"}},
                 Json{},
             }) {
            check(request(params)["code"] == "invalid_request", "写错的 " + params.dump());
        }
    }

    // ---- 执行 Python

    Json evaluation(const std::string& expression) {
        return {{"module_name", "__builtin__"}, {"func_name", "eval"}, {"args", {expression}}, {"use_instance", false}};
    }

    struct Commanding {
        FakeGame            engine;
        std::optional<Loop> running{std::in_place};
        Loop&               loop = *running;
        std::atomic<int>    readied{0};
        Commands            commands{loop, [this] { ++readied; }};

        Commanding() {
            game          = &engine;
            engine.python = [](const std::string& expression) {
                if (expression == "True") return Json{{"ret", true}};
                if (expression.starts_with("fail")) return Json{{"code", 3}, {"error", "没有这个名字"}};
                return Json{{"ret", expression}};
            };
        }
        ~Commanding() { running.reset(); }

        void message(const Json& message) {
            onLoop(loop, [&] { commands.runtimeMessage(message.dump(), message); });
        }
        void ready() {
            message({{"rn_call_python", "event:engineIsReady()"}});
            check(until([&] { return python(); }) && readied == 1, "试探成功后 Python 就绪，说一次");
        }
        bool python() {
            bool ready = false;
            onLoop(loop, [&] { ready = commands.pythonReady(); });
            return ready;
        }
        Json call(Json (Commands::*method)(const Json&), const Json& params) {
            Json answer;
            onLoop(loop, [&] { answer = (commands.*method)(params); });
            return answer;
        }
        Json submit(const std::string& id, const std::string& expression, Json more = Json::object()) {
            more["request_id"] = id;
            more["command"]    = evaluation(expression);
            return call(&Commands::submit, more);
        }
        Json result(const std::string& id) { return call(&Commands::result, {{"request_id", id}}); }
        Json finished(const std::string& id) {
            Json now;
            until([&] {
                now = result(id);
                return now["state"] != "queued" && now["state"] != "running";
            });
            return now;
        }
    };

    void commands() {
        Commanding session;
        check(session.submit("a", "1")["state"] == "queued" && session.submit("b", "2")["side"] == "client", "先排着");
        session.submit("s", "3", {{"readiness", "scripts"}});
        std::this_thread::sleep_for(20ms);
        turn();
        check(session.engine.asked.empty(), "引擎准备好之前不打扰它");
        session.ready();
        check(
            session.finished("a")
                == Json{{"request_id", "a"}, {"state", "completed"}, {"side", "client"}, {"value", "1"}},
            "结果"
        );
        session.finished("b");
        check(session.engine.asked == Calls{"True", "1", "2"}, "按先后执行：" + joined(session.engine.asked));
        check(session.result("s")["state"] == "queued", "脚本还没就绪");
        session.message({{"top_screen", "hud_screen"}});
        check(session.result("s")["state"] == "queued", "两样都要有");
        session.message({{"top_screen", "hud_screen"}, {"mtl_level", 1}});
        check(session.finished("s")["value"] == "3", "脚本就绪之后执行");

        check(session.submit("a", "1")["value"] == "1", "同样的编号和内容是同一个请求");
        check(session.submit("a", "9")["state"] == "failed", "内容不同就是用错了编号");
        const auto failed = [&] {
            session.submit("f", "fail()");
            return session.finished("f");
        }();
        check(failed["state"] == "failed" && failed["error"] == "没有这个名字", "引擎的错误：" + failed.dump());
        check(session.call(&Commands::release, {{"request_id", "a"}})["state"] == "released", "取走结果");
        check(session.result("a")["state"] == "failed" && session.result("a")["error"].is_string(), "之后就没有了");

        // 带条件的不挡着别人。
        std::atomic<int> polls{0};
        session.engine.python = [&](const std::string& expression) {
            return expression == "ready?" ? Json{{"ret", ++polls >= 3}} : Json{{"ret", expression}};
        };
        const auto begin = Clock::now();
        session.submit("c", "last", {{"condition", evaluation("ready?")}});
        session.submit("d", "first");
        check(
            session.finished("d")["state"] == "completed" && session.result("c")["state"] == "queued",
            "后面的先执行"
        );
        check(session.finished("c")["value"] == "last" && polls == 3, "问到成立为止");
        check(Clock::now() - begin >= 200ms, "每 0.1 秒问一次");
        polls = -1000;
        session.submit("e", "never", {{"condition", evaluation("ready?")}, {"queue_timeout_ms", 150}});
        check(session.finished("e")["state"] == "failed", "等得太久");
        session.submit("g", "never", {{"condition", evaluation("ready?")}});
        check(session.call(&Commands::cancel, {{"request_id", "g"}})["state"] == "cancelled", "撤回");
        check(session.call(&Commands::release, {{"request_id", "g"}})["state"] == "released", "撤回的也能取走");

        for (const auto& params : {
                 Json{{"request_id", "x"}},
                 Json{{"request_id", "x"}, {"command", {{"module_name", "a"}}}},
                 Json{{"command", evaluation("1")}},
                 Json{{"request_id", "x"}, {"command", evaluation("1")}, {"readiness", "now"}},
                 Json{{"request_id", "x"}, {"command", evaluation("1")}, {"queue_timeout_ms", 0}},
                 Json{{"request_id", "x"}, {"command", evaluation(std::string(200'000, 'x'))}},
             }) {
            check(
                session.call(&Commands::submit, params)["state"] == "failed",
                "写错的请求 " + params.dump().substr(0, 80)
            );
        }

        check(
            until([&] {
                bool running = true;
                onLoop(session.loop, [&] { running = session.commands.running(); });
                return !running;
            }),
            "闲下来"
        );
        session.engine.hangs = true;
        session.submit("h", "hang");
        check(until([&] { return session.result("h")["state"] == "running"; }), "交给引擎了");
        for (int index = 0; index < 200; ++index) session.submit("n" + std::to_string(index), "1");
        check(session.result("n199")["state"] == "failed", "最多 128 个");
        check(
            session.result("n0")["state"] == "queued" && session.result("b")["state"] == "failed",
            "没人取的旧结果让出位置"
        );
        check(session.call(&Commands::cancel, {{"request_id", "h"}})["state"] == "running", "正在执行的撤不回");
    }

    void startup() {
        const auto run = [](Commanding& session, const std::vector<Json>& commands) {
            std::vector<std::string> texts;
            for (const auto& command : commands) texts.push_back(command.dump());
            onLoop(session.loop, [&] { session.commands.start(texts); });
        };
        auto hide         = evaluation("hide");
        hide["readiness"] = "python";
        hide["wait_for"]  = "scene";
        std::atomic<int> scenes{0};
        const auto       python = [&](const std::string& expression) {
            if (expression == "True") return Json{{"ret", true}};
            if (expression == "bool(scene)") return Json{{"ret", ++scenes > 1}};
            return Json{{"ret", expression == "bad" ? Json(-1) : Json{}}};
        };
        {
            Commanding session;
            session.engine.python = python;
            run(session, {hide, evaluation("open"), evaluation("later")});
            session.ready();
            until([&] { return session.engine.asked.size() >= 4; });
            check(
                session.engine.asked == Calls{"True", "bool(scene)", "bool(scene)", "hide"},
                "第一条等条件：" + joined(session.engine.asked)
            );
            std::this_thread::sleep_for(150ms);
            turn();
            check(session.engine.asked.size() == 4, "第二条要等脚本就绪");
            session.message({{"top_screen", "x"}, {"mtl_level", 1}});
            until([&] { return session.engine.asked.size() >= 6; });
            check(
                session.engine.asked[4] == "open" && session.engine.asked[5] == "later",
                "按顺序，一条完成才有下一条"
            );
        }
        {
            Commanding session;
            session.engine.python = python;
            run(session, {evaluation("bad"), evaluation("open")});
            session.message({{"top_screen", "x"}, {"mtl_level", 1}, {"rn_call_python", "event:engineIsReady()"}});
            until([&] { return session.engine.asked.size() >= 2; });
            std::this_thread::sleep_for(50ms);
            turn();
            check(
                session.engine.asked == Calls{"True", "bad"},
                "返回 -1 算失败，后面的不再执行：" + joined(session.engine.asked)
            );
        }
    }

    // ---- 截图

    Frame nextFrame;

    void screenshots() {
        const auto folder = fs::temp_directory_path() / ("shots-" + std::to_string(::getpid()));
        fs::create_directories(folder);
        std::optional<Loop> running{std::in_place};
        Loop&               loop = *running;
        Screenshots         shots(loop, folder);
        const auto          request = [&](const char* op, const std::string& id) {
            Json answer;
            onLoop(loop, [&] { answer = shots.request({{"op", op}, {"request_id", id}}); });
            return answer;
        };
        const std::string one(32, '1');
        const std::string two(32, '2');
        shots.frame(); // 没有人要
        check(request("capture", one)["state"] == "queued", "等下一帧");
        check(request("capture", two)["code"] == "busy", "一次一张");
        check(
            request("capture", one)["state"] == "queued" && request("poll", one)["state"] == "queued",
            "同一个编号就是同一张"
        );
        nextFrame = {2, 1, {1, 2, 3, 4, 5, 6, 7, 8}};
        shots.frame();
        const auto done = request("poll", one);
        check(
            done["state"] == "completed" && done["width"] == 2 && done["height"] == 1 && done["source_time_ns"] > 0
                && done["protocol"] == 1,
            "完成：" + done.dump()
        );
        std::ifstream file(folder / ("screenshot-" + one + ".rgba"), std::ios::binary);
        check(std::string(std::istreambuf_iterator(file), {}) == "\1\2\3\4\5\6\7\10", "文件里就是那些像素");
        check(request("capture", two)["state"] == "queued", "上一张没取走也能接着截");
        request("release", one);
        request("release", two);
        check(fs::is_empty(folder), "取走之后删掉");
        check(request("poll", one)["code"] == "unknown_request", "不认识的编号");
        for (const auto& id : {std::string("../../etc/passwd"), std::string(31, '1'), std::string(32, 'g')}) {
            check(request("capture", id)["code"] == "invalid_request", "编号会变成文件名，只收十六进制数");
        }
        request("capture", one);
        check(until([&] { return request("poll", one)["code"] == "capture_timeout"; }, 6s), "5 秒没有画面");
        check(request("capture", two)["state"] == "queued", "超时的不再占着");
        running.reset();
        fs::remove_all(folder);
    }

    // ---- 结束游戏

    void shutdown() {
        struct Ending : Commanding {
            std::atomic<int>  finished{0};
            std::atomic<bool> inside{false}; // 引擎在一个存档里
            Shutdown          shutdown{loop, commands, [this] { ++finished; }};

            Ending() {
                worldIsOpen   = false;
                engine.python = [this](const std::string& expression) {
                    if (expression == "True") return Json{{"ret", true}};
                    if (expression.find("get_level_id") != std::string::npos)
                        return Json{{"ret", inside ? Json("abc") : Json(-1)}};
                    if (expression.find("quit_local_game") != std::string::npos && !stubborn) inside = false;
                    return Json{{"ret", nullptr}};
                };
            }
            ~Ending() { running.reset(); }

            std::chrono::milliseconds end() {
                const auto begin = Clock::now();
                onLoop(loop, [this] { shutdown.request(); });
                until([this] { return finished != 0; }, 6s);
                return std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now() - begin);
            }
            [[nodiscard]] long asks(std::string_view part) const {
                return std::ranges::count_if(engine.asked, [&](const auto& asked) {
                    return asked.find(part) != std::string::npos;
                });
            }
            std::atomic<bool> stubborn{false}; // 不肯离开
        };
        {
            Ending ending;
            check(
                ending.end() < 100ms && ending.finished == 1 && ending.engine.asked.empty(),
                "引擎还在启动，没有存档：立刻结束"
            );
        }
        {
            Ending ending;
            ending.ready();
            check(ending.end() < 100ms && ending.finished >= 1 && ending.asks("quit") == 0, "在主界面：立刻结束");
        }
        {
            Ending ending;
            ending.ready();
            worldIsOpen   = true;
            ending.inside = true;
            ending.submit("late", "x", {{"readiness", "scripts"}});
            std::thread saving([&] {
                while (ending.inside) std::this_thread::sleep_for(1ms);
                std::this_thread::sleep_for(300ms); // 保存
                worldIsOpen = false;
            });
            const auto  time = ending.end();
            saving.join();
            check(
                time >= 300ms && time < 600ms && ending.asks("quit") == 1,
                "开着存档：让引擎离开一次，等文件都关上，" + std::to_string(time.count()) + " 毫秒"
            );
            check(ending.result("late")["state"] == "failed", "还没执行的不再执行");
        }
        {
            Ending ending;
            ending.ready();
            worldIsOpen = true;
            std::thread entering([&] {
                std::this_thread::sleep_for(300ms);
                ending.inside = true;
                while (ending.inside) std::this_thread::sleep_for(1ms);
                worldIsOpen = false;
            });
            const auto  time = ending.end();
            entering.join();
            check(time >= 300ms && time < 600ms && ending.asks("quit") == 1, "正在进入存档：等进去了再离开");
        }
        {
            Ending ending;
            ending.ready();
            ending.inside = true;
            check(ending.end() < 200ms && ending.asks("quit") == 1, "在别人的存档里：先离开");
        }
        {
            Ending ending;
            ending.ready();
            ending.inside   = true;
            ending.stubborn = true;
            const auto time = ending.end();
            check(time >= 3s && time < 3500ms && ending.asks("quit") == 1, "做客时最多等 3 秒");
        }
        {
            Ending ending;
            ending.ready();
            ending.inside       = true;
            ending.engine.hangs = true;
            const auto time     = ending.end();
            check(time >= 3s && time < 3500ms && ending.finished == 1, "引擎不再回答也只等 3 秒");
        }
        worldIsOpen = false;
    }

    // ---- 整个控制通道，在另一个进程里，和 mcdk 用同样的方式连接

    class Client {
    public:
        explicit Client(const std::string& path) {
            sockaddr_un address{};
            address.sun_family = AF_UNIX;
            std::strcpy(address.sun_path, path.c_str());
            mSocket   = ::socket(AF_UNIX, SOCK_STREAM, 0);
            connected = ::connect(mSocket, reinterpret_cast<sockaddr*>(&address), sizeof(address)) == 0;
            const timeval limit{10, 0};
            ::setsockopt(mSocket, SOL_SOCKET, SO_RCVTIMEO, &limit, sizeof(limit));
        }
        Client(const Client&) = delete;
        ~Client() { ::close(mSocket); }

        void post(const std::string& text) { (void)::write(mSocket, text.data(), text.size()); }
        Json read() {
            char byte = 0;
            while (mText.find('\n') == std::string::npos && ::read(mSocket, &byte, 1) == 1) mText += byte;
            const auto line = mText.substr(0, mText.find('\n'));
            mText.erase(0, line.size() + 1);
            return Json::parse(line, nullptr, false);
        }
        Json call(const std::string& method, const Json& params = Json::object()) {
            post(Json{{"id", ++mId}, {"method", method}, {"params", params}}.dump() + "\n");
            const auto answer = read();
            check(answer.value("id", 0) == mId, method + " 的回答：" + answer.dump());
            return answer.value("result", answer);
        }

        bool connected = false;

    private:
        int         mSocket = -1;
        int         mId     = 0;
        std::string mText;
    };

    // 引擎重新读取界面定义：第一次还没有启动好，第二次没有找到，之后每次要 20 帧。
    int reloads      = 0;
    int reloadFrames = 0;

    // 子进程：一个会画画面、会回答 Python 的假游戏，由真的 Control 控制。
    [[noreturn]] void play() {
        FakeGame   engine;
        FakeWindow window;
        Input      input;
        game          = &engine;
        engine.input  = &input;
        engine.python = [&](const std::string& expression) {
            if (expression.find("get_level_id") != std::string::npos)
                return Json{{"ret", worldIsOpen ? Json("a") : Json{}}};
            if (expression.find("quit_local_game") != std::string::npos) worldIsOpen = false;
            if (expression == "enter") worldIsOpen = true;
            return Json{{"ret", expression == "True" ? Json(true) : Json(expression)}};
        };
        nextFrame     = {1, 1, {9, 9, 9, 9}};
        auto& control = *new Control;
        std::this_thread::sleep_for(100ms); // 装载引擎
        input.attach(window);
        control.attach(input, window);
        control.runtimeMessage(
            R"json({"rn_call_python":"event:engineIsReady()","top_screen":"hud_screen","mtl_level":3})json"
        );
        while (true) {
            turn();
            ++drawnFrames;
            control.frame();
            control.tick();
            std::this_thread::sleep_for(5ms);
        }
    }

    void process(const fs::path& data) {
        const auto metadata = data / "python-control.json";
        const auto child    = ::fork();
        if (child == 0) play();
        const auto connect = [&] {
            Json control;
            until([&] {
                std::ifstream input(metadata);
                control = Json::parse(input, nullptr, false);
                return control.is_object();
            });
            return control;
        };
        const auto  control = connect();
        const auto  socket  = control.value("socket", "");
        const auto  folder  = fs::path(socket).parent_path();
        struct stat info{};
        ::stat(metadata.c_str(), &info);
        check(
            (info.st_mode & 0777) == 0600 && control["pid"] == child && control["protocol"] == 1,
            "控制文件只有本人能读"
        );
        ::stat(folder.c_str(), &info);
        check((info.st_mode & 0777) == 0700 && folder.parent_path() == "/tmp", "socket 在一个私有目录里");

        Client client(socket);
        check(client.connected, "很早就能连上");
        check(client.call("input", {{"op", "state"}})["code"] == "window_not_ready", "窗口还没建好");
        auto status = client.call("status");
        check(
            status["pid"] == child && status["input_protocol"] == 1 && status["window_protocol"] == 1
                && status["screenshot_protocol"] == 1 && status["stopping"] == false
                && status["runtime_id"].is_string(),
            "status " + status.dump()
        );
        check(until([&] { return client.call("status")["scripts_ready"] == true; }), "引擎就绪");
        check(client.call("jump").contains("error"), "不认识的方法");
        client.post("not json\n[1]\n{\"id\":7}\n");
        check(
            client.read().contains("error") && client.read().contains("error") && client.read()["id"] == 7,
            "写错的行也有回答，连接不断"
        );
        client.post(R"({"id":8,"method":"status"})");
        client.post("\n{\"id\":9,\"method\":\"sta");
        check(client.read()["id"] == 8, "没有 params 也可以");
        client.post("tus\",\"params\":{}}\n");
        check(client.read()["id"] == 9, "分成几段到达的一行");

        // 慢的回答不挡着别的连接。
        Client other(socket);
        other.post(
            R"({"id":1,"method":"input","params":{"op":"send","hold":"connection","events":[{"t":"key","code":87,"down":true},{"t":"wait","ms":400}]}})"
            "\n"
        );
        until([&] { return client.call("input", {{"op", "state"}})["frames"] > 20; });
        const auto busy = client.call("input", {{"op", "state"}});
        check(
            busy["held"]["keys"] == Json::array({'W'}) && busy["queued"] == 1 && busy["passes"] > 15,
            "同时能查看：" + busy.dump()
        );
        check(other.read()["result"]["state"] == "completed", "慢的也答了");
        {
            Client dying(socket);
            dying.post(
                R"({"id":1,"method":"input","params":{"op":"send","hold":"connection","events":[{"t":"key","code":83,"down":true},{"t":"wait","ms":9000}]}})"
                "\n"
            );
            until([&] { return client.call("input", {{"op", "state"}})["held"]["keys"].size() == 2; });
        }
        check(
            until([&] { return client.call("input", {{"op", "state"}})["held"]["keys"] == Json::array({'W'}); }, 500ms),
            "断开的连接按着的键松开"
        );

        client.call("screenshot", {{"op", "capture"}, {"request_id", std::string(32, 'a')}});
        check(
            until([&] {
                return client.call("screenshot", {{"op", "poll"}, {"request_id", std::string(32, 'a')}})["state"]
                    == "completed";
            }),
            "截图"
        );
        check(fs::file_size(folder / ("screenshot-" + std::string(32, 'a') + ".rgba")) == 4, "截图文件在 socket 旁边");

        check(client.call("reload_ui")["code"] == "engine_not_ready", "引擎还没启动好时不重载界面");
        check(client.call("reload_ui")["code"] == "unsupported_engine", "没有找到要用的函数");
        const auto asked = Clock::now();
        client.post("{\"id\":10,\"method\":\"reload_ui\"}\n{\"id\":11,\"method\":\"reload_ui\"}\n");
        for (const int id : {10, 11}) {
            const auto answer = client.read();
            check(answer["id"] == id && answer["result"]["state"] == "completed", "重载界面 " + answer.dump());
        }
        check(Clock::now() - asked >= 200ms, "读完才回答，几个请求一个接一个");

        client.call("submit", {{"request_id", "in"}, {"command", evaluation("enter")}});
        check(until([&] { return client.call("result", {{"request_id", "in"}})["value"] == "enter"; }), "执行 Python");
        ::kill(child, SIGTERM);
        ::kill(child, SIGTERM); // mcdk 的看护进程可能也来一次
        int        state = 0;
        const auto begin = Clock::now();
        until([&] { return ::waitpid(child, &state, WNOHANG) == child; }, 5s);
        check(
            WIFEXITED(state) && WEXITSTATUS(state) == 0 && Clock::now() - begin < 2s,
            "SIGTERM 让它离开存档后正常结束"
        );
        check(!fs::exists(metadata) && !fs::exists(folder), "控制文件和目录都清掉了");
        check(client.read().is_discarded(), "连接随之关闭");
    }

    // ---- 平台里不需要系统框架的部分

    // 画布：交给系统的要等屏幕刷新、下一块显示出来才还回来，看不见时就不再还。
    void drawables() {
        std::mutex              mutex;
        std::condition_variable returned;
        int                     free    = 3;
        bool                    visible = true;
        std::atomic<bool>       running{true};
        int                     queued = 0; // 等着显示的
        bool                    shown  = false;
        std::thread             display([&] {
            while (running) {
                std::this_thread::sleep_for(8ms);
                const std::lock_guard lock(mutex);
                if (!visible || queued == 0) continue;
                --queued;
                if (std::exchange(shown, true)) ++free; // 前一块让出来
                returned.notify_all();
            }
        });
        int                     serial = 0;
        DrawableSupply<int*>    supply([&](int*& drawable) {
            std::unique_lock lock(mutex);
            if (!returned.wait_for(lock, 300ms, [&] { return free > 0; })) return; // 系统等一秒
            --free;
            drawable = new int(++serial);
        });
        // 引擎的渲染线程：画完一帧，下一块准备好了才交出手里这块。
        int*       current = supply.next();
        bool       waits   = true;
        const auto draw    = [&] {
            if (!supply.ready(waits)) return false;
            {
                const std::lock_guard lock(mutex);
                ++queued;
            }
            delete std::exchange(current, supply.next());
            return true;
        };
        auto begin = Clock::now();
        int  drawn = 0;
        for (int index = 0; index < 50; ++index) drawn += draw() ? 1 : 0;
        const auto time = std::chrono::duration<double, std::milli>(Clock::now() - begin).count();
        check(
            drawn == 50 && time > 300 && time < 900,
            std::format("看得见时跟着屏幕刷新，50 帧用了 {:.0f} 毫秒", time)
        );
        waits      = false; // 不限帧率
        begin      = Clock::now();
        int frames = 0;
        for (drawn = 0; Clock::now() - begin < 200ms; ++frames) {
            drawn += draw() ? 1 : 0;
            std::this_thread::sleep_for(1ms);
        }
        check(
            drawn >= 10 && drawn <= 30 && frames > 2 * drawn,
            std::format("不限帧率时画了 {} 帧，屏幕上显示 {} 帧", frames, drawn)
        );
        waits = true;
        {
            const std::lock_guard lock(mutex);
            visible = false;
        }
        begin        = Clock::now();
        drawn        = 0;
        auto longest = Clock::duration{};
        for (int index = 0; index < 100; ++index) {
            const auto start  = Clock::now();
            drawn            += draw() ? 1 : 0;
            longest           = std::max(longest, Clock::now() - start);
            std::this_thread::sleep_for(2ms);
        }
        check(
            drawn <= 3 && longest < 200ms,
            std::format(
                "看不见时画布用完就留着手里这块，渲染线程最多等 {} 毫秒",
                std::chrono::duration_cast<std::chrono::milliseconds>(longest).count()
            )
        );
        {
            const std::lock_guard lock(mutex);
            visible = true;
        }
        check(until([&] { return draw(); }, 1s) && draw(), "看得见之后接着交出去");
        running = false;
        display.join();
        delete current;
    }

    void bursts() {
        float       last  = 0;
        int         fills = 0;
        BurstBuffer buffer(8, [&](std::span<float> burst) {
            ++fills;
            check(burst.size() == 8, "每次恰好一段");
            for (auto& sample : burst) sample = ++last;
        });
        float       wanted = 0;
        bool        steady = true;
        for (const std::size_t count : {3, 5, 8, 1, 30, 0, 9, 7, 1}) {
            std::vector<float> output(count);
            buffer.read(output);
            for (const float sample : output) steady = steady && sample == ++wanted;
        }
        check(steady && fills == 8, "不管每次要多少，声音都接得上，不多取");
    }
} // namespace

namespace runtime {
    void onMainThread(std::function<void()> task, std::chrono::milliseconds delay) {
        const std::lock_guard lock(taskMutex);
        tasks.emplace(delay.count() == 0 ? Clock::time_point{} : Clock::now() + delay, std::move(task));
    }
    Game& Game::instance() { return *game; }
    bool  worldOpen() { return worldIsOpen; }
    Frame readFrame() { return nextFrame; }

    unsigned long long framesDrawn() { return drawnFrames; }

    Engine::Reload Engine::reloadUi() {
        reloadFrames = 20;
        ++reloads;
        return reloads == 1 ? Reload::NotReady : reloads == 2 ? Reload::NotFound : Reload::Started;
    }
    bool Engine::reloadingUi() { return --reloadFrames > 0; }
} // namespace runtime

int main() {
    std::signal(SIGPIPE, SIG_IGN);
    std::string folder = (fs::temp_directory_path() / "control-test-XXXXXX").string();
    if (::mkdtemp(folder.data()) == nullptr) return 2;
    std::string arguments[]{
        "test",
        "--game-dir",
        folder,
        "--data-dir",
        folder,
        "--cache-dir",
        folder,
        "--lan",
        "--width",
        "800",
        "--x",
        "-20"
    };
    std::vector<char*> pointers;
    for (auto& argument : arguments) pointers.push_back(argument.data());
    parseOptions(static_cast<int>(pointers.size()), pointers.data());
    const bool switches = options().lan && !options().background;
    const bool place    = options().width == 800 && options().height == 960 && options().x == -20 && !options().y;
    check(place && switches, "命令行");

    process(folder); // 要在有别的线程之前
    for (const auto& [name, test] : std::initializer_list<std::pair<const char*, void (*)()>>{
             {"order", order},         {"changingOver", changingOver},
             {"waiting", waiting},     {"text", text},
             {"holding", holding},     {"stalled", stalled},
             {"limits", limits},       {"user", user},
             {"typing", typing},       {"selecting", selecting},
             {"composing", composing}, {"finger", finger},
             {"windows", windows},     {"commands", commands},
             {"startup", startup},     {"screenshots", screenshots},
             {"shutdown", shutdown},   {"drawables", drawables},
             {"bursts", bursts},
         }) {
        const int before = failures;
        test();
        tasks.clear(); // 留下的任务属于已经结束的那一局
        std::cerr << (failures == before ? "ok   " : "FAIL ") << name << '\n';
    }
    fs::remove_all(folder);
    std::cout << checks - failures << " / " << checks << " 通过\n";
    return failures == 0 ? 0 : 1;
}
