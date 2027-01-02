#include "bionic.hpp"

#include <cxxabi.h>
#include <new>

#include "network.hpp"
#include "topics.hpp"

namespace runtime {
    namespace {
        // 安卓的 libstdc++ 只有这几个；libfmod 依赖它。内存都来自 malloc，与引擎的 delete 可以混用。
        Symbols cxxSymbols() {
            return {
                {"_ZdaPv", address(static_cast<void (*)(void*)>(::operator delete[]))},
                {"_ZdlPv", address(static_cast<void (*)(void*)>(::operator delete))},
                {"_Znam", address(static_cast<void* (*)(std::size_t)>(::operator new[]))},
                {"_Znwm", address(static_cast<void* (*)(std::size_t)>(::operator new))},
                {"__cxa_guard_acquire", address(abi::__cxa_guard_acquire)},
                {"__cxa_guard_release", address(abi::__cxa_guard_release)},
                {"__cxa_pure_virtual", address(abi::__cxa_pure_virtual)},
            };
        }
    } // namespace

    Symbols bionicSymbols() {
        Symbols table;
        for (auto* const topic :
             {cxxSymbols,
              bionic::diagnosticSymbols,
              bionic::dynamicSymbols,
              bionic::eventSymbols,
              bionic::fileSymbols,
              bionic::localeSymbols,
              bionic::mathSymbols,
              bionic::memorySymbols,
              bionic::networkSymbols,
              bionic::processSymbols,
              bionic::stdioSymbols,
              bionic::systemSymbols,
              bionic::threadSymbols,
              bionic::timeSymbols}) {
            table.merge(topic());
        }
        return table;
    }

    // PlayFab 声明了依赖 libz，但没有一个库导入它的函数。
    Symbols zlibSymbols() { return {}; }

    Symbols bionicInterposers() {
        // V8 编译脚本时要一段同时可写、可执行的内存，苹果不给，引擎就会崩溃。所以让它只解释执行（--jitless）。
        static bool interpretOnly = true;
        return {
            {"_ZN2v88internal12FLAG_jitlessE", &interpretOnly},
            {"_ZN3rtc10getifaddrsEPP7ifaddrs", address(bionic::listInterfaces)},
        };
    }
} // namespace runtime
