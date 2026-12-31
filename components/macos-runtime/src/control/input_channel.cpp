#include "input_channel.hpp"

#include <algorithm>
#include <cmath>
#include <format>
#include <optional>
#include <ranges>
#include <stdexcept>

#include "../platform/graphics.hpp"
#include "fields.hpp"
#include "input_events.hpp"

namespace runtime {
    namespace {
        using Kind         = InputEvent::Kind;
        using Milliseconds = std::chrono::milliseconds;

        constexpr int Protocol      = 1;
        constexpr int Enter         = 13;
        constexpr int Backspace     = 8;
        constexpr int ShortestTouch = 3; // 两帧之内就抬起的点击，引擎会漏掉

        // 引擎现在接不了这个事件。
        struct Refused : std::runtime_error {
            std::string code;
            Refused(std::string reason, const std::string& message)
            : std::runtime_error(message),
              code(std::move(reason)) {}
        };

        long long milliseconds(Loop::Clock::duration time) {
            return std::chrono::duration_cast<Milliseconds>(time).count();
        }
    } // namespace

    // 一个 send 请求。
    struct InputChannel::Batch : Job, std::enable_shared_from_this<Batch> {
        std::vector<InputEvent> events;
        Milliseconds            timeout{5000};
        Milliseconds            settle{1000};
        Milliseconds            lease{60000};
        bool                    byConnection = false;
        std::atomic<bool>       over{false}; // 提前结束了，或者客户端走了：它按着的要松开

        explicit Batch(InputChannel& owner) : channel(owner), input(owner.mInput) {}

        std::optional<Json> step() override {
            now = Clock::now();
            if (!started) started = now;
            channel.mLastRequest = now;
            // 送出最后一个之后再等一轮才回答，这时引擎已经收到了。
            if (delivered == events.size()) {
                return Json{
                    {"protocol", Protocol},
                    {"state", "completed"},
                    {"delivered", events.size()},
                    {"elapsed_ms", milliseconds(now - *started)},
                    {"held", channel.heldBy(nullptr)}
                };
            }
            try {
                while (delivered < events.size() && deliver(events[delivered])) {
                    const bool waited = events[delivered].kind == Kind::Wait;
                    ++delivered;
                    current = {};
                    if (!waited) break; // 等完了的不必再占一轮
                }
            } catch (const Refused& refused) {
                over = true;

                auto result        = failed(refused.code, refused.what());
                result["released"] = channel.heldBy(this);
                return result;
            }
            deadline = Clock::now() + timeout;
            return std::nullopt;
        }

        Json interrupted(std::string_view code) override {
            over = true;
            return failed(
                code,
                code == "busy"                    ? "Another batch was still running"
                : code == "window_thread_timeout" ? "The game window did not take the next event in time"
                                                  : "The batch was cancelled"
            );
        }

    private:
        // 正在送的那个事件进行到哪里了。
        struct Progress {
            int                              part = 0;
            std::optional<Clock::time_point> since;   // 第一次尝试的时间
            std::optional<Clock::time_point> offered; // 上一次递字符给界面的时间
            char                             opener     = 0;
            bool                             openerDown = false;
        };

        [[nodiscard]] Json failed(std::string_view code, std::string_view message) const {
            auto result         = failure(code, message);
            result["protocol"]  = Protocol;
            result["delivered"] = delivered.load();
            result["index"]     = delivered.load();
            return result;
        }

        // 引擎对前一个事件的反应要晚几帧：按键打开界面，界面放开指针，文本框得到焦点。先等一等再拒绝。
        bool ready(bool condition, const char* code, const std::string& message) {
            if (condition) return true;
            if (!current.since) current.since = now;
            if (now - *current.since >= settle) throw Refused(code, message);
            return false;
        }

        void requireInFrame(const InputEvent& event) {
            const auto [width, height, scale] = channel.mWindow.metrics();
            if (event.x < 0 || event.y < 0 || event.x > width || event.y > height) {
                throw Refused(
                    "out_of_frame",
                    std::format("The position is outside the game frame of {}x{} pixels", width, height)
                );
            }
        }

        // 把指针带到事件的位置，在那里待过一轮之后返回 true。
        bool arrived(const InputEvent& event) {
            if (current.part != 0) return true;
            if (event.positioned) {
                if (!ready(
                        !input.pointerLocked(),
                        "pointer_locked",
                        "The game has locked the pointer: use look, or leave out x and y"
                    )) {
                    return false;
                }
                requireInFrame(event);
            }
            current.part  = 1;
            const auto at = event.positioned ? Input::Point{event.x, event.y} : input.pointer();
            if (input.pointerAt(at)) return true;
            input.pointerLocked() ? input.look(0, 0) : input.move(at.x, at.y);
            return false;
        }

