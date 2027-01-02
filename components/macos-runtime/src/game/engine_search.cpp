#include "engine_search.hpp"

#include "../loader/a64.hpp"

#include <algorithm>
#include <array>
#include <bitset>
#include <functional>
#include <iterator>
#include <map>
#include <set>
#include <span>
#include <utility>
#include <vector>

namespace runtime {
    namespace {
        using Address  = std::uintptr_t;
        using Function = std::span<std::uint32_t>;

        // 从哪些类型出发，名字里含有这一段就算。6__funcI 是 std::function 里装的 lambda，后面是写它的函数。
        enum Anchor { Reloaded, DropScreens, DeleteCache, InputHandlers, ForEachClient, SendChat, Count };
        constexpr std::array<std::string_view, Count> TypeNames{
            "6__funcIZN13MinecraftGame25handleReloadUIDefinitionsEvE",
            "6__funcIZZN13MinecraftGame20onClientCreatedLevelE",
            "6__funcIZN18NeteasePackStorage15deletePackCacheE",
            "6__funcIZN21MinecraftInputHandler22_registerInputHandlersEvE",
            "FvR15IClientInstanceEEE",
            "6__funcIZN20ChatScreenController16_sendChatMessageEvE",
        };
        constexpr int CallOperator = 6; // std::function 的函数对象，虚表里的第几个是调用
        constexpr int TableSize    = 9;

        template <class T>
        T as(Address address) {
            return reinterpret_cast<T>(address);
        }
        bool contains(const auto& range, const auto& value) { return std::ranges::find(range, value) != range.end(); }

        Address startOf(Function function) { return reinterpret_cast<Address>(function.data()); }

        // 要找的一批地址。绝大多数查询的答案是“不在”，先查一张位图。
        class AddressSet {
        public:
            explicit AddressSet(const std::vector<Address>& addresses, Address mask = ~Address{0}) {
                for (const auto address : addresses) {
                    mAddresses.insert(address & mask);
                    mQuick.set(slot(address & mask));
                }
            }
            [[nodiscard]] bool contains(Address address) const {
                return mQuick.test(slot(address)) && mAddresses.contains(address);
            }

        private:
            static std::size_t slot(Address address) { return (address ^ address >> 12) & 0xffff; }

            std::set<Address>    mAddresses;
            std::bitset<0x10000> mQuick;
        };

        class Search {
        public:
            explicit Search(const ElfImage& engine);

            std::expected<ReloadParts, std::string_view>    reload() const;
            std::expected<std::uint32_t*, std::string_view> chatActivity() const;

        private:
            using Slot   = const std::uintptr_t*;                   // 别的库的函数，地址从这里取
            using Places = std::map<Address, std::vector<Address>>; // 要找的地址 → 哪些地方提到它

            struct Use {
                Function             function;
                const std::uint32_t* place;
            };

            [[nodiscard]] std::vector<Address>            texts(std::string_view part) const;
            [[nodiscard]] Places                          pointersTo(const std::vector<Address>& targets) const;
            [[nodiscard]] Places                          referencesTo(const std::vector<Address>& targets) const;
            [[nodiscard]] static std::span<const Address> placesOf(const Places& places, Address target) {
                const auto found = places.find(target);
                return found == places.end() ? std::span<const Address>{} : found->second;
            }

            [[nodiscard]] std::vector<Use> usesOf(Anchor anchor) const;
            [[nodiscard]] Function         functionAt(Address address) const { return mEngine.functionAt(address); }
            // 依次直接调用了哪些函数，包括最后跳过去的。
            [[nodiscard]] std::vector<Address> callees(Function function) const;
            [[nodiscard]] bool                 callsImport(Function function, Slot slot) const;

            const ElfImage&                         mEngine;
            Function                                mCode;
            Slot                                    mGuard; // 函数里的静态变量第一次用到时才构造
            Slot                                    mSteadyClock;
            std::array<std::vector<Address>, Count> mTables; // 各个类型的虚表
            Places                                  mReferences;
        };

        Search::Search(const ElfImage& engine)
        : mEngine(engine),
          mCode(engine.code()),
          mGuard(engine.importSlot("__cxa_guard_acquire")),
          mSteadyClock(engine.importSlot("_ZNSt6__ndk16chrono12steady_clock3nowEv")) {
            std::array<std::vector<Address>, Count> names;
            std::vector<Address>                    wanted;
            for (std::size_t anchor = 0; anchor < Count; ++anchor) {
                names[anchor] = texts(TypeNames[anchor]);
                std::ranges::copy(names[anchor], std::back_inserter(wanted));
            }
            // 类型信息的第二个字是名字；虚表从它的第一个成员算起，往前依次是类型信息、到对象开头的距离。
            const auto namePointers = pointersTo(wanted);
            wanted.clear();
            for (const auto& [name, places] : namePointers) {
                for (const auto place : places) wanted.push_back(place - sizeof(Address));
            }
            const auto typePointers = pointersTo(wanted);
            wanted.clear();
            for (std::size_t anchor = 0; anchor < Count; ++anchor) {
                for (const auto name : names[anchor]) {
                    for (const auto place : placesOf(namePointers, name)) {
                        for (const auto type : placesOf(typePointers, place - sizeof(Address))) {
                            if (as<const Address*>(type)[-1] == 0) mTables[anchor].push_back(type + sizeof(Address));
                        }
                    }
                }
                std::ranges::copy(mTables[anchor], std::back_inserter(wanted));
            }
            mReferences = referencesTo(wanted);
        }

