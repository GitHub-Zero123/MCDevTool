#include "profiler.hpp"

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <span>
#include <string>
#include <unordered_set>
#include <utility>

#include "../loader/loader.hpp"
#include "../loader/memory.hpp"

namespace runtime {
    namespace {
        // 和 3.10 内置的 Tracy 0.11.1 一致：ServerQueryPacket、SourceLocationData。
        struct [[gnu::packed]] Question {
            std::uint8_t  kind;
            std::uint64_t address;
            std::uint32_t extra;
        };
        constexpr std::uint8_t AskSourceLocation = 3;

        struct SourceLocation {
            const char*   name; // 可以没有
            const char*   function;
            const char*   file;
            std::uint32_t line;
            std::uint32_t color;
        };

        // 抄一份，读不到时是空指针。抄下来的一直留着，采样端还会按它的地址来要内容。
        const char* copyOf(const char* text) {
            constexpr std::size_t                  Longest = 4096;
            static std::unordered_set<std::string> copies;

            std::string copy;
            for (std::array<char, 256> part; copy.size() < Longest;) {
                const auto address = reinterpret_cast<std::uintptr_t>(text) + copy.size();
                const auto wanted  = std::span(part).first(std::min(part.size(), PageSize - address % PageSize));
                if (!readMemory(address, std::as_writable_bytes(wanted))) return nullptr;
                const auto end = std::ranges::find(wanted, '\0');
                copy.append(wanted.begin(), end);
                if (end != wanted.end()) break;
            }
            return copies.insert(std::move(copy)).first->c_str();
        }

        SourceLocation describe(std::uint64_t address) {
            SourceLocation found{};
            if (readMemory(address, std::as_writable_bytes(std::span(&found, 1)))) {
                const auto* const name     = found.name == nullptr ? "" : copyOf(found.name);
                const auto* const function = copyOf(found.function);
                const auto* const file     = copyOf(found.file);
                if (name != nullptr && function != nullptr && file != nullptr) {
                    return {found.name == nullptr ? nullptr : name, function, file, found.line, found.color};
                }
            }
            return {.name = nullptr, .function = "???", .file = "???", .line = 0, .color = 0};
        }
    } // namespace

    int receiveQuestion(ReceiveFunction* receive, void* socket, void* buffer, int length, int timeout) {
        // 只有 Tracy 自己的那个线程来收。一个问题可能分几次收完。
        static std::byte*     start = nullptr;
        static SourceLocation answer;

        auto* const place = static_cast<std::byte*>(buffer);
        if (length == sizeof(Question)) start = place;
        const int received = receive(socket, buffer, length, timeout);
        if (start == nullptr || received != length || place + length != start + sizeof(Question)) return received;

        Question question{};
        std::memcpy(&question, start, sizeof(question));
        if (question.kind == AskSourceLocation) {
            answer           = describe(question.address);
            question.address = reinterpret_cast<std::uintptr_t>(&answer);
            std::memcpy(start, &question, sizeof(question));
        }
        start = nullptr;
        return received;
    }

    Symbols profilerInterposers() {
        static constexpr const char* Name    = "_ZN5tracy6Socket12RecvBufferedEPvii";
        constexpr auto               receive = [](void* socket, void* buffer, int length, int timeout) {
            static auto* const original =
                reinterpret_cast<ReceiveFunction*>(loader().find("libminecraftpe.so")->symbol(Name));
            return receiveQuestion(original, socket, buffer, length, timeout);
        };
        return {{Name, address(+receive)}};
    }
} // namespace runtime