        [[nodiscard]] bool textFollows() const {
            return std::ranges::any_of(events | std::views::drop(delivered.load()), [](const auto& event) {
                return event.kind == Kind::Text;
            });
        }

        // 文本框开着，而且里面只有正文时返回 true。还没有开时递一个字符过去，见 Input::offer：
        // 正文的第一个字符，不是 ASCII 时用空格，之后再删掉。
        bool typing(const InputEvent& event) {
            const char first     = event.text[0][0];
            const char character = first > ' ' && first < 0x7F ? first : ' ';
            if (current.openerDown) {
                input.offer(character, false);
                current.openerDown = false;
                return false;
            }
            if (input.fieldOpen()) {
                const auto text = input.fieldText();
                if (text.empty() || text.back() != current.opener) current.opener = 0; // 不是它叫出来的
                if (current.opener == 0 || current.opener == first || current.part != 0) return true;
                press(Backspace);
                current.opener = 0;
                return false;
            }
            ready(false, "no_text_field", "No text field of the game takes text now; click one first");
            // 点击和刚打开的界面可能自己就会让文本框得到焦点，先等 0.1 秒。递过去的字符一两帧内就有反应，
            // 0.3 秒还没有就是没人要，可以再递。
            const auto quiet = now - current.offered.value_or(*current.since);
            if (current.part == 0 && !input.pointerLocked() && quiet >= Milliseconds(current.offered ? 300 : 100)) {
                input.offer(character, true);
                current.opener     = character;
                current.openerDown = true;
                current.offered    = now;
            }
            return false;
        }

        void press(int code) {
            input.key(code, true, 0);
            input.key(code, false, 0);
        }

        [[nodiscard]] bool tooShort(Device device, int code) const {
            const auto found = channel.mHeld.find({device, code});
            return found != channel.mHeld.end() && framesDrawn() - found->second.frame < ShortestTouch;
        }

        void hold(Device device, int code, bool down, Input::Point at = {}) {
            auto& held = channel.mHeld;
            if (!down) {
                held.erase({device, code});
                return;
            }
            const auto [entry, added] = held.try_emplace({device, code});
            if (added) {
                entry->second.order = ++channel.mPressed;
                entry->second.frame = framesDrawn();
            }
            entry->second.by = shared_from_this();
            entry->second.at = at;
        }

        // 这个事件送完了就返回 true。
        bool deliver(const InputEvent& event) {
            switch (event.kind) {
            case Kind::Wait:
                if (!current.since) current.since = now;
                return now - *current.since >= Milliseconds(event.code);
            case Kind::Move:
                if (!ready(!input.pointerLocked(), "pointer_locked", "The game has locked the pointer: use look")) {
                    return false;
                }
                requireInFrame(event);
                input.move(event.x, event.y);
                return true;
            case Kind::Button:
                if (!arrived(event)) return false;
                if (!event.down && input.touching() && tooShort(Device::Button, event.code)) return false;
                input.button(event.code, event.down);
                hold(Device::Button, event.code, event.down);
                return true;
            case Kind::Look:
                if (!ready(
                        input.pointerLocked(),
                        "pointer_not_locked",
                        "The game does not have the pointer locked: a screen is open"
                    )) {
                    return false;
                }
                input.look(event.dx, event.dy);
                return true;
            case Kind::Wheel: {
                if (!arrived(event)) return false;
                // 引擎每个事件算一格，不看大小。
                const double total = event.dx + event.dy;
                const double left  = std::ceil(std::abs(total)) - (current.part - 1);
                if (left > 0) input.wheel(total > 0);
                ++current.part;
                return left <= 1;
            }
            case Kind::Key: {
                // 引擎停在触摸上时，按键打开的聊天框不接键盘。
                if (event.down && !input.fieldOpen() && textFollows() && !input.showMouse()) return false;
                hold(Device::Key, event.code, event.down);
                const int         mods  = event.mods.value_or(channel.heldModifiers());
                const auto* const key   = keyForCode(event.code);
                const char        typed = (mods & Shift) != 0 ? key->shifted : key->plain;
                const bool        types = typed != 0 && (mods & (Ctrl | Command | Option)) == 0;
                input.key(event.code, event.down, mods, std::string_view(&typed, types ? 1 : 0));
                return true;
            }
            case Kind::Text: {
                if (!typing(event)) return false;
                const auto& text  = event.text[static_cast<std::size_t>(current.part++)];
                const bool  typed = current.part == 1 && current.opener != 0; // 第一个字符已经在里面了
                if (text == "\n") {
                    press(Enter);
                } else if (text == "\b") {
                    press(Backspace);
                } else if (const auto rest = text.substr(typed ? 1 : 0); !rest.empty()) {
                    input.type(rest);
                }
                return current.part == std::ssize(event.text);
            }
            case Kind::Touch: {
                const bool down = channel.mHeld.contains({Device::Touch, event.code});
                if (down == (event.phase == Input::TouchPhase::Start)) {
                    throw Refused(
                        "touch_state",
                        down ? "This touch has started already" : "This touch has not started"
                    );
                }
                requireInFrame(event);
                const bool ends = event.phase == Input::TouchPhase::End;
                if (ends && tooShort(Device::Touch, event.code)) return false;
                input.touch(event.code, event.phase, event.x, event.y);
                hold(Device::Touch, event.code, !ends, {event.x, event.y});
                return true;
            }
            }
            return true;
        }

