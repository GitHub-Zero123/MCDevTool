#pragma once

#include <string>
#include <string_view>
#include <vector>

namespace mcdk {

    namespace GameEnvironmentVariables {
        inline constexpr auto DebugOptions = L"MCDEV_DEBUG_OPTIONS";
        inline constexpr auto TargetModDirs = L"MCDEV_TARGET_MOD_DIRS";
        inline constexpr auto DebugIpcPort = L"MCDEV_DEBUG_IPC_PORT";
        inline constexpr auto LogProtocol = L"MCDEV_LOG_PROTOCOL";
    } // namespace GameEnvironmentVariables

    class GameEnvironmentBuilder final {
    public:
#ifdef _WIN32
        using Block = std::wstring; // CreateProcessW 的环境块
#else
        using Block = std::vector<std::string>; // NAME=VALUE
#endif

        GameEnvironmentBuilder& set(std::wstring_view name, std::wstring value);
        GameEnvironmentBuilder& setUtf8(std::wstring_view name, std::string_view value);

        // 当前进程的环境，去掉 MCDEV_* 之后加上这里设置的变量。
        [[nodiscard]] Block build() &&;

    private:
#ifdef _WIN32
        std::vector<std::wstring> mEntries;
#else
        Block mEntries;
#endif
    };

} // namespace mcdk
