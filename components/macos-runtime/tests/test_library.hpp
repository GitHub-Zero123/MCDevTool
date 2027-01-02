#pragma once

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <string>
#include <string_view>
#include <vector>

#include "../src/loader/elf_image.hpp"

// 现做一个安卓的 arm64 库写进文件，布局和引擎一样：第一段是各种表、展开异常的记录、代码，第二段是数据，
// 文件里的位置和内存里的差一页。
class TestLibrary {
public:
    static constexpr std::uint64_t Page = 0x4000;
    static constexpr std::uint64_t Code = Page;     // 前一页放表
    static constexpr std::uint64_t Data = 3 * Page; // 文件里是第二页；第一页重定位之后只读，第二页起可写
    static constexpr std::size_t   Zero = 3 * Page; // 后面还有这么多没有写在文件里的零

    static constexpr std::uint32_t Return = 0xd65f03c0;

    explicit TestLibrary(std::string name, std::vector<std::string> needed = {})
    : mName(std::move(name)),
      mNeeded(std::move(needed)) {}

    // 下一个函数会放在哪里。
    [[nodiscard]] std::uint64_t nextFunction() const { return Code + mCode.size() * 4; }

    std::uint64_t function(const std::string& name, const std::vector<std::uint32_t>& words) {
        const auto address = nextFunction();
        mExports.push_back({name, address, words.size() * 4, 2});
        mCode.insert(mCode.end(), words.begin(), words.end());
        return address;
    }
    // 数据里的一个字，装载时填上符号的地址。
    std::uint64_t slot(const std::string& symbol, bool weak = false) {
        const auto address = Slots + mSlots.size() * 8;
        mSlots.push_back({symbol, weak});
        return address;
    }
    void constructor(std::uint64_t function) { mConstructors.push_back(function); }

    // 跳到 slot 里的地址。place 是这几条指令所在的位置。
    static std::vector<std::uint32_t> jumpThrough(std::uint64_t place, std::uint64_t slot) {
        const auto pages = static_cast<std::uint32_t>((slot >> 12) - (place >> 12));
        return {
            0x90000010 | (pages & 3) << 29 | (pages >> 2 & 0x7ffff) << 5,      // ADRP X16, slot
            0xf9400210 | static_cast<std::uint32_t>((slot & 0xfff) / 8) << 10, // LDR X16, [X16, slot]
            0xd61f0200,                                                        // BR X16
        };
    }

    bool symbolic = false; // DT_SYMBOLIC
    bool gnuHash  = true;  // 否则用旧的那种散列表

    void write(const std::filesystem::path& directory) const {
        const auto image = build();
        std::ofstream(directory / mName, std::ios::binary)
            .write(reinterpret_cast<const char*>(image.data()), static_cast<std::streamsize>(image.size()));
    }

private:
    using Segment = runtime::ElfImage::Segment;
    using Symbol  = runtime::ElfImage::Symbol;

    static constexpr std::uint64_t Slots        = Data + 0x800;
    static constexpr std::uint64_t Constructors = Data + 0x400;

    struct Export {
        std::string   name;
        std::uint64_t address;
        std::uint64_t size;
        std::uint8_t  type; // 1 数据，2 函数
    };
    struct Slot {
        std::string symbol;
        bool        weak;
    };

