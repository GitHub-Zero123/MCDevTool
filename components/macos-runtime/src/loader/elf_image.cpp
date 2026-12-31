#include "elf_image.hpp"

#include <algorithm>
#include <cstring>
#include <format>
#include <stdexcept>
#include <string>
#include <utility>

namespace runtime {
    namespace {
        struct FileHeader { // Elf64_Ehdr
            unsigned char identification[16];
            std::uint16_t type;
            std::uint16_t machine;
            std::uint32_t version;
            std::uint64_t entry;
            std::uint64_t programHeaders;
            std::uint64_t sectionHeaders;
            std::uint32_t flags;
            std::uint16_t size;
            std::uint16_t programHeaderSize;
            std::uint16_t programHeaderCount;
        };
        constexpr unsigned char Elf64LittleEndian[]{0x7f, 'E', 'L', 'F', 2, 1};
        constexpr std::uint16_t SharedObject = 3;
        constexpr std::uint16_t Arm64        = 183;

        struct DynamicEntry { // Elf64_Dyn
            enum Tag : std::int64_t {
                Needed               = 1,
                CallRelocationsSize  = 2,
                SysvHash             = 4,
                Strings              = 5,
                Symbols              = 6,
                Relocations          = 7,
                RelocationsSize      = 8,
                Initializer          = 12,
                Symbolic             = 16,
                CallRelocations      = 23,
                InitializerArray     = 25,
                InitializerArraySize = 27,
                Flags                = 30,         // 值里的 2 也表示 Symbolic
                PackedRelocations    = 36,         // DT_RELR
                AndroidRelocations   = 0x60000011, // DT_ANDROID_RELA
                GnuHash              = 0x6ffffef5,
            };

            std::int64_t  tag;
            std::uint64_t value;
        };

        enum RelocationType : std::uint32_t { Absolute = 257, GlobalData = 1025, JumpSlot = 1026, Relative = 1027 };
        enum Binding : std::uint8_t { Local = 0, Weak = 2 };
        constexpr std::uint8_t DataObject = 1;

        constexpr std::uintptr_t Unresolved = ~std::uintptr_t{0};
    } // namespace

    ElfImage::Name::Name(std::string_view name) : text(name) {
        for (const unsigned char character : name) {
            gnuHash          = gnuHash * 33 + character;
            sysvHash         = (sysvHash << 4) + character;
            const auto high  = sysvHash & 0xf0000000;
            sysvHash        ^= high | high >> 24;
        }
    }

    std::vector<ElfImage::Segment> ElfImage::readSegments(std::span<const std::byte> fileStart) {
        FileHeader header{};
        std::memcpy(&header, fileStart.data(), std::min(sizeof(header), fileStart.size()));
        const auto size = header.programHeaderCount * sizeof(Segment);
        if (std::memcmp(header.identification, Elf64LittleEndian, sizeof(Elf64LittleEndian)) != 0
            || header.type != SharedObject || header.machine != Arm64 || header.programHeaderSize != sizeof(Segment)
            || header.programHeaders + size > fileStart.size()) {
            throw std::runtime_error("不是 arm64 的动态库");
        }
        std::vector<Segment> segments(header.programHeaderCount);
        std::memcpy(segments.data(), fileStart.data() + header.programHeaders, size);
        return segments;
    }

    std::size_t ElfImage::sizeInMemory(std::span<const Segment> segments) {
        std::uint64_t end = 0;
        for (const auto& segment : segments) {
            if (segment.type == Segment::Load) end = std::max(end, segment.address + segment.memorySize);
        }
        return end;
    }

    ElfImage::ElfImage(std::byte* base, std::vector<Segment> segments)
    : mBase(base),
      mSegments(std::move(segments)),
      mSize(sizeInMemory(mSegments)) {
        for (const auto& segment : mSegments) {
            if (segment.type == Segment::Dynamic) readDynamic(segment);
            if (segment.type == Segment::Unwind) readFunctions(segment);
        }
    }

