// 真的窗口、图形和声音，不需要游戏：在 Mac 上开一个后台窗口，像引擎那样画图、放（没有声音的）声音。
// 屏幕睡着、窗口被挡住时结果应该一样，也不该抢走焦点。
#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <format>
#include <functional>
#include <future>
#include <iostream>
#include <string>
#include <thread>
#include <vector>

#include <EGL/egl.h>
#include <GLES3/gl3.h>

#include "../src/options.hpp"
#include "../src/platform/graphics.hpp"
#include "../src/platform/input.hpp"
#include "../src/platform/main_thread.hpp"
#include "../src/platform/window.hpp"

using namespace runtime;
using namespace std::chrono_literals;

namespace {
    int failures = 0;

    void check(bool condition, const std::string& what) {
        std::cout << (condition ? "ok      " : "FAILED: ") << what << std::endl;
        if (!condition) ++failures;
    }

    // 调用一个本来是给引擎用的函数。
    template <class Result = int, class... Args>
    Result call(const Symbols& symbols, const std::string& name, Args... args) {
        return reinterpret_cast<Result (*)(Args...)>(symbols.at(name))(args...);
    }

    void onMain(std::function<void()> task) {
        std::promise<void> done;
        onMainThread([&] {
            task();
            done.set_value();
        });
        done.get_future().wait();
    }

    // 引擎的渲染线程：下半边红，上半边蓝。窗口大小变了就重建表面。
    std::atomic<bool> resized{false};
    std::atomic<bool> wanted{false}; // 要一帧画面
    Frame             taken;

