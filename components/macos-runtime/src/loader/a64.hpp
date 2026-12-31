#pragma once

#include <cstdint>

// arm64 指令里写着的地址。改写代码和在引擎里找函数都要读它们；place 是指令所在的位置。
namespace runtime::a64 {
    constexpr std::int64_t signedField(std::uint32_t word, int low, int bits) {
        return static_cast<std::int64_t>(static_cast<std::uint64_t>(word) << (64 - low - bits)) >> (64 - bits);
    }

    constexpr bool isCall(std::uint32_t word) { return (word & 0xfc000000) == 0x94000000; }           // BL
    constexpr bool isJump(std::uint32_t word) { return (word & 0xfc000000) == 0x14000000; }           // B
    constexpr bool isRegisterBranch(std::uint32_t word) { return (word & 0xfe000000) == 0xd6000000; } // BR、BLR、RET
    constexpr bool isAddress(std::uint32_t word) { return (word & 0x1f000000) == 0x10000000; }        // ADR、ADRP

    // B、BL、B.cond、CBZ、TBZ 的目标，别的指令返回空。
    constexpr const std::uint32_t* branchTarget(const std::uint32_t* place) {
        const auto word = *place;
        if (isCall(word) || isJump(word)) return place + signedField(word, 0, 26);
        if ((word & 0xfe000000) == 0x54000000) return place + signedField(word, 5, 19);
        if ((word & 0x7e000000) == 0x34000000) return place + signedField(word, 5, 19);
        if ((word & 0x7e000000) == 0x36000000) return place + signedField(word, 5, 14);
        return nullptr;
    }

    // ADR 的地址，ADRP 的页。
    inline std::uintptr_t addressIn(const std::uint32_t* place) {
        const auto word     = *place;
        const auto origin   = reinterpret_cast<std::uintptr_t>(place);
        const auto distance = static_cast<std::uintptr_t>(signedField(word, 5, 19) * 4 + (word >> 29 & 3));
        return (word >> 31) != 0 ? (origin & ~std::uintptr_t{0xfff}) + (distance << 12) : origin + distance;
    }
} // namespace runtime::a64
