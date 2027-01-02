#include <mcdk/mc_command_mcp.hpp>
#include <mcdk/mc_world_mcp.hpp>

#include <cstdlib>
#include <iostream>
#include <string>
#include <vector>

namespace {
    using Json     = nlohmann::json;
    namespace game = mcdk::mc_game;

    bool passed = true;

    void expect(bool condition, const std::string& message) {
        if (!condition) {
            std::cerr << "FAIL: " << message << '\n';
            passed = false;
        }
    }

    // 记录发给游戏的请求，按预设内容应答。
    struct FakeGame {
        std::vector<std::pair<std::string, Json>> requests;
        std::uint32_t                             waitMs = 0;
        game::Outcome<Json>                       reply  = Json::object();

        game::Requester requester() {
            return [this](std::string_view method, Json params, std::uint32_t wait) {
                requests.emplace_back(std::string{method}, std::move(params));
                waitMs = wait;
                return reply;
            };
        }
    };

    std::string codeOf(const Json& result) {
        const auto& error = result.at("structuredContent").at("error");
        return error.is_null() ? "" : error.at("code").get<std::string>();
    }

    void rejected(const char* tool, const std::string& text) {
        FakeGame   fake;
        const auto arguments = Json::parse(text);
        const auto result    = std::string{tool} == "mc_command"
                                 ? mcdk::mc_command_mcp::handleRequest(fake.requester(), arguments)
                                 : mcdk::mc_world_mcp::handleRequest(fake.requester(), arguments);
        expect(result.at("isError").get<bool>() && codeOf(result) == "INVALID_ARGUMENT", text + " must be rejected");
        expect(fake.requests.empty(), text + " must not reach the game");
    }

    void testArguments() {
        for (const auto* text : {
                 R"({})",
                 R"({"op":"/run","extra":1})",
                 R"({"op":"/run","args":[]})",
                 R"({"op":"/run","args":{}})",
                 R"({"op":"/run","args":{"commands":[]}})",
                 R"({"op":"/run","args":{"commands":"time set day"}})",
                 R"({"op":"/run","args":{"commands":[1]}})",
                 R"({"op":"/run","args":{"commands":[" / "]}})",
                 R"({"op":"/run","args":{"commands":["say a\nsay b"]}})",
                 R"({"op":"/run","args":{"commands":["list"],"as":""}})",
                 R"({"op":"/run","args":{"commands":["list"],"stop_on_error":1}})",
                 R"({"op":"/run","args":{"commands":["list"],"timeout_ms":100}})",
                 R"({"op":"/run","args":{"commands":["list"],"player":"a"}})",
             }) {
            rejected("mc_command", text);
        }
        for (const auto* text : {
                 R"({"op":"/state","args":{"time":1}})",
                 R"({"op":"/set"})",
                 R"({"op":"/set","args":{"timeout_ms":1000}})",
                 R"({"op":"/set","args":{"time":24000}})",
                 R"({"op":"/set","args":{"time":"evening"}})",
                 R"({"op":"/set","args":{"weather":"snow"}})",
                 R"({"op":"/set","args":{"difficulty":4}})",
                 R"({"op":"/set","args":{"game_mode":"spectator"}})",
                 R"({"op":"/set","args":{"rules":{}}})",
                 R"({"op":"/set","args":{"rules":{"pvp true\nkill":true}}})",
                 R"({"op":"/set","args":{"rules":{"pvp":"yes"}}})",
                 R"({"op":"/set","args":{"spawn":{"position":[1.5,2,3]}}})",
                 R"({"op":"/set","args":{"spawn":{}}})",
                 R"({"op":"/set","args":{"player":{}}})",
                 R"({"op":"/set","args":{"player":{"name":"a"}}})",
                 R"({"op":"/set","args":{"player":{"dimension":1}}})",
                 R"({"op":"/set","args":{"player":{"rotation":[91,0]}}})",
                 R"({"op":"/set","args":{"player":{"health":-1}}})",
                 R"({"op":"/set","args":{"player":{"hp":1}}})",
                 R"({"op":"/set","args":{"blocks":1}})",
             }) {
            rejected("mc_world", text);
        }
    }

