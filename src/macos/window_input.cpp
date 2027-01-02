// macOS 上的输入注入。事件经启动器的控制通道进入游戏自己的窗口，系统看不到它们：
// 用户的鼠标不动，前台不变，后台窗口和多开同样可用。所以两种 delivery 走同一条路，
// focus、ime、restore_cursor 无事可做，look 在后台也能用。
// 步骤的展开方式、停顿、记账和错误码与 Windows 版（src/window_input.cpp）保持一致。
#include "mcdevtool/window_input.h"

#include "mcdevtool/launcher_control.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <csignal>
#include <iterator>
#include <mutex>
#include <ranges>
#include <thread>
#include <utility>

namespace MCDevTool::Input {
    namespace {
        using Clock = std::chrono::steady_clock;
        using Json  = nlohmann::json;
        using MacOS::ControlError;
        using MacOS::LauncherControl;

        constexpr int         SliceMs      = 20;    // 睡眠切片，保证守卫及时生效
        constexpr int         LockWaitMs   = 250;   // 输入互斥的等待上限
        constexpr int         RepeatGapMs  = 8;     // 重复按键之间的间隔
        constexpr int         DoubleGapMs  = 40;    // 双击两次按下之间的间隔
        constexpr int         HeldLeaseMs  = 60000; // leave_held 的租期上限，超时视为泄漏
        constexpr int         MaxFrameMs   = 50;    // 从停顿里最多扣掉这么多，游戏卡顿时不至于按得太短
        constexpr std::size_t MaxTextBytes = 4096;  // 启动器单个 text 事件的上限
        constexpr auto        StateTimeout = std::chrono::seconds(5);
        // 窗口线程卡住 5 秒启动器就会作答；一直不答说明进程已经没有反应。
        constexpr auto SendTimeout = std::chrono::seconds(20);

        // --- 键名 -> 启动器的 KeyCode ---

        struct KeyCode {
            std::string_view name;
            int              code;
        };

        constexpr int RightSide = 256; // 左右成对的键，右边那个加这一位

        // 字母和数字的编码就是大写 ASCII，不必列出。小键盘回车与主回车在启动器里是同一个键。
        constexpr KeyCode KeyCodes[]{
            {"backspace", 8},
            {"tab", 9},
            {"enter", 13},
            {"numpadenter", 13},
            {"shift", 16},
            {"rshift", 16 | RightSide},
            {"ctrl", 17},
            {"rctrl", 17 | RightSide},
            {"alt", 18},
            {"ralt", 18 | RightSide},
            {"capslock", 20},
            {"esc", 27},
            {"space", 32},
            {"pageup", 33},
            {"pagedown", 34},
            {"end", 35},
            {"home", 36},
            {"left", 37},
            {"up", 38},
            {"right", 39},
            {"down", 40},
            {"insert", 45},
            {"delete", 46},
            {"numpad0", 96},
            {"numpad1", 97},
            {"numpad2", 98},
            {"numpad3", 99},
            {"numpad4", 100},
            {"numpad5", 101},
            {"numpad6", 102},
            {"numpad7", 103},
            {"numpad8", 104},
            {"numpad9", 105},
            {"numpadplus", 107},
            {"numpadminus", 109},
            {"numpaddot", 110},
            {"numpadslash", 111},
            {"f1", 112},
            {"f2", 113},
            {"f3", 114},
            {"f4", 115},
            {"f5", 116},
            {"f6", 117},
            {"f7", 118},
            {"f8", 119},
            {"f9", 120},
            {"f10", 121},
            {"f11", 122},
            {"f12", 123},
            {"numlock", 144},
            {"scrolllock", 145},
            {"semicolon", 186},
            {"equal", 187},
            {"comma", 188},
            {"minus", 189},
            {"period", 190},
            {"slash", 191},
            {"grave", 192},
            {"bracketleft", 219},
            {"backslash", 220},
            {"bracketright", 221},
            {"apostrophe", 222},
        };

        int keyCode(std::string_view name) noexcept {
            if (name.size() == 1) {
                const char letter = name.front();
                return letter >= 'a' && letter <= 'z' ? letter - 'a' + 'A' : letter;
            }
            const auto found = std::ranges::find(KeyCodes, name, &KeyCode::name);
            return found == std::end(KeyCodes) ? 0 : found->code;
        }

        // --- 错误 ---

