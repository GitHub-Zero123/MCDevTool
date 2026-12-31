#include <mcdk/mc_game_request.hpp>

#include <algorithm>
#include <utility>

#include <mcdevtool/debug.h>

namespace mcdk::mc_game {
    using Json = nlohmann::json;

    Requester makeIpcRequester(std::shared_ptr<MCDevTool::Debug::DebugIPCServer> ipcServer) {
        return [ipcServer =
                    std::move(ipcServer)](std::string_view method, Json params, std::uint32_t waitMs) -> Outcome<Json> {
            if (!ipcServer || ipcServer->getClientCount() == 0) {
                return std::unexpected(
                    Failure{"GAME_NOT_READY", "No world is open. Wait until the player is in a world.", true}
                );
            }
            auto reply = ipcServer->requestJsonValue(method, std::move(params), waitMs);
            if (!reply.success) {
                if (reply.timeout) {
                    return std::unexpected(
                        Failure{
                            "GAME_TIMEOUT",
                            "The game did not answer in time (paused or loading?). The request may or may not have "
                            "run.",
                            true,
                        }
                    );
                }
                return std::unexpected(Failure{"IPC_ERROR", reply.errorMessage, true});
            }
            auto response =
                reply.responseValue ? std::move(*reply.responseValue) : Json::parse(reply.responseJson, nullptr, false);
            if (!response.is_object()) {
                return std::unexpected(Failure{"IPC_ERROR", "The game returned invalid JSON.", false});
            }
            if (response.value("ok", false)) {
                return response.contains("result") ? std::move(response["result"]) : Json::object();
            }
            const auto error = response.value("error", Json::object());
            return std::unexpected(
                Failure{
                    error.value("code", "GAME_EXCEPTION"),
                    error.value("message", "The game reported an error without a message."),
                    false,
                }
            );
        };
    }

    std::unexpected<Failure> invalid(std::string message) {
        return std::unexpected(Failure{"INVALID_ARGUMENT", std::move(message), false});
    }

    Outcome<void>
    onlyFields(const Json& value, std::initializer_list<std::string_view> allowed, std::string_view where) {
        if (!value.is_object()) {
            return invalid(std::string{where} + " must be an object.");
        }
        for (const auto& [key, ignored] : value.items()) {
            if (std::ranges::find(allowed, std::string_view{key}) == allowed.end()) {
                std::string names;
                for (const auto name : allowed) {
                    names += names.empty() ? "" : ", ";
                    names += name;
                }
                return invalid(
                    std::string{where} + ": unknown field \"" + key
                    + "\". Accepted: " + (names.empty() ? "none" : names) + "."
                );
            }
        }
        return {};
    }

    Outcome<int> readTimeoutMs(const Json& args) {
        const auto found = args.find("timeout_ms");
        if (found == args.end()) {
            return DefaultTimeoutMs;
        }
        if (!found->is_number_integer() || found->get<double>() < 500 || found->get<double>() > 60000) {
            return invalid("timeout_ms must be an integer from 500 to 60000.");
        }
        return found->get<int>();
    }

    Outcome<Request> parseRequest(const Json& arguments, std::string_view operations) {
        if (auto checked = onlyFields(arguments, {"op", "args"}, "arguments"); !checked) {
            return std::unexpected(checked.error());
        }
        const auto op = arguments.find("op");
        if (op == arguments.end() || !op->is_string()) {
            return invalid("op is required and must be a string. Available: " + std::string{operations} + ".");
        }
        const auto args = arguments.find("args");
        if (args != arguments.end() && !args->is_object()) {
            return invalid("args must be an object.");
        }
        return Request{op->get<std::string>(), args == arguments.end() ? Json::object() : *args};
    }

    std::string opOf(const Json& arguments) {
        return arguments.is_object() && arguments.contains("op") && arguments["op"].is_string()
                 ? arguments["op"].get<std::string>()
                 : std::string{"?"};
    }

    namespace {
        Json toolResult(Json body, const std::string& summary) {
            return Json{
                {"isError", !body.at("ok").get<bool>()},
                {"content", Json::array({Json{{"type", "text"}, {"text", summary}}})},
                {"structuredContent", std::move(body)},
            };
        }
    } // namespace

    Json successResult(std::string_view op, Json data, const std::string& summary) {
        return toolResult(Json{{"ok", true}, {"op", op}, {"data", std::move(data)}, {"error", nullptr}}, summary);
    }

    Json failureResult(std::string_view op, const Failure& failure) {
        return toolResult(
            Json{
                {"ok", false},
                {"op", op},
                {"data", nullptr},
                {"error", {{"code", failure.code}, {"message", failure.message}, {"retryable", failure.retryable}}},
            },
            std::string{op} + " failed: [" + failure.code + "] " + failure.message
        );
    }

} // namespace mcdk::mc_game
