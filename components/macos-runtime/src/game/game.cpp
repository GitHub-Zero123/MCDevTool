#include "host.hpp"

#include <csignal>
#include <functional>
#include <memory>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>

#include <android/game_activity.h>

#include "../android/android.hpp"
#include "../jni/classes.hpp"
#include "../jni/environment.hpp"
#include "../jni/native_call.hpp"
#include "../jni/object.hpp"
#include "../loader/loader.hpp"
#include "../log.hpp"
#include "../options.hpp"
#include "../platform/native_window.hpp"

namespace runtime {
    namespace {
        using Json = nlohmann::json;
        using java::Ref;

        // nativeJsCall 的回调对象，引擎在自己的线程上告诉它结果。
        struct PythonAnswer : java::Object {
            using Object::Object;
            std::function<void(Json)> receive;
        };

        void loadLibraries() {
            // 引擎的 JNI_OnLoad 给 SIGTERM 换上一个什么也不做的处理函数，这里换回来。
            struct sigaction terminate{};
            ::sigaction(SIGTERM, nullptr, &terminate);
            for (const auto name : {"libPlayFabMultiplayer.so", "libfmod.so", "libminecraftpe.so"}) {
                const auto* library = loader().find(name);
                const auto  load    = library != nullptr ? library->symbol("JNI_OnLoad") : nullptr;
                if (load == nullptr) {
                    logWarn("Game", "{} 没有 JNI_OnLoad", name);
                    continue;
                }
                const java::LocalFrame frame;
                if (reinterpret_cast<jint (*)(JavaVM*, void*)>(load)(java::virtualMachine(), nullptr) <= 0) {
                    logWarn("Game", "{} 初始化失败", name);
                }
            }
            ::sigaction(SIGTERM, &terminate, nullptr);
        }

        class RunningGame : public Game {
        public:
            RunningGame() : mObject(java::findClass("com/mojang/minecraftpe/MainActivity").create()) {
                java::defineClass("com/facebook/react/bridge/Callback")
                    .instances<PythonAnswer>()
                    .add("Result", [](PythonAnswer& self, int code, std::string text) { answered(self, code, text); })
                    .add("Reject", [](PythonAnswer& self, int code) { answered(self, code, "引擎没有执行"); });
                createActivity();
                startEngine();
            }

            void windowCreated(ANativeWindow* window) override {
                mWindow = window;
                resized(window->width, window->height);
                mActivity->callbacks->onNativeWindowCreated(mActivity, window);
                // 之后也不说失去焦点：引擎会停下来，后台的窗口却要照常运行。
                mActivity->callbacks->onWindowFocusChanged(mActivity, true);
            }
            void windowResized(int width, int height) override {
                resized(width, height);
                mActivity->callbacks->onNativeWindowResized(mActivity, mWindow, width, height);
            }

            void motion(const GameActivityMotionEvent& event) override {
                mActivity->callbacks->onTouchEvent(mActivity, &event);
            }
            void key(const GameActivityKeyEvent& event, bool down) override {
                const auto& callbacks = *mActivity->callbacks;
                (down ? callbacks.onKeyDown : callbacks.onKeyUp)(mActivity, &event);
            }
            void returnKey() override { call("nativeReturnKeyPressed"); }
            void setText(std::string_view text, int start, int end) override {
                // 3.10 的方法不看后两个参数，光标另外说。
                call("nativeSetTextboxText", text, start, end);
                if (mCaretApart) call("nativeCaretPosition", end);
            }
            [[nodiscard]] bool echoesText() const override { return mCaretApart; }

            void callPython(const Json& command, std::function<void(Json)> answer) override {
                const auto callback =
                    std::make_shared<PythonAnswer>(java::findClass("com/facebook/react/bridge/Callback"));
                callback->receive = std::move(answer);
                call("nativeJsCall", command.dump(-1, ' ', false, Json::error_handler_t::replace), callback);
            }

        private:
            template <class... A>
            void call(std::string_view method, const A&... arguments) {
                const auto name = std::string("com_mojang_minecraftpe_MainActivity_").append(method);
                java::callNative(java::EngineLibrary, name, mObject, arguments...);
            }