        // 含有 part 的文字，返回整段文字的开头。
        std::vector<Address> Search::texts(std::string_view part) const {
            const std::boyer_moore_horspool_searcher searcher(part.begin(), part.end());
            const auto                               data = mEngine.constants();
            std::vector<Address>                     found;
            for (auto at = data.begin(); (at = std::search(at, data.end(), searcher)) != data.end(); ++at) {
                auto start = at;
                while (start != data.begin() && start[-1] != 0) --start;
                found.push_back(reinterpret_cast<Address>(&*start));
            }
            return found;
        }

        // 数据里指向 targets 的指针。
        Search::Places Search::pointersTo(const std::vector<Address>& targets) const {
            const AddressSet wanted(targets);
            Places           places;
            for (const auto& segment : mEngine.segments()) {
                if (segment.type != ElfImage::Segment::Load || (segment.flags & ElfImage::Segment::Write) == 0)
                    continue;
                const auto first = (segment.address + sizeof(Address) - 1) / sizeof(Address);
                const auto last  = (segment.address + segment.fileSize) / sizeof(Address);
                for (const auto& word :
                     std::span(reinterpret_cast<const Address*>(mEngine.base()) + first, last - first)) {
                    if (wanted.contains(word)) places[word].push_back(reinterpret_cast<Address>(&word));
                }
            }
            return places;
        }

        // 代码里取 targets 的地址的指令。
        Search::Places Search::referencesTo(const std::vector<Address>& targets) const {
            const AddressSet wanted(targets);
            const AddressSet pages(targets, ~Address{0xfff});
            Places           places;
            const auto       visit = [&](Address address, const std::uint32_t* place) {
                if (wanted.contains(address)) places[address].push_back(reinterpret_cast<Address>(place));
            };
            const auto* const end = mCode.data() + mCode.size();
            for (const auto* place = mCode.data(); place < end; ++place) {
                if (!a64::isAddress(*place)) continue;
                const auto address = a64::addressIn(place);
                if ((*place >> 31) == 0) { // ADR
                    visit(address, place);
                    continue;
                }
                if (!pages.contains(address)) continue;
                const auto holder = *place & 31; // ADRP 得到页，后面不远处的 ADD 补上页内的位置
                for (const auto* next = place + 1; next < std::min(place + 32, end); ++next) {
                    if (a64::isAddress(*next) && (*next & 31) == holder) break;
                    if ((*next & 0xffc003e0) == (0x91000000 | holder << 5))
                        visit(address + (*next >> 10 & 0xfff), next);
                }
            }
            return places;
        }

        // 用到这些虚表的函数，同一张表里每个只列一次。不算表自己的成员：复制函数对象时也要用到虚表。
        std::vector<Search::Use> Search::usesOf(Anchor anchor) const {
            std::vector<Use> uses;
            for (const auto table : mTables[anchor]) {
                const std::span members(as<const Address*>(table), TableSize);
                Address         previous = 0;
                for (const auto place : placesOf(mReferences, table)) {
                    const auto function = functionAt(place);
                    if (function.empty() || startOf(function) == previous || contains(members, startOf(function)))
                        continue;
                    previous = startOf(function);
                    uses.push_back({function, as<const std::uint32_t*>(place)});
                }
            }
            return uses;
        }

        std::vector<Address> Search::callees(Function function) const {
            const auto inside = [](Function range, const std::uint32_t* place) {
                return place >= range.data() && place < range.data() + range.size();
            };
            std::vector<Address> found;
            for (const auto& word : function) {
                if (!a64::isCall(word) && !a64::isJump(word)) continue;
                const auto* target = a64::branchTarget(&word);
                if (a64::isJump(word) && inside(function, target)) continue;
                // 代码超过一条 B 跳得到的 128 MB，链接器在中间放了只有一条 B 的跳板。
                for (int hop = 0; hop < 3 && inside(mCode, target) && a64::isJump(*target); ++hop) {
                    target = a64::branchTarget(target);
                }
                if (inside(mCode, target))
                    found.push_back(reinterpret_cast<Address>(target)); // 不在代码里的是误认的数据
            }
            return found;
        }

        // 调用别的库要经过一小段固定的代码：ADRP X16、LDR X17，前面可能还有一条 BTI。
        bool Search::callsImport(Function function, Slot slot) const {
            return std::ranges::any_of(callees(function), [slot](Address callee) {
                const auto* code = as<const std::uint32_t*>(callee);
                if (*code == 0xd503245f) ++code;
                return (code[0] & 0x9f00001f) == 0x90000010 && (code[1] & 0xffc003ff) == 0xf9400211
                    && a64::addressIn(code) + (code[1] >> 10 & 0xfff) * 8 == reinterpret_cast<Address>(slot);
            });
        }

