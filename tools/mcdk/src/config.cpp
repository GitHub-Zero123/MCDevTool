#include <mcdk/config.hpp>

#include <algorithm>
#include <charconv>
#include <cstdlib>
#include <fstream>
#include <iostream>
#include <iterator>
#include <stdexcept>
#include <string>
#include <system_error>

#include <mcdevtool/env.h>
#include <mcdevtool/utils.h>
#include <nlohmann/json.hpp>

#include <mcdk/env.hpp>
#include <mcdk/macos_paths.hpp>
#include <mcdk/plugin_declarations.hpp>

namespace mcdk {
    namespace {
        using Json = nlohmann::json;

        // 配置里写的路径。macOS 上顺带把 Windows 路径换成本机的对应位置。
        std::filesystem::path configuredPath(const std::string& text) {
#ifdef __APPLE__
            return localizePath(text);
#else
            return std::filesystem::u8path(text);
#endif
        }

        // 换不到本机目录的 Windows 路径，提示一次后跳过。
        bool isAvailable([[maybe_unused]] const std::string& text, [[maybe_unused]] const std::filesystem::path& path) {
#ifdef __APPLE__
            std::error_code error;
            if (isWindowsPath(text) && !std::filesystem::exists(path, error)) {
                std::cerr << "[WARN] 这台 Mac 上找不到 " << text << " 对应的目录，已跳过\n";
                return false;
            }
#endif
            return true;
        }

        std::vector<UserModDirConfig> parseModDirectories(const Json& value) {
            if (!value.is_array()) {
                throw std::runtime_error("Mod directories configuration should be an array.");
            }

            std::vector<UserModDirConfig> directories;
            directories.reserve(value.size());
            for (const auto& item : value) {
                UserModDirConfig directory;
                std::string      text = "./";
                if (item.is_string()) {
                    text                = item.get<std::string>();
                    directory.hotReload = true;
                } else if (item.is_object()) {
                    text                = item.value("path", "./");
                    directory.hotReload = item.value("hot_reload", true);
                    directory.enabled   = item.value("enabled", true);
                } else {
                    throw std::runtime_error("Invalid mod directory configuration format.");
                }

                directory.path = configuredPath(text);
                if (directory.enabled && isAvailable(text, directory.path)) {
                    directories.push_back(std::move(directory));
                }
            }
            return directories;
        }

        WorldSourceConfig parseWorldSource(const Json& root) {
            const auto setting = root.find("world_source_path");
            if (setting == root.end() || (setting->is_string() && setting->get<std::string>() == "auto")) {
                return {};
            }
            if (setting->is_null() || (setting->is_string() && setting->get<std::string>().empty())) {
                return {.mode = WorldSourceConfig::Mode::Disabled};
            }
            if (!setting->is_string()) {
                throw std::runtime_error("world_source_path 必须为路径字符串、auto 或 null。");
            }
            return {
                .mode = WorldSourceConfig::Mode::Path,
                .path = configuredPath(setting->get<std::string>()),
            };
        }

        constexpr std::string_view kWorldKeys[] = {
            "world_name",     "world_folder_name", "world_source_path", "reset_world",      "auto_join_game",
            "world_seed",     "world_type",        "game_mode",         "enable_cheats",    "keep_inventory",
            "do_weather_cycle", "do_daylight_cycle", "experiment_options",
        };

        template <class T>
        void readIfPresent(const Json& source, const char* key, T& target) {
            if (const auto found = source.find(key); found != source.end()) {
                target = found->get<T>();
            }
        }

        void parseDebugOptions(const Json& root, DebugModOptions& options) {
            const auto value = root.find("debug_options");
            if (value == root.end() || !value->is_object()) {
                return;
            }
            // Serialize the README-defined object once; the embedded Python module is the only consumer of this data.
            options.serializedJson = value->dump();
        }

