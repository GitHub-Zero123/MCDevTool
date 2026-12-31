// 截图、键鼠、窗口样式和界面重载在 macOS 上都经启动器的控制通道完成。
// 这里在本进程里开一个假的启动器，逐条核对发出的请求和对各种回答的处理，不需要游戏。
#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <functional>
#include <future>
#include <iostream>
#include <map>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include <CoreGraphics/CoreGraphics.h>
#include <ImageIO/ImageIO.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <unistd.h>

#include <mcdevtool/env.h>
#include <mcdevtool/style.h>
#include <mcdevtool/window_input.h>
#include <nlohmann/json.hpp>

#include "mcdevtool/launcher_control.h"

namespace fs    = std::filesystem;
namespace Input = MCDevTool::Input;
using Json      = nlohmann::json;
using MCDevTool::MacOS::ControlError;
using MCDevTool::MacOS::LauncherControl;
using namespace std::chrono_literals;

namespace {
    namespace Style = MCDevTool::Style; // 放在里面：系统头文件在全局定义了同名类型

    int failures = 0;

    void check(bool condition, const std::string& what) {
        if (!condition) {
            ++failures;
            std::cerr << "FAILED: " << what << '\n';
        }
    }

    const int Self = static_cast<int>(::getpid());

    // 假的启动器：真的 socket、真的控制文件，回答由各个测试决定。
    class FakeLauncher {
    public:
        using Handler = std::function<Json(const Json& params)>;

        explicit FakeLauncher(const fs::path& data) : mMetadata(data / "python-control.json") {
            char folder[]    = "/tmp/mcdk-test-XXXXXX";
            mFolder          = ::mkdtemp(folder);
            const auto  path = mFolder / "control.sock";
            sockaddr_un address{};
            address.sun_family = AF_UNIX;
            std::strcpy(address.sun_path, path.c_str());
            mListener = ::socket(AF_UNIX, SOCK_STREAM, 0);
            ::bind(mListener, reinterpret_cast<sockaddr*>(&address), sizeof(address));
            ::listen(mListener, 8);
            publish({{"pid", Self}, {"protocol", 1}, {"socket", path.string()}});

            on("input", [this](const Json& params) { return input(params); });
            on("window", [this](const Json& params) { return window(params); });
            on("screenshot", [this](const Json& params) { return screenshot(params); });
            mAccepting = std::thread([this] { acceptLoop(); });
        }

        ~FakeLauncher() {
            ::shutdown(mListener, SHUT_RDWR);
            ::close(mListener);
            mAccepting.join();
            disconnectAll();
            for (auto& client : mClients) client.join();
            fs::remove_all(mFolder);
            fs::remove(mMetadata);
        }

        void publish(const Json& control, mode_t mode = 0600) {
            fs::remove(mMetadata);
            std::ofstream(mMetadata) << control;
            ::chmod(mMetadata.c_str(), mode);
        }

        void on(const std::string& method, Handler handler) {
            const std::lock_guard lock{mMutex};
            mHandlers[method] = std::move(handler);
        }

        void disconnectAll() {
            const std::lock_guard lock{mMutex};
            for (const int client : mSockets) ::shutdown(client, SHUT_RDWR);
        }

        // 到目前为止投递给游戏的事件，取走后清空。
        std::vector<Json> takeEvents() {
            const std::lock_guard lock{mMutex};
            return std::exchange(events, {});
        }

        std::vector<Json> requests(const std::string& method) {
            const std::lock_guard lock{mMutex};
            std::vector<Json>     found;
            for (const auto& [name, params] : mRequests) {
                if (name == method) found.push_back(params);
            }
            return found;
        }

        [[nodiscard]] fs::path folder() const { return mFolder; }

        // 游戏窗口的样子。
        std::atomic<bool> pointerLocked = false;
        std::atomic<bool> minimized     = false;
        std::atomic<bool> restores      = true;
        std::atomic<int>  busyShots     = 0;
        std::string       refuseType; // 遇到这种事件时拒绝
        std::string       refuseCode;
        Json              placement = {
            {"protocol", 1},
            {"x", 40},
            {"y", 60},
            {"width", 720},
            {"height", 480},
            {"title_bar", 28},
            {"scale", 2.0},
            {"minimized", false},
            {"display", {{"x", 0}, {"y", 33}, {"width", 1512}, {"height", 900}}}
        };
        int               width    = 1440;
        int               height   = 939; // 奇数，换算时的取整才测得到
        double            pointerX = 720;
        double            pointerY = 300;
        std::string       mode     = "touch"; // 刚启动时是触屏模式，没有指针
        std::vector<Json> events;

