#include <mcdk/mc_world_mcp.hpp>

#include <algorithm>
#include <array>
#include <string>
#include <utility>

namespace {
    using Json = nlohmann::json;
    using namespace mcdk::mc_game;

    // 游戏内最多花这么久等改动生效（换维度）。
    constexpr int SettleMs = 10000;

    constexpr std::array<std::string_view, 3> Weathers{"clear", "rain", "thunder"};
    constexpr std::array<std::string_view, 4> Difficulties{"peaceful", "easy", "normal", "hard"};
    constexpr std::array<std::string_view, 3> GameModes{"survival", "creative", "adventure"};

    struct NamedTime {
        std::string_view name;
        int              ticks;
    };

    constexpr NamedTime NamedTimes[]{
        {"sunrise", 23000},
        {"day", 1000},
        {"noon", 6000},
        {"sunset", 12000},
        {"night", 13000},
        {"midnight", 18000},
    };

    Json help() {
        return Json{
            {"operations",
             {{"/help", "This text."},
              {"/state", "args: {timeout_ms?}. Players, time, weather, difficulty, game rules, seed, spawn, engine."},
              {"/set",
               "args: {time?: 0-23999 | sunrise|day|noon|sunset|night|midnight, weather?: clear|rain|thunder, "
               "difficulty?: peaceful|easy|normal|hard (or 0-3), game_mode?: survival|creative|adventure (or 0-2; "
               "the world default), rules?: {name: bool|int}, spawn?: {position: [x,y,z], dimension?}, player?: "
               "{name?, position?: [x,y,z] (feet), rotation?: [pitch,yaw], dimension? (needs position), "
               "game_mode?, health?}, timeout_ms?}"}}},
            {"result",
             "/set returns data.state (the same as /state, read after writing) and data.not_applied: one "
             "{field, requested, actual, reason} per value that did not take effect; empty means all applied."},
            {"notes",
             Json::array(
                 {"Without player.name the first player is changed.",
                  "rules accepts the names listed in state.rules (keep_inventory, pvp, random_tick_speed, ...) and "
                  "any /gamerule name (fallDamage, doImmediateRespawn, ...).",
                  "spawn y=32767 in state means no spawn height was ever set.",
                  "The call answers once the values are read back, after half a second at least."}
             )},
            {"example",
             Json::parse(R"({"op":"/set","args":{"time":"noon","weather":"clear","rules":{"keep_inventory":true}}})")},
        };
    }

    bool isIntegerIn(const Json& value, double low, double high) {
        return value.is_number_integer() && value.get<double>() >= low && value.get<double>() <= high;
    }

    bool isNumberIn(const Json& value, double low, double high) {
        return value.is_number() && value.get<double>() >= low && value.get<double>() <= high;
    }

    // 名字或下标，统一成名字。
    template <std::size_t N>
    Outcome<Json> readName(const Json& value, const std::array<std::string_view, N>& names, std::string_view field) {
        if (isIntegerIn(value, 0, N - 1)) {
            return Json(names[value.get<std::size_t>()]);
        }
        if (value.is_string()
            && std::ranges::find(names, std::string_view{value.get_ref<const std::string&>()}) != names.end()) {
            return value;
        }
        std::string accepted;
        for (const auto name : names) {
            accepted += accepted.empty() ? "" : ", ";
            accepted += name;
        }
        return invalid(std::string{field} + " must be one of " + accepted + ".");
    }

    Outcome<Json> readTime(const Json& value) {
        if (isIntegerIn(value, 0, 23999)) {
            return value;
        }
        if (value.is_string()) {
            for (const auto& named : NamedTimes) {
                if (value.get_ref<const std::string&>() == named.name) {
                    return Json(named.ticks);
                }
            }
        }
        return invalid("time must be 0-23999 or one of sunrise, day, noon, sunset, night, midnight.");
    }

