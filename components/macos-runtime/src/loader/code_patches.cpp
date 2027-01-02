#include "code_patches.hpp"

#include "a64.hpp"

#include <algorithm>
#include <array>
#include <bit>
#include <concepts>
#include <iterator>
#include <optional>

namespace runtime {
    namespace {
        // 指令里可能是寄存器的四个域，数值是起始位。
        enum Field : unsigned { Rd = 0, Rn = 5, Ra = 10, Rm = 16 };
        constexpr std::array Fields{Rd, Rn, Ra, Rm};

        constexpr unsigned      field(std::uint32_t word, Field at) { return word >> at & 31; }
        constexpr std::uint32_t replaced(std::uint32_t word, Field at, unsigned value) {
            return (word & ~(31u << at)) | value << at;
        }
        constexpr unsigned set(std::same_as<Field> auto... fields) { return ((1u << fields) | ...); }

        // 哪几个域是通用寄存器。覆盖 armv8-a 的全部指令，安卓的库只会用这些。
        unsigned generalFields(std::uint32_t word) {
            const auto is = [word](std::uint32_t mask, std::uint32_t value) { return (word & mask) == value; };
            if (is(0x1c000000, 0x10000000)) {                                                 // 立即数
                if (is(0x1f000000, 0x10000000) || is(0x1f800000, 0x12800000)) return set(Rd); // ADR、MOVZ
                return is(0x1f800000, 0x13800000) ? set(Rd, Rn, Rm) : set(Rd, Rn);            // EXTR
            }
            if (is(0x1c000000, 0x14000000)) {                                                 // 跳转、系统
                if (is(0x7c000000, 0x34000000) || is(0xffc00000, 0xd5000000)) return set(Rd); // CBZ、TBZ、MRS
                return is(0xfe000000, 0xd6000000) ? set(Rn) : 0;                              // BR、BLR、RET
            }
            if (is(0x0a000000, 0x08000000)) {                                                     // 读写内存
                if (is(0xbe000000, 0x0c000000)) return is(0x00800000, 0) ? set(Rn) : set(Rn, Rm); // LD1、ST1
                if (is(0x3f000000, 0x08000000)) return set(Rd, Rn, Ra, Rm);                       // LDXR、CAS
                const bool prefetch = is(0xffc00000, 0xf9800000) || is(0xffe00c00, 0xf8800000)
                                   || is(0xffe00c00, 0xf8a00800) || is(0xff000000, 0xd8000000);
                const auto data = prefetch || !is(0x04000000, 0) ? 0 : set(Rd);               // 向量寄存器不算
                if (is(0x3b000000, 0x18000000)) return data;                                  // 相对 PC
                if (is(0x3a000000, 0x28000000)) return data == 0 ? set(Rn) : set(Rd, Rn, Ra); // LDP
                return data | (is(0x01200400, 0x00200000) ? set(Rn, Rm) : set(Rn));           // 偏移在寄存器里、LDADD
            }
            if (is(0x0e000000, 0x0a000000)) {                                                // 寄存器
                if (is(0x1f000000, 0x1b000000)) return set(Rd, Rn, Ra, Rm);                  // MADD
                if (is(0x1fe00000, 0x1a400000)) return is(0x800, 0) ? set(Rn, Rm) : set(Rn); // CCMP
                return is(0x5fe00000, 0x5ac00000) ? set(Rd, Rn) : set(Rd, Rn, Rm);           // CLZ
            }
            if (is(0x7f20fc00, 0x1e200000) || is(0x7f200000, 0x1e000000)) { // 浮点和整数互换
                const auto operation = word >> 16 & 7;
                return operation == 2 || operation == 3 || operation == 7 ? set(Rn) : set(Rd);
            }
            if (is(0xbfe08c00, 0x0e000c00)) return is(0x2000, 0) ? set(Rn) : set(Rd); // DUP、INS；SMOV、UMOV
            return 0;
        }

        // 指令在哪几个域里提到了一个通用寄存器。
        unsigned mentions(std::uint32_t word, unsigned target) {
            unsigned candidates = 0;
            for (const auto at : Fields) candidates |= field(word, at) == target ? set(at) : 0;
            return candidates == 0 ? 0 : candidates & generalFields(word);
        }

        // 可能用到的向量寄存器，每位一个。宁可多算：这些域里是立即数时也算上。
        std::uint32_t vectorRegisters(std::uint32_t word) {
            const auto run = [](unsigned first, int count) {
                return std::rotl((1u << count) - 1, static_cast<int>(first));
            };
            if ((word & 0x0e000000) == 0x0e000000) {
                const bool table = (word & 0xbf208c00) == 0x0e000000; // TBL 从 Rn 起最多连用四个
                return run(field(word, Rd), 1) | run(field(word, Rn), table ? 4 : 1) | run(field(word, Ra), 1)
                     | run(field(word, Rm), 1);
            }
            if ((word & 0x0e000000) == 0x0c000000) {
                const bool structure = (word & 0xbe000000) == 0x0c000000; // LD4 从 Rt 起连用四个
                return run(field(word, Rd), structure ? 4 : 1) | run(field(word, Ra), 1);
            }
            return 0;
        }

