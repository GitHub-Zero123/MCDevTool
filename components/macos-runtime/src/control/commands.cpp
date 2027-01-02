#include "commands.hpp"

#include <algorithm>
#include <array>
#include <format>
#include <utility>

#include "../game/host.hpp"
#include "../log.hpp"
#include "../platform/main_thread.hpp"
#include "../python_call.hpp"
#include "fields.hpp"

namespace runtime {
    namespace {
        using Milliseconds = std::chrono::milliseconds;

        constexpr std::size_t MaxRequests = 128;
        constexpr std::size_t MaxCommand  = 128 * 1024;
        constexpr auto        AskInterval = Milliseconds(100);

        bool isCommand(const Json& value) {
            return value.is_object() && value.value("module_name", Json{}).is_string()
                && value.value("func_name", Json{}).is_string();
        }

        std::string nameOf(const Json& command) {
            return command["module_name"].get<std::string>() + "." + command["func_name"].get<std::string>();
        }

        Json commandIn(Fields& fields, const char* name) {
            const auto& command = fields.object(name);
            if (!isCommand(command)) fields.refuse(std::string("must have module_name and func_name in ") + name);
            if (command.dump(-1, ' ', false, Json::error_handler_t::replace).size() > MaxCommand) {
                fields.refuse(std::string("has more than 128 KB in ") + name);
            }
            return command;
        }

        Json refused(std::string_view reason) { return {{"state", "failed"}, {"error", reason}}; }
    } // namespace