    Outcome<Json> readRules(const Json& value) {
        if (!value.is_object() || value.empty()) {
            return invalid("rules must be a non-empty object of name: bool|integer.");
        }
        for (const auto& [name, rule] : value.items()) {
            // 名字会拼进 /gamerule 命令，只允许标识符字符。
            const bool plain = !name.empty() && name.size() <= 64 && std::ranges::all_of(name, [](char c) {
                return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || c == '_';
            });
            if (!plain || !(rule.is_boolean() || isIntegerIn(rule, 0, 2147483647))) {
                return invalid(
                    "rules." + name + ": names are letters and _, values are a bool or a non-negative integer."
                );
            }
        }
        return value;
    }

    Outcome<Json> readPosition(const Json& value, bool integers, std::string_view field) {
        const auto valid = [integers](const Json& axis) {
            return integers ? isIntegerIn(axis, -30000000, 30000000) : isNumberIn(axis, -30000000, 30000000);
        };
        if (!value.is_array() || value.size() != 3 || !std::ranges::all_of(value, valid)) {
            return invalid(std::string{field} + " must be [x, y, z]" + (integers ? " integers." : " numbers."));
        }
        return value;
    }

    Outcome<Json> readDimension(const Json& value, std::string_view field) {
        if (!isIntegerIn(value, 0, 2147483647)) {
            return invalid(std::string{field} + " must be a dimension id: 0 overworld, 1 nether, 2 the end.");
        }
        return value;
    }

    Outcome<void> store(Json& target, const char* key, Outcome<Json> value) {
        if (!value) {
            return std::unexpected(value.error());
        }
        target[key] = std::move(*value);
        return {};
    }

    Outcome<Json> readSpawn(const Json& value) {
        if (auto checked = onlyFields(value, {"position", "dimension"}, "spawn"); !checked) {
            return std::unexpected(checked.error());
        }
        if (!value.contains("position")) {
            return invalid("spawn.position is required.");
        }
        Json spawn  = Json::object();
        auto result = store(spawn, "position", readPosition(value["position"], true, "spawn.position"));
        if (result && value.contains("dimension")) {
            result = store(spawn, "dimension", readDimension(value["dimension"], "spawn.dimension"));
        }
        if (!result) {
            return std::unexpected(result.error());
        }
        return spawn;
    }

    Outcome<Json> readPlayer(const Json& value) {
        if (auto checked =
                onlyFields(value, {"name", "position", "rotation", "dimension", "game_mode", "health"}, "player");
            !checked) {
            return std::unexpected(checked.error());
        }
        if (value.size() == (value.contains("name") ? 1U : 0U)) {
            return invalid("player needs at least one of position, rotation, dimension, game_mode, health.");
        }
        if (value.contains("dimension") && !value.contains("position")) {
            return invalid("player.dimension needs player.position: the destination must be chosen.");
        }
        Json player = Json::object();
        for (const auto& [key, field] : value.items()) {
            Outcome<void> result{};
            if (key == "name") {
                if (!field.is_string() || field.get_ref<const std::string&>().empty()) {
                    return invalid("player.name must be a non-empty string.");
                }
                player["name"] = field;
            } else if (key == "position") {
                result = store(player, "position", readPosition(field, false, "player.position"));
            } else if (key == "rotation") {
                if (!field.is_array() || field.size() != 2 || !isNumberIn(field[0], -90, 90)
                    || !isNumberIn(field[1], -180, 180)) {
                    return invalid("player.rotation must be [pitch -90..90, yaw -180..180].");
                }
                player["rotation"] = field;
            } else if (key == "dimension") {
                result = store(player, "dimension", readDimension(field, "player.dimension"));
            } else if (key == "game_mode") {
                result = store(player, "game_mode", readName(field, GameModes, "player.game_mode"));
            } else {
                if (!isNumberIn(field, 0, 1000000)) {
                    return invalid("player.health must be a number from 0.");
                }
                player["health"] = field;
            }
            if (!result) {
                return std::unexpected(result.error());
            }
        }
        return player;
    }