        std::expected<ReloadParts, std::string_view> Search::reload() const {
            if (mTables[Reloaded].size() != 1) return std::unexpected("handleReloadUIDefinitions 的回调");
            if (mTables[DropScreens].size() != 1) return std::unexpected("onClientCreatedLevel 的回调");

            // 给 Java 用的函数有导出的名字。nativeIsInGame 先取单例，再从里面取 MinecraftGame。
            const auto* const ready =
                mEngine.find(ElfImage::Name("Java_com_mojang_minecraftpe_MainActivity_nativeIsEngineReady"));
            const auto* const inGame =
                mEngine.find(ElfImage::Name("Java_com_mojang_minecraftpe_MainActivity_nativeIsInGame"));
            if (ready == nullptr || inGame == nullptr) return std::unexpected("nativeIsEngineReady 和 nativeIsInGame");
            const auto called = callees(functionAt(mEngine.addressOf(*inGame)));
            if (called.size() < 2 || !callsImport(functionAt(called[0]), mGuard)) {
                return std::unexpected("保管 MinecraftGame 的单例");
            }

            // 登记过的输入处理里，只有重新读取界面定义的那个会清掉包的缓存，自己清或者交给另一个函数。
            const auto caching = usesOf(DeleteCache);
            if (caching.size() != 1) return std::unexpected("deletePackCache");
            const auto deletesCache = [&](Address address) {
                return contains(callees(functionAt(address)), startOf(caching.front().function));
            };
            std::vector<Address> handlers;
            for (const auto table : mTables[InputHandlers]) {
                const auto handler = as<const Address*>(table)[CallOperator];
                if (deletesCache(handler) || std::ranges::any_of(callees(functionAt(handler)), deletesCache)) {
                    handlers.push_back(handler);
                }
            }
            if (handlers.size() != 1) return std::unexpected("重新读取界面定义的输入处理");

            // MinecraftGame::forEachClientInstance(std::function<void(IClientInstance&)>) 有几十处调用，按多数认定：
            // 用到虚表（造函数对象）之后的第一次间接调用，它的地址从 MinecraftGame 的虚表里取。
            std::map<std::size_t, int> votes;
            for (const auto& use : usesOf(ForEachClient)) {
                const auto* const end  = use.function.data() + use.function.size();
                const auto* const call = std::find_if(use.place, end, [](std::uint32_t word) {
                    return (word & 0xfffffc1f) == 0xd63f0000; // BLR
                });
                if (call == end) continue;
                for (const auto* load = call - 1; load > use.place - 16 && load >= use.function.data(); --load) {
                    if ((*load & 0xffc0001f) != (0xf9400000 | (*call >> 5 & 31))) continue; // LDR Xn, [Xm, #序号]
                    ++votes[*load >> 10 & 0xfff];
                    break;
                }
            }
            if (votes.empty()) return std::unexpected("forEachClientInstance");
            const auto most = std::ranges::max_element(votes, {}, [](const auto& entry) { return entry.second; });

            auto* const reloaded = as<void (**)(void*, void*)>(mTables[Reloaded].front()) + CallOperator;
            return ReloadParts{
                .ready         = as<bool (*)()>(mEngine.addressOf(*ready)),
                .owner         = as<void* (*)()>(called[0]),
                .game          = as<void* (*)(void*)>(called[1]),
                .forEachClient = most->first,
                .reload        = as<void (*)(void*, const int*, void*)>(handlers.front()),
                .reloaded      = reloaded,
                .dropScreens   = as<const void*>(mTables[DropScreens].front()),
            };
        }

        // 从发送聊天消息的函数出发，几层调用之内，唯一读取时钟的那个小函数。
        std::expected<std::uint32_t*, std::string_view> Search::chatActivity() const {
            constexpr int         MaxDepth = 5;
            constexpr std::size_t Small    = 256;

            std::set<Address>     seen;
            std::vector<Function> level;
            for (const auto& use : usesOf(SendChat)) level.push_back(use.function);
            if (level.empty()) return std::unexpected("ChatScreenController::_sendChatMessage");
            std::vector<Function> found;
            for (int depth = 0; depth < MaxDepth; ++depth) {
                std::vector<Function> next;
                for (const auto function : level) {
                    if (callsImport(function, mGuard)) continue; // 构造单例的过程不算
                    if (callsImport(function, mSteadyClock)) found.push_back(function);
                    for (const auto callee : callees(function)) {
                        const auto inner = functionAt(callee);
                        if (!inner.empty() && seen.insert(callee).second) next.push_back(inner);
                    }
                }
                level = std::move(next);
            }
            if (found.size() != 1 || found.front().size() > Small) return std::unexpected("登记聊天时间的函数");
            return found.front().data();
        }
    } // namespace

    EngineParts findEngineParts(const ElfImage& engine) {
        const Search search(engine);
        return {.reload = search.reload(), .chatActivity = search.chatActivity()};
    }
} // namespace runtime
