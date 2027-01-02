#include "window_channel.hpp"

#include <algorithm>
#include <chrono>

#include "../options.hpp"
#include "fields.hpp"

namespace runtime {
    namespace {
        constexpr int         MinSize     = 160;
        constexpr int         MaxSize     = 16384;
        constexpr int         MaxPosition = 32768;
        constexpr std::size_t MaxTitle    = 200;
        constexpr auto        Limit       = std::chrono::seconds(5);

        Json areaJson(const Placement::Area& area) {
            return {{"x", area.x}, {"y", area.y}, {"width", area.width}, {"height", area.height}};
        }

        Json describe(Window& window) {
            const auto place = window.placement();
            auto       state = areaJson(place.frame);
            state.update({
                {"protocol", 1},
                {"title_bar", place.titleBar},
                {"scale", window.metrics().scale},
                {"foreground", window.focused()},
                {"minimized", window.minimized()},
                {"topmost", place.topmost},
                {"fullscreen", place.fullscreen},
                {"background", options().background},
                {"display", place.display ? areaJson(*place.display) : Json{}},
            });
            return state;
        }

        // state 没有字段，返回空的。
        WindowChange parseChange(const Json& params) {
            Fields       fields(params, "params");
            WindowChange change;
            const auto   op = fields.string("op");
            if (op != "state" && op != "set") fields.refuse("must have the op state or set");
            if (op == "set") {
                const auto integer = [&](const char* name, std::optional<int>& value, int low, int high) {
                    if (fields.has(name)) value = fields.integer(name, low, high);
                };
                const auto boolean = [&](const char* name, std::optional<bool>& value) {
                    if (fields.has(name)) value = fields.boolean(name);
                };
                integer("width", change.width, MinSize, MaxSize);
                integer("height", change.height, MinSize, MaxSize);
                integer("x", change.x, -MaxPosition, MaxPosition);
                integer("y", change.y, -MaxPosition, MaxPosition);
                boolean("topmost", change.topmost);
                boolean("minimized", change.minimized);
                boolean("decorated", change.decorated);
                boolean("dock_icon", change.dockIcon);
                if (fields.has("title")) change.title = fields.string("title", MaxTitle);
                if (fields.has("opacity")) change.opacity = fields.number("opacity", 0, 1);
                if (fields.has("activate")) change.activate = fields.boolean("activate");
                if (fields.has("title_bar_color")) {
                    const auto& color = fields.array("title_bar_color");
                    if (color.size() != 3 || !std::ranges::all_of(color, [](const Json& part) {
                            return part.is_number_integer() && part >= 0 && part <= 255;
                        })) {
                        fields.refuse("must have three numbers from 0 to 255 in title_bar_color");
                    }
                    change.titleBarColor = color.get<std::array<int, 3>>();
                }
            }
            fields.end();
            if (change.activate && change.minimized == true) {
                fields.refuse("cannot have both activate and minimized");
            }
            return change;
        }
    } // namespace

    struct WindowChannel::Change : Job {
        Window&      window;
        WindowChange change;
        bool         changes = false; // 只是查看时为 false

        explicit Change(Window& target) : window(target) {}

        std::optional<Json> step() override {
            if (!changes) return describe(window);
            const auto now = Loop::Clock::now();
            if (!mApplied) {
                if (window.placement().fullscreen && (change.x || change.y || change.width || change.height)) {
                    return failure("fullscreen", "A fullscreen window has no size or position of its own");
                }
                window.change(change);
                mApplied = now;
                deadline = now + Limit;
                return std::nullopt;
            }
            // 系统过一会儿才报告新的大小和焦点，收进程序坞还有一段动画。
            const bool settled = (!change.activate || window.focused())
                              && (!change.minimized || window.minimized() == *change.minimized);
            if (now - *mApplied < std::chrono::milliseconds(settled ? 100 : 1500)) return std::nullopt;
            return describe(window);
        }

        Json interrupted(std::string_view code) override {
            return failure(code, "The game window did not react in time");
        }

    private:
        std::optional<Loop::Clock::time_point> mApplied;
    };

    void WindowChannel::request(const Json& params, const Reply& reply) {
        const auto job = std::make_shared<Change>(mWindow);
        try {
            job->change = parseChange(params);
        } catch (const InvalidRequest& error) {
            return reply(failure("invalid_request", error.what()));
        }
        job->changes  = params.size() > 1; // op 之外还有别的
        job->reply    = reply;
        job->deadline = Loop::Clock::now() + Limit;
        if (!mQueue.add(job)) reply(failure("busy", "Too many window requests are waiting"));
    }
} // namespace runtime
