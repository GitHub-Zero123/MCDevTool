#pragma once

#include <cstdint>
#include <filesystem>
#include <string>
#include <string_view>
#include <vector>

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#endif

namespace mcdk::detail {

#ifdef _WIN32
    class UniqueHandle {
    public:
        UniqueHandle() = default;
        explicit UniqueHandle(HANDLE handle) noexcept : mHandle(handle) {}
        ~UniqueHandle() { reset(); }

        UniqueHandle(const UniqueHandle&)            = delete;
        UniqueHandle& operator=(const UniqueHandle&) = delete;

        UniqueHandle(UniqueHandle&& other) noexcept : mHandle(other.release()) {}

        UniqueHandle& operator=(UniqueHandle&& other) noexcept {
            if (this != &other) {
                reset(other.release());
            }
            return *this;
        }

        [[nodiscard]] HANDLE get() const noexcept { return mHandle; }

        HANDLE* receive() noexcept {
            reset();
            return &mHandle;
        }

        HANDLE release() noexcept {
            const HANDLE handle = mHandle;
            mHandle             = nullptr;
            return handle;
        }

        void reset(HANDLE handle = nullptr) noexcept {
            if (mHandle != nullptr && mHandle != INVALID_HANDLE_VALUE) {
                CloseHandle(mHandle);
            }
            mHandle = handle;
        }

    private:
        HANDLE mHandle = nullptr;
    };

    [[nodiscard]] std::wstring convertUtf8ToUtf16(const std::string& utf8);
    // 按长度转换，内嵌的 \0 原样保留（环境块要用）。
    [[nodiscard]] std::string convertUtf16ToUtf8(std::wstring_view utf16);
#else
    struct SpawnOptions {
        std::vector<std::string> environment; // 空表示沿用当前的环境变量
        std::filesystem::path    directory;   // 空表示沿用当前目录
        int                      input  = -1; // 标准输入输出接到哪个描述符，-1 是 /dev/null
        int                      output = -1;
        int                      error  = -1;
        std::vector<int>         inherited;         // 另外留给子进程的描述符，其余一律不继承
        bool                     newSession = true; // 自成会话，终端的 Ctrl+C 只发给 mcdk
    };

    // 启动程序，返回进程号。失败抛 std::system_error。
    int spawnProcess(const std::vector<std::string>& arguments, const SpawnOptions& options);
#endif

    [[nodiscard]] std::uint32_t         currentProcessId() noexcept;
    [[nodiscard]] std::filesystem::path currentExecutablePath();
    [[nodiscard]] std::filesystem::path currentExecutableDirectory();
    void                                debuggerAttachToProcess(std::uint32_t processId, int port);

} // namespace mcdk::detail