    private:
        Json input(const Json& params) {
            if (params["op"] == "state") {
                return {
                    {"protocol", 1},
                    {"width", width},
                    {"height", height},
                    {"scale", 2.0},
                    {"foreground", false},
                    {"minimized", minimized.load()},
                    {"pointer_locked", pointerLocked.load()},
                    {"mode", mode},
                    {"pointer", {{"x", pointerX}, {"y", pointerY}}}
                };
            }
            check(params["op"] == "send" && params["hold"] == "connection", "按键归连接所有");
            const std::lock_guard lock{mMutex};
            std::size_t           delivered = 0;
            for (const auto& event : params["events"]) {
                const bool locked = pointerLocked && (event["t"] == "move" || event.contains("x"));
                if (locked || event["t"] == refuseType) {
                    return {
                        {"state", "failed"},
                        {"code", locked ? "pointer_locked" : refuseCode},
                        {"message", "refused by the test"},
                        {"delivered", delivered}
                    };
                }
                events.push_back(event);
                ++delivered;
                if (event == Json{{"t", "key"}, {"code", 'E'}, {"down", true}}) {
                    pointerLocked = false; // 打开背包，指针随之放开
                }
            }
            return {{"state", "completed"}, {"delivered", delivered}, {"elapsed_ms", 5}};
        }

        Json window(const Json& params) {
            if (params["op"] == "set") {
                for (const auto* key : {"x", "y", "width", "height"}) {
                    if (params.contains(key)) placement[key] = params[key];
                }
                if (params.contains("minimized") && restores) minimized = params["minimized"].get<bool>();
            }
            return placement;
        }

        // 左上红、右上绿、左下蓝、右下白。
        Json screenshot(const Json& params) {
            const auto id   = params["request_id"].get<std::string>();
            const auto file = mFolder / ("screenshot-" + id + ".rgba");
            if (params["op"] == "release") {
                fs::remove(file);
                return {{"state", "released"}};
            }
            if (params["op"] == "capture") {
                if (busyShots-- > 0) return {{"state", "failed"}, {"code", "busy"}};
                return {{"state", "queued"}};
            }
            std::ofstream output(file, std::ios::binary);
            for (int row = height - 1; row >= 0; --row) {
                for (int column = 0; column < width; ++column) {
                    const bool right  = column >= width / 2;
                    const bool bottom = row >= height / 2;
                    const char pixel[]{
                        static_cast<char>(right == bottom ? 255 : 0),
                        static_cast<char>(right ? 255 : 0),
                        static_cast<char>(bottom ? 255 : 0),
                        0, // 透明度不该影响结果
                    };
                    output.write(pixel, 4);
                }
            }
            return {{"state", "completed"}, {"width", width}, {"height", height}};
        }

        void acceptLoop() {
            while (true) {
                const int client = ::accept(mListener, nullptr, nullptr);
                if (client < 0) return;
                const std::lock_guard lock{mMutex};
                mSockets.push_back(client);
                mClients.emplace_back([this, client] { serve(client); });
            }
        }

        void serve(int client) {
            std::string received;
            char        buffer[4096];
            while (true) {
                const auto count = ::read(client, buffer, sizeof(buffer));
                if (count <= 0) break;
                received.append(buffer, static_cast<std::size_t>(count));
                for (auto end = received.find('\n'); end != std::string::npos; end = received.find('\n')) {
                    const auto request = Json::parse(received.substr(0, end));
                    received.erase(0, end + 1);
                    const auto method = request["method"].get<std::string>();
                    Handler    handler;
                    {
                        const std::lock_guard lock{mMutex};
                        mRequests.emplace_back(method, request["params"]);
                        if (const auto found = mHandlers.find(method); found != mHandlers.end())
                            handler = found->second;
                    }
                    Json answer{{"id", request["id"]}};
                    if (!handler) {
                        answer["error"] = {{"code", -32601}, {"message", "Method not found"}, {"data", nullptr}};
                    } else if (auto result = handler(request["params"]); result.is_null()) {
                        continue; // 不回答
                    } else {
                        answer["result"] = std::move(result);
                    }
                    const auto line = answer.dump() + "\n";
                    (void)::write(client, line.data(), line.size());
                }
            }
            const std::lock_guard lock{mMutex};
            std::erase(mSockets, client);
            ::close(client);
        }

        fs::path                                  mMetadata;
        fs::path                                  mFolder;
        int                                       mListener = -1;
        std::thread                               mAccepting;
        std::mutex                                mMutex;
        std::vector<int>                          mSockets;
        std::vector<std::thread>                  mClients;
        std::map<std::string, Handler>            mHandlers;
        std::vector<std::pair<std::string, Json>> mRequests;
    };

    // --- 控制通道 ---