    Outcome<Json> readSetValues(const Json& args) {
        if (auto checked = onlyFields(
                args,
                {"time", "weather", "difficulty", "game_mode", "rules", "spawn", "player", "timeout_ms"},
                "/set"
            );
            !checked) {
            return std::unexpected(checked.error());
        }
        Json values = Json::object();
        for (const auto& [key, value] : args.items()) {
            Outcome<void> result{};
            if (key == "time") {
                result = store(values, "time", readTime(value));
            } else if (key == "weather") {
                if (!value.is_string()) {
                    return invalid("weather must be one of clear, rain, thunder.");
                }
                result = store(values, "weather", readName(value, Weathers, "weather"));
            } else if (key == "difficulty") {
                result = store(values, "difficulty", readName(value, Difficulties, "difficulty"));
            } else if (key == "game_mode") {
                result = store(values, "game_mode", readName(value, GameModes, "game_mode"));
            } else if (key == "rules") {
                result = store(values, "rules", readRules(value));
            } else if (key == "spawn") {
                result = store(values, "spawn", readSpawn(value));
            } else if (key == "player") {
                result = store(values, "player", readPlayer(value));
            }
            if (!result) {
                return std::unexpected(result.error());
            }
        }
        if (values.empty()) {
            return invalid("/set needs at least one value to set.");
        }
        return values;
    }

    Json call(const Requester& request, const std::string& op, const Json& args) {
        const bool set = op == "/set";
        Json       body{{"op", set ? "set" : "state"}};
        if (set) {
            auto values = readSetValues(args);
            if (!values) {
                return failureResult(op, values.error());
            }
            body["values"] = std::move(*values);
        } else if (auto checked = onlyFields(args, {"timeout_ms"}, op); !checked) {
            return failureResult(op, checked.error());
        }
        const auto timeout = readTimeoutMs(args);
        if (!timeout) {
            return failureResult(op, timeout.error());
        }
        if (!request) {
            return failureResult(op, {"GAME_NOT_READY", "No game is attached to this MCDK instance.", true});
        }
        body["timeout"] = *timeout / 1000.0;
        const int wait  = *timeout + (set ? SettleMs : 0) + 1000;
        auto      reply = request("mc_world", std::move(body), static_cast<std::uint32_t>(wait));
        if (!reply) {
            return failureResult(op, reply.error());
        }
        if (!set) {
            const auto summary = "World state: " + std::to_string(reply->at("players").size()) + " player(s).";
            return successResult(op, std::move(*reply), summary);
        }
        std::string summary;
        for (const auto& failure : reply->at("not_applied")) {
            summary += "\n" + failure.value("field", "") + ": " + failure.value("reason", "");
        }
        summary = summary.empty()
                    ? "All values applied."
                    : std::to_string(reply->at("not_applied").size()) + " value(s) not applied:" + summary;
        return successResult(op, std::move(*reply), summary);
    }

} // namespace

namespace mcdk::mc_world_mcp {

    nlohmann::json handleRequest(const mc_game::Requester& request, const nlohmann::json& arguments) noexcept {
        const auto op = opOf(arguments);
        try {
            const auto parsed = parseRequest(arguments, "/help, /state, /set");
            if (!parsed) {
                return failureResult(op, parsed.error());
            }
            if (parsed->op == "/help") {
                return successResult(op, help(), "mc_world: /state, /set. See data for details.");
            }
            if (parsed->op == "/state" || parsed->op == "/set") {
                return call(request, op, parsed->args);
            }
            return failureResult(
                op,
                {"UNKNOWN_OPERATION", "Unknown operation \"" + op + "\". Available: /help, /state, /set.", false}
            );
        } catch (const std::exception& error) {
            return failureResult(op, {"INTERNAL", error.what(), false});
        }
    }

} // namespace mcdk::mc_world_mcp