        std::unexpected<Error> fail(ErrorCode code, std::string message) {
            return std::unexpected(Error{code, std::move(message), {}});
        }

        constexpr std::string_view PointerHeld =
            "The game holds the pointer (in-world view), so absolute coordinates do not apply. "
            "Use look for camera motion, click without at for in-place clicks, or press esc first.";

        // 启动器拒绝输入的原因 -> 对外错误。message 为空时用启动器自己的说明。
        struct Refusal {
            std::string_view code;
            ErrorCode        error;
            std::string_view message;
        };

        constexpr Refusal Refusals[]{
            {"pointer_locked", ErrorCode::PointerModeMismatch, PointerHeld},
            {"pointer_not_locked",
             ErrorCode::PointerModeMismatch,
             "A screen is open, so the game does not hold the pointer and look does not turn the camera. "
             "Close the screen with esc first, or use move with coordinates."},
            {"no_text_field",
             ErrorCode::PartialFailure,
             "No text field of the game takes text now, so nothing was typed. Click one or open the chat first."},
            {"window_thread_timeout",
             ErrorCode::PartialFailure,
             "The game did not take the next input in time. It may be loading or frozen."},
            {"out_of_frame", ErrorCode::InvalidArgument, {}},
            {"invalid_request", ErrorCode::InvalidArgument, {}},
            {"busy", ErrorCode::Busy, "Another program is sending input to this game."},
            {"window_not_ready", ErrorCode::WindowNotFound, "The game window is still starting."},
            {"session_stopping", ErrorCode::GameExited, "The game is shutting down."},
        };

        // disconnected：通道断开时说明什么。批次开始前是还没有窗口，执行中是游戏退出了。
        Error toError(const ControlError& error, ErrorCode disconnected) {
            switch (error.kind) {
            case ControlError::Kind::NotConnected:
                return disconnected == ErrorCode::GameExited
                         ? Error{disconnected, "The game exited during the batch.", {}}
                         : Error{disconnected, "No Minecraft window was found for the game process.", {}};
            case ControlError::Kind::Timeout:
                return Error{ErrorCode::PartialFailure, "The game did not answer in time. It may be frozen.", {}};
            case ControlError::Kind::Rejected:
                break;
            }
            const auto found = std::ranges::find(Refusals, error.code, &Refusal::code);
            if (found == std::end(Refusals)) {
                return Error{ErrorCode::PartialFailure, "The launcher refused the input: " + error.message, {}};
            }
            return Error{found->error, std::string{found->message.empty() ? error.message : found->message}, {}};
        }

        // --- 窗口状态 ---

        struct State {
            WindowInfo window;
            bool       minimized = false;
        };

        std::expected<State, ControlError> readState(LauncherControl& control) {
            return control.call("input", {{"op", "state"}}, StateTimeout).transform([](const Json& state) {
                return State{
                    {
                        .width         = state.value("width", 0),
                        .height        = state.value("height", 0),
                        .foreground    = state.value("foreground", false),
                        .pointerLocked = state.value("pointer_locked", false),
                    },
                    state.value("minimized", false),
                };
            });
        }

        // --- 已按下未释放的输入 ---

        struct Held {
            std::string       name;
            Json              event; // 启动器事件，差 down 字段
            Clock::time_point since = Clock::now();
        };

        Held asHeld(const Key& key) { return Held{std::string{key.name}, {{"t", "key"}, {"code", keyCode(key.name)}}}; }

        Held asHeld(MouseButton button) {
            constexpr std::string_view names[]{"mouse:left", "mouse:right", "mouse:middle"};
            const auto                 index = static_cast<std::size_t>(button);
            return Held{std::string{names[index]}, {{"t", "button"}, {"button", index + 1}}};
        }

        Json heldEvent(const Held& held, bool down) {
            auto event    = held.event;
            event["down"] = down;
            return event;
        }

        void eraseMatch(std::vector<Held>& entries, const Held& held) {
            auto       reversed = entries | std::views::reverse;
            const auto found    = std::ranges::find(reversed, held.event, &Held::event);
            if (found != reversed.end()) entries.erase(std::prev(found.base()));
        }

        std::vector<std::string> namesOf(const std::vector<Held>& entries) {
            std::vector<std::string> names;
            std::ranges::transform(entries, std::back_inserter(names), &Held::name);
            return names;
        }