    void testConnection(FakeLauncher& launcher, const fs::path& data) {
        const auto refused = [] {
            const auto control = LauncherControl::connect(Self);
            return !control && control.error().kind == ControlError::Kind::NotConnected;
        };
        const Json real = Json::parse(std::ifstream(data / "python-control.json"));

        check(LauncherControl::connect(Self).has_value(), "连得上自己的游戏");
        check(!LauncherControl::connect(Self + 1) && !LauncherControl::connect(0), "不连别的进程");
        auto other   = real;
        other["pid"] = Self + 1;
        launcher.publish(other);
        check(refused(), "上次崩溃留下的控制文件不算数");
        launcher.publish(real, 0644);
        check(refused(), "别人能读到的控制文件不可信");
        other             = real;
        other["protocol"] = 2;
        launcher.publish(other);
        check(refused(), "不认识的协议版本不连");
        launcher.publish("not json");
        check(refused(), "写坏的控制文件不报错");
        launcher.publish(real);

        auto control = LauncherControl::connect(Self);
        launcher.on("slow", [](const Json&) -> Json {
            std::this_thread::sleep_for(150ms);
            return {{"value", 1}};
        });
        const auto late = control->call("slow", Json::object(), 30ms);
        check(!late && late.error().kind == ControlError::Kind::Timeout, "时限到了就返回");
        launcher.on("fast", [](const Json&) -> Json { return {{"value", 2}}; });
        const auto next = control->call("fast", Json::object(), 2s);
        check(next && (*next)["value"] == 2, "迟到的回答不会当成下一个请求的");

        launcher.on("no", [](const Json&) -> Json {
            return {{"state", "failed"}, {"code", "why"}, {"message", "text"}};
        });
        const auto rejected = control->call("no", Json::object(), 2s);
        check(
            !rejected && rejected.error().kind == ControlError::Kind::Rejected && rejected.error().code == "why"
                && rejected.error().message == "text",
            "启动器的拒绝带着原因"
        );

        launcher.disconnectAll();
        const auto closed = control->call("fast", Json::object(), 2s);
        check(!closed && closed.error().kind == ControlError::Kind::NotConnected, "游戏退出后马上知道");
    }

    void testPython(FakeLauncher& launcher) {
        std::atomic<int> polls = 0;
        launcher.on("submit", [](const Json& params) -> Json {
            return {{"request_id", params["request_id"]}, {"state", "queued"}};
        });
        launcher.on("result", [&polls](const Json&) -> Json {
            if (++polls < 3) return {{"state", "running"}};
            return {{"state", "completed"}, {"value", 7}};
        });
        launcher.on("release", [](const Json&) -> Json { return {{"state", "released"}}; });
        auto       control   = LauncherControl::connect(Self);
        const auto value     = control->callPython("a", "b", Json::array({1}), 2s);
        const auto submitted = launcher.requests("submit");
        check(
            value && *value == 7 && submitted.size() == 1 && submitted[0]["command"]["module_name"] == "a"
                && submitted[0]["command"]["func_name"] == "b" && submitted[0]["command"]["args"][0] == 1,
            "等到执行完，取回返回值"
        );
        check(launcher.requests("release").size() == 1, "取完结果就让启动器忘掉请求");

        launcher.on("result", [](const Json&) -> Json {
            return {{"state", "failed"}, {"error", "Python bridge rejected the call"}};
        });
        const auto refused = control->callPython("a", "b", Json::array(), 2s);
        check(!refused && refused.error().message == "Python bridge rejected the call", "引擎拒绝时带着原因");

        launcher.on("result", [](const Json&) -> Json { return {{"state", "queued"}}; });
        launcher.on("cancel", [](const Json&) -> Json { return {{"state", "cancelled"}}; });
        const auto waited = control->callPython("a", "b", Json::array(), 80ms);
        check(
            !waited && waited.error().kind == ControlError::Kind::Timeout && launcher.requests("cancel").size() == 1,
            "等不到执行就撤回请求"
        );
    }

    void testUiReload(FakeLauncher& launcher) {
        launcher.on("reload_ui", [](const Json&) -> Json { return {{"state", "completed"}}; });
        check(Style::triggerMinecraftUiReloadShortcut(Self), "启动器说读完了");
        check(launcher.requests("reload_ui").size() == 1 && launcher.requests("submit").empty(), "只要一个请求");
        launcher.on("reload_ui", [](const Json&) -> Json {
            return {{"state", "failed"}, {"code", "engine_not_ready"}, {"message", "The engine is still starting"}};
        });
        check(!Style::triggerMinecraftUiReloadShortcut(Self), "没有重载时如实返回");
    }

    // --- 截图 ---

    struct Picture {
        std::size_t          width  = 0;
        std::size_t          height = 0;
        std::vector<uint8_t> rgba;

        // 相对位置上的颜色，如 "RG-" 表示红、绿两个通道都亮。
        [[nodiscard]] std::string at(double x, double y) const {
            const auto* pixel = rgba.data()
                              + (static_cast<std::size_t>(y * static_cast<double>(height)) * width
                                 + static_cast<std::size_t>(x * static_cast<double>(width)))
                                    * 4;
            std::string name = "RGB";
            for (int channel = 0; channel < 3; ++channel) {
                if (pixel[channel] < 60) name[channel] = '-';
                else if (pixel[channel] < 195) name[channel] = '?';
            }
            return name;
        }
    };

