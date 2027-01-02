#include "engine.hpp"

#include "../loader/loader.hpp"
#include "../loader/memory.hpp"
#include "../log.hpp"
#include "engine_search.hpp"

#include <array>
#include <cstddef>
#include <future>
#include <optional>

namespace runtime {
    namespace {
        std::future<EngineParts>   gSearch;
        std::optional<ReloadParts> gReload;
        void (*gReloaded)(void* self, void* reports) = nullptr; // 引擎自己的，见 definitionsReloaded
        bool gReloading                              = false;

        // 引擎里的 std::function<void(IClientInstance&)>：先是放函数对象的 32 字节，再是指向它的指针。
        // 函数对象的第一个字是虚表，第 6 个成员是调用。
        struct ClientFunction {
            const void* table;
            void*       captured[3]{};
            void*       target = nullptr;
        };
        static_assert(offsetof(ClientFunction, target) == 32);

        void forEachClient(void* game, ClientFunction& function) {
            using Method            = void (*)(void* game, ClientFunction* function);
            function.target         = &function;
            const auto* const table = *static_cast<const Method* const*>(game);
            table[gReload->forEachClient](game, &function);
        }

        void rememberFirst(ClientFunction* self, void* client) {
            if (self->captured[0] == nullptr) self->captured[0] = client;
        }

        // 新的定义读完了，引擎在主线程上执行它。引擎自己只更新正开着的界面，打开过又关掉的仍留着旧的内容；
        // 创建世界时引擎会让每个客户端丢掉它们，这里用同一个函数对象再做一遍。
        void definitionsReloaded(void* self, void* reports) {
            gReloaded(self, reports);
            ClientFunction drop{.table = gReload->dropScreens};
            forEachClient(static_cast<void**>(self)[1], drop); // lambda 只捕获了 MinecraftGame
            gReloading = false;
        }

        // 改一处写保护了的内存，再用 protect 恢复。那一页有片刻不能执行，这时引擎还没有开始工作，没有线程在用它。
        template <class T>
        void rewrite(T& place, T value, void (*protect)(std::span<std::byte>)) {
            const auto      page = reinterpret_cast<std::uintptr_t>(&place) & ~(PageSize - 1);
            const std::span pages(reinterpret_cast<std::byte*>(page), PageSize);
            makeWritable(pages);
            place = value;
            flushInstructions(std::as_bytes(std::span(&place, 1)));
            protect(pages);
        }
    } // namespace

    void Engine::analyze() {
        const auto& module = *loader().find("libminecraftpe.so");
        gSearch            = std::async(std::launch::async, [&module] {
            const auto  headers = module.programHeaders();
            const auto* first   = reinterpret_cast<const ElfImage::Segment*>(headers.data());
            return findEngineParts(ElfImage(
                reinterpret_cast<std::byte*>(module.base()),
                {first, first + headers.size() / sizeof(ElfImage::Segment)}
            ));
        });
    }

    void Engine::install() {
        const auto parts = gSearch.get();
        if (parts.reload) {
            gReload   = *parts.reload;
            gReloaded = *gReload->reloaded;
            rewrite(*gReload->reloaded, definitionsReloaded, makeReadOnly);
        } else {
            logWarn("Engine", "这个版本的引擎里没有找到“{}”，不能重新读取界面定义", parts.reload.error());
        }
        if (parts.chatActivity) {
            // 它替微软的消息服务记下玩家在聊天，好让服务多查几次有没有新消息。服务要等联网登录，启动后十几秒才创建，
            // 引擎不检查就往里写。这里用不上那个服务，让它直接返回。
            constexpr std::uint32_t Return = 0xd65f03c0;
            rewrite(**parts.chatActivity, Return, makeExecutable);
        } else {
            logWarn("Engine", "这个版本的引擎里没有找到“{}”，刚启动就发聊天消息会崩溃", parts.chatActivity.error());
        }
    }

    Engine::Reload Engine::reloadUi() {
        if (!gReload) return Reload::NotFound;
        // 引擎还在启动时就有 tick 了，那时没有客户端，也没有存放界面定义的地方，重新读取会让它崩溃。
        if (!gReload->ready()) return Reload::NotReady;

        static const std::array<void*, 9>
            table{nullptr, nullptr, nullptr, nullptr, nullptr, nullptr, address(rememberFirst), nullptr, nullptr};
        ClientFunction first{.table = table.data()};
        forEachClient(gReload->game(gReload->owner()), first);
        void*     self[2]{};
        const int impact = 0;
        gReloading       = true;
        gReload->reload(self, &impact, first.captured[0]);
        return Reload::Started;
    }

    bool Engine::reloadingUi() { return gReloading; }
} // namespace runtime