        GameLogProtocol parseLogProtocol(const Json& root) {
            const auto value = root.find("log_protocol");
            if (value == root.end()) {
                return GameLogProtocol::Stdio;
            }
            if (!value->is_number_integer()) {
                throw std::runtime_error("log_protocol must be an integer: 0 (stdio) or 1 (Safaia).");
            }

            switch (value->get<int>()) {
                case 0:
                    return GameLogProtocol::Stdio;
                case 1:
                    return GameLogProtocol::Safaia;
                default:
                    throw std::runtime_error("log_protocol must be 0 (stdio) or 1 (Safaia).");
            }
        }

        PackLinkMode parsePackLinkMode(const Json& root) {
            const auto mode = root.find("pack_link_mode");
            if (mode == root.end() || *mode == "global") {
                return PackLinkMode::Global;
            }
            if (*mode == "world") {
                return PackLinkMode::World;
            }
            throw std::runtime_error("pack_link_mode must be \"global\" or \"world\".");
        }

        void parseWindowStyle(const Json& root, MCDevTool::Style::StyleConfig& style) {
            const auto value = root.find("window_style");
            if (value == root.end()) {
                return;
            }

            style.alwaysOnTop     = value->value("always_on_top", false);
            style.hideTitleBar    = value->value("hide_title_bar", false);
            style.hideTaskbarIcon = value->value("hide_taskbar_icon", false);

            if (const auto color = value->find("title_bar_color");
                color != value->end() && color->is_array() && color->size() >= 3) {
                style.titleBarColor = MCDevTool::Style::RgbColor{
                    .red   = (*color)[0].get<uint8_t>(),
                    .green = (*color)[1].get<uint8_t>(),
                    .blue  = (*color)[2].get<uint8_t>(),
                };
            }
            if (const auto opacity = value->find("opacity"); opacity != value->end() && opacity->is_number_integer()) {
                const int amount = opacity->get<int>();
                if (amount >= 0 && amount <= 255) {
                    style.windowOpacity = static_cast<uint8_t>(amount);
                }
            }
            if (const auto size = value->find("fixed_size");
                size != value->end() && size->is_array() && size->size() >= 2) {
                style.fixedSize = MCDevTool::Style::WindowSize{
                    .width  = (*size)[0].get<int>(),
                    .height = (*size)[1].get<int>(),
                };
            }
            if (const auto position = value->find("fixed_position");
                position != value->end() && position->is_array() && position->size() >= 2) {
                style.fixedPosition = MCDevTool::Style::WindowPosition{
                    .x = (*position)[0].get<int>(),
                    .y = (*position)[1].get<int>(),
                };
            }
            if (const auto corner = value->find("lock_corner"); corner != value->end() && corner->is_number_integer()) {
                style.lockCorner = static_cast<MCDevTool::Style::WindowCorner>(corner->get<int>());
            }
        }

#ifdef __APPLE__
        // 游戏来自导入过的测试版 APK，按版本选；没有指定时用最新的，没有这个版本时返回空。
        std::filesystem::path importedGame(const std::string& version) {
            const auto& games = MCDevTool::autoMatchGameExePaths();
            const auto  found = std::ranges::find_if(games, [&version](const auto& game) {
                return version.empty() || MCDevTool::gameVersionName(game) == version;
            });
            return found == games.end() ? std::filesystem::path{} : *found;
        }
#endif