        // 到游戏的长连接，以及跨调用保留的按键。按着的键归连接所有：连接一断，启动器就全部松开，
        // 所以 mcdk 无论怎么退出都不会把键留在游戏里。只在持有输入互斥时访问，heldKeys 除外。
        class Channel {
        public:
            // 连上 pid 这个游戏并读取窗口状态。旧连接已断时重连一次。
            Result<State> open(int pid) {
                if (mPid != pid) {
                    close();
                    mPid = pid;
                }
                auto state = mControl ? readState(*mControl) : std::unexpected(ControlError{});
                if (!state && state.error().kind == ControlError::Kind::NotConnected) {
                    close();
                    auto control = LauncherControl::connect(pid);
                    if (!control) {
                        return std::unexpected(toError(control.error(), ErrorCode::WindowNotFound));
                    }
                    mControl = std::move(*control);
                    state    = readState(*mControl);
                }
                return std::move(state).transform_error([](const ControlError& error) {
                    return toError(error, ErrorCode::WindowNotFound);
                });
            }

            // 在一次请求里按顺序投递，每个窗口循环投递一个事件；全部被游戏取走后才返回。
            // 返回花掉的毫秒数。
            Result<int> send(Json events) {
                if (!mControl) {
                    return std::unexpected(toError({}, ErrorCode::GameExited));
                }
                const Json request{{"op", "send"}, {"events", std::move(events)}, {"hold", "connection"}};
                const auto answer = mControl->call("input", request, SendTimeout);
                if (!answer) {
                    if (answer.error().kind != ControlError::Kind::Rejected) {
                        close(); // 不知道投递到哪了：断开连接，启动器会取消剩下的并松开按键
                    }
                    return std::unexpected(toError(answer.error(), ErrorCode::GameExited));
                }
                return answer->value("elapsed_ms", 0);
            }

            bool restore() {
                return mControl
                    && mControl->call("window", {{"op", "set"}, {"minimized", false}}, StateTimeout).has_value();
            }

            // 逆序松开，返回按下顺序的名字。发不出去也算松开了：连接随之关闭。
            std::vector<std::string> release(std::vector<Held>& entries) {
                auto released = namesOf(entries);
                Json events   = Json::array();
                for (const auto& entry : entries | std::views::reverse) {
                    events.push_back(heldEvent(entry, false));
                }
                entries.clear();
                if (!events.empty() && !send(std::move(events))) {
                    close();
                }
                return released;
            }

            std::vector<std::string> releaseKept() {
                auto entries = take([](const Held&) { return true; });
                return release(entries);
            }

            // 超过租期仍未释放的保留输入按泄漏处理：卡住的 shift 会让此后的操作都是错的。
            std::vector<std::string> releaseExpired() {
                const auto limit   = Clock::now() - std::chrono::milliseconds(HeldLeaseMs);
                auto       entries = take([limit](const Held& held) { return held.since <= limit; });
                return release(entries);
            }

            void keep(std::vector<Held>& entries) {
                const std::lock_guard lock{mKeptMutex};
                for (auto& entry : entries) { // 重复按住同一个键不应留下两条
                    eraseMatch(mKept, entry);
                    mKept.push_back(std::move(entry));
                }
                entries.clear();
            }

            void forget(const Held& held) {
                const std::lock_guard lock{mKeptMutex};
                eraseMatch(mKept, held);
            }

            std::vector<std::string> keptNames() {
                const std::lock_guard lock{mKeptMutex};
                return namesOf(mKept);
            }

        private:
            void close() {
                mControl.reset();
                (void)take([](const Held&) { return true; });
            }

            std::vector<Held> take(auto&& which) {
                const std::lock_guard lock{mKeptMutex};
                std::vector<Held>     taken;
                std::erase_if(mKept, [&](Held& held) {
                    const bool chosen = which(held);
                    if (chosen) taken.push_back(held);
                    return chosen;
                });
                return taken;
            }

            int                            mPid = 0;
            std::optional<LauncherControl> mControl;
            std::mutex                     mKeptMutex;
            std::vector<Held>              mKept;
        };

        Channel& channel() {
            static Channel shared;
            return shared;
        }

        // 批次内按下的输入。任何退出路径（正常、报错、异常）都由析构逆序释放。
        struct Ledger {
            std::vector<Held> entries;

            Ledger()                         = default;
            Ledger(const Ledger&)            = delete;
            Ledger& operator=(const Ledger&) = delete;
            ~Ledger() { (void)channel().release(entries); }
        };

        // --- 执行上下文与守卫 ---

