#pragma once

namespace runtime::bionic {
    // WebRTC 自带的 ifaddrs（rtc_base/ifaddrs_android.h），比系统的短。它用 delete 逐块释放，所以每块都来自 malloc。
    struct WebRtcInterface {
        WebRtcInterface* next;
        char*            name;
        unsigned         flags;
        void*            address; // 安卓的 sockaddr
        void*            netmask;
    };
    static_assert(sizeof(WebRtcInterface) == 40);

    int listInterfaces(WebRtcInterface** result);
} // namespace runtime::bionic
