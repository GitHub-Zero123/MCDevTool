#include "platform.hpp"

#include <iostream>
#include <stdexcept>
#include <vector>

#ifndef _WIN32
#include <system_error>

#include <fcntl.h>
#include <spawn.h>
#include <unistd.h>

#include <mcdevtool/macos.h>

extern char** environ;
#endif

#define _MCDEV_LOG_OUTPUT_ENDL "\n"

#ifdef MCDEV_LOG_FORCE_FLUSH_ENDL
#undef _MCDEV_LOG_OUTPUT_ENDL
#define _MCDEV_LOG_OUTPUT_ENDL std::endl
#endif

namespace mcdk::detail {

    std::filesystem::path currentExecutableDirectory() { return currentExecutablePath().parent_path(); }

#ifdef _WIN32
    std::uint32_t currentProcessId() noexcept { return GetCurrentProcessId(); }

    std::filesystem::path currentExecutablePath() {
        std::vector<wchar_t> buffer(512);
        while (true) {
            const auto written = GetModuleFileNameW(nullptr, buffer.data(), static_cast<DWORD>(buffer.size()));
            if (written == 0) {
                throw std::runtime_error("GetModuleFileNameW failed");
            }
            if (written < buffer.size() - 1) {
                return std::filesystem::path(std::wstring(buffer.data(), written));
            }
            buffer.resize(buffer.size() * 2);
        }
    }

    void debuggerAttachToProcess(std::uint32_t processId, int port) {
        std::string command;
        command.reserve(48);
        command.append("mcdbg.exe --pid ");
        command.append(std::to_string(processId));
        command.append(" --port ");
        command.append(std::to_string(port));

        STARTUPINFOA startupInfo = {sizeof(startupInfo)};
        PROCESS_INFORMATION processInfo = {};
        if (!CreateProcessA(
                nullptr,
                command.data(),
                nullptr,
                nullptr,
                FALSE,
                CREATE_NO_WINDOW,
                nullptr,
                nullptr,
                &startupInfo,
                &processInfo
            )) {
            std::cerr << "警告：无法启动mcdbg.exe附加调试器，请确保其在环境变量路径中。"
                      << _MCDEV_LOG_OUTPUT_ENDL;
            return;
        }

        UniqueHandle debuggerProcess(processInfo.hProcess);
        UniqueHandle debuggerThread(processInfo.hThread);
        std::cout << "调试器已启动，正在附加到进程PID：" << processId << " 端口：" << port << " ..."
                  << _MCDEV_LOG_OUTPUT_ENDL;
    }

    std::wstring convertUtf8ToUtf16(const std::string& utf8) {
        if (utf8.empty()) {
            return {};
        }
        const int wideLength = MultiByteToWideChar(
            CP_UTF8,
            0,
            utf8.data(),
            static_cast<int>(utf8.size()),
            nullptr,
            0
        );
        if (wideLength == 0) {
            throw std::runtime_error("Failed to convert UTF-8 to UTF-16.");
        }
        std::wstring utf16(wideLength, L'\0');
        MultiByteToWideChar(
            CP_UTF8,
            0,
            utf8.data(),
            static_cast<int>(utf8.size()),
            utf16.data(),
            wideLength
        );
        return utf16;
    }

    std::string convertUtf16ToUtf8(std::wstring_view utf16) {
        if (utf16.empty()) {
            return {};
        }
        const int length = WideCharToMultiByte(
            CP_UTF8,
            0,
            utf16.data(),
            static_cast<int>(utf16.size()),
            nullptr,
            0,
            nullptr,
            nullptr
        );
        if (length == 0) {
            throw std::runtime_error("Failed to convert UTF-16 to UTF-8.");
        }
        std::string utf8(length, '\0');
        WideCharToMultiByte(
            CP_UTF8,
            0,
            utf16.data(),
            static_cast<int>(utf16.size()),
            utf8.data(),
            length,
            nullptr,
            nullptr
        );
        return utf8;
    }
#else
    std::uint32_t currentProcessId() noexcept { return static_cast<std::uint32_t>(::getpid()); }

    std::filesystem::path currentExecutablePath() { return MCDevTool::MacOS::executablePath(); }

    int spawnProcess(const std::vector<std::string>& arguments, const SpawnOptions& options) {
        const auto pointers = [](const std::vector<std::string>& texts) {
            std::vector<char*> result;
            for (const auto& text : texts) {
                result.push_back(const_cast<char*>(text.c_str()));
            }
            result.push_back(nullptr);
            return result;
        };
        const auto argv = pointers(arguments);
        const auto envp = pointers(options.environment);

        posix_spawn_file_actions_t actions;
        posix_spawn_file_actions_init(&actions);
        const int standard[]{options.input, options.output, options.error};
        for (int target = 0; target < 3; ++target) {
            if (standard[target] < 0) {
                posix_spawn_file_actions_addopen(&actions, target, "/dev/null", O_RDWR, 0);
            } else if (standard[target] == target) {
                posix_spawn_file_actions_addinherit_np(&actions, target);
            } else {
                posix_spawn_file_actions_adddup2(&actions, standard[target], target);
            }
        }
        for (const int descriptor : options.inherited) {
            posix_spawn_file_actions_addinherit_np(&actions, descriptor);
        }
        if (!options.directory.empty()) {
            posix_spawn_file_actions_addchdir_np(&actions, options.directory.c_str());
        }
        posix_spawnattr_t attributes;
        posix_spawnattr_init(&attributes);
        posix_spawnattr_setflags(
            &attributes,
            POSIX_SPAWN_CLOEXEC_DEFAULT | (options.newSession ? POSIX_SPAWN_SETSID : 0)
        );

        pid_t     pid    = -1;
        const int result = posix_spawn(
            &pid,
            argv.front(),
            &actions,
            &attributes,
            argv.data(),
            options.environment.empty() ? environ : envp.data()
        );
        posix_spawn_file_actions_destroy(&actions);
        posix_spawnattr_destroy(&attributes);
        if (result != 0) {
            throw std::system_error(result, std::generic_category(), "无法启动 " + arguments.front());
        }
        return pid;
    }

    void debuggerAttachToProcess(std::uint32_t, int) {
        std::cerr << "警告：modpc_debugger（mcdbg 注入）只能在 Windows 上使用，本次忽略。" << _MCDEV_LOG_OUTPUT_ENDL;
    }
#endif

} // namespace mcdk::detail