        constexpr bool isJumpThroughX18(std::uint32_t word) { return word == 0xd61f0240; }
        constexpr bool isConditionalOnRegister(std::uint32_t word) { return (word & 0x7c000000) == 0x34000000; } // CBZ
        constexpr bool isLiteralLoad(std::uint32_t word) { return (word & 0x3b000000) == 0x18000000; }

        // 执行之后栈指针变了的指令。适配代码靠栈指针找回借用的寄存器，不能处理它们。
        bool movesStack(std::uint32_t word) {
            constexpr unsigned Stack     = 31;
            const bool         pair      = (word & 0x3a800000) == 0x28800000;
            const bool         single    = (word & 0x3b200400) == 0x38000400;
            const bool         immediate = (word & 0x3f000000) == 0x11000000;
            const bool         extended  = (word & 0x3fe00000) == 0x0b200000;
            return ((pair || single) && field(word, Rn) == Stack)
                || ((immediate || extended) && field(word, Rd) == Stack);
        }

        // 写入 target 而不看它原来的值。拿不准的不算。
        bool overwrites(std::uint32_t word, unsigned target) {
            const bool keeps   = (word & 0x7f800000) == 0x72800000 || (word & 0x7f800000) == 0x33000000; // MOVK、BFI
            const bool compute = ((word & 0x1c000000) == 0x10000000 && !keeps) || (word & 0x0e000000) == 0x0a000000;
            const bool load    = (word & 0x3ec00000) == 0x38400000;
            return (compute || load) && mentions(word, target) == set(Rd);
        }

        // 通用寄存器 target 里的值，在函数的哪些地方以后还会被读到。只会多说，不会少说：
        // 运行时才知道跳到哪里的 BR，按可能跳到任何一个基本块算。
        struct Liveness {
            bool atBlockStart = false; // 某个基本块的开头
            bool afterCall    = false; // 某次函数调用之后
        };
        Liveness livenessOf(std::span<const std::uint32_t> function, unsigned target) {
            // 函数以外的都算作函数结尾，那里是 false。
            const auto indexOf = [&](const std::uint32_t* place) {
                const bool inside = place >= function.data() && place < function.data() + function.size();
                return inside ? static_cast<std::size_t>(place - function.data()) : function.size();
            };
            std::vector<bool> starts(function.size() + 1);
            for (std::size_t index = 0; index < function.size(); ++index) {
                const auto* const destination = a64::branchTarget(&function[index]);
                if (destination == nullptr && !a64::isRegisterBranch(function[index])) continue;
                starts[index + 1]            = true;
                starts[indexOf(destination)] = true;
            }
            Liveness          found;
            std::vector<bool> live(function.size() + 1); // 这条指令之前；从后往前推，直到不再变多
            for (bool changed = true; changed;) {
                changed = false;
                for (auto index = function.size(); index-- > 0;) {
                    const auto        word        = function[index];
                    const auto* const destination = a64::branchTarget(&function[index]);
                    const bool        call        = a64::isCall(word) || (word & 0xfffffc1f) == 0xd63f0000; // BLR
                    const bool        leaves      = !call && (a64::isJump(word) || a64::isRegisterBranch(word));
                    const bool        anywhere    = (word & 0xfffffc1f) == 0xd61f0000 && found.atBlockStart; // BR

                    const bool after =
                        (!leaves && live[index + 1]) || (!call && live[indexOf(destination)]) || anywhere;
                    const bool now     = !overwrites(word, target) && (after || mentions(word, target) != 0);
                    changed            = changed || now != live[index];
                    live[index]        = now;
                    found.atBlockStart = found.atBlockStart || (now && starts[index]);
                    found.afterCall    = found.afterCall || (call && live[index + 1]);
                }
            }
            return found;
        }

        // 改写一个函数。
        class X18Function {
        public:
            X18Function(std::span<const std::uint32_t> function, CodeSpace& space, std::uint32_t threadSlot)
            : mSpace(space),
              mSlot(threadSlot / 8) {
                std::uint32_t used = 0x0000ffff; // v0 到 v15 传参数，或者要替调用者保存，不用
                for (const auto word : function) used |= vectorRegisters(word);
                // 被调用的函数可能改掉向量寄存器。x18
                // 的值通常不会跨过调用，但看得见被调用的函数没有用它的编译器可以这么做。
                if (used != ~0u && !livenessOf(function, 18).afterCall) {
                    mVector = 31 - static_cast<unsigned>(std::countl_one(used));
                }
                if (std::ranges::none_of(function, isJumpThroughX18)) return;
                for (unsigned candidate = 9; candidate < 18; ++candidate) {
                    if (!livenessOf(function, candidate).atBlockStart) mBranchRegister = candidate;
                }
            }

