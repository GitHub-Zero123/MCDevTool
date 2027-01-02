#include "options.hpp"

#include <charconv>
#include <cstdlib>
#include <iostream>
#include <string_view>
#include <utility>

namespace runtime {
    namespace {
        constexpr int MinSize      = 160;
        constexpr int MaxSize      = 16384;
        constexpr int MaxFrameRate = 1000;

        Options& parsed() {
            static Options options;
            return options;
        }

        [[noreturn]] void reject(const std::string& reason) {
            std::cerr << "McdkRuntime: " << reason << '\n';
            std::exit(2);
        }

        int integer(std::string_view name, std::string_view text, int least, int most) {
            int        number = 0;
            const auto end    = std::from_chars(text.data(), text.data() + text.size(), number).ptr;
            if (end != text.data() + text.size() || number < least || number > most) {
                reject(
                    std::string(name) + " 应该是 " + std::to_string(least) + " 到 " + std::to_string(most) + " 的整数："
                    + std::string(text)
                );
            }
            return number;
        }
    } // namespace

    void parseOptions(int argc, char** argv) {
        auto& options = parsed();
        for (int index = 1; index < argc; ++index) {
            const std::string_view name  = argv[index];
            const auto             value = [&] {
                if (index + 1 >= argc) reject(std::string(name) + " 后面缺少内容");
                return std::string(argv[++index]);
            };
            if (name == "--game-dir") {
                options.gameDirectory = value();
            } else if (name == "--data-dir") {
                options.dataDirectory = value();
            } else if (name == "--cache-dir") {
                options.cacheDirectory = value();
            } else if (name == "--command") {
                options.commands.push_back(value());
            } else if (name == "--lan") {
                options.lan = true;
            } else if (name == "--background") {
                options.background = true;
            } else if (name == "--width") {
                options.width = integer(name, value(), MinSize, MaxSize);
            } else if (name == "--height") {
                options.height = integer(name, value(), MinSize, MaxSize);
            } else if (name == "--x") {
                options.x = integer(name, value(), -MaxSize, MaxSize);
            } else if (name == "--y") {
                options.y = integer(name, value(), -MaxSize, MaxSize);
            } else if (name == "--name") {
                options.name = value();
            } else if (name == "--frame-rate") {
                options.frameRate = integer(name, value(), 1, MaxFrameRate);
            } else {
                reject("不认识的参数 " + std::string(name));
            }
        }
        for (const auto& [name, directory] :
             {std::pair{"--game-dir", &options.gameDirectory},
              std::pair{"--data-dir", &options.dataDirectory},
              std::pair{"--cache-dir", &options.cacheDirectory}}) {
            if (!std::filesystem::is_directory(*directory)) {
                reject(std::string(name) + " 需要一个已有的目录：" + directory->string());
            }
        }
    }

    const Options& options() { return parsed(); }
} // namespace runtime