    void ElfImage::readDynamic(const Segment& segment) {
        const std::span entries(at<const DynamicEntry>(segment.address), segment.memorySize / sizeof(DynamicEntry));
        const auto      value = [&](DynamicEntry::Tag tag) {
            const auto found = std::ranges::find(entries, tag, &DynamicEntry::tag);
            return found == entries.end() ? 0 : found->value;
        };
        if (value(DynamicEntry::PackedRelocations) != 0 || value(DynamicEntry::AndroidRelocations) != 0) {
            throw std::runtime_error("重定位表是压缩过的，还不支持"); // 引擎到 3.11 为止没有用
        }
        const auto relocations = [&](DynamicEntry::Tag table, DynamicEntry::Tag size) {
            return std::span(at<const Relocation>(value(table)), value(size) / sizeof(Relocation));
        };

        mStrings         = at<const char>(value(DynamicEntry::Strings));
        mRelocations     = relocations(DynamicEntry::Relocations, DynamicEntry::RelocationsSize);
        mCallRelocations = relocations(DynamicEntry::CallRelocations, DynamicEntry::CallRelocationsSize);
        mInitializer     = value(DynamicEntry::Initializer);
        mInitializers    = {
            at<const std::uintptr_t>(value(DynamicEntry::InitializerArray)),
            value(DynamicEntry::InitializerArraySize) / sizeof(std::uintptr_t)
        };
        mSymbolic = (value(DynamicEntry::Flags) & 2) != 0
                 || std::ranges::find(entries, DynamicEntry::Symbolic, &DynamicEntry::tag) != entries.end();
        for (const auto& entry : entries) {
            if (entry.tag == DynamicEntry::Needed) mNeeded.emplace_back(mStrings + entry.value);
        }
        if (const auto hash = value(DynamicEntry::GnuHash)) mGnuHash = at<const std::uint32_t>(hash);
        if (const auto hash = value(DynamicEntry::SysvHash)) mSysvHash = at<const std::uint32_t>(hash);
        mSymbols = {at<const Symbol>(value(DynamicEntry::Symbols)), countSymbols()};
    }

    // 动态段里没有符号的个数，要从散列表推出来。
    std::size_t ElfImage::countSymbols() const {
        if (mSysvHash != nullptr) return mSysvHash[1];
        if (mGnuHash == nullptr) return 0;
        const std::span buckets(mGnuHash + 4 + mGnuHash[2] * 2, mGnuHash[0]);
        const auto      first = mGnuHash[1]; // 前面这些没有导出，不在表里
        const auto*     chain = buckets.data() + buckets.size();
        auto            last  = std::ranges::max(buckets);
        if (last < first) return first;
        while ((chain[last - first] & 1) == 0) ++last;
        return last + 1;
    }

    void ElfImage::readFunctions(const Segment& segment) {
        // 编码方式固定：表头之后是 4 字节的 .eh_frame 位置、4 字节的个数，然后是相对表头的 32 位数对。
        const auto* header = at<const std::uint8_t>(segment.address);
        if (header[0] != 1 || header[1] != 0x1b || header[2] != 0x03 || header[3] != 0x3b) return;
        mFunctionTable = at<std::byte>(segment.address);
        mFunctions     = {at<const Function>(segment.address + 12), *at<const std::uint32_t>(segment.address + 8)};
    }

    const ElfImage::Symbol* ElfImage::find(const Name& name) const {
        const auto matches = [&](const Symbol& symbol) { return symbol.section != 0 && nameOf(symbol) == name.text; };
        if (mGnuHash != nullptr) {
            const auto [bucketCount, first, bloomCount, shift] =
                *reinterpret_cast<const std::uint32_t (*)[4]>(mGnuHash);
            const auto* bloom = reinterpret_cast<const std::uint64_t*>(mGnuHash + 4);
            const auto  hash  = name.gnuHash;
            const auto  bits  = std::uint64_t{1} << (hash % 64) | std::uint64_t{1} << ((hash >> shift) % 64);
            if ((bloom[hash / 64 % bloomCount] & bits) != bits) return nullptr; // 多数查找到这里就结束
            const auto* buckets = reinterpret_cast<const std::uint32_t*>(bloom + bloomCount);
            const auto* chain   = buckets + bucketCount;
            auto        index   = buckets[hash % bucketCount];
            if (index < first) return nullptr;
            while (true) {
                const auto entry = chain[index - first];
                if ((entry | 1) == (hash | 1) && matches(mSymbols[index])) return &mSymbols[index];
                if ((entry & 1) != 0) return nullptr;
                ++index;
            }
        }
        if (mSysvHash != nullptr) {
            const auto* buckets = mSysvHash + 2;
            const auto* chain   = buckets + mSysvHash[0];
            for (auto index = buckets[name.sysvHash % mSysvHash[0]]; index != 0; index = chain[index]) {
                if (matches(mSymbols[index])) return &mSymbols[index];
            }
        }
        return nullptr;
    }

    const ElfImage::Symbol* ElfImage::containing(std::uintptr_t address) const {
        const Symbol* best = nullptr;
        for (const auto& symbol : mSymbols) {
            if (symbol.section == 0 || addressOf(symbol) > address) continue;
            if (best == nullptr || symbol.value > best->value) best = &symbol;
        }
        const bool inside = best != nullptr && (best->size == 0 || address < addressOf(*best) + best->size);
        return inside ? best : nullptr;
    }

    std::uintptr_t ElfImage::resolve(const Symbol& symbol, const Scope& scope) const {
        const auto binding = symbol.info >> 4;
        if (symbol.section != 0 && (binding == Local || mSymbolic || scope.libraries.front() == this)) {
            return addressOf(symbol);
        }
        const Name        name(nameOf(symbol));
        const std::string text(name.text);
        if (const auto found = scope.interposed.find(text); found != scope.interposed.end()) {
            return reinterpret_cast<std::uintptr_t>(found->second);
        }
        for (const auto* library : scope.libraries) {
            if (const auto* found = library->find(name)) return library->addressOf(*found);
        }
        for (const auto* symbols : scope.system) {
            if (const auto found = symbols->find(text); found != symbols->end()) {
                return reinterpret_cast<std::uintptr_t>(found->second);
            }
        }
        if (binding == Weak) return 0;
        if ((symbol.info & 15) == DataObject) throw std::runtime_error("没有哪个库提供变量 " + text);
        return scope.missingFunction(name.text.data());
    }

