#include <mcdk/macos_paths.hpp>

#include <algorithm>
#include <cctype>
#include <string>
#include <vector>

namespace mcdk {
    namespace fs = std::filesystem;

    namespace {
        std::string forwardSlashes(std::string_view text) {
            std::string result(text);
            std::ranges::replace(result, '\\', '/');
            while (result.size() > 1 && result.ends_with('/')) {
                result.pop_back();
            }
            return result;
        }

        fs::path neighbour(const std::string& text) {
            if (text.size() <= 3) {
                return {}; // 只有盘符
            }
            std::vector<std::string> parts;
            for (const auto& part : fs::path(text.substr(3))) {
                parts.push_back(part.string());
            }
            std::error_code error;
            auto            directory = fs::current_path();
            for (int level = 0; level < 5 && directory.has_relative_path(); ++level) {
                directory = directory.parent_path();
                for (std::size_t count = std::min<std::size_t>(parts.size(), 3); count > 0; --count) {
                    auto candidate = directory;
                    for (std::size_t index = parts.size() - count; index < parts.size(); ++index) {
                        candidate /= parts[index];
                    }
                    if (fs::exists(candidate, error)) {
                        return candidate;
                    }
                }
            }
            return {};
        }
    } // namespace

    bool isWindowsPath(std::string_view text) noexcept {
        return text.size() >= 3 && std::isalpha(static_cast<unsigned char>(text[0])) != 0 && text[1] == ':'
            && (text[2] == '\\' || text[2] == '/');
    }

    fs::path localizePath(std::string_view text) {
        const auto normalized = forwardSlashes(text);
        if (isWindowsPath(text)) {
            if (auto path = neighbour(normalized); !path.empty()) {
                return path;
            }
        }
        return normalized;
    }

} // namespace mcdk
