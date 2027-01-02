#pragma once

#include <memory>
#include <type_traits>

#include <CoreFoundation/CoreFoundation.h>

namespace runtime {
    struct ReleaseObject {
        void operator()(CFTypeRef object) const { CFRelease(object); }
    };
    // 系统给的对象，用完放掉。
    template <class T>
    using Owned = std::unique_ptr<std::remove_pointer_t<T>, ReleaseObject>;
} // namespace runtime