    Json Commands::submit(const Json& params) {
        const auto request = std::make_shared<Request>();
        int        limit   = 30'000;
        try {
            Fields fields(params, "params");
            request->id      = fields.string("request_id", 128);
            request->command = commandIn(fields, "command");
            if (fields.has("condition")) request->condition = commandIn(fields, "condition");
            if (fields.has("queue_timeout_ms")) limit = fields.integer("queue_timeout_ms", 1, 300'000);
            if (fields.has("readiness")) {
                const auto readiness  = fields.string("readiness");
                request->needsScripts = readiness == "scripts";
                if (!request->needsScripts && readiness != "python") {
                    fields.refuse("must have the readiness python or scripts");
                }
            }
            fields.end();
        } catch (const InvalidRequest& error) {
            return refused(error.what());
        }
        request->asked = {request->command, request->condition, request->needsScripts};
        if (const auto known = find(params)) {
            return known->asked == request->asked ? describe(*known)
                                                  : refused("request_id is already used by another command");
        }
        if (mRequests.size() >= MaxRequests) {
            // 结果没有人来取的，留到放不下为止。
            const auto finished =
                std::ranges::find_if(mRequests, [](const Entry& entry) { return entry->state > State::Running; });
            if (finished == mRequests.end()) return refused("Too many commands are waiting");
            mRequests.erase(finished);
        }
        mRequests.push_back(request);
        mLoop.postAt(Loop::Clock::now() + Milliseconds(limit), [this, limit, watched = std::weak_ptr(request)] {
            const auto late = watched.lock();
            if (late && late->state == State::Queued) {
                finish(late, State::Failed, std::format("The command did not start within {} ms", limit));
            }
        });
        auto answer = describe(*request);
        pump();
        return answer;
    }

    Json Commands::result(const Json& params) {
        const auto request = find(params);
        return request ? describe(*request) : refused("Unknown request_id");
    }

    Json Commands::cancel(const Json& params) {
        const auto request = find(params);
        if (request && request->state == State::Queued) finish(request, State::Cancelled, nullptr);
        return result(params);
    }

    Json Commands::release(const Json& params) {
        const auto request = find(params);
        if (!request) return refused("Unknown request_id");
        if (request->state <= State::Running) return refused("The command has not finished");
        mRequests.remove(request);
        return {{"request_id", request->id}, {"state", "released"}};
    }

    void Commands::start(const std::vector<std::string>& commands) {
        for (const auto& text : commands) {
            const auto request = std::make_shared<Request>();
            request->command   = Json::parse(text, nullptr, false);
            if (!isCommand(request->command)) {
                logError("Launcher", "启动命令不是引擎认识的格式：{}", text);
                return;
            }
            const auto take = [&](const char* key) {
                auto value = request->command.value(key, Json{});
                request->command.erase(key);
                return value;
            };
            request->needsScripts = take("readiness") != "python";
            if (const auto expression = take("wait_for"); expression.is_string()) {
                request->condition = pythonExpression("bool(" + expression.get<std::string>() + ")");
            }
            request->done = [this](const Request& finished) {
                const auto& value = finished.value;
                if (finished.state != State::Completed || value == false || value == -1) {
                    logError("Launcher", "启动命令 {} 没有成功：{}", nameOf(finished.command), value.dump());
                    mStartup.clear();
                }
                startNext();
            };
            mStartup.push_back(request);
        }
        startNext();
    }

    void Commands::startNext() {
        if (mStartup.empty()) return;
        mRequests.push_back(mStartup.front());
        mStartup.pop_front();
        pump();
    }

    void Commands::runtimeMessage(const std::string& text, const Json& message) {
        if (message.is_object()) {
            auto shown = message;
            shown.erase("rn_call_python");
            // mcdk 从这里得知最上面是哪个界面。
            log(LogLevel::Info, "GameRuntime", shown.dump(-1, ' ', false, Json::error_handler_t::replace));
            mScripts = mScripts || (message.contains("mtl_level") && message.contains("top_screen"));
        }
        if (!mPython && !mAsked && text.contains("event:engineIsReady()")) {
            mAsked = true;
            tryPython();
        }
        pump();
    }

    // 引擎说自己好了之后，可能还要过一会儿才真的能执行。
    void Commands::tryPython() {
        call(pythonExpression("True"), [this](bool succeeded, const Json& value) {
            mPython = succeeded && value == true;
            if (mPython) return mReady();
            mLoop.postAt(Loop::Clock::now() + AskInterval, [this] { tryPython(); });
        });
    }

    void Commands::stop() {
        mStartup.clear();
        std::erase_if(mRequests, [](const Entry& request) { return request->state == State::Queued && request->done; });
        for (const auto& request : mRequests) {
            if (request->state == State::Queued) finish(request, State::Failed, "The game is shutting down");
        }
    }

    void Commands::evaluate(std::string expression, std::function<void(const Json&)> done) {
        const auto request = std::make_shared<Request>();
        request->command   = pythonExpression(std::move(expression));
        request->done      = [done = std::move(done)](const Request& finished) {
            done(finished.state == State::Completed ? finished.value : Json{});
        };
        mRequests.push_front(request);
        pump();
    }

    std::size_t Commands::queued() const {
        return static_cast<std::size_t>(std::ranges::count(mRequests, State::Queued, &Request::state));
    }

    // 挑出下一件可以交给引擎的事。
    void Commands::pump() {
        if (mBusy || !mPython) return;
        const auto now   = Loop::Clock::now();
        const auto found = std::ranges::find_if(mRequests, [&](const Entry& entry) {
            return entry->state == State::Queued && (mScripts || !entry->needsScripts) && entry->nextAsk <= now;
        });
        if (found == mRequests.end()) return;
        const auto request = *found;
        if (request->condition.is_null()) {
            request->state = State::Running;
            call(request->command, [this, request](bool succeeded, const Json& value) {
                finish(request, succeeded ? State::Completed : State::Failed, value);
            });
            return;
        }
        call(request->condition, [this, request](bool, const Json& value) {
            if (value == true) {
                request->condition = nullptr;
            } else {
                request->nextAsk = Loop::Clock::now() + AskInterval;
                mLoop.postAt(request->nextAsk, [this] { pump(); });
            }
        });
    }

    void Commands::call(const Json& command, std::function<void(bool, const Json&)> answer) {
        mBusy               = true;
        const auto answered = [this, answer = std::move(answer)](const Json& reply) {
            mLoop.post([this, answer, reply] {
                mBusy             = false;
                const bool failed = !reply.is_object() || reply.value("code", Json(0)) != 0;
                answer(!failed, failed ? reply.value("error", Json(reply.dump())) : reply.value("ret", Json{}));
                pump();
            });
        };
        onMainThread([command, answered] { Game::instance().callPython(command, answered); });
    }

    void Commands::finish(const Entry& request, State state, Json value) {
        request->state = state;
        request->value = std::move(value);
        if (!request->done) return;
        mRequests.remove(request);
        request->done(*request);
    }

    Commands::Entry Commands::find(const Json& params) const {
        const auto id = params.is_object() ? params.value("request_id", Json{}) : Json{};
        if (!id.is_string() || id == "") return nullptr; // 启动命令没有编号
        const auto found = std::ranges::find_if(mRequests, [name = id.get<std::string>()](const Entry& entry) {
            return entry->id == name;
        });
        return found == mRequests.end() ? nullptr : *found;
    }

    Json Commands::describe(const Request& request) {
        constexpr std::array names{"queued", "running", "completed", "failed", "cancelled"};

        Json answer{
            {"request_id", request.id},
            {"state", names[static_cast<std::size_t>(request.state)]},
            {"side", "client"},
        };
        if (request.state == State::Completed) answer["value"] = request.value;
        if (request.state == State::Failed) answer["error"] = request.value;
        return answer;
    }
} // namespace runtime