        UserConfig parseUserConfigJson(const Json& root) {
            if (!root.is_object()) {
                throw std::runtime_error("配置文件根节点必须是 JSON 对象。");
            }

            UserConfig config;
#ifdef __APPLE__
            config.gameExecutablePath = importedGame(root.value("macos_game_version", ""));
            config.macosFrameRate     = root.value("macos_frame_rate", 0);
            if (config.macosFrameRate < 0 || config.macosFrameRate > 1000) {
                throw std::runtime_error("macos_frame_rate 应该是 0 到 1000 的整数，0 表示不指定。");
            }
#else
            config.gameExecutablePath = std::filesystem::u8path(root.value("game_executable_path", ""));
#endif
            config.modDirectories     = parseModDirectories(root.value("included_mod_dirs", Json::array({"./"})));

            applyWorldConfig(root, config.world);

            config.player.name = root.value("user_name", "developer");
            if (const auto skin = root.find("skin_info"); skin != root.end() && skin->is_object()) {
                config.player.skin = SkinConfig{
                    .slim = skin->value("slim", false),
                    .path = configuredPath(skin->value("skin", "")),
                };
                if (!isAvailable(skin->value("skin", ""), config.player.skin->path)) {
                    config.player.skin->path.clear();
                }
            }

            config.includeDebugMod     = root.value("include_debug_mod", true);
            config.packLinkMode        = parsePackLinkMode(root);
#ifdef __APPLE__
            // 安卓引擎不看存档里的包清单，包只能放在数据目录里；每个会话的数据目录本来就是独立的。
            config.packLinkMode = PackLinkMode::Global;
#endif
            config.hotReload.mods      = root.value("auto_hot_reload_mods", true);
            config.hotReload.ui        = root.value("auto_hot_reload_ui", false);
            config.hotReload.shaders   = root.value("auto_hot_reload_shaders", false);
            config.hotReload.materials = root.value("auto_hot_reload_materials", false);
            config.hotReload.particles = root.value("auto_hot_reload_particles", false);
            parseDebugOptions(root, config.debugOptions);
            config.logProtocol = parseLogProtocol(root);

            if (const auto debugger = root.find("modpc_debugger"); debugger != root.end() && debugger->is_object()) {
                config.modPcDebugger.enabled = debugger->value("enabled", false);
                config.modPcDebugger.port    = debugger->value("port", 5632);
            }
            if (const auto debugger = root.find("ptvsd_debugger"); debugger != root.end() && debugger->is_object()) {
                config.ptvsdDebugger.enabled = debugger->value("enabled", false);
                config.ptvsdDebugger.ip      = debugger->value("ip", "localhost");
                config.ptvsdDebugger.port    = debugger->value("port", 56788);
            }

            parseWindowStyle(root, config.windowStyle);

            if (const auto netease = root.find("netease_config"); netease != root.end() && netease->is_object()) {
                config.netease.chatExtension = netease->value("chat_extension", false);
            }
            if (const auto mcp = root.find("mcp_server_config"); mcp != root.end() && mcp->is_object()) {
                config.mcpServer.enabled    = mcp->value("enabled", false);
                config.mcpServer.serverIp   = mcp->value("server_ip", "localhost");
                config.mcpServer.serverPort = mcp->value("server_port", 19133);
            }
#ifdef __APPLE__
            // localhost 有 IPv6、IPv4 两个地址，监听时只占其中一个。两个 mcdk 会各占一个而都以为成功，
            // 客户端连到哪个游戏就全看它先试哪个地址。固定用一个，占用了才会如实报错。
            if (config.mcpServer.serverIp == "localhost") {
                config.mcpServer.serverIp = "127.0.0.1";
            }
#endif
            config.plugins = plugin_host::detail::parsePluginDeclarations(root);
            return config;
        }

        Json defaultConfigJson(const UserConfig& config) {
            return {
                {"included_mod_dirs", Json::array({"./"})},
                {"world_seed", nullptr},
                {"reset_world", config.world.reset},
                {"world_name", config.world.name},
                {"world_folder_name", config.world.folderName},
                {"world_source_path", "auto"},
                {"auto_join_game", config.world.autoJoin},
                {"include_debug_mod", config.includeDebugMod},
                {"log_protocol", static_cast<int>(config.logProtocol)},
                {"auto_hot_reload_mods", config.hotReload.mods},
                {"auto_hot_reload_ui", config.hotReload.ui},
                {"auto_hot_reload_shaders", config.hotReload.shaders},
                {"auto_hot_reload_materials", config.hotReload.materials},
                {"auto_hot_reload_particles", config.hotReload.particles},
                {"world_type", config.world.level.worldType},
                {"game_mode", config.world.level.gameMode},
                {"enable_cheats", config.world.level.enableCheats},
                {"keep_inventory", config.world.level.keepInventory},
#ifdef __APPLE__
                {"macos_game_version", ""}, // 用最新的，以后导入了新版本也一样
#else
                {"game_executable_path", MCDevTool::Utils::pathToGenericUtf8(config.gameExecutablePath)},
#endif
            };
        }