    [[nodiscard]] std::vector<std::byte> build() const {
        std::vector<std::byte> file(4 * Page); // 表一页、代码一页、数据两页
        const auto             put = [&](std::uint64_t offset, const auto& value) {
            std::memcpy(file.data() + offset, &value, sizeof(value));
        };
        const auto putAll = [&](std::uint64_t offset, const auto& values) {
            std::memcpy(file.data() + offset, values.data(), values.size() * sizeof(values[0]));
        };
        const auto inFile = [](std::uint64_t address) { return address < Data ? address : address - Page; };

        // 符号：要别人提供的在前，导出的在后。
        std::string         names(1, 0);
        std::vector<Symbol> symbols(1);
        const auto          addName = [&](const std::string& name) {
            const auto position  = static_cast<std::uint32_t>(names.size());
            names               += name + '\0';
            return position;
        };
        for (const auto& slot : mSlots) {
            const bool own = std::ranges::any_of(mExports, [&](const auto& e) { return e.name == slot.symbol; });
            if (!own) symbols.push_back({addName(slot.symbol), std::uint8_t(slot.weak ? 0x20 : 0x12), 0, 0, 0, 0});
        }
        const auto firstExport = static_cast<std::uint32_t>(symbols.size());
        for (const auto& exported : mExports) {
            const auto info = static_cast<std::uint8_t>(0x10 | exported.type);
            symbols.push_back({addName(exported.name), info, 0, 1, exported.address, exported.size});
        }
        const auto indexOf = [&](const std::string& name) {
            const auto found = std::ranges::find_if(symbols, [&](const Symbol& symbol) {
                return symbol.name != 0 && names.c_str() + symbol.name == name;
            });
            return static_cast<std::uint64_t>(found - symbols.begin());
        };

        struct DynamicEntry {
            std::int64_t  tag;
            std::uint64_t value;
        };
        std::vector<DynamicEntry> dynamic;
        for (const auto& needed : mNeeded) dynamic.push_back({1, addName(needed)});

        struct Relocation {
            std::uint64_t offset, info;
            std::int64_t  addend;
        };
        std::vector<Relocation> relocations;
        for (std::size_t index = 0; index < mConstructors.size(); ++index) {
            relocations.push_back({Constructors + index * 8, 1027, static_cast<std::int64_t>(mConstructors[index])});
        }
        for (std::size_t index = 0; index < mSlots.size(); ++index) {
            relocations.push_back({Slots + index * 8, indexOf(mSlots[index].symbol) << 32 | 1025, 0});
        }

        constexpr std::uint64_t    Hash = 0x400, Symbols = 0x800, Names = 0x1000, Relocations = 0x1800, Unwind = 0x3000;
        std::vector<std::uint32_t> hash;
        if (gnuHash) { // 只有一个桶，布隆过滤器的位全是 1
            hash = {1, firstExport, 1, 6, ~0u, ~0u, firstExport};
            for (std::size_t index = firstExport; index < symbols.size(); ++index) {
                const runtime::ElfImage::Name name(names.c_str() + symbols[index].name);
                hash.push_back((name.gnuHash & ~1u) | (index + 1 == symbols.size() ? 1 : 0));
            }
        } else { // 一个桶，链上是全部符号
            hash = {1, static_cast<std::uint32_t>(symbols.size()), 1, 0};
            for (std::uint32_t index = 1; index < symbols.size(); ++index) {
                hash.push_back(index + 1 < symbols.size() ? index + 1 : 0);
            }
        }

        // 展开异常的表：表头、按地址排好的函数，后面是每个函数的记录。
        const auto count   = static_cast<std::uint32_t>(mExports.size());
        const auto records = Unwind + 12 + count * 8;
        put(Unwind, std::uint32_t{0x3b031b01});
        put(Unwind + 8, count);
        std::uint32_t function = 0;
        for (const auto& exported : mExports) {
            const auto record = records + function * 16;
            put(Unwind + 12 + function * 8, static_cast<std::int32_t>(exported.address - Unwind));
            put(Unwind + 16 + function * 8, static_cast<std::int32_t>(record - Unwind));
            put(record, std::uint32_t{12});
            put(record + 8, static_cast<std::int32_t>(exported.address - record - 8));
            put(record + 12, static_cast<std::uint32_t>(exported.size));
            ++function;
        }

        dynamic.push_back({gnuHash ? 0x6ffffef5 : 4, Hash});
        dynamic.push_back({5, Names});
        dynamic.push_back({6, Symbols});
        dynamic.push_back({7, Relocations});
        dynamic.push_back({8, relocations.size() * sizeof(Relocation)});
        dynamic.push_back({25, Constructors});
        dynamic.push_back({27, mConstructors.size() * 8});
        if (symbolic) dynamic.push_back({16, 0});
        dynamic.push_back({0, 0});

        const std::vector<Segment> segments{
            {Segment::Load, 5, 0, 0, 0, 2 * Page, 2 * Page, Page},
            {Segment::Load, 6, inFile(Data), Data, Data, 2 * Page, 2 * Page + Zero, Page},
            {Segment::Dynamic, 6, inFile(Data), Data, Data, dynamic.size() * 16, dynamic.size() * 16, 8},
            {Segment::Unwind, 4, Unwind, Unwind, Unwind, records - Unwind, records - Unwind, 4},
            {Segment::ReadOnly, 4, inFile(Data), Data, Data, Page, Page, 1},
        };
        constexpr unsigned char Identification[16]{0x7f, 'E', 'L', 'F', 2, 1, 1};
        put(0, Identification);
        put(16, std::uint32_t{183u << 16 | 3}); // arm64 的动态库
        put(32, std::uint64_t{64});             // 程序头紧跟在文件头之后
        put(54, static_cast<std::uint32_t>(segments.size() << 16 | sizeof(Segment)));
        putAll(64, segments);
        putAll(Hash, hash);
        putAll(Symbols, symbols);
        putAll(Names, names);
        putAll(Relocations, relocations);
        putAll(Code, mCode);
        putAll(inFile(Data), dynamic);
        std::fill_n(
            file.begin() + static_cast<std::ptrdiff_t>(inFile(Data + Page)),
            Page,
            std::byte{0x5a}
        ); // 可写的数据
        return file;
    }

    std::string                mName;
    std::vector<std::string>   mNeeded;
    std::vector<std::uint32_t> mCode;
    std::vector<Export>        mExports;
    std::vector<Slot>          mSlots;
    std::vector<std::uint64_t> mConstructors;
};