        InputChannel&                    channel;
        Input&                           input;
        std::atomic<std::size_t>         delivered{0};
        Progress                         current;
        std::optional<Clock::time_point> started;
        Clock::time_point                now;
    };

    struct InputChannel::Release : Job {
        InputChannel& channel;
        std::size_t   cancelled = 0;

        explicit Release(InputChannel& owner) : channel(owner) {}

        std::optional<Json> step() override {
            // 按着的每轮松开一个，全部松开之后才会轮到这里。
            return Json{
                {"protocol", Protocol},
                {"state", "completed"},
                {"released", channel.mReleasing},
                {"cancelled", cancelled}
            };
        }

        Json interrupted(std::string_view code) override {
            return failure(code, "The game window did not let go of the held inputs in time");
        }
    };

    void InputChannel::request(int client, const Json& params, const Reply& reply) {
        mLastRequest = Clock::now();
        try {
            Fields     fields(params, "params");
            const auto op = fields.string("op");
            if (op == "send") return send(client, fields, reply);
            if (op != "state" && op != "release_all") fields.refuse("must have the op state, send or release_all");
            fields.end();
            if (op == "state") {
                reply(state());
            } else {
                releaseAll(reply);
            }
        } catch (const InvalidRequest& error) {
            auto result = failure("invalid_request", error.what());
            if (error.index >= 0) result["index"] = error.index;
            reply(std::move(result));
        }
    }