        Json readConfigJson(const std::filesystem::path& path) {
            auto result = plugin_host::detail::readConfigJson(path);
            if (!result) {
                throw std::runtime_error("配置文件解析失败，JSON异常，请检查格式是否正确。");
            }
            return std::move(*result);
        }
    } // namespace

    std::string noGameMessage() {
#ifdef __APPLE__
        return "还没有导入游戏。先到 https://mcdev.webapp.163.com 下载「手机版测试工具」，再执行 mcdk games install "
               "<APK 文件>";
#else
        return "未能找到有效的游戏exe文件。";
#endif
    }

    std::vector<std::string> knownConfigKeys() {
        std::vector<std::string> keys(std::begin(kWorldKeys), std::end(kWorldKeys));
        for (const auto* key : {"game_executable_path", "included_mod_dirs", "user_name", "skin_info",
                                "include_debug_mod", "pack_link_mode", "auto_hot_reload_mods", "auto_hot_reload_ui",
                                "auto_hot_reload_shaders", "auto_hot_reload_materials", "auto_hot_reload_particles",
                                "debug_options", "log_protocol", "modpc_debugger", "ptvsd_debugger", "window_style",
                                "netease_config", "mcp_server_config", "plugins", "macos_game_version",
                                "macos_frame_rate"}) {
            keys.emplace_back(key);
        }
        return keys;
    }

    std::vector<std::string>
    unknownOverrideKeys(const std::filesystem::path& path, const std::vector<std::string>& overrides) {
        const auto root  = std::filesystem::is_regular_file(path) ? readConfigJson(path) : Json::object();
        const auto known = knownConfigKeys();
        std::vector<std::string> unknown;
        for (const auto& expression : overrides) {
            const auto key = expression.substr(0, expression.find_first_of(".="));
            if (std::ranges::find(known, key) == known.end() && !(root.is_object() && root.contains(key))) {
                unknown.push_back(key);
            }
        }
        return unknown;
    }

    bool isWorldConfigKey(std::string_view key) noexcept {
        return std::find(std::begin(kWorldKeys), std::end(kWorldKeys), key) != std::end(kWorldKeys);
    }

    void applyWorldConfig(const Json& source, WorldProjectConfig& world) {
        readIfPresent(source, "world_name", world.name);
        readIfPresent(source, "world_folder_name", world.folderName);
        if (source.contains("world_source_path")) {
            world.source = parseWorldSource(source);
        }
        readIfPresent(source, "reset_world", world.reset);
        readIfPresent(source, "auto_join_game", world.autoJoin);

        auto& level = world.level;
        readIfPresent(source, "world_type", level.worldType);
        readIfPresent(source, "game_mode", level.gameMode);
        readIfPresent(source, "enable_cheats", level.enableCheats);
        readIfPresent(source, "keep_inventory", level.keepInventory);
        readIfPresent(source, "do_weather_cycle", level.doWeatherCycle);
        readIfPresent(source, "do_daylight_cycle", level.doDaylightCycle);
        if (const auto seed = source.find("world_seed"); seed != source.end()) {
            level.seed = seed->is_null() ? std::nullopt : std::optional<uint64_t>(seed->get<uint64_t>());
        }

        const auto experiments = source.find("experiment_options");
        if (experiments == source.end()) {
            return;
        }
        // 给了对象就整体启用并逐项取值；给 null 或其他值就是关闭。
        auto& options = level.experimentsOptions;
        options       = {};
        if (experiments->is_object()) {
            options.enable                     = true;
            options.dataDrivenBiomes           = experiments->value("data_driven_biomes", false);
            options.upcomingCreatorFeatures    = experiments->value("upcoming_creator_features", false);
            options.experimentalCreatorCameras = experiments->value("experimental_creator_cameras", false);
            options.gametest                   = experiments->value("gametest", false);
            options.deferredTechnicalPreview   = experiments->value("deferred_technical_preview", false);
        }
    }

