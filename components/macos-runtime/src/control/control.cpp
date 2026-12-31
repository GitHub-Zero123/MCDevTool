#include "control.hpp"

#include <csignal>
#include <cstdlib>
#include <format>
#include <random>

#include <unistd.h>

#include "../game/engine.hpp"
#include "../options.hpp"
#include "../platform/main_thread.hpp"

namespace runtime {
    namespace {
        // 引擎不出新画面（装载、最小化）时，主线程隔这么久也走一轮。
        constexpr auto PassInterval = std::chrono::milliseconds(50);
        constexpr auto ReloadLimit  = std::chrono::seconds(10);

        std::string randomId() {
            std::random_device source;
            return std::format("{:08x}{:08x}{:08x}{:08x}", source(), source(), source(), source());
        }

        // 让引擎重新读取界面定义，读完才算做完。
        struct UiReload : Job {
            std::optional<Json> step() override {
                if (mStarted && Engine::reloadingUi()) return std::nullopt;
                if (mStarted) return Json{{"state", "completed"}};
                switch (Engine::reloadUi()) {
                case Engine::Reload::NotFound:
                    return failure("unsupported_engine", "This engine version cannot reload its UI definitions");
                case Engine::Reload::NotReady:
                    return failure("engine_not_ready", "The engine is still starting");
                case Engine::Reload::Started:
                    mStarted = true;
                }
                return std::nullopt;
            }
            Json interrupted(std::string_view) override {
                return failure("reload_timeout", "The engine did not finish reading its UI definitions in time");
            }

        private:
            bool mStarted = false;
        };
    } // namespace

    Control::Control()
    : mServer(mLoop, options().dataDirectory),
      mCommands(mLoop, [this] { onMainThread([this] { mOwnedDesk->input.engineReady(); }); }),
      mScreenshots(mLoop, mServer.directory()),
      mShutdown(
          mLoop,
          mCommands,
          [this] {
              mServer.close();
              std::_Exit(0); // 引擎的全局对象析构时会卡住
          }
      ),
      mRuntimeId(randomId()) {
        mLoop.post([this] {
            for (const int signal : {SIGTERM, SIGINT}) mLoop.onSignal(signal, [this] { mShutdown.request(); });
            mCommands.start(options().commands);
        });
        mServer.start({
            .request =
                [this](int client, const std::string& method, const Json& params, const Reply& reply) {
                    return handle(client, method, params, reply);
                },
            .disconnected =
                [this](int client) {
                    if (auto* const desk = mDesk.load()) desk->inputs.disconnected(client);
                },
        });
    }

    void Control::attach(Input& input, Window& window) {
        mOwnedDesk   = std::make_unique<Desk>(mLoop, input, window);
        input.onText = [this](std::string text) { mOwnedDesk->inputs.type(std::move(text)); };
        mDesk        = mOwnedDesk.get();
        wake(true);
    }

    void Control::frame() {
        mScreenshots.frame();
        if (mDesk.load() != nullptr) wake(true);
    }

    void Control::runtimeMessage(std::string_view json) {
        mLoop.post([this, text = std::string(json)] {
            const auto message = Json::parse(text, nullptr, false);
            mCommands.runtimeMessage(text, message);
            auto* const desk = mDesk.load();
            if (desk == nullptr || !message.is_object()) return;
            if (const auto screen = message.value("top_screen", Json{}); screen.is_string()) {
                desk->input.topScreen(screen.get<std::string>());
            }
        });
    }

    void Control::requestExit() {
        mLoop.post([this] { mShutdown.request(); });
    }

    bool Control::handle(int client, const std::string& method, const Json& params, const Reply& reply) {
        const auto op     = params.is_object() ? params.value("op", Json{}) : Json{};
        const bool starts = method == "submit" || method == "reload_ui"
                         || ((method == "input" || method == "window") && op != "state")
                         || (method == "screenshot" && op == "capture");
        if (starts && mShutdown.requested()) {
            reply(failure("session_stopping", "The game is shutting down"));
            return true;
        }
        if (method == "status") {
            reply(status());
        } else if (method == "submit") {
            reply(mCommands.submit(params));
        } else if (method == "result") {
            reply(mCommands.result(params));
        } else if (method == "cancel") {
            reply(mCommands.cancel(params));
        } else if (method == "release") {
            reply(mCommands.release(params));
        } else if (method == "screenshot") {
            reply(mScreenshots.request(params));
        } else if (method == "reload_ui") {
            const auto job = std::make_shared<UiReload>();
            job->reply     = reply;
            job->deadline  = Loop::Clock::now() + ReloadLimit;
            if (!mReloads.add(job)) reply(failure("busy", "Too many reloads are waiting"));
        } else if (method == "input" || method == "window") {
            auto* const desk = mDesk.load();
            if (desk == nullptr) {
                reply(failure("window_not_ready", "The game window is still starting"));
            } else if (method == "input") {
                desk->inputs.request(client, params, reply);
            } else {
                desk->windows.request(params, reply);
                wake(false);
            }
            keepAwake();
        } else {
            return false;
        }
        return true;
    }

    Json Control::status() const {
        return {
            {"protocol", 1},
            {"pid", ::getpid()},
            {"runtime_id", mRuntimeId},
            {"python_ready", mCommands.pythonReady()},
            {"scripts_ready", mCommands.scriptsReady()},
            {"running", mCommands.running()},
            {"queued", mCommands.queued()},
            {"stopping", mShutdown.requested()},
            {"screenshot_protocol", 1},
            {"input_protocol", 1},
            {"window_protocol", 1}
        };
    }

    // 主线程的一轮。
    void Control::pass() {
        mPassPending = false;
        mOwnedDesk->windows.pass();
        if (!mInputDue.exchange(false)) return;
        mOwnedDesk->inputs.pass();
        mPassed = true;
    }

    void Control::wake(bool inputDue) {
        if (inputDue) mInputDue = true;
        if (!mPassPending.exchange(true)) onMainThread([this] { pass(); });
    }

    // 循环线程：还有要在主线程上做的事时，不全靠新画面来推动。
    void Control::keepAwake() {
        auto* const desk = mDesk.load();
        if (mKeepingAwake || desk == nullptr) return;
        mKeepingAwake = true;
        mLoop.postAt(Loop::Clock::now() + PassInterval, [this, desk] {
            mKeepingAwake = false;
            if (!desk->inputs.busy() && !desk->windows.busy()) return;
            if (!mPassed.exchange(false)) wake(true);
            keepAwake();
        });
    }
} // namespace runtime
