#include <iostream>
#include <string>
#include <string_view>
#include <thread>
#include <functional>
#include <vector>
#include <filesystem>
#include <fstream>
#include <mcdevtool.h>
#include "../src/window_capture.h"

#define NOMINMAX
#define WIN32_LEAN_AND_MEAN
#include <windows.h>

// 定义搜索Minecraft窗口句柄的函数 标题包含 L"Minecraft"
static HWND findMinecraftWindowHwnd() {
    struct Context {
        HWND hwnd;
    } ctx{nullptr};

    EnumWindows(
        [](HWND hwnd, LPARAM lParam) -> BOOL {
            auto& ctx = *(Context*)lParam;

            if (!IsWindowVisible(hwnd)) return TRUE;
            if (GetWindow(hwnd, GW_OWNER) != nullptr) return TRUE;

            // 标题过滤
            wchar_t buf[512];
            int     len = GetWindowTextW(hwnd, buf, 512);
            if (len == 0) return TRUE;

            std::wstring title = buf;
            if (title.find(L"Minecraft") == std::wstring::npos) return TRUE;

            ctx.hwnd = hwnd;
            return FALSE; // 找到了就停止枚举
        },
        (LPARAM)&ctx
    );

    return ctx.hwnd;
}

int main(int argc, char* argv[]) {
    SetConsoleCP(CP_UTF8);
    SetConsoleOutputCP(CP_UTF8);

    bool                  useFallback = false;
    std::filesystem::path outPut      = "capture.jpg";
    for (int i = 1; i < argc; ++i) {
        const std::string_view arg = argv[i];
        if (arg == "--fallback") {
            useFallback = true;
        } else {
            outPut = arg;
        }
    }

    HWND hwnd = findMinecraftWindowHwnd();
    if (!hwnd) {
        std::cerr << "Minecraft window not found." << std::endl;
        return 1;
    }
    DWORD pid = 0;
    GetWindowThreadProcessId(hwnd, &pid);

    auto data = useFallback
        ? MCDevTool::Style::Detail::captureWindowJpegFallback(hwnd)
        : MCDevTool::Style::captureMinecraftWindowJpeg(static_cast<int>(pid));
    if (!data.has_value()) {
        std::cerr << "Failed to capture Minecraft window: " << MCDevTool::Style::describeCaptureError(data.error())
                  << std::endl;
        return 1;
    }
    std::ofstream file(outPut, std::ios::binary);
    if (!file.is_open()) {
        std::cerr << "Failed to open output file: " << outPut << std::endl;
        return 1;
    }
    file.write(reinterpret_cast<const char*>(data->data()), static_cast<std::streamsize>(data->size()));
    file.close();
    if (!file) {
        std::cerr << "Failed to write screenshot: " << outPut << std::endl;
        return 1;
    }
    std::cout << "Screenshot saved to: " << std::filesystem::absolute(outPut) << std::endl;

    return 0;
}