    Picture decode(const std::vector<uint8_t>& jpeg) {
        const auto data   = CFDataCreate(nullptr, jpeg.data(), static_cast<CFIndex>(jpeg.size()));
        const auto source = CGImageSourceCreateWithData(data, nullptr);
        const auto image  = CGImageSourceCreateImageAtIndex(source, 0, nullptr);
        Picture    picture{CGImageGetWidth(image), CGImageGetHeight(image), {}};
        picture.rgba.resize(picture.width * picture.height * 4);
        const auto colors  = CGColorSpaceCreateDeviceRGB();
        const auto context = CGBitmapContextCreate(
            picture.rgba.data(),
            picture.width,
            picture.height,
            8,
            picture.width * 4,
            colors,
            static_cast<CGBitmapInfo>(kCGImageAlphaNoneSkipLast) | kCGBitmapByteOrder32Big
        );
        CGContextDrawImage(
            context,
            CGRectMake(0, 0, static_cast<CGFloat>(picture.width), static_cast<CGFloat>(picture.height)),
            image
        );
        CGContextRelease(context);
        CGColorSpaceRelease(colors);
        CGImageRelease(image);
        CFRelease(source);
        CFRelease(data);
        return picture;
    }

    void testCapture(FakeLauncher& launcher) {
        const auto shoot = [](Style::CaptureOptions options = {}) {
            const auto jpeg = Style::captureMinecraftWindowJpeg(Self, options);
            return jpeg ? decode(*jpeg) : Picture{};
        };
        const auto error = [](Style::CaptureOptions options = {}) {
            const auto jpeg = Style::captureMinecraftWindowJpeg(Self, options);
            return jpeg ? std::optional<Style::CaptureError>{} : jpeg.error();
        };

        const auto whole = shoot();
        check(whole.width == 736 && whole.height == 480, "默认缩到 480 高，保持比例");
        check(
            whole.at(0.25, 0.25) == "R--" && whole.at(0.75, 0.25) == "-G-" && whole.at(0.25, 0.75) == "--B"
                && whole.at(0.75, 0.75) == "RGB",
            "画面没有上下或左右颠倒"
        );
        const auto large = shoot({.maxHeight = 4000});
        check(large.width == 1440 && large.height == 939, "小窗口不放大");
        const auto part = shoot({.maxHeight = 1080, .region = {0.5, 0.0, 1.0, 0.5}});
        check(part.width == 720 && part.height == 470, "区域截图按原始像素裁剪");
        check(part.at(0.1, 0.1) == "-G-" && part.at(0.9, 0.9) == "-G-", "裁的是右上那一块");
        const auto middle = shoot({.region = {0.4, 0.4, 0.6, 0.6}});
        check(
            middle.at(0.1, 0.1) == "R--" && middle.at(0.9, 0.1) == "-G-" && middle.at(0.1, 0.9) == "--B"
                && middle.at(0.9, 0.9) == "RGB",
            "跨越中线的区域四角颜色正确"
        );
        const auto dot = shoot({.region = {0.2, 0.2, 0.20001, 0.20001}});
        check(dot.width == 1 && dot.height == 1, "再小的区域也有一个像素");

        launcher.mode      = "mouse";
        const auto pointed = shoot({.maxHeight = 1080});
        const auto pixel   = [](const Picture& picture, int x, int y) {
            return picture.at(
                (x + 0.5) / static_cast<double>(picture.width),
                (y + 0.5) / static_cast<double>(picture.height)
            );
        };
        check(pixel(pointed, 724, 316) == "RGB" && pixel(pointed, 720, 326) == "---", "界面里的指针画成白底黑边的箭头");
        check(pixel(pointed, 716, 296) == "R--" && pixel(pointed, 760, 316) == "-G-", "箭头之外的画面不变");
        const auto cropped = shoot({.maxHeight = 1080, .region = {0.4, 0.2, 0.9, 0.9}});
        check(
            pixel(cropped, 724 - 576, 316 - 188) == "RGB" && pixel(cropped, 716 - 576, 296 - 188) == "R--",
            "区域截图里指针在同一处"
        );
        launcher.pointerLocked = true;
        check(pixel(shoot({.maxHeight = 1080}), 724, 316) == "-G-", "视角锁定时没有指针");
        launcher.pointerLocked = false;
        launcher.mode          = "touch";

        using enum Style::CaptureError;
        check(error({.region = {0.5, 0.0, 0.5, 1.0}}) == InvalidRegion, "空区域被拒绝");
        check(error({.region = {0.0, 0.0, 1.5, 1.0}}) == InvalidRegion, "越界区域被拒绝");
        check(!Style::captureMinecraftWindowJpeg(Self + 1).has_value(), "没有这个游戏时报错");

        launcher.busyShots = 3;
        check(shoot().width == 736, "别人正在截图时等一等");
        check(
            std::ranges::none_of(
                fs::directory_iterator(launcher.folder()),
                [](const fs::directory_entry& entry) { return entry.path().extension() == ".rgba"; }
            ),
            "画面文件用完即删"
        );

        const auto original = [&launcher](const char* code) {
            launcher.on("screenshot", [code](const Json& params) -> Json {
                return params["op"] == "release" ? Json{{"state", "released"}}
                                                 : Json{{"state", "failed"}, {"code", code}};
            });
        };
        original("capture_graphics_error");
        check(error() == Failed, "启动器截图失败");
        original("capture_timeout");
        check(error() == Timeout, "启动器等不到新画面");
        launcher.minimized = true;
        check(error() == WindowMinimized, "窗口最小化时说清原因");
        launcher.minimized = false;
        check(
            Style::describeCaptureError(WindowMinimized).find("Windows Graphics") == std::string_view::npos,
            "说明里不提 Windows"
        );
    }