    Json worldConfigToJson(const WorldProjectConfig& world) {
        Json source = "auto";
        if (world.source.mode == WorldSourceConfig::Mode::Disabled) {
            source = nullptr;
        } else if (world.source.mode == WorldSourceConfig::Mode::Path) {
            source = MCDevTool::Utils::pathToGenericUtf8(world.source.path);
        }

        const auto& level       = world.level;
        const auto& experiments = level.experimentsOptions;
        Json        options     = nullptr;
        if (experiments.enable) {
            options = {
                {"data_driven_biomes", experiments.dataDrivenBiomes},
                {"upcoming_creator_features", experiments.upcomingCreatorFeatures},
                {"experimental_creator_cameras", experiments.experimentalCreatorCameras},
                {"gametest", experiments.gametest},
                {"deferred_technical_preview", experiments.deferredTechnicalPreview},
            };
        }
        return {
            {"world_name", world.name},
            {"world_folder_name", world.folderName},
            {"world_source_path", std::move(source)},
            {"reset_world", world.reset},
            {"auto_join_game", world.autoJoin},
            {"world_seed", level.seed ? Json(*level.seed) : Json(nullptr)},
            {"world_type", level.worldType},
            {"game_mode", level.gameMode},
            {"enable_cheats", level.enableCheats},
            {"keep_inventory", level.keepInventory},
            {"do_weather_cycle", level.doWeatherCycle},
            {"do_daylight_cycle", level.doDaylightCycle},
            {"experiment_options", std::move(options)},
        };
    }

    std::optional<std::filesystem::path> selectGameExePath(const std::vector<std::filesystem::path>& paths) {
        if (paths.empty()) {
            return std::nullopt;
        }
        if (getEnvIsSubprocessMode()) {
            return paths.front();
        }
        if (paths.size() == 1) {
            const auto version = MCDevTool::gameVersionName(paths.front());
            std::cout << "Discovered game version: " << version << "  "
                      << MCDevTool::Utils::pathToGenericUtf8(paths.front()) << '\n';
            return paths.front();
        }

        std::cout << "Discovered game versions (newest first):\n";
        std::size_t versionWidth = 0;
        for (const auto& path : paths) {
            versionWidth = std::max(versionWidth, MCDevTool::gameVersionName(path).size());
        }
        for (std::size_t index = 0; index < paths.size(); ++index) {
            const auto version = MCDevTool::gameVersionName(paths[index]);
            std::cout << "  [" << index + 1 << "] " << version << std::string(versionWidth - version.size(), ' ')
                      << (index == 0 ? " [latest]" : "         ") << "  "
                      << MCDevTool::Utils::pathToGenericUtf8(paths[index]) << '\n';
        }

        while (true) {
            std::cout << "Select game version [1-" << paths.size() << "] (default 1): " << std::flush;
            std::string input;
            if (!std::getline(std::cin, input)) {
                std::cout << '\n';
                return paths.front();
            }
            const auto first = input.find_first_not_of(" \t");
            if (first == std::string::npos) {
                const auto version = MCDevTool::gameVersionName(paths.front());
                std::cout << "Selected: " << version << " [latest]\n";
                return paths.front();
            }
            const auto last = input.find_last_not_of(" \t");
            input           = input.substr(first, last - first + 1);

            std::size_t selected    = 0;
            const auto [end, error] = std::from_chars(input.data(), input.data() + input.size(), selected);
            if (error == std::errc{} && end == input.data() + input.size() && selected >= 1
                && selected <= paths.size()) {
                const auto& selectedPath = paths[selected - 1];
                const auto  version      = MCDevTool::gameVersionName(selectedPath);
                std::cout << "Selected: " << version << (selected == 1 ? " [latest]" : "") << '\n';
                return selectedPath;
            }
            std::cout << "Invalid selection. Enter a number from 1 to " << paths.size() << ".\n";
        }
    }

