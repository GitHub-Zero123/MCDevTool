#include <mcdk/mc_command_mcp.hpp>

#include <string>
#include <utility>

namespace {
    using Json = nlohmann::json;
    using namespace mcdk::mc_game;

    constexpr std::size_t MaxCommands     = 50;
    constexpr std::size_t MaxCommandBytes = 2048;

    Json help() {
        return Json{
            {"operations",
             {{"/help", "This text."},
              {"/run",
               "args: {commands: [string, ...] (1-50, leading slash optional), as?: \"player\" (default, the first "
               "player) | player name | \"server\", stop_on_error?: bool, timeout_ms?: 500-60000 (default 10000)}"}}},
            {"result",
             "data.results has one entry per command: {command, ok, output: [lines]}. data.failed counts the "
             "commands with ok=false."},
            {"notes",
             Json::array(
                 {"All commands run in order within one server tick.",
                  "output is the game's own feedback text in the game's language, colour codes removed. Some "
                  "commands succeed without printing anything (/say, /me, /tellraw).",
                  "The engine gives no error text for most failed commands. Such an entry carries usage (the /help "
                  "syntax of that command: check the arguments, or nothing matched) or unknown_command=true.",
                  "\"server\" passes no executor to the engine, which then picks one of the online players. The "
                  "engine offers no true server console.",
#ifdef __APPLE__
                  "The Android engine drops a player who is sent more than about ten lines of command output at once. "
                  "/help is handled; for other listings that long, read the data with execute_code instead.",
#endif
                  "Only output produced while the command runs is collected."}
             )},
            {"example", Json::parse(R"({"op":"/run","args":{"commands":["/time set day","/time query daytime"]}})")},
        };
    }

    Outcome<Json> readRunParams(const Json& args) {
        if (auto checked = onlyFields(args, {"commands", "as", "stop_on_error", "timeout_ms"}, "/run"); !checked) {
            return std::unexpected(checked.error());
        }
        const auto commands = args.find("commands");
        if (commands == args.end() || !commands->is_array() || commands->empty() || commands->size() > MaxCommands) {
            return invalid("/run: commands must be an array of 1 to 50 strings.");
        }
        for (const auto& command : *commands) {
            if (!command.is_string()) {
                return invalid("/run: every command must be a string.");
            }
            const auto& text = command.get_ref<const std::string&>();
            if (text.find_first_not_of(" \t/") == std::string::npos || text.size() > MaxCommandBytes
                || text.find_first_of("\r\n") != std::string::npos) {
                return invalid("/run: each command must be one non-empty line of at most 2048 bytes.");
            }
        }
        Json params{{"commands", *commands}, {"as", "player"}, {"stop_on_error", false}};
        if (const auto as = args.find("as"); as != args.end()) {
            if (!as->is_string() || as->get_ref<const std::string&>().empty()) {
                return invalid("/run: as must be \"player\", \"server\" or a player name.");
            }
            params["as"] = *as;
        }
        if (const auto stop = args.find("stop_on_error"); stop != args.end()) {
            if (!stop->is_boolean()) {
                return invalid("/run: stop_on_error must be a boolean.");
            }
            params["stop_on_error"] = *stop;
        }
        return params;
    }

    Json run(const Requester& request, const std::string& op, const Json& args) {
        const auto params = readRunParams(args);
        if (!params) {
            return failureResult(op, params.error());
        }
        const auto timeout = readTimeoutMs(args);
        if (!timeout) {
            return failureResult(op, timeout.error());
        }
        if (!request) {
            return failureResult(op, {"GAME_NOT_READY", "No game is attached to this MCDK instance.", true});
        }
        auto body       = *params;
        body["timeout"] = *timeout / 1000.0;
        auto reply      = request("mc_command", std::move(body), static_cast<std::uint32_t>(*timeout) + 1000);
        if (!reply) {
            return failureResult(op, reply.error());
        }

        std::size_t failed = 0;
        std::size_t total  = 0;
        std::string lines;
        for (const auto& item : reply->at("results")) {
            const bool ok      = item.value("ok", false);
            const bool skipped = item.value("skipped", false);
            ++total;
            failed += ok ? 0 : 1;
            lines  += "\n" + std::string{ok ? "ok      " : skipped ? "skipped " : "failed  "}
                   + item.value("command", "");
            for (const auto& line : item.at("output")) {
                lines += "\n  " + line.get<std::string>();
            }
        }
        auto data      = std::move(*reply);
        data["failed"] = failed;
        return successResult(
            op,
            std::move(data),
            std::to_string(total - failed) + "/" + std::to_string(total) + " command(s) succeeded." + lines
        );
    }

} // namespace

namespace mcdk::mc_command_mcp {

    nlohmann::json handleRequest(const mc_game::Requester& request, const nlohmann::json& arguments) noexcept {
        const auto op = opOf(arguments);
        try {
            const auto parsed = parseRequest(arguments, "/help, /run");
            if (!parsed) {
                return failureResult(op, parsed.error());
            }
            if (parsed->op == "/help") {
                return successResult(op, help(), "mc_command: /run {commands:[...]}. See data for details.");
            }
            if (parsed->op == "/run") {
                return run(request, op, parsed->args);
            }
            return failureResult(
                op,
                {"UNKNOWN_OPERATION", "Unknown operation \"" + op + "\". Available: /help, /run.", false}
            );
        } catch (const std::exception& error) {
            return failureResult(op, {"INTERNAL", error.what(), false});
        }
    }

} // namespace mcdk::mc_command_mcp