        struct Runtime {
            int               pid = 0;
            WindowInfo        window;
            const Options&    options;
            Clock::time_point deadline;
            Ledger&           ledger;
            int               sinceLastMs = 0; // 等启动器作答时，最后一个事件已经过去的时间
        };

        Result<void> guard(const Runtime& runtime) {
            if (Clock::now() >= runtime.deadline) {
                return fail(ErrorCode::DeadlineExceeded, "The input batch exceeded its time budget.");
            }
            if (::kill(runtime.pid, 0) != 0) {
                return fail(ErrorCode::GameExited, "The game exited during the batch.");
            }
            return {};
        }

        // 停到距最后一个事件 milliseconds 为止。分片休眠，长按期间守卫依然按时生效。
        // dry_run 下不消耗真实时间。
        Result<void> settle(Runtime& runtime, int milliseconds) {
            milliseconds       -= std::exchange(runtime.sinceLastMs, 0);
            const auto   until  = Clock::now() + std::chrono::milliseconds(runtime.options.dryRun ? 0 : milliseconds);
            Result<void> result{};
            while (result.has_value() && Clock::now() < until) {
                result = guard(runtime);
                std::this_thread::sleep_for(
                    std::min<Clock::duration>(until - Clock::now(), std::chrono::milliseconds(SliceMs))
                );
            }
            return result;
        }

        // --- 投递 ---

        // 合在一次请求里的若干事件。启动器每个窗口循环投递一个，游戏取走最后一个之后才作答：
        // 事件各自落在不同的帧上，而请求越少，等回答花掉的帧也越少。
        class Burst {
        public:
            explicit Burst(Runtime& runtime) : mRuntime(runtime) {}

            Burst& add(Json event) {
                mEvents.push_back(std::move(event));
                return *this;
            }

            Burst& move(std::optional<Pixel> at) {
                return at ? add({{"t", "move"}, {"x", at->x}, {"y", at->y}}) : *this;
            }

            Burst& press(const Held& target) { return change(target, true); }
            Burst& release(const Held& target) { return change(target, false); }

            // 按下顺序进入，逆序退出。
            Burst& press(std::span<const Key> keys) {
                for (const auto& key : keys) press(asHeld(key));
                return *this;
            }

            Burst& release(std::span<const Key> keys) {
                for (const auto& key : keys | std::views::reverse) release(asHeld(key));
                return *this;
            }

            // 成功之后才记账：请求失败时，其中按下的键由启动器松开。
            Result<void> send() {
                if (mEvents.empty() || mRuntime.options.dryRun) return {};
                const auto count = static_cast<int>(mEvents.size());
                return channel().send(std::move(mEvents)).transform([&](int elapsed) {
                    mRuntime.sinceLastMs = std::min(elapsed / count, MaxFrameMs);
                    for (const auto& [target, down] : mChanges) {
                        if (down) {
                            mRuntime.ledger.entries.push_back(target);
                        } else { // 本批次的账和跨调用保留的账都要销
                            eraseMatch(mRuntime.ledger.entries, target);
                            channel().forget(target);
                        }
                    }
                });
            }

        private:
            Burst& change(const Held& target, bool down) {
                mChanges.emplace_back(target, down);
                return add(heldEvent(target, down));
            }

            Runtime&                           mRuntime;
            Json                               mEvents = Json::array();
            std::vector<std::pair<Held, bool>> mChanges;
        };

        // 修饰键包住主键或鼠标键，长按由 hold_ms 表达。action=down 只按下不释放，交给后续步骤或 leave_held。
        Result<void> strike(
            Runtime&             runtime,
            std::optional<Pixel> at,
            std::span<const Key> modifiers,
            const Held&          target,
            PressAction          action,
            int                  holdMs
        ) {
            Burst begin{runtime};
            begin.move(at).press(modifiers);
            if (action == PressAction::Down) return begin.press(target).release(modifiers).send();
            if (action == PressAction::Up) return begin.release(target).release(modifiers).send();

            auto result = begin.press(target).send();
            if (action == PressAction::Double) {
                result = result.and_then([&] { return settle(runtime, holdMs); })
                             .and_then([&] { return Burst{runtime}.release(target).send(); })
                             .and_then([&] { return settle(runtime, DoubleGapMs); })
                             .and_then([&] { return Burst{runtime}.press(target).send(); });
            }
            return result.and_then([&] { return settle(runtime, holdMs); }).and_then([&] {
                return Burst{runtime}.release(target).release(modifiers).send();
            });
        }