    void paint(ANativeWindow* window) {
        const auto egl     = eglSymbols();
        const auto gl      = glesSymbols();
        const auto display = call<EGLDisplay>(egl, "eglGetDisplay", EGL_DEFAULT_DISPLAY);
        call(egl, "eglInitialize", display, nullptr, nullptr);
        constexpr EGLint wantedConfig[]{
            EGL_RENDERABLE_TYPE,
            EGL_OPENGL_ES3_BIT,
            EGL_RED_SIZE,
            8,
            EGL_ALPHA_SIZE,
            8,
            EGL_DEPTH_SIZE,
            24,
            EGL_STENCIL_SIZE,
            8,
            EGL_NONE
        };
        constexpr EGLint wantedContext[]{EGL_CONTEXT_CLIENT_VERSION, 3, EGL_NONE};
        EGLConfig        config = nullptr;
        EGLint           count  = 0;
        call(egl, "eglChooseConfig", display, wantedConfig, &config, 1, &count);
        const auto context = call<EGLContext>(egl, "eglCreateContext", display, config, EGL_NO_CONTEXT, wantedContext);
        const auto connect = [&] {
            const auto native  = static_cast<EGLNativeWindowType>(window);
            const auto surface = call<EGLSurface>(egl, "eglCreateWindowSurface", display, config, native, nullptr);
            call(egl, "eglMakeCurrent", display, surface, surface, context);
            return surface;
        };
        auto surface = connect();
        call(egl, "eglSwapInterval", display, 0);
        check(count == 1 && call<EGLint>(egl, "eglGetError") == EGL_SUCCESS, "图形准备好了");
        std::cout << "        " << call<const char*>(gl, "glGetString", GL_RENDERER) << std::endl;

        while (true) {
            if (resized.exchange(false)) {
                call(egl, "eglMakeCurrent", display, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
                call(egl, "eglDestroySurface", display, surface);
                surface = connect();
            }
            call<void>(gl, "glDisable", GL_SCISSOR_TEST);
            call<void>(gl, "glClearColor", 0.F, 0.F, 1.F, 1.F);
            call<void>(gl, "glClear", GL_COLOR_BUFFER_BIT);
            call<void>(gl, "glEnable", GL_SCISSOR_TEST);
            call<void>(gl, "glScissor", 0, 0, window->width.load(), window->height / 2);
            call<void>(gl, "glClearColor", 1.F, 0.F, 0.F, 1.F);
            call<void>(gl, "glClear", GL_COLOR_BUFFER_BIT);
            call(egl, "eglSwapBuffers", display, surface);
        }
    }

    class FakeGame : public Game {
    public:
        void windowCreated(ANativeWindow*) override {}
        void windowResized(int, int) override { resized = true; }
        void motion(const GameActivityMotionEvent&) override {}
        void key(const GameActivityKeyEvent&, bool) override {}
        void setText(std::string_view, int, int) override {}
        bool echoesText() const override { return false; }
        void returnKey() override {}
        void callPython(const nlohmann::json&, std::function<void(nlohmann::json)>) override {}
    };

    // 接下来一秒画了几帧。
    int framesPerSecond() {
        const auto before = framesDrawn();
        std::this_thread::sleep_for(1s);
        return static_cast<int>(framesDrawn() - before);
    }

    void checkFrame(const Window& window, const std::string& when) {
        std::this_thread::sleep_for(300ms); // 可能正在重建表面
        wanted = true;
        for (int turn = 0; turn < 200 && wanted; ++turn) std::this_thread::sleep_for(10ms);
        const auto [width, height, scale] = window.metrics();
        const auto size                   = std::format("{}x{}", taken.width, taken.height);
        check(!wanted && taken.width == width && taken.height == height, when + "，画面大小是 " + size);
        if (taken.pixels.empty()) return;
        const std::array<std::uint8_t, 4> red{255, 0, 0, 255};
        const std::array<std::uint8_t, 4> blue{0, 0, 255, 255};
        check(std::ranges::equal(std::span(taken.pixels).first(4), red), when + "，第一行在画面最下面");
        check(std::ranges::equal(std::span(taken.pixels).last(4), blue), when + "，最后一行在最上面");
    }

    void checkRate(const std::string& when) {
        const int rate = framesPerSecond();
        check(rate >= 27 && rate <= 33, std::format("{}，每秒 {} 帧，后台应该是 30", when, rate));
    }

    void checkWindow(Window& window) {
        const auto change = [&](const WindowChange& wantedChange) {
            Placement place;
            onMain([&] { window.change(wantedChange); });
            std::this_thread::sleep_for(500ms);
            onMain([&] { place = window.placement(); });
            return place;
        };
        checkRate("刚打开");
        checkFrame(window, "刚打开");
        const auto [width, height, scale] = window.metrics();
        check(width == 1440 && height == 960 && scale == 2, "后台的画面是 1440x960，不管接的是什么显示器");

        auto place = change({.x = 40, .y = 60, .width = 640, .height = 400});
        check(place.frame.x == 40 && place.frame.y == 60, "窗口移到了 40,60");
        check(
            place.frame.width == 640 && place.frame.height == 400 && place.titleBar > 0,
            "画面是 640x400，另有标题栏"
        );
        checkFrame(window, "改大小之后");

        place = change({.width = 640, .height = 400, .topmost = true, .decorated = false, .opacity = 0.9});
        check(place.titleBar == 0 && place.topmost && place.frame.height == 400, "去掉标题栏，置顶");
        checkFrame(window, "没有标题栏时");
        place = change({.topmost = false, .decorated = true, .title = "测试", .titleBarColor = {{30, 30, 40}}});
        check(place.titleBar > 0 && !place.topmost, "装回标题栏");

        change({.minimized = true});
        std::this_thread::sleep_for(1s); // 收进程序坞的动画
        check(window.minimized(), "最小化了");
        checkRate("最小化时");
        checkFrame(window, "最小化时");
        change({.minimized = false});
        check(!window.minimized(), "恢复了");
        checkRate("恢复之后");
        check(!window.focused(), "始终没有抢焦点");
    }

    // 像引擎里的 FMOD 那样打开声音，听一秒。
    void checkSound() {
        const auto              audio   = audioSymbols();
        void*                   builder = nullptr;
        void*                   stream  = nullptr;
        static std::atomic<int> bursts{0};
        const auto              fill = +[](void*, void*, void* samples, int count) {
            std::fill_n(static_cast<float*>(samples), count * 2, 0.F);
            ++bursts;
            return 0;
        };
        call(audio, "AAudio_createStreamBuilder", &builder);
        call<void>(audio, "AAudioStreamBuilder_setDataCallback", builder, fill, nullptr);
        if (call(audio, "AAudioStreamBuilder_openStream", builder, &stream) != 0) {
            std::cout << "跳过声音：没有输出设备" << std::endl;
            return;
        }
        call(audio, "AAudioStream_requestStart", stream);
        std::this_thread::sleep_for(500ms); // 设备要一会儿才转起来
        const int before = bursts;
        std::this_thread::sleep_for(1s);
        const int rate = bursts - before;
        check(rate >= 85 && rate <= 103, std::format("每秒要 {} 次声音，应该是 94", rate));
        call(audio, "AAudioStream_requestStop", stream);
        const int after = bursts;
        std::this_thread::sleep_for(200ms);
        check(bursts == after, "停下之后不再要");
        call(audio, "AAudioStream_close", stream);
    }
} // namespace

namespace runtime {
    Game& Game::instance() {
        static FakeGame game;
        return game;
    }
} // namespace runtime

int main() {
    auto  folder = std::filesystem::temp_directory_path().string();
    char* arguments[]{
        const_cast<char*>("platform_test"),
        const_cast<char*>("--background"),
        const_cast<char*>("--game-dir"),
        folder.data(),
        const_cast<char*>("--data-dir"),
        folder.data(),
        const_cast<char*>("--cache-dir"),
        folder.data(),
    };
    parseOptions(static_cast<int>(std::size(arguments)), arguments);
    onFrame([] {
        if (wanted) {
            taken  = readFrame();
            wanted = false;
        }
    });

    auto& input  = *new Input;
    auto& window = *createWindow(input, [] {}).release();
    std::thread([&] { paint(window.native()); }).detach();
    std::thread([&] {
        std::this_thread::sleep_for(1s);
        checkWindow(window);
        checkSound();
        std::cout << (failures == 0 ? "全部通过" : std::format("{} 项失败", failures)) << std::endl;
        std::_Exit(failures == 0 ? 0 : 1);
    }).detach();
    runMainLoop();
}