    // --- 键鼠 ---

    Input::Key key(std::string_view name) {
        const auto found = Input::findKey(name);
        check(found.has_value(), "认识按键 " + std::string{name});
        return found.value_or(Input::Key{});
    }

    Json keyEvent(int code, bool down) { return {{"t", "key"}, {"code", code}, {"down", down}}; }
    Json buttonEvent(int button, bool down) { return {{"t", "button"}, {"button", button}, {"down", down}}; }
    Json moveEvent(int x, int y) { return {{"t", "move"}, {"x", x}, {"y", y}}; }

    Input::Result<Input::Report> tryRun(std::vector<Input::Step> steps, Input::Options options = {}) {
        options.stepDelayMs = 0;
        return Input::run(Self, steps, options);
    }

    Input::Report runSteps(std::vector<Input::Step> steps, Input::Options options = {}) {
        auto report = tryRun(std::move(steps), std::move(options));
        check(report.has_value(), report ? "" : "批次执行失败：" + report.error().message);
        return report.value_or(Input::Report{});
    }

    using Events = std::vector<Json>;

    void testSteps(FakeLauncher& launcher) {
        const auto w = key("w");
        (void)runSteps({Input::KeyStep{{w}, Input::PressAction::Press, 0, 1}});
        check(launcher.takeEvents() == Events{keyEvent('W', true), keyEvent('W', false)}, "按键先按下再松开");

        (void)runSteps({Input::KeyStep{{key("ctrl"), key("shift"), key("r")}, Input::PressAction::Press, 0, 1}});
        check(
            launcher.takeEvents()
                == Events{keyEvent(17, true), keyEvent(16, true), keyEvent('R', true), keyEvent('R', false), keyEvent(16, false), keyEvent(17, false)},
            "组合键逆序松开"
        );

        (void)runSteps({Input::KeyStep{{w}, Input::PressAction::Press, 0, 3}});
        check(launcher.takeEvents().size() == 6, "重复三次就是三次完整的按键");

        const auto click = runSteps(
            {Input::ClickStep{Input::Point{0.5, 0.25}, Input::MouseButton::Left, Input::PressAction::Press, 0, {}}}
        );
        check(
            launcher.takeEvents() == Events{moveEvent(720, 235), buttonEvent(1, true), buttonEvent(1, false)},
            "点击先移动，坐标是画面像素"
        );
        check(
            click.steps.size() == 1 && click.steps[0].at && click.steps[0].at->x == 720 && click.executed == 1
                && click.window.width == 1440 && click.window.height == 939,
            "报告里有换算后的坐标和窗口尺寸"
        );

        (void)runSteps({Input::ClickStep{std::nullopt, Input::MouseButton::Right, Input::PressAction::Double, 0, {}}});
        check(
            launcher.takeEvents()
                == Events{buttonEvent(2, true), buttonEvent(2, false), buttonEvent(2, true), buttonEvent(2, false)},
            "原地双击不移动指针"
        );

        (void)runSteps({Input::ClickStep{
            Input::Point{0.5, 0.5},
            Input::MouseButton::Middle,
            Input::PressAction::Press,
            0,
            {key("shift")}
        }});
        check(
            launcher.takeEvents()
                == Events{moveEvent(720, 470), keyEvent(16, true), buttonEvent(3, true), buttonEvent(3, false), keyEvent(16, false)},
            "修饰键包住点击"
        );

        Input::DragStep drag;
        drag.from     = {0.1, 0.1};
        drag.to       = {0.9, 0.9};
        drag.holdMs   = 0;
        drag.segments = 4;
        (void)runSteps({drag});
        const auto dragged = launcher.takeEvents();
        check(
            dragged.size() == 7 && dragged[0] == moveEvent(144, 94) && dragged[1] == buttonEvent(1, true)
                && dragged[2] == moveEvent(432, 281) && dragged[5] == moveEvent(1296, 845)
                && dragged[6] == buttonEvent(1, false),
            "拖拽按住左键经过每个插值点"
        );

        (void)runSteps(
            {Input::ScrollStep{Input::Point{0.5, 0.5}, -2, Input::ScrollAxis::Vertical, {}},
             Input::ScrollStep{std::nullopt, 3, Input::ScrollAxis::Horizontal, {}}}
        );
        check(
            launcher.takeEvents()
                == Events{moveEvent(720, 470), {{"t", "wheel"}, {"dy", -2}}, {{"t", "wheel"}, {"dx", 3}}},
            "滚轮按格数发送"
        );

        Input::Options background;
        background.delivery = Input::Delivery::Post;
        (void)runSteps({Input::LookStep{100.0, -33.0, 4}}, background);
        const auto looked = launcher.takeEvents();
        int        dx = 0, dy = 0;
        for (const auto& event : looked) {
            dx += event["dx"].get<int>();
            dy += event["dy"].get<int>();
        }
        check(looked.size() == 4 && dx == 100 && dy == -33, "后台投递也能转视角，分段不丢精度");

        (void)runSteps({Input::TextStep{"a测\r\nb\rc"}});
        check(launcher.takeEvents() == Events{{{"t", "text"}, {"s", "a测\nb\nc"}}}, "文字整段发送，换行统一");
        std::string essay;
        while (essay.size() < 5000) essay += "测";
        (void)runSteps({Input::TextStep{essay}});
        const auto pieces = launcher.takeEvents();
        check(
            pieces.size() == 2 && pieces[0]["s"].get<std::string>().size() == 4095
                && pieces[0]["s"].get<std::string>() + pieces[1]["s"].get<std::string>() == essay,
            "长文字分段时不切断汉字"
        );
        const auto tab = tryRun({Input::TextStep{"a\tb"}});
        check(
            !tab && tab.error().code == Input::ErrorCode::InvalidArgument && launcher.takeEvents().empty(),
            "打不出来的控制字符被拒绝"
        );

        std::vector<std::string> unmapped;
        for (const auto& known : Input::keyTable()) {
            (void)runSteps({Input::KeyStep{{known}, Input::PressAction::Press, 0, 1}});
            const auto sent = launcher.takeEvents();
            if (sent.size() != 2 || sent[0]["code"] == 0) unmapped.emplace_back(known.name);
        }
        check(unmapped.empty(), "每个键名都有启动器编码" + (unmapped.empty() ? "" : "，缺 " + unmapped.front()));

        std::optional<double> turned;
        Input::Options        withTurn;
        withTurn.turn = [&turned](const Input::TurnStep& step) -> std::optional<std::string> {
            turned = step.yaw;
            return step.pitch > 0 ? std::optional<std::string>{"no"} : std::nullopt;
        };
        (void)runSteps({Input::TurnStep{90.0, 0.0, false}}, withTurn);
        check(turned == 90.0 && launcher.takeEvents().empty(), "turn 交给游戏里的脚本");
        const auto failed = tryRun({Input::TurnStep{0.0, 1.0, false}}, withTurn);
        check(!failed && failed.error().message.find("no") != std::string::npos, "turn 失败时带上原因");
        check(!tryRun({Input::TurnStep{}}), "没有连上游戏时 turn 不可用");
    }

