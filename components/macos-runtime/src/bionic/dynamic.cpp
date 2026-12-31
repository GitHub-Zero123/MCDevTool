#include <string>

#include <dlfcn.h>

#include "../loader/loader.hpp"
#include "abi.hpp"
#include "topics.hpp"

namespace runtime::bionic {
    namespace {
        // dlopen(nullptr) 的结果，安卓的 RTLD_DEFAULT 是 0；都表示在所有的库里找。
        void* const Everything = reinterpret_cast<void*>(1);

        thread_local std::string error;
        thread_local std::string reported; // dlerror 交出去的，下一次调用前有效

        void* openLibrary(const char* path, int) {
            if (path == nullptr) {
                return Everything;
            }
            if (Module* const loaded = loader().find(path)) {
                return loaded;
            }
            try {
                // 只装得下游戏目录里的库，其余的在这里得到错误。装载器自己排队：这里再加锁会和它的锁互相等待
                // （它运行构造函数时，构造函数也会调用 dlopen）
                const std::string_view name   = path;
                Module&                module = loader().load(name.substr(name.rfind('/') + 1));
                loader().initialize();
                return &module;
            } catch (const std::exception& exception) {
                error = exception.what();
            }
            return nullptr;
        }

        void* findSymbol(void* handle, const char* name) {
            void* symbol = nullptr;
            if (handle == nullptr || handle == Everything) {
                for (const auto* const module : loader().modules()) {
                    symbol = symbol != nullptr ? symbol : module->symbol(name);
                }
            } else if (handle != RTLD_NEXT) { // 引擎不用这一种
                symbol = static_cast<Module*>(handle)->symbol(name);
            }
            if (symbol == nullptr) {
                error = std::string("undefined symbol: ") + name;
            }
            return symbol;
        }

        int closeLibrary(void*) { return 0; } // 装进来的不再卸载

        const char* lastError() {
            reported.clear();
            reported.swap(error);
            return reported.empty() ? nullptr : reported.c_str();
        }

        int findAddress(const void* address, Dl_info* info) {
            const Module* const module = loader().containing(address);
            if (module == nullptr) {
                return 0;
            }
            const auto nearest = module->nearest(reinterpret_cast<std::uintptr_t>(address));
            const bool known   = !nearest.name.empty();
            info->dli_fname    = module->path().c_str();
            info->dli_fbase    = reinterpret_cast<void*>(module->base());
            info->dli_sname    = known ? nearest.name.data() : nullptr; // 指向库的字符串表，以 0 结尾
            info->dli_saddr    = known ? reinterpret_cast<void*>(nearest.address) : nullptr;
            return 1;
        }

        // C++ 异常靠它找到每个库的展开信息。
        int iterateModules(int (*visit)(ModuleInfo*, std::size_t, void*), void* data) {
            const auto modules = loader().modules();
            for (const auto* const module : modules) {
                const auto headers = module->programHeaders();
                if (headers.empty()) {
                    continue; // 由本程序提供的系统库
                }
                ModuleInfo info{
                    .base               = module->base(),
                    .name               = module->path().c_str(),
                    .programHeaders     = headers.data(),
                    .programHeaderCount = static_cast<std::uint16_t>(headers.size() / sizeof(ProgramHeader)),
                    .added              = modules.size(), // 数目变了，展开库就知道缓存过期
                    .removed            = 0,
                    .tlsModule          = 0,
                    .tlsData            = nullptr,
                };
                if (const int result = visit(&info, sizeof(info), data); result != 0) {
                    return result;
                }
            }
            return 0;
        }
    } // namespace

    Symbols dynamicSymbols() {
        return {
            {"dl_iterate_phdr", address(iterateModules)},
            {"dladdr", address(findAddress)},
            {"dlclose", address(closeLibrary)},
            {"dlerror", address(lastError)},
            {"dlopen", address(openLibrary)},
            {"dlsym", address(findSymbol)},
        };
    }
} // namespace runtime::bionic
