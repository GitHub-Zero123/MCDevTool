// 采样端来问引擎里的一段程序叫什么：抄下来的名字不怕原来的释放，坏地址不会崩溃，别的问题原样放过。
#include <array>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <deque>
#include <iostream>
#include <span>
#include <string>
#include <vector>

#include <sys/mman.h>

#include "../src/game/profiler.hpp"
#include "../src/loader/memory.hpp"

namespace {
    int failures = 0;

    void check(bool condition, const std::string& what) {
        std::cout << (condition ? "ok      " : "FAILED: ") << what << '\n';
        if (!condition) ++failures;
    }

    struct SourceLocation {
        const char*   name;
        const char*   function;
        const char*   file;
        std::uint32_t line;
        std::uint32_t color;
    };

    using Packet = std::array<std::byte, 13>;

    std::deque<std::vector<std::byte>> arriving; // 每次收到的一段，空的表示还没有数据

    int receive(void*, void* buffer, int length, int) {
        if (arriving.empty()) return 0;
        const auto part = arriving.front();
        arriving.pop_front();
        if (part.empty() || std::ssize(part) > length) return -1;
        std::memcpy(buffer, part.data(), part.size());
        return static_cast<int>(part.size());
    }

    // 和引擎一样，一直收到够了为止。cuts 是在哪几处断开，返回引擎看到的问题。
    Packet ask(std::uint8_t kind, std::uint64_t address, const std::vector<std::size_t>& cuts = {}) {
        Packet sent{};
        sent[0] = std::byte{kind};
        std::memcpy(&sent[1], &address, sizeof(address));
        sent.back()       = std::byte{7};
        std::size_t begin = 0;
        for (const auto cut : cuts) {
            arriving.emplace_back(sent.begin() + begin, sent.begin() + cut);
            arriving.emplace_back();
            begin = cut;
        }
        arriving.emplace_back(sent.begin() + begin, sent.end());

        Packet seen{};
        for (std::size_t done = 0; done < seen.size();) {
            const int count = runtime::receiveQuestion(
                receive,
                nullptr,
                seen.data() + done,
                static_cast<int>(seen.size() - done),
                10
            );
            if (count == 0) break;
            if (count > 0) done += static_cast<std::size_t>(count);
        }
        return seen;
    }

    std::uint64_t addressIn(const Packet& packet) {
        std::uint64_t address = 0;
        std::memcpy(&address, &packet[1], sizeof(address));
        return address;
    }

    // 引擎照这个回答。
    SourceLocation answerTo(const void* asked, const std::vector<std::size_t>& cuts = {}) {
        const auto packet = ask(3, reinterpret_cast<std::uintptr_t>(asked), cuts);
        check(packet.front() == std::byte{3} && packet.back() == std::byte{7}, "问题的其他部分不变");
        return *reinterpret_cast<const SourceLocation*>(addressIn(packet));
    }

    bool unknown(const SourceLocation& answer) {
        return answer.name == nullptr && std::string("???") == answer.function && std::string("???") == answer.file
            && answer.line == 0;
    }
} // namespace

int main() {
    const auto* const nowhere = reinterpret_cast<const char*>(0x16100000160); // 崩溃时引擎去读的就是这个地址

    std::string name = "MarkEquippableMobForUpgradeToBodySlotSystem", function = "tick", file = "a/very/long/path.cpp";
    const SourceLocation original{name.c_str(), function.c_str(), file.c_str(), 29, 5};
    const auto           answer = answerTo(&original);
    const auto           again  = answerTo(&original, {1, 6});
    name.assign(name.size(), '-');
    function.assign(function.size(), '-');
    file.assign(file.size(), '-');
    check(
        std::string(answer.name) == "MarkEquippableMobForUpgradeToBodySlotSystem"
            && std::string(answer.function) == "tick" && std::string(answer.file) == "a/very/long/path.cpp"
            && answer.line == 29 && answer.color == 5,
        "原来的内容变了以后，抄下来的名字还在"
    );
    check(again.name == answer.name && again.file == answer.file, "分几次收到的问题也一样，同样的名字只抄一份");

    const SourceLocation nameless{nullptr, "f", "g", 1, 0};
    check(answerTo(&nameless).name == nullptr, "没有名字的仍然没有");

    check(unknown(answerTo(nowhere)), "整块数据读不到");
    for (const SourceLocation& broken :
         {SourceLocation{nowhere, "f", "g", 1, 0},
          SourceLocation{nullptr, nowhere, "g", 1, 0},
          SourceLocation{"n", "f", nullptr, 1, 0}}) {
        check(unknown(answerTo(&broken)), "其中一个名字读不到");
    }

    // 三页，最后一页不能读。
    const auto  memory = std::span(runtime::reserveAddresses(3 * runtime::PageSize), 3 * runtime::PageSize);
    const auto  usable = memory.first(2 * runtime::PageSize);
    auto* const middle = reinterpret_cast<char*>(memory.data()) + runtime::PageSize;
    auto* const last   = middle + runtime::PageSize - 1;
    runtime::allocate(usable);
    std::memset(middle - 100, 'x', 600);
    *last = 'y';
    const SourceLocation crossing{middle - 100, "f", "g", 1, 0};
    check(std::string(answerTo(&crossing).name) == std::string(600, 'x'), "跨页的长名字");
    const SourceLocation endless{last, "f", "g", 1, 0};
    check(unknown(answerTo(&endless)), "名字一直到不能读的地方都没有结束");
    *last = '\0';
    const SourceLocation atEnd{last, "f", "g", 1, 0};
    check(std::string(answerTo(&atEnd).name).empty(), "刚好在能读的地方结束");

    check(addressIn(ask(1, 0x1234)) == 0x1234, "别的问题不改");
    std::array<std::byte, 8> greeting{};
    arriving.emplace_back(8, std::byte{3});
    check(
        runtime::receiveQuestion(receive, nullptr, greeting.data(), 8, 10) == 8 && greeting[1] == std::byte{3},
        "握手时收的内容不改"
    );
    check(runtime::receiveQuestion(receive, nullptr, greeting.data(), 8, 10) == 0, "对方断开了");
    return failures == 0 ? 0 : 1;
}