    UserConfig createDefaultConfig() {
        std::filesystem::path gameExecutablePath;
#ifdef __APPLE__
        gameExecutablePath = importedGame(""); // 一个都没有时留空，启动时再请用户导入
#else
        if (auto discovered = selectGameExePath(MCDevTool::autoMatchGameExePaths())) {
            gameExecutablePath = std::move(*discovered);
        } else {
            std::string input;
            std::cout << "请输入游戏可执行文件路径：";
            std::getline(std::cin, input);
            if (input.size() > 2 && input.front() == '"' && input.back() == '"') {
                input = input.substr(1, input.size() - 2);
            }
            gameExecutablePath = std::filesystem::u8path(input);
        }
        if (!std::filesystem::is_regular_file(gameExecutablePath)) {
            std::cerr << "路径无效，文件不存在。\n";
            std::exit(1);
        }
#endif

        UserConfig config;
        config.gameExecutablePath = std::move(gameExecutablePath);
        config.modDirectories.emplace_back("./", true, true);
        return config;
    }

    UserConfig parseUserConfig(std::string_view jsonText) {
        auto root = Json::parse(jsonText, nullptr, false, true);
        if (root.is_discarded()) {
            throw std::runtime_error("配置文件解析失败，JSON异常，请检查格式是否正确。");
        }
        return parseUserConfigJson(root);
    }

    UserConfig userParseConfig() {
        const auto configPath = std::filesystem::current_path() / ".mcdev.json";
        if (!std::filesystem::is_regular_file(configPath)) {
            auto          config = createDefaultConfig();
            std::ofstream output(configPath, std::ios::binary);
            output << defaultConfigJson(config).dump(4);
            return config;
        }
        return parseUserConfigJson(readConfigJson(configPath));
    }

    void applyConfigOverride(nlohmann::json& root, std::string_view expression) {
        const auto separator = expression.find('=');
        if (separator == std::string_view::npos || separator == 0) {
            throw std::runtime_error("覆写项格式应为 key=value：" + std::string(expression));
        }
        const auto key  = expression.substr(0, separator);
        const auto text = expression.substr(separator + 1);

        auto*       target = &root;
        std::size_t begin  = 0;
        while (true) {
            const auto dot     = key.find('.', begin);
            const auto segment = key.substr(begin, dot == std::string_view::npos ? dot : dot - begin);
            if (target->is_null()) {
                *target = nlohmann::json::object();
            }
            if (segment.empty() || !target->is_object()) {
                throw std::runtime_error("覆写项的键无效：" + std::string(key));
            }
            target = &(*target)[std::string(segment)];
            if (dot == std::string_view::npos) {
                break;
            }
            begin = dot + 1;
        }

        auto value = nlohmann::json::parse(text, nullptr, false);
        *target    = value.is_discarded() ? nlohmann::json(std::string(text)) : std::move(value);
    }

    UserConfig loadUserConfig(const std::filesystem::path& path, const std::vector<std::string>& overrides) {
        if (!std::filesystem::is_regular_file(path)) {
            throw std::runtime_error("配置文件不存在：" + MCDevTool::Utils::pathToGenericUtf8(path));
        }
        auto root = readConfigJson(path);
        if (!root.is_object()) {
            throw std::runtime_error("配置文件根节点必须是 JSON 对象。");
        }
        for (const auto& expression : overrides) {
            applyConfigOverride(root, expression);
        }
        return parseUserConfigJson(root);
    }

    bool updateGamePath(std::filesystem::path& path) {
        auto discovered = selectGameExePath(MCDevTool::autoMatchGameExePaths());
        if (!discovered) {
            return false;
        }
        path = std::move(*discovered);
        return true;
    }

    void tryUpdateUserGamePath(const std::filesystem::path& newPath) {
        const auto configPath          = std::filesystem::current_path() / ".mcdev.json";
        auto       config              = readConfigJson(configPath);
#ifdef __APPLE__
        config["macos_game_version"] = MCDevTool::gameVersionName(newPath);
#else
        config["game_executable_path"] = MCDevTool::Utils::pathToGenericUtf8(newPath);
#endif

        std::ofstream output(configPath, std::ios::binary | std::ios::trunc);
        output << config.dump(4);
    }

} // namespace mcdk