    void ElfImage::relocate(const Scope& scope) const {
        std::vector<std::uintptr_t> values(mSymbols.size(), Unresolved);
        if (!values.empty()) values[0] = 0; // 编号 0 表示不涉及符号
        // 库自己导出的、要换掉的符号先填好，其余的第一次用到时再查。
        for (const auto& [name, replacement] : scope.interposed) {
            if (const auto* symbol = find(Name(name))) {
                values[static_cast<std::size_t>(symbol - mSymbols.data())] =
                    reinterpret_cast<std::uintptr_t>(replacement);
            }
        }
        const auto base = reinterpret_cast<std::uintptr_t>(mBase);
        for (const auto& table : {mRelocations, mCallRelocations}) {
            for (const auto& relocation : table) {
                auto&      target = *at<std::uintptr_t>(relocation.offset);
                const auto addend = static_cast<std::uintptr_t>(relocation.addend);
                const auto type   = static_cast<std::uint32_t>(relocation.info);
                if (type == Relative) {
                    target = base + addend;
                    continue;
                }
                if (type != Absolute && type != GlobalData && type != JumpSlot) {
                    throw std::runtime_error(std::format("不认识的重定位类型 {}", type));
                }
                const auto index = relocation.info >> 32;
                if (values[index] == Unresolved) values[index] = resolve(mSymbols[index], scope);
                target = values[index] + addend;
            }
        }
    }

    std::vector<std::uintptr_t> ElfImage::initializers() const {
        std::vector<std::uintptr_t> functions;
        if (mInitializer != 0) functions.push_back(reinterpret_cast<std::uintptr_t>(mBase + mInitializer));
        std::ranges::copy_if(mInitializers, std::back_inserter(functions), [](std::uintptr_t function) {
            return function != 0 && function != ~std::uintptr_t{0}; // 旧工具链留下的占位
        });
        return functions;
    }

    const std::uintptr_t* ElfImage::importSlot(std::string_view name) const {
        const auto found = std::ranges::find(mCallRelocations, name, [&](const Relocation& relocation) {
            return nameOf(mSymbols[relocation.info >> 32]);
        });
        return found == mCallRelocations.end() ? nullptr : at<const std::uintptr_t>(found->offset);
    }

    std::span<std::uint32_t> ElfImage::functionAt(std::uintptr_t address) const {
        const auto position = static_cast<std::int64_t>(address - reinterpret_cast<std::uintptr_t>(mFunctionTable));
        const auto next     = std::ranges::upper_bound(mFunctions, position, {}, &Function::start);
        if (next == mFunctions.begin()) return {};
        const auto& function = *std::prev(next);
        // 记录里依次是：长度、所属的公共记录、函数起点（相对这个数自己）、函数字节数。
        const auto* record = reinterpret_cast<const std::uint32_t*>(mFunctionTable + function.record);
        if (static_cast<std::int32_t>(record[2]) + function.record + 8 != function.start
            || position >= function.start + static_cast<std::int64_t>(record[3])) {
            return {};
        }
        return {reinterpret_cast<std::uint32_t*>(mFunctionTable + function.start), record[3] / 4};
    }

    std::span<std::uint32_t> ElfImage::code() const {
        const auto segment = std::ranges::find_if(mSegments, [](const Segment& candidate) {
            return candidate.type == Segment::Load && (candidate.flags & Segment::Execute) != 0;
        });
        if (segment == mSegments.end()) return {};
        const auto end   = segment->address + segment->fileSize;
        auto       begin = segment->address;
        if (!mFunctions.empty()) {
            // LLD 把只读数据放在代码前面，最后是展开异常用的记录，它们一完就是代码。
            const auto last = std::ranges::max(mFunctions, {}, &Function::record).record;
            if (last < mFunctions.front().start) {
                const auto* record = mFunctionTable + last;
                const auto  length = *reinterpret_cast<const std::uint32_t*>(record);
                begin = std::max(begin, static_cast<std::uint64_t>(record - mBase) + sizeof(length) + length);
            }
        }
        return {at<std::uint32_t>(begin), (end - begin) / 4};
    }

    std::string_view ElfImage::constants() const {
        const auto* const begin = reinterpret_cast<const char*>(mCallRelocations.data() + mCallRelocations.size());
        const auto* const end   = reinterpret_cast<const char*>(mFunctionTable);
        return begin < end && end < reinterpret_cast<const char*>(code().data()) ? std::string_view(begin, end) : "";
    }
} // namespace runtime
