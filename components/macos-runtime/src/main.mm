#include <csignal>
#include <exception>
#include <string>
#include <utility>

#include "android/android.hpp"
#include "bionic/bionic.hpp"
#include "control/control.hpp"
#include "game/engine.hpp"
#include "game/host.hpp"
#include "game/profiler.hpp"
#include "loader/loader.hpp"
#include "log.hpp"
#include "options.hpp"
#include "platform/graphics.hpp"
#include "platform/input.hpp"
#include "platform/window.hpp"

namespace runtime {
    namespace {
        // 引擎提出的事，转给负责的部分。
        class EngineHost final : public Host {
        public:
            EngineHost(Window& window, Input& input, Control& control)
            : mWindow(window),
              mInput(input),
              mControl(control) {}

            Metrics metrics() const override { return mWindow.metrics(); }
            void    lockPointer(bool locked) override { mInput.lockPointer(locked); }
            void    openTextField(std::string text, int maximum, bool multiline) override {
                mInput.openTextField(text, maximum, multiline);
            }
            void        closeTextField() override { mInput.closeTextField(); }
            void        replaceText(std::string text) override { mInput.replaceText(text); }
            void        select(int start, int end) override { mInput.select(start, end); }
            std::string fieldText() const override { return mInput.fieldText(); }
            int         caret() const override { return mInput.caret(); }
            int         typedCharacter(int androidKeyCode) override { return mInput.typedCharacter(androidKeyCode); }
            void        setClipboard(std::string text) override { mWindow.setClipboard(std::move(text)); }
            void        runtimeMessage(std::string_view json) override { mControl.runtimeMessage(json); }
            void        gameFinished() override { mControl.requestExit(); }
            void        tick() override { mControl.tick(); }

        private:
            Window&  mWindow;
            Input&   mInput;
            Control& mControl;
        };

        void loadEngine() {
            auto& loader = *new Loader(options().gameDirectory / "lib/arm64-v8a"); // 之后用 loader() 取
            for (const auto* name : {"libc.so", "libm.so", "libdl.so", "libstdc++.so"}) {
                loader.provide(name, bionicSymbols());
            }
            loader.provide("liblog.so", logSymbols());
            loader.provide("libz.so", zlibSymbols());
            loader.provide("libandroid.so", androidSymbols());
            loader.provide("libEGL.so", eglSymbols());
            for (const auto* name : {"libGLESv2.so", "libGLESv3.so"}) loader.provide(name, glesSymbols());
            loader.provide("libaaudio.so", audioSymbols());
            loader.interpose(bionicInterposers());
            loader.interpose(androidInterposers());
            // 3.11 起引擎发送事件时就带上名字，用不着它，以后的 Tracy 也不一定还是这个格式。
            const auto version = options().gameDirectory.filename().string();
            if (version.starts_with("3.10.")) loader.interpose(profilerInterposers());

            // 和 MainActivity 一样一个一个装。3.10 的 PlayFab 带着另一份 libc++，一起装时别的库会用错。
            for (const auto* name :
                 {"libc++_shared.so",
                  "libHttpClient.Android.so",
                  "libPlayFabMultiplayer.so",
                  "libfmod.so",
                  "libminecraftpe.so"}) {
                loader.load(name);
            }
            Engine::analyze(); // 和构造函数同时进行
            loader.initialize();
            Engine::install();
        }

        void run() {
            // 这几个和进程活得一样久，进程用 _Exit 结束，不析构。
            auto& control = *new Control;
            onFrame([&control] { control.frame(); });
            loadEngine();

            auto& input  = *new Input;
            auto& window = *createWindow(input, [&control] { control.requestExit(); }).release();
            Game::start(*new EngineHost(window, input, control));
            Game::instance().windowCreated(window.native());
            control.attach(input, window);
        }
    } // namespace
} // namespace runtime

int main(int argc, char** argv) {
    runtime::parseOptions(argc, argv);
    std::signal(SIGPIPE, SIG_IGN); // mcdk 不在了，写日志失败就算了，不能因此退出
    runtime::installCrashReporter();
    try {
        runtime::run();
    } catch (const std::exception& error) {
        runtime::fatal("Launcher", std::string("游戏没能启动：") + error.what());
    }
    runtime::runMainLoop();
}