        // --- 坐标 ---

        // 百分比 -> 游戏画面像素，与截图一致。越界即刻拒绝，并把实际尺寸写进错误里。
        Result<Pixel> toClient(const Runtime& runtime, Point point) {
            const auto& window = runtime.window;
            const Pixel pixel{
                static_cast<int>(std::lround(point.x * window.width)),
                static_cast<int>(std::lround(point.y * window.height))
            };
            if (pixel.x >= 0 && pixel.y >= 0 && pixel.x < window.width && pixel.y < window.height) {
                return pixel;
            }
            return fail(
                ErrorCode::InvalidArgument,
                "Coordinate (" + std::to_string(point.x) + ", " + std::to_string(point.y)
                    + ") is outside the 0.0-1.0 range of the " + std::to_string(window.width) + "x"
                    + std::to_string(window.height) + " client area."
            );
        }

        Result<std::optional<Pixel>> resolve(const Runtime& runtime, const std::optional<Point>& at) {
            if (!at) return std::optional<Pixel>{};
            return toClient(runtime, *at).transform([](Pixel pixel) { return std::optional<Pixel>{pixel}; });
        }

        // --- 文字 ---

        // 换行统一成 \n，它相当于回车；其余控制字符不是打出来的。
        Result<std::string> typeable(const std::string& utf8) {
            std::string text;
            for (std::size_t index = 0; index < utf8.size(); ++index) {
                const char character = utf8[index];
                if (character == '\r') {
                    if (index + 1 == utf8.size() || utf8[index + 1] != '\n') text += '\n';
                } else if (static_cast<unsigned char>(character) < 0x20 && character != '\n') {
                    return fail(
                        ErrorCode::InvalidArgument,
                        "The text value contains a control character. Use a key step for keys such as tab."
                    );
                } else {
                    text += character;
                }
            }
            return text;
        }

        // text 开头不超过 MaxTextBytes 的一段，不从一个字的中间切开。
        std::string_view leadingPiece(std::string_view text) {
            auto length = std::min(text.size(), MaxTextBytes);
            while (length < text.size() && (static_cast<unsigned char>(text[length]) & 0xC0) == 0x80) {
                --length;
            }
            return text.substr(0, length);
        }

        // --- 步骤执行：每种步骤一个重载，由 std::visit 穷尽分发 ---

        struct Runner {
            using Outcome = Result<std::optional<Pixel>>;

            Runtime& runtime;

            static Outcome at(std::optional<Pixel> where, Result<void> result) {
                return std::move(result).transform([where] { return where; });
            }

            Outcome operator()(const MoveStep& step) const {
                return resolve(runtime, step.at).and_then([&](std::optional<Pixel> where) {
                    return at(where, Burst{runtime}.move(where).send());
                });
            }

            Outcome operator()(const ClickStep& step) const {
                return resolve(runtime, step.at).and_then([&](std::optional<Pixel> where) {
                    return at(
                        where,
                        strike(runtime, where, step.modifiers, asHeld(step.button), step.action, step.holdMs)
                    );
                });
            }

            // 拖拽必须产生中间移动事件：Minecraft 的分发式拖拽按经过的格子判定，
            // 只有起点和终点两个事件会被当成一次普通点击。
            Outcome operator()(const DragStep& step) const {
                const auto from = toClient(runtime, step.from);
                const auto to   = toClient(runtime, step.to);
                if (!from) return std::unexpected(from.error());
                if (!to) return std::unexpected(to.error());

                const auto button = asHeld(step.button);
                const int  total  = std::max(step.segments, 1);
                Burst      glide{runtime};
                for (int part = 1; part <= total; ++part) {
                    glide.move(
                        Pixel{
                            from->x + (to->x - from->x) * part / total,
                            from->y + (to->y - from->y) * part / total,
                        }
                    );
                }
                return at(
                    *to,
                    Burst{runtime}
                        .move(*from)
                        .press(step.modifiers)
                        .press(button)
                        .send()
                        // 先停顿，游戏才会把按下判定落在起点上；松开前再停顿，终点才会收到悬停
                        .and_then([&] { return settle(runtime, step.holdMs); })
                        .and_then([&] { return glide.send(); })
                        .and_then([&] { return settle(runtime, step.holdMs); })
                        .and_then([&] { return Burst{runtime}.release(button).release(step.modifiers).send(); })
                );
            }

