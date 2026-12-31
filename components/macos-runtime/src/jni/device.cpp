#include "device.hpp"

#include <array>
#include <cstddef>
#include <memory>

#include <arpa/inet.h>
#include <ifaddrs.h>
#include <mach/mach.h>
#include <net/if.h>
#include <netinet/in.h>
#include <sys/sysctl.h>

namespace runtime::device {
    namespace {
        std::int64_t number(const char* name) {
            std::int64_t value = 0;
            std::size_t  size  = sizeof(value);
            // 有的项是 4 字节，写在低位。
            return ::sysctlbyname(name, &value, &size, nullptr, 0) == 0 ? value : 0;
        }
    } // namespace

    std::int64_t totalMemory() { return number("hw.memsize"); }

    std::int64_t availableMemory() {
        vm_statistics64_data_t memory{};
        mach_msg_type_number_t count = HOST_VM_INFO64_COUNT;
        const auto             host  = ::mach_host_self();
        ::host_statistics64(host, HOST_VM_INFO64, reinterpret_cast<host_info64_t>(&memory), &count);
        ::mach_port_deallocate(::mach_task_self(), host);
        const auto pages = static_cast<std::int64_t>(memory.free_count) + memory.inactive_count;
        return pages * static_cast<std::int64_t>(vm_kernel_page_size);
    }

    std::int64_t footprint() {
        task_vm_info_data_t    memory{};
        mach_msg_type_number_t count = TASK_VM_INFO_COUNT;
        ::task_info(::mach_task_self(), TASK_VM_INFO, reinterpret_cast<task_info_t>(&memory), &count);
        return static_cast<std::int64_t>(memory.phys_footprint);
    }

    std::string processorName() {
        std::array<char, 128> name{};
        std::size_t           size = name.size() - 1;
        ::sysctlbyname("machdep.cpu.brand_string", name.data(), &size, nullptr, 0);
        return name.data();
    }

    int coreCount() { return static_cast<int>(number("hw.logicalcpu")); }
    int performanceCoreCount() { return static_cast<int>(number("hw.perflevel0.logicalcpu")); }
    int clusterCount() { return static_cast<int>(number("hw.nperflevels")); }

    std::vector<std::string> addresses(bool broadcast) {
        std::vector<std::string> result;
        ifaddrs*                 first = nullptr;
        if (::getifaddrs(&first) != 0) {
            return result;
        }
        const std::unique_ptr<ifaddrs, decltype(&::freeifaddrs)> all(first, ::freeifaddrs);
        for (const auto* entry = first; entry != nullptr; entry = entry->ifa_next) {
            const auto* address = broadcast ? entry->ifa_dstaddr : entry->ifa_addr;
            const auto  wanted  = IFF_UP | (broadcast ? IFF_BROADCAST : 0U);
            if (address == nullptr || address->sa_family != AF_INET || (entry->ifa_flags & wanted) != wanted
                || (entry->ifa_flags & IFF_LOOPBACK) != 0) {
                continue;
            }
            const auto internet = reinterpret_cast<const sockaddr_in*>(address)->sin_addr;
            if (!IN_LINKLOCAL(ntohl(internet.s_addr))) result.emplace_back(::inet_ntoa(internet));
        }
        return result;
    }
} // namespace runtime::device