            [[nodiscard]] bool supports(const std::uint32_t& word) const {
                if (mVector && inVector(word)) return true;
                constexpr std::ptrdiff_t Reach    = 1 << 25; // B 指令，单位是 4 字节
                const auto               distance = mSpace.words.data() - &word;
                if (distance < -Reach || distance + std::ssize(mSpace.words) > Reach || movesStack(word)) return false;
                return !a64::isRegisterBranch(word) || (isJumpThroughX18(word) && mBranchRegister);
            }

            // 返回有没有绕道。
            bool rewrite(std::uint32_t& word) {
                if (const auto single = mVector ? inVector(word) : std::nullopt) {
                    word = *single;
                    return false;
                }
                auto* const start = mSpace.words.data() + mSpace.used;
                mNext             = start;
                if (a64::isRegisterBranch(word)) {
                    load(*mBranchRegister, *mBranchRegister);
                    emit(replaced(word, Rn, *mBranchRegister));
                } else {
                    writeAdapter(word);
                }
                mSpace.used = static_cast<std::size_t>(mNext - mSpace.words.data());
                word        = branch(&word, start);
                return true;
            }

        private:
            // 换成向量寄存器之后仍是一条指令的写法。
            [[nodiscard]] std::optional<std::uint32_t> inVector(std::uint32_t word) const {
                const auto named = mentions(word, 18);
                const bool wide  = (word >> 31) != 0;
                // LDR、STR，包括相对 PC 的；带符号扩展的除外。向量寄存器的那一种只差一位。
                const bool plain = (word & 0x3f800000) == 0x39000000 || (word & 0x3fa00000) == 0x38000000
                                || (word & 0x3fa00c00) == 0x38200800 || (word & 0xbf000000) == 0x18000000;
                const bool unprivileged = (word & 0x3f200c00) == 0x38000800;
                if (plain && !unprivileged && named == set(Rd)) return replaced(word | 0x04000000, Rd, *mVector);
                if ((word & 0x7fe0ffe0) == 0x2a0003e0) { // MOV 寄存器，变成 FMOV
                    if (named == set(Rd)) return (wide ? 0x9e670000 : 0x1e270000) | field(word, Rm) << 5 | *mVector;
                    if (named == set(Rm)) return (wide ? 0x9e660000 : 0x1e260000) | *mVector << 5 | field(word, Rd);
                }
                if ((word & 0xfffefc00) == (wide ? 0x9e660000 : 0x1e260000)) { // 与向量寄存器互传的 FMOV
                    const auto kept = field(word, named == set(Rd) ? Rn : Rd);
                    const auto move = wide ? 0x1e604000u : 0x1e204000u;
                    return named == set(Rd) ? move | kept << 5 | *mVector : move | *mVector << 5 | kept;
                }
                return std::nullopt;
            }

            // 借两个这条指令没提到的寄存器，其中一个顶替 x18。借用的先存到栈指针下面：
            // 苹果的调用约定保证系统不碰那里的 128 字节，安卓的代码也不往那里放东西。
            void writeAdapter(std::uint32_t& word) {
                std::array<unsigned, 2> borrowed{};
                for (unsigned found = 0, candidate = 0; found < 2; ++candidate) {
                    if (std::ranges::none_of(Fields, [&](Field at) { return field(word, at) == candidate; })) {
                        borrowed[found++] = candidate;
                    }
                }
                const auto [value, base] = borrowed;
                const auto leave         = [&](const std::uint32_t* destination) {
                    emit(0xa97f03e0 | base << 10 | value); // LDP value, base, [SP, #-16]
                    emit(branch(mNext, destination));
                };

                emit(0xa93f03e0 | base << 10 | value); // STP value, base, [SP, #-16]
                load(value, base);
                if (isConditionalOnRegister(word)) {
                    const auto offsetField = (word & 0x02000000) != 0 ? 0x0007ffe0u : 0x00ffffe0u;
                    emit(replaced((word & ~offsetField) | 3 << 5, Rd, value)); // 跳到第二个 leave
                    leave(&word + 1);
                    leave(a64::branchTarget(&word));
                    return;
                }
                if (a64::isAddress(word) || isLiteralLoad(word)) {
                    const auto literal = reinterpret_cast<std::uintptr_t>(&word + a64::signedField(word, 5, 19));
                    emitAddress(value, isLiteralLoad(word) ? literal : a64::addressIn(&word));
                    constexpr std::array Loads{0xb9400000u, 0xf9400000u, 0xb9800000u}; // LDR W、LDR X、LDRSW
                    if (isLiteralLoad(word)) emit(Loads[word >> 30] | value << 5 | value);
                } else {
                    auto       changed = word;
                    const auto named   = mentions(word, 18);
                    for (const auto at : Fields) {
                        if ((named & set(at)) != 0) changed = replaced(changed, at, value);
                    }
                    emit(changed);
                }
                store(value, base);
                leave(&word + 1);
            }