    void testTiming(FakeLauncher& launcher) {
        const auto spent = [](std::vector<Input::Step> steps) {
            const auto started = std::chrono::steady_clock::now();
            (void)runSteps(std::move(steps));
            return std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - started)
                .count();
        };
        const auto held =
            spent({Input::ClickStep{std::nullopt, Input::MouseButton::Left, Input::PressAction::Press, 200, {}}});
        check(held >= 190 && held < 600, "hold_ms 决定按住多久");
        check(spent({Input::WaitStep{150}}) >= 150, "wait 等够时间");
        (void)launcher.takeEvents();

        Input::Options dry;
        dry.dryRun         = true;
        const auto started = std::chrono::steady_clock::now();
        const auto report  = runSteps(
            {Input::ClickStep{Input::Point{0.5, 0.5}, Input::MouseButton::Left, Input::PressAction::Press, 5000, {}},
              Input::WaitStep{5000}},
            dry
        );
        check(
            launcher.takeEvents().empty() && report.dryRun && report.executed == 2 && report.steps[0].at
                && std::chrono::steady_clock::now() - started < 2s,
            "dry_run 只换算坐标"
        );

        const auto outside = tryRun({Input::MoveStep{{1.0, 0.5}}}, dry);
        check(
            !outside && outside.error().code == Input::ErrorCode::InvalidArgument
                && outside.error().message.find("1440x939") != std::string::npos,
            "越界坐标报出窗口尺寸"
        );