            Outcome operator()(const ScrollStep& step) const {
                return resolve(runtime, step.at).and_then([&](std::optional<Pixel> where) {
                    Burst burst{runtime};
                    burst.move(where).press(step.modifiers);
                    if (step.amount != 0) { // 启动器把它拆成一格一个事件，游戏按事件计数
                        burst.add({{"t", "wheel"}, {step.axis == ScrollAxis::Horizontal ? "dx" : "dy", step.amount}});
                    }
                    return at(where, burst.release(step.modifiers).send());
                });
            }

            // 相对位移，累计取整避免分段丢失精度。
            Outcome operator()(const LookStep& step) const {
                const int total = std::max(step.segments, 1);
                long long sentX = 0;
                long long sentY = 0;
                Burst     burst{runtime};
                for (int part = 1; part <= total; ++part) {
                    const long long targetX = std::llround(step.dx * part / total);
                    const long long targetY = std::llround(step.dy * part / total);
                    burst.add({{"t", "look"}, {"dx", targetX - sentX}, {"dy", targetY - sentY}});
                    sentX = targetX;
                    sentY = targetY;
                }
                return at({}, burst.send());
            }

            Outcome operator()(const TurnStep& step) const {
                if (!runtime.options.turn) {
                    return fail(ErrorCode::Unsupported, "turn needs a connection to the game, which is not available.");
                }
                if (!runtime.options.dryRun) {
                    if (auto error = runtime.options.turn(step)) {
                        return fail(ErrorCode::Internal, "turn failed: " + *error);
                    }
                }
                return std::optional<Pixel>{};
            }

            Outcome operator()(const KeyStep& step) const {
                if (step.keys.empty()) return fail(ErrorCode::InvalidArgument, "A key step requires at least one key.");

                // 组合键：前置键作为修饰键按住，最后一个键承担实际动作。down 和 up 对每个键都生效。
                const std::span<const Key> keys{step.keys};
                const auto                 once = [&] {
                    switch (step.action) {
                    case PressAction::Down:
                        return Burst{runtime}.press(keys).send();
                    case PressAction::Up:
                        return Burst{runtime}.release(keys).send();
                    default:
                        return strike(
                            runtime,
                            {},
                            keys.first(keys.size() - 1),
                            asHeld(keys.back()),
                            step.action,
                            step.holdMs
                        );
                    }
                };
                Result<void> result{};
                for (int count = 0; count < std::max(step.repeat, 1) && result.has_value(); ++count) {
                    result = once().and_then([&] { return settle(runtime, RepeatGapMs); });
                }
                return at({}, std::move(result));
            }

            Outcome operator()(const TextStep& step) const {
                const auto text = typeable(step.value);
                if (!text) return std::unexpected(text.error());

                Result<void> result{};
                for (std::string_view rest = *text; !rest.empty() && result.has_value();) {
                    const auto piece = leadingPiece(rest);
                    result           = Burst{runtime}.add({{"t", "text"}, {"s", piece}}).send();
                    rest.remove_prefix(piece.size());
                }
                return at({}, std::move(result));
            }

            Outcome operator()(const WaitStep& step) const { return at({}, settle(runtime, step.ms)); }
        };

        int elapsedMs(Clock::time_point since) {
            return static_cast<int>(
                std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now() - since).count()
            );
        }

        Result<void> execute(Runtime& runtime, std::span<const Step> steps, Report& report) {
            Result<void> result{};
            for (std::size_t index = 0; index < steps.size() && result.has_value(); ++index) {
                const auto started = Clock::now();
                result             = guard(runtime)
                             .and_then([&] { return std::visit(Runner{runtime}, steps[index]); })
                             .transform([&](std::optional<Pixel> at) {
                                 report.steps.push_back({index, stepName(steps[index]), at, elapsedMs(started)});
                                 report.executed = index + 1;
                             })
                             .and_then([&] { return settle(runtime, runtime.options.stepDelayMs); });
            }
            return result;
        }

        // --- 前置检查 ---

        // 指针被游戏独占时坐标没有意义。但前面的步骤可能会打开界面（按 e、按 t），
        // 那种批次放行，到那一步仍被独占时由启动器拒绝。
        bool pointerHeldAtFirstCoordinate(std::span<const Step> steps) {
            const auto first = std::ranges::find_if(steps, &stepUsesAbsoluteCoords);
            return first != steps.end() && std::none_of(steps.begin(), first, [](const Step& step) {
                       return !std::holds_alternative<LookStep>(step) && !std::holds_alternative<TurnStep>(step)
                           && !std::holds_alternative<ScrollStep>(step);
                   });
        }