            void load(unsigned value, unsigned base) {
                if (mVector) {
                    emit(0x9e660000 | *mVector << 5 | value); // FMOV value, Dn
                    return;
                }
                emit(0xd53bd060 | base);                            // MRS base, TPIDRRO_EL0
                emit(0x927df000 | base << 5 | base);                // AND base, base, #~7，低位可能是处理器编号
                emit(0xf9400000 | mSlot << 10 | base << 5 | value); // LDR value, [base, #slot]
            }
            void store(unsigned value, unsigned base) {
                emit(mVector ? 0x9e670000 | value << 5 | *mVector : 0xf9000000 | mSlot << 10 | base << 5 | value);
            }

            void emitAddress(unsigned target, std::uintptr_t address) {
                const auto pages =
                    static_cast<std::uint32_t>((address >> 12) - (reinterpret_cast<std::uintptr_t>(mNext) >> 12));
                emit(0x90000000 | (pages & 3) << 29 | (pages >> 2 & 0x7ffff) << 5 | target);                 // ADRP
                emit(0x91000000 | static_cast<std::uint32_t>(address & 0xfff) << 10 | target << 5 | target); // ADD
            }

            void                 emit(std::uint32_t word) { *mNext++ = word; }
            static std::uint32_t branch(const std::uint32_t* from, const std::uint32_t* to) {
                return 0x14000000 | (static_cast<std::uint32_t>(to - from) & 0x03ffffff);
            }

            CodeSpace&              mSpace;
            std::uint32_t           mSlot;
            std::optional<unsigned> mVector;         // 代替 x18 的向量寄存器，没有时放在内存里
            std::optional<unsigned> mBranchRegister; // BR X18 借用的寄存器
            std::uint32_t*          mNext = nullptr;
        };
    } // namespace

    std::vector<const std::uint32_t*> patchInstructions(std::span<std::uint32_t> code) {
        constexpr std::uint32_t ReadThreadPointer = 0xd53bd040; // MRS Xt, TPIDR_EL0；加上 0x20 就是 TPIDRRO_EL0
        constexpr std::uint32_t SystemCall        = 0xd4000001; // SVC #0
        constexpr std::uint32_t ReturnNoSys       = 0x928004a0; // MOV X0, #-38

        std::vector<const std::uint32_t*> writers;
        constexpr std::size_t             Block = 16; // 写成固定长度的小循环，编译器才会用向量指令
        for (std::size_t start = 0; start < code.size(); start += Block) {
            const auto block    = code.subspan(start, std::min(Block, code.size() - start));
            bool       possible = false;
            for (auto& word : block) {
                possible |= (word & 31) == 18;
                word     |= (word & 0xffffffe0) == ReadThreadPointer ? 0x20 : 0;
                word      = word == SystemCall ? ReturnNoSys : word;
            }
            if (!possible) continue;
            for (const auto& word : block) {
                if ((mentions(word, 18) & set(Rd)) != 0) writers.push_back(&word);
            }
        }
        return writers;
    }

    X18Report moveX18(
        const ElfImage&                       image,
        std::span<const std::uint32_t* const> writers,
        CodeSpace&                            space,
        std::uint32_t                         threadSlot
    ) {
        X18Report            report;
        const std::uint32_t* done = nullptr; // writers 按地址排好序，同一个函数的挨在一起
        for (const auto* writer : writers) {
            if (writer < done) continue;
            const auto function = image.functionAt(reinterpret_cast<std::uintptr_t>(writer));
            if (function.empty()) continue; // 不在函数里的是数据
            done = function.data() + function.size();

            std::vector<std::uint32_t*> places;
            for (auto& word : function) {
                if (mentions(word, 18) != 0) places.push_back(&word);
            }
            if (places.size() < 2) continue; // 只提到一次，没有传递什么值
            X18Function           rewriter(function, space, threadSlot);
            constexpr std::size_t LongestAdapter = 10;
            const bool            fits           = space.words.size() - space.used >= places.size() * LongestAdapter;
            const auto            known          = report.unsupported.size();
            std::ranges::copy_if(places, std::back_inserter(report.unsupported), [&](const auto* place) {
                return !fits || !rewriter.supports(*place);
            });
            if (report.unsupported.size() != known) continue;
            for (auto* place : places) report.adapters += rewriter.rewrite(*place) ? 1 : 0;
            report.instructions += places.size();
            ++report.functions;
        }
        return report;
    }
} // namespace runtime