        Input::Options tight;
        tight.budgetMs = 80;
        const auto overrun =
            tryRun({Input::KeyStep{{key("w")}, Input::PressAction::Down, 0, 1}, Input::WaitStep{2000}}, tight);
        const auto events = launcher.takeEvents();
        check(
            !overrun && overrun.error().code == Input::ErrorCode::DeadlineExceeded
                && overrun.error().progress.executed == 1
                && overrun.error().progress.released == std::vector<std::string>{"w"},
            "超出时间预算时停下并说明停在哪"
        );
        check(!events.empty() && events.back() == keyEvent('W', false), "失败的批次不留下按着的键");
    }

    void testHeld(FakeLauncher& launcher) {
        Input::Options keep;
        keep.leaveHeld    = true;
        const auto report = runSteps(
            {Input::KeyStep{{key("w")}, Input::PressAction::Down, 0, 1},
             Input::ClickStep{std::nullopt, Input::MouseButton::Left, Input::PressAction::Down, 0, {}}},
            keep
        );
        const std::vector<std::string> both{"w", "mouse:left"};
        check(report.held == both && Input::heldKeys() == both, "leave_held 的按键登记在案");
        check(launcher.takeEvents().size() == 2, "只按下，不松开");

        const auto again = runSteps({Input::KeyStep{{key("w")}, Input::PressAction::Up, 0, 1}});
        check(again.held == std::vector<std::string>{"mouse:left"}, "单独松开的键从登记里去掉");
        check(launcher.takeEvents() == Events{keyEvent('W', false)}, "没有动别的键");

        const auto released = Input::releaseHeld(Self);
        check(
            released && released->released == std::vector<std::string>{"mouse:left"} && Input::heldKeys().empty()
                && released->window.width == 1440,
            "全部松开并报告名字"
        );
        check(launcher.takeEvents() == Events{buttonEvent(1, false)}, "松开的事件发给了游戏");
        check(Input::releaseHeld(0).has_value(), "没有按键也没有游戏时照样成功");

        (void)runSteps({Input::KeyStep{{key("shift")}, Input::PressAction::Down, 0, 1}}, keep);
        launcher.disconnectAll(); // 连接断开时启动器自己会松开按键
        (void)launcher.takeEvents();
        const auto fresh = runSteps({Input::WaitStep{0}});
        check(fresh.held.empty() && Input::heldKeys().empty(), "重连之后不再当作按着");
    }

    void testPointerMode(FakeLauncher& launcher) {
        const Input::ClickStep at{Input::Point{0.5, 0.5}, Input::MouseButton::Left, Input::PressAction::Press, 0, {}};
        launcher.pointerLocked = true;
        for (const auto delivery : {Input::Delivery::SendInput, Input::Delivery::Post}) {
            Input::Options options;
            options.delivery   = delivery;
            const auto refused = tryRun({Input::LookStep{1, 0, 1}, at}, options);
            check(
                !refused && refused.error().code == Input::ErrorCode::PointerModeMismatch
                    && refused.error().progress.executed == 0 && refused.error().progress.window.width == 0
                    && launcher.takeEvents().empty(),
                "指针被游戏独占时一步都不执行"
            );
        }
        (void)runSteps({Input::ClickStep{}});
        check(launcher.takeEvents().size() == 2, "独占时仍能原地点击");

        const auto opened = tryRun({Input::KeyStep{{key("e")}, Input::PressAction::Press, 0, 1}, at});
        check(opened.has_value(), "先打开界面再点坐标可以放在一批里");
        launcher.pointerLocked = true;
        (void)launcher.takeEvents();
        const auto stuck = tryRun({Input::KeyStep{{key("q")}, Input::PressAction::Press, 0, 1}, at});
        check(
            !stuck && stuck.error().code == Input::ErrorCode::PointerModeMismatch
                && stuck.error().progress.executed == 1,
            "界面没打开时停在那一步"
        );
        launcher.pointerLocked = false;
        (void)launcher.takeEvents();
    }

    void testRefusals(FakeLauncher& launcher) {
        const auto codeOf = [&](std::vector<Input::Step> steps) {
            const auto result = tryRun(std::move(steps));
            return result ? std::string_view{"ok"} : Input::errorCodeName(result.error().code);
        };
        const std::pair<const char*, const char*> expected[]{
            {"no_text_field", "PARTIAL_FAILURE"},
            {"window_thread_timeout", "PARTIAL_FAILURE"},
            {"pointer_not_locked", "POINTER_MODE_MISMATCH"},
            {"busy", "BUSY"},
            {"session_stopping", "GAME_EXITED"},
            {"something_new", "PARTIAL_FAILURE"},
        };
        launcher.refuseType = "text";
        for (const auto& [code, name] : expected) {
            launcher.refuseCode = code;
            check(codeOf({Input::TextStep{"x"}}) == name, std::string{"启动器的 "} + code + " 对应 " + name);
        }
        launcher.refuseType.clear();

        launcher.minimized = true;
        Input::Options stay;
        stay.restoreIfMinimized = false;
        const auto hidden       = tryRun({Input::WaitStep{0}}, stay);
        check(!hidden && hidden.error().code == Input::ErrorCode::WindowMinimized, "不许还原时报窗口最小化");
        check(!Input::inspect(Self), "查询状态同样如实报告");
        launcher.restores = false;
        check(codeOf({Input::WaitStep{0}}) == "WINDOW_MINIMIZED", "还原不了时报窗口最小化");
        launcher.restores = true;
        check(codeOf({Input::WaitStep{0}}) == "ok" && !launcher.minimized, "默认先把窗口还原");

        std::vector<Input::Step> slow{Input::KeyStep{{key("w")}, Input::PressAction::Down, 0, 1}, Input::WaitStep{700}};
        auto                     first = std::async(std::launch::async, [&] { return tryRun(slow); });
        std::this_thread::sleep_for(100ms);
        check(Input::inspect(Self).has_value(), "批次执行期间可以查询");
        check(codeOf({Input::WaitStep{0}}) == "BUSY", "同一时间只执行一批");
        check(first.get().has_value(), "前一批不受影响");
        (void)launcher.takeEvents();

        auto cut = std::async(std::launch::async, [&] {
            return tryRun({Input::WaitStep{200}, Input::KeyStep{{key("w")}, Input::PressAction::Press, 0, 1}});
        });
        std::this_thread::sleep_for(80ms);
        launcher.disconnectAll();
        const auto exited = cut.get();
        check(
            !exited && exited.error().code == Input::ErrorCode::GameExited && exited.error().progress.executed == 1,
            "游戏中途退出时说明停在哪"
        );

        check(Input::inspect(Self + 1).error().code == Input::ErrorCode::WindowNotFound, "没有这个游戏");
    }

    // --- 窗口样式 ---

    void testStyle(FakeLauncher& launcher) {
        const auto changes = [&] {
            auto requests = launcher.requests("window");
            std::erase_if(requests, [](const Json& request) { return request["op"] == "state"; });
            return requests;
        };
        const auto applied = [&](const Style::StyleConfig& config) {
            const auto before = changes().size();
            check(Style::applyStyleToMinecraftWindow(Self, config), "样式处理完就结束");
            Json       merged = Json::object();
            const auto after  = changes();
            for (std::size_t index = before; index < after.size(); ++index) merged.update(after[index]);
            merged.erase("op");
            return merged;
        };

        check(applied({.alwaysOnTop = true}) == Json{{"topmost", true}}, "置顶");
        check(
            applied({.fixedSize = Style::WindowSize{1280, 720}}) == Json{{"width", 640}, {"height", 360}},
            "尺寸是画面的物理像素"
        );
        check(
            applied({.fixedPosition = Style::WindowPosition{200, 300}}) == Json{{"x", 100}, {"y", 150}},
            "位置按物理像素"
        );
        check(
            applied({.fixedPosition = Style::WindowPosition{0, 0}}) == Json{{"x", 0}, {"y", 33}},
            "标题栏不藏到菜单栏底下"
        );
        check(
            applied({.fixedPosition = Style::WindowPosition{0, 0}, .lockCorner = Style::WindowCorner::BottomRight})
                == Json{{"x", 1512 - 640}, {"y", 33 + 900 - 360 - 28}},
            "角落优先，按新的大小计算"
        );
        check(
            applied({.fixedSize = Style::WindowSize{4000, 3000}, .lockCorner = Style::WindowCorner::TopRight})["x"]
                == 0,
            "比屏幕大的窗口靠左上放"
        );
        check(
            applied(
                {.hideTitleBar    = true,
                 .hideTaskbarIcon = true,
                 .titleBarColor   = Style::RgbColor{1, 2, 3},
                 .windowOpacity   = uint8_t{51}}
            ) == Json{{"decorated", false}, {"dock_icon", false}, {"title_bar_color", {1, 2, 3}}, {"opacity", 0.2}},
            "标题栏、程序坞图标、颜色和不透明度"
        );

        check(!Style::applyStyleToMinecraftWindow(Self + 1, {.alwaysOnTop = true}), "游戏没起来时稍后再试");
        launcher.on("window", [](const Json&) -> Json { return {{"state", "failed"}, {"code", "window_not_ready"}}; });
        check(!Style::applyStyleToMinecraftWindow(Self, {.alwaysOnTop = true}), "窗口没建好时稍后再试");
    }
} // namespace

int main() {
    const auto home = fs::temp_directory_path() / ("mcdk-window-test-" + std::to_string(Self));
    MCDevTool::setAppDataPathOverride(home);
    const auto data = MCDevTool::getMinecraftDataPath();
    fs::create_directories(data);

    // 每组各用一个启动器，互不影响。
    const auto with = [&data](const std::function<void(FakeLauncher&)>& test) {
        FakeLauncher launcher{data};
        test(launcher);
    };
    with([&data](FakeLauncher& launcher) { testConnection(launcher, data); });
    with(&testPython);
    with(&testUiReload);
    with(&testCapture);
    with(&testSteps);
    with(&testTiming);
    with(&testHeld);
    with(&testPointerMode);
    with(&testRefusals);
    with(&testStyle);
    check(!LauncherControl::connect(Self), "控制文件没了就连不上");

    fs::remove_all(home);
    std::cout << (failures == 0 ? "all passed\n" : "some checks failed\n");
    return failures == 0 ? 0 : 1;
}