    void InputChannel::send(int client, Fields& fields, const Reply& reply) {
        auto batch    = std::make_shared<Batch>(*this);
        batch->events = parseInputEvents(fields.array("events"));
        if (fields.has("timeout_ms")) batch->timeout = Milliseconds(fields.integer("timeout_ms", 100, 60'000));
        if (fields.has("settle_ms")) batch->settle = Milliseconds(fields.integer("settle_ms", 0, 10'000));
        if (fields.has("hold_ms")) batch->lease = Milliseconds(fields.integer("hold_ms", 100, 600'000));
        if (fields.has("hold")) {
            const auto hold     = fields.string("hold");
            batch->byConnection = hold == "connection";
            if (!batch->byConnection && hold != "lease") fields.refuse("must have the hold lease or connection");
        }
        fields.end();
        if (auto now = state(); now.contains("code")) return reply(std::move(now)); // 窗口还没建好

        batch->reply    = reply;
        batch->deadline = Clock::now() + batch->timeout;
        if (batch->byConnection) {
            auto& owned = mConnections[client];
            std::erase_if(owned, [](const auto& entry) { return entry.expired(); });
            owned.push_back(batch);
        }
        if (!mQueue.add(batch)) reply(failure("busy", "Too many batches are waiting"));
    }

    void InputChannel::releaseAll(const Reply& reply) {
        const auto job = std::make_shared<Release>(*this);
        mReleaseAll    = true; // 先记下按着什么，再结束批次
        job->cancelled = mQueue.interrupt("cancelled", [](const Job&) { return true; });
        job->reply     = reply;
        job->deadline  = Clock::now() + std::chrono::seconds(5);
        mQueue.add(job);
    }

    void InputChannel::disconnected(int client) {
        const auto owned = mConnections.extract(client);
        if (owned.empty()) return;
        std::vector<const Job*> batches;
        for (const auto& entry : owned.mapped()) {
            if (const auto batch = entry.lock()) {
                batch->over = true;
                batches.push_back(batch.get());
            }
        }
        mQueue.interrupt("cancelled", [&](const Job& job) {
            return std::ranges::find(batches, &job) != batches.end();
        });
    }

    void InputChannel::type(std::string text) {
        const auto batch = std::make_shared<Batch>(*this);
        batch->events.push_back({.kind = Kind::Text, .text = {std::move(text)}});
        batch->reply    = [](const Json&) {};
        batch->deadline = Clock::now() + batch->timeout;
        mQueue.add(batch);
    }

    void InputChannel::pass() {
        if (mReleaseAll.exchange(false)) {
            mReleasing = heldBy(nullptr);
            for (auto& [input, held] : mHeld) held.by->over = true;
        }
        const bool pointing =
            std::ranges::any_of(mHeld | std::views::keys, [](const auto& key) { return key.first != Device::Key; });
        mInput.reserved = pointing || mQueue.size() != 0;
        if (!releaseOne()) mQueue.pass();
        mHolding = !mHeld.empty();
        takeSnapshot();
    }

    // 松开最后按下的那个：它的批次提前结束了，客户端走了，或者租期内没有任何请求。没有要松开的返回 false。
    bool InputChannel::releaseOne() {
        const auto idle   = Clock::now() - mLastRequest.load();
        auto       latest = mHeld.end();
        for (auto entry = mHeld.begin(); entry != mHeld.end(); ++entry) {
            const auto& by  = *entry->second.by;
            const bool  due = by.over || (!by.byConnection && idle > by.lease);
            if (due && (latest == mHeld.end() || entry->second.order > latest->second.order)) latest = entry;
        }
        if (latest == mHeld.end()) return false;
        const auto [device, code] = latest->first;
        const auto at             = latest->second.at;
        mHeld.erase(latest);
        switch (device) {
        case Device::Key:
            mInput.key(code, false, heldModifiers());
            break;
        case Device::Button:
            mInput.button(code, false);
            break;
        case Device::Touch:
            mInput.touch(code, Input::TouchPhase::End, at.x, at.y);
            break;
        }
        return true;
    }

    void InputChannel::takeSnapshot() {
        const auto            metrics = mWindow.metrics();
        auto                  held    = heldBy(nullptr);
        const std::lock_guard lock(mMutex);
        mSnapshot = {
            .metrics   = metrics,
            .pointer   = mInput.pointer(),
            .focused   = mWindow.focused(),
            .minimized = mWindow.minimized(),
            .locked    = mInput.pointerLocked(),
            .field     = mInput.fieldOpen(),
            .touching  = mInput.touching(),
            .held      = std::move(held),
            .passes    = mSnapshot.passes + 1,
            .at        = Clock::now()
        };
    }

    Json InputChannel::state() const {
        const std::lock_guard lock(mMutex);
        const auto&           now = mSnapshot;
        if (now.passes == 0) return failure("window_not_ready", "The game window is still starting");
        return {
            {"protocol", Protocol},
            {"width", now.metrics.width},
            {"height", now.metrics.height},
            {"scale", now.metrics.scale},
            {"foreground", now.focused},
            {"minimized", now.minimized},
            {"pointer_locked", now.locked},
            {"mode", now.touching ? "touch" : "mouse"},
            {"text_field", now.field},
            {"pointer", {{"x", now.pointer.x}, {"y", now.pointer.y}}},
            {"held", now.held},
            {"queued", mQueue.size()},
            {"passes", now.passes},
            {"frames", framesDrawn()},
            {"age_ms", milliseconds(Clock::now() - now.at)}
        };
    }

    Json InputChannel::heldBy(const Batch* batch) const {
        Json result{{"keys", Json::array()}, {"buttons", Json::array()}, {"touches", Json::array()}};
        for (const auto& [input, held] : mHeld) {
            if (batch != nullptr && held.by.get() != batch) continue;
            const auto [device, code] = input;
            result[device == Device::Key ? "keys" : device == Device::Button ? "buttons" : "touches"].push_back(code);
        }
        return result;
    }

    int InputChannel::heldModifiers() const {
        const auto down = [this](int code, int modifier) {
            const bool held = mHeld.contains({Device::Key, code}) || mHeld.contains({Device::Key, code | RightSide});
            return held ? modifier : 0;
        };
        return down(16, Shift) | down(17, Ctrl) | down(18, Option);
    }
} // namespace runtime