            void createActivity() {
                constexpr auto method = "com_google_androidgamesdk_GameActivity_initializeNativeCode";
                const auto     create = java::findNative(java::EngineLibrary, method);
                if (create == nullptr) {
                    throw std::runtime_error("引擎没有 GameActivity.initializeNativeCode");
                }
                using Create = jlong (*)(JNIEnv*, jobject, jstring, jstring, jstring, jobject, jbyteArray, jobject);
                const java::LocalFrame frame;
                auto&                  env = frame.environment;
                const auto object = [&env](std::string_view type) { return env.local(java::findClass(type).create()); };
                const auto data   = static_cast<jstring>(env.local(java::string(options().dataDirectory.string())));
                // 内部存储、OBB、外部存储都是数据目录；没有上一次的状态。
                const auto handle = reinterpret_cast<Create>(create)(
                    &env,
                    env.local(mObject),
                    data,
                    data,
                    data,
                    object("android/content/res/AssetManager"),
                    nullptr,
                    object("android/content/res/Configuration")
                );
                mActivity = reinterpret_cast<GameActivity*>(handle);
                if (mActivity == nullptr) {
                    throw std::runtime_error("GameActivity.initializeNativeCode 失败");
                }
                // 它的 C++ 一侧用 RegisterNatives 登记了其余的本地方法。
                constexpr auto input = "(JLcom/google/androidgamesdk/gametextinput/InputConnection;)V";
                void* const    set   = mObject->type().method("setInputConnectionNative", input).native;
                if (set != nullptr) {
                    reinterpret_cast<void (*)(JNIEnv*, jobject, jlong, jobject)>(set)(
                        &env,
                        env.local(mObject),
                        handle,
                        object("com/google/androidgamesdk/gametextinput/InputConnection")
                    );
                }
            }

            // 顺序和 MainActivity.onCreate、onStart、onResume 一样。
            void startEngine() {
                call("initLibHTTPClient", java::findClass("android/app/Application").create());
                // 等引擎的线程把平台层建好。在那之前告诉它的大小、网络状态会被丢掉，Python 调用会让它崩溃。
                call("nativeWaitCrashManagementSetupComplete");
                call("nativeProcessLaunchType", std::string_view());
                for (const auto name :
                     {"CocosUIKeyboard_NativeRegisterClass",
                      "CocosWebView_NativeRegisterClass",
                      "CocosUIMTextFont_nativeRegisterClass",
                      "Photo_NativeRegisterClass",
                      "CCLive_NativeRegisterClass"}) {
                    const std::string method(name);
                    auto& type = java::findClass("com/mojang/minecraftpe/" + method.substr(0, method.find('_')));
                    java::callNative(java::EngineLibrary, "com_mojang_minecraftpe_" + method, type.shared_from_this());
                }
                if (options().lan) {
                    // 有线网络、无线网络、其他。没有网络时安卓也不来通知。
                    java::callNative(
                        java::EngineLibrary,
                        "com_mojang_minecraftpe_NetworkMonitor_nativeUpdateNetworkStatus",
                        java::findClass("com/mojang/minecraftpe/NetworkMonitor").create(),
                        false,
                        true,
                        false
                    );
                }
                mActivity->callbacks->onStart(mActivity);
                mActivity->callbacks->onResume(mActivity);
            }

            void resized(int width, int height) { call("nativeResize", width, height); }

            // 在引擎的线程上。
            static void answered(const PythonAnswer& answer, int code, const std::string& text) {
                if (code != 0) {
                    answer.receive({{"code", code}, {"error", text}});
                    return;
                }
                auto value = Json::parse(text, nullptr, false);
                if (value.is_discarded()) value = {{"code", -1}, {"error", "引擎的回答不是 JSON：" + text}};
                answer.receive(std::move(value));
            }

            // 3.11 没有这个方法了，MainActivity 也不再把引擎自己改的说回去：说了它会丢掉选中的范围。
            const bool mCaretApart =
                java::findNative(java::EngineLibrary, "com_mojang_minecraftpe_MainActivity_nativeCaretPosition")
                != nullptr;

            const Ref      mObject; // MainActivity 的对象
            GameActivity*  mActivity = nullptr;
            ANativeWindow* mWindow   = nullptr;
        };

        std::unique_ptr<RunningGame> gGame;
    } // namespace

    void Game::start(Host& host) {
        prepareMainLooper();
        java::defineMainActivity(host);
        java::defineSystemClasses();
        java::defineSecurityClasses();
        java::defineHttpClasses();
        loadLibraries();
        gGame = std::make_unique<RunningGame>();
    }

    Game& Game::instance() { return *gGame; }
} // namespace runtime