        Result<WindowInfo> prepare(int pid, std::span<const Step> steps, const Options& options) {
            // 进程号还没有时先挡住，否则会连上别的东西。
            if (pid <= 0) {
                return fail(ErrorCode::WindowNotFound, "The game process id is not set, so no game window exists yet.");
            }
            auto state = channel().open(pid);
            if (!state) return std::unexpected(state.error());

            if (state->minimized) {
                if (!options.restoreIfMinimized) {
                    return fail(
                        ErrorCode::WindowMinimized,
                        "The game window is minimized and restore_if_minimized is off."
                    );
                }
                if (channel().restore()) state = channel().open(pid);
                if (!state || state->minimized) {
                    return fail(ErrorCode::WindowMinimized, "The game window could not be restored.");
                }
            }
            if (state->window.width <= 0 || state->window.height <= 0) {
                return fail(ErrorCode::WindowMinimized, "The game window client area is empty.");
            }
            if (state->window.pointerLocked && pointerHeldAtFirstCoordinate(steps)) {
                return fail(ErrorCode::PointerModeMismatch, std::string{PointerHeld});
            }
            return state->window;
        }

        // --- 批次串行化 ---

        using Lock = std::unique_lock<std::timed_mutex>;

        Result<Lock> acquireLock() {
            static std::timed_mutex mutex;
            Lock                    lock{mutex, std::defer_lock};
            if (!lock.try_lock_for(std::chrono::milliseconds(LockWaitMs))) {
                return fail(ErrorCode::Busy, "Another input batch is still running.");
            }
            return lock;
        }
    } // namespace

    Result<Report> run(int pid, std::span<const Step> steps, const Options& options) {
        return acquireLock().and_then([&]([[maybe_unused]] Lock lock) -> Result<Report> {
            Report report;
            report.total  = steps.size();
            report.dryRun = options.dryRun;
            // 先回收超租的保留输入：即使这次调用随后失败，泄漏的按键也已经放开了。
            report.released = channel().releaseExpired();

            return prepare(pid, steps, options)
                .and_then([&](const WindowInfo& window) -> Result<Report> {
                    report.window = window;

                    Ledger  ledger;
                    Runtime runtime{
                        pid,
                        window,
                        options,
                        Clock::now() + std::chrono::milliseconds(options.budgetMs),
                        ledger,
                    };

                    // 副作用记账只有这一处：无论成功还是失败，报告都说明停在哪一步、
                    // 哪些输入已被释放、哪些仍然按着。
                    auto outcome = execute(runtime, steps, report);
                    if (options.leaveHeld && outcome.has_value()) {
                        channel().keep(ledger.entries);
                    } else {
                        std::ranges::move(channel().release(ledger.entries), std::back_inserter(report.released));
                    }
                    report.held = channel().keptNames();

                    return outcome.transform([&] { return std::move(report); });
                })
                .transform_error([&](Error error) {
                    error.progress = std::move(report);
                    return error;
                });
        });
    }

    // 查询用自己的连接，批次执行期间也能问。
    Result<WindowInfo> inspect(int pid) {
        if (pid <= 0) {
            return fail(ErrorCode::WindowNotFound, "The game process id is not set, so no game window exists yet.");
        }
        return LauncherControl::connect(pid)
            .and_then([](LauncherControl control) { return readState(control); })
            .transform_error([](const ControlError& error) { return toError(error, ErrorCode::WindowNotFound); })
            .and_then([](const State& state) -> Result<WindowInfo> {
                if (state.minimized) {
                    return fail(ErrorCode::WindowMinimized, "The game window is minimized.");
                }
                return state.window;
            });
    }

    // 释放没有前置条件：通道不在时，启动器早已松开了属于它的按键。
    Result<Report> releaseHeld(int pid) {
        return acquireLock().and_then([&]([[maybe_unused]] Lock lock) -> Result<Report> {
            Report report;
            report.released = channel().releaseKept();
            if (const auto window = inspect(pid)) {
                report.window = *window;
            }
            return report;
        });
    }

    std::vector<std::string> heldKeys() { return channel().keptNames(); }
} // namespace MCDevTool::Input