    void testUnknownOperationAndHelp() {
        const game::Requester none;
        auto                  result = mcdk::mc_command_mcp::handleRequest(none, {{"op", "/made-up"}});
        expect(codeOf(result) == "UNKNOWN_OPERATION", "mc_command unknown op");
        result = mcdk::mc_world_mcp::handleRequest(none, {{"op", "/made-up"}});
        expect(codeOf(result) == "UNKNOWN_OPERATION", "mc_world unknown op");
        expect(!mcdk::mc_command_mcp::handleRequest(none, {{"op", "/help"}}).at("isError").get<bool>(), "command help");
        expect(!mcdk::mc_world_mcp::handleRequest(none, {{"op", "/help"}}).at("isError").get<bool>(), "world help");
        result = mcdk::mc_world_mcp::handleRequest(none, {{"op", "/state"}});
        expect(codeOf(result) == "GAME_NOT_READY", "no game attached");
    }

    void testNoWorld() {
        const auto request = game::makeIpcRequester(nullptr);
        const auto result =
            mcdk::mc_command_mcp::handleRequest(request, {{"op", "/run"}, {"args", {{"commands", {"list"}}}}});
        expect(codeOf(result) == "GAME_NOT_READY", "no world open");
    }

    void testCommandResult() {
        FakeGame fake;
        fake.reply        = Json::parse(R"({"as":"player","results":[
            {"command":"/say 中文","ok":true,"output":[]},
            {"command":"/nosuch","ok":false,"output":[],"unknown_command":true},
            {"command":"/list","ok":false,"output":[],"skipped":true}]})");
        const auto result = mcdk::mc_command_mcp::handleRequest(
            fake.requester(),
            Json::parse(R"({"op":"/run","args":{"commands":["/say 中文","/nosuch","/list"],"stop_on_error":true}})")
        );
        expect(!result.at("isError").get<bool>(), "a failed command is data, not a tool error");
        expect(result.at("structuredContent").at("data").at("failed") == 2, "failed count");
        const auto text = result.at("content")[0].at("text").get<std::string>();
        expect(text.starts_with("1/3 command(s) succeeded.") && text.find("中文") != std::string::npos, "summary");
        expect(fake.requests.at(0).first == "mc_command", "IPC method");
        const auto& sent = fake.requests.at(0).second;
        expect(sent.at("as") == "player" && sent.at("stop_on_error") == true && sent.at("timeout") == 10.0, "defaults");
        expect(fake.waitMs == 11000, "wait covers the game deadline");
    }

    void testSetNormalisesValues() {
        FakeGame fake;
        fake.reply =
            Json::parse(R"({"state":{},"not_applied":[{"field":"player.health","reason":"above max_health 20"}]})");
        const auto result = mcdk::mc_world_mcp::handleRequest(
            fake.requester(),
            Json::parse(R"({"op":"/set","args":{"time":"night","difficulty":3,"game_mode":1,"weather":"rain",
                "rules":{"keep_inventory":true},"spawn":{"position":[1,-60,3]},"player":{"health":100}}})")
        );
        const auto& values = fake.requests.at(0).second.at("values");
        expect(
            values.at("time") == 13000 && values.at("difficulty") == "hard" && values.at("game_mode") == "creative",
            "names and indices are normalised"
        );
        expect(fake.waitMs == 21000, "set waits for the values to settle");
        const auto text = result.at("content")[0].at("text").get<std::string>();
        expect(text.find("player.health: above max_health 20") != std::string::npos, "summary names the field");
    }

    void testGameErrorPassesThrough() {
        FakeGame fake;
        fake.reply        = std::unexpected(game::Failure{"PLAYER_NOT_FOUND", "No player named \"x\".", false});
        const auto result = mcdk::mc_command_mcp::handleRequest(
            fake.requester(),
            Json::parse(R"({"op":"/run","args":{"commands":["list"],"as":"x"}})")
        );
        expect(codeOf(result) == "PLAYER_NOT_FOUND" && result.at("isError").get<bool>(), "game error code");
    }
} // namespace

int main() {
    testArguments();
    testUnknownOperationAndHelp();
    testNoWorld();
    testCommandResult();
    testSetNormalisesValues();
    testGameErrorPassesThrough();
    std::cout << (passed ? "mc_game tools tests passed" : "mc_game tools tests failed") << '\n';
    return passed ? EXIT_SUCCESS : EXIT_FAILURE;
}
