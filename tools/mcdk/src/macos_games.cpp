#include "macos_games.hpp"

#include <cerrno>
#include <csignal>
#include <cstdlib>
#include <fstream>
#include <iostream>
#include <iterator>
#include <regex>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

#include <sys/wait.h>
#include <unistd.h>

#include <mcdevtool/macos.h>

#include <mcdk/config.hpp>

#include "game_process/platform.hpp"

namespace mcdk {
    namespace fs = std::filesystem;

    namespace {
        // 解到旁边再改名，中断了也不会留下不完整的版本。
        constexpr std::string_view StagingPrefix = ".importing-";

        class Staging {
        public:
            explicit Staging(const fs::path& games)
            : mPath(games / (std::string(StagingPrefix) + std::to_string(::getpid()))) {
                std::error_code error;
                for (const auto& entry : fs::directory_iterator(games, error)) {
                    const auto name = entry.path().filename().string();
                    // 上次被强行结束时留下的，名字里是当时的进程号。
                    if (name.starts_with(StagingPrefix)
                        && ::kill(std::atoi(name.c_str() + StagingPrefix.size()), 0) != 0) {
                        fs::remove_all(entry.path(), error);
                    }
                }
                fs::create_directories(mPath);
            }
            ~Staging() {
                std::error_code error;
                fs::remove_all(mPath, error);
            }
            Staging(const Staging&)            = delete;
            Staging& operator=(const Staging&) = delete;

            [[nodiscard]] const fs::path& path() const noexcept { return mPath; }

        private:
            fs::path mPath;
        };

        // 系统自带的 tar 能直接读 APK，出错的原因由它自己写到终端。
        void extract(const fs::path& apk, const fs::path& target, std::initializer_list<const char*> members) {
            std::vector<std::string> arguments{"/usr/bin/tar", "-xf", apk.string(), "-C", target.string()};
            arguments.insert(arguments.end(), members.begin(), members.end());
            const int child = detail::spawnProcess(arguments, {.error = STDERR_FILENO, .newSession = false});
            // Ctrl+C 让 tar 停下，这里接着清理。
            const auto interrupt = std::signal(SIGINT, SIG_IGN);
            int        status    = 0;
            while (::waitpid(child, &status, 0) < 0 && errno == EINTR) {}
            std::signal(SIGINT, interrupt);
            if (status != 0) {
                throw std::runtime_error("解不开这个文件，可能不是 APK，或者没有下载完整：" + apk.string());
            }
        }

        // 清单是二进制的，文字以 UTF-16 存放。去掉零字节就能当普通文本查，四段的版本号里面只有一个。
        std::string readVersion(const fs::path& manifest) {
            std::ifstream input(manifest, std::ios::binary);
            std::string   text(std::istreambuf_iterator<char>(input), {});
            std::erase(text, '\0');
            std::smatch version;
            if (!text.contains("com.netease.mctest")
                || !std::regex_search(text, version, std::regex(R"(\d+\.\d+\.\d+\.\d+)"))) {
                throw std::runtime_error("这不是网易「手机版测试工具」的 APK（包名应为 com.netease.mctest）");
            }
            return version.str();
        }

        // 拖进终端的文件名：特殊字符前有反斜杠，或者整个加了引号，末尾常带一个空格。
        std::string droppedFile(std::string_view text) {
            std::string name;
            char        quote = '\0';
            for (std::size_t index = 0; index < text.size(); ++index) {
                const char character = text[index];
                if (character == '\\' && quote == '\0' && index + 1 < text.size()) {
                    name += text[++index];
                } else if (quote == '\0' && (character == '\'' || character == '"')) {
                    quote = character;
                } else if (quote != '\0' && character == quote) {
                    quote = '\0';
                } else {
                    name += character;
                }
            }
            return name.substr(0, name.find_last_not_of(' ') + 1);
        }
    } // namespace

    fs::path importGame(const fs::path& apk) {
        const auto    games = MCDevTool::MacOS::gamesDirectory();
        const Staging staging(games);
        extract(apk, staging.path(), {"AndroidManifest.xml"});
        const auto version = readVersion(staging.path() / "AndroidManifest.xml");
        const auto target  = games / version;
        if (fs::is_directory(target)) {
            std::cerr << version << " 已经导入过\n";
        } else {
            std::cerr << "正在导入 " << version << "，约 3 GB...\n";
            extract(apk, staging.path(), {"assets", "lib/arm64-v8a"});
            fs::rename(staging.path(), target);
        }
        return MCDevTool::MacOS::gameLibrary(target);
    }

    fs::path askForGame() {
        std::cout << "还没有导入游戏。先到 https://mcdev.webapp.163.com 下载「手机版测试工具」，\n"
                     "再把 APK 文件拖进这个窗口，按回车："
                  << std::flush;
        std::string input;
        if (!std::getline(std::cin, input) || input.empty()) {
            throw std::runtime_error(noGameMessage());
        }
        return importGame(droppedFile(input));
    }

} // namespace mcdk
