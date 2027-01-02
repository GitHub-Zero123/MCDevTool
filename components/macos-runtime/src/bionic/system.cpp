#include "system.hpp"

#include <algorithm>
#include <cstdlib>
#include <cstring>

#include <mach/mach.h>
#include <malloc/malloc.h>
#include <sys/resource.h>
#include <sys/sysctl.h>
#include <unistd.h>

#include "abi.hpp"
#include "threads.hpp"
#include "topics.hpp"
#include "translate.hpp"

namespace runtime::bionic {
    namespace {
        // 每一代 M 系列都有的扩展，名字和位照 Linux 的 AT_HWCAP。
        // 有意不报 cpuid（第 11 位）：引擎见到它就会读处理器的标识寄存器，苹果不允许。
        struct Feature {
            int         bit;
            const char* name;
        };
        constexpr Feature Features[]{
            {0, "fp"},    {1, "asimd"},   {3, "aes"},     {4, "pmull"},    {5, "sha1"},      {6, "sha2"},
            {7, "crc32"}, {8, "atomics"}, {9, "fphp"},    {10, "asimdhp"}, {12, "asimdrdm"}, {13, "jscvt"},
            {14, "fcma"}, {15, "lrcpc"},  {17, "sha3"},   {20, "asimddp"}, {21, "sha512"},   {23, "asimdfhm"},
            {24, "dit"},  {25, "uscat"},  {26, "ilrcpc"}, {27, "flagm"},
        };

        unsigned long auxiliaryValue(unsigned long type) {
            constexpr unsigned long PageSize = 6;
            constexpr unsigned long Hardware = 16;
            unsigned long           features = 0;
            switch (type) {
            case PageSize:
                return getpagesize();
            case Hardware:
                for (const auto& feature : Features) {
                    features |= 1ul << feature.bit;
                }
                return features;
            default:
                return 0; // 没有这一项
            }
        }

        long configuration(int name) {
            switch (name) {
            case 6: // CLK_TCK
                return 100;
            case 11: // OPEN_MAX
                return ::sysconf(_SC_OPEN_MAX);
            case 39: // PAGESIZE
            case 40: // PAGE_SIZE
                return getpagesize();
            case 72: // GETPW_R_SIZE_MAX
                return 4096;
            case 96: // NPROCESSORS_CONF
            case 97: // NPROCESSORS_ONLN
                return coreCount();
            case 98: // PHYS_PAGES
                return static_cast<long>(memoryUsage().total / getpagesize());
            case 99: // AVPHYS_PAGES
                return static_cast<long>(memoryUsage().available / getpagesize());
            default:
                return fail(EINVAL);
            }
        }

        int systemInfo(SystemInfo* info) {
            const auto memory = memoryUsage();
            timespec   uptime;
            ::clock_gettime(CLOCK_MONOTONIC_RAW, &uptime);
            double loads[3]{};
            ::getloadavg(loads, 3);
            *info              = {};
            info->uptime       = uptime.tv_sec;
            info->totalMemory  = memory.total;
            info->freeMemory   = memory.free;
            info->bufferMemory = memory.cached;
            info->processes    = 1;
            info->unit         = 1;
            std::ranges::transform(loads, info->loads, [](double load) {
                return static_cast<std::uint64_t>(load * 65536);
            });
            return 0;
        }

        int systemName(SystemName* name) {
            *name = {
                .system  = "Linux",
                .node    = "localhost",
                .release = "5.10.0-android12",
                .version = "#1 SMP PREEMPT",
                .machine = "aarch64",
                .domain  = "localdomain",
            };
            return 0;
        }

        int hostName(char* name, std::size_t size) {
            ::strlcpy(name, "localhost", size); // 安卓上就是这个，引擎还会拿它查自己的地址
            return 0;
        }

        // 安卓的系统属性一个都没有。
        int systemProperty(const char*, char* value) {
            *value = '\0';
            return 0;
        }

        MallocInfo mallocInfo() {
            malloc_statistics_t statistics;
            malloc_zone_statistics(nullptr, &statistics);
            MallocInfo info{};
            info.arena     = statistics.size_allocated;
            info.usedBytes = statistics.size_in_use;
            info.freeBytes = statistics.size_allocated - statistics.size_in_use;
            return info;
        }

        int resourceLimit(int resource, rlimit* limit) {
            constexpr int Resources[]{
                RLIMIT_CPU,
                RLIMIT_FSIZE,
                RLIMIT_DATA,
                RLIMIT_STACK,
                RLIMIT_CORE,
                RLIMIT_RSS,
                RLIMIT_NPROC,
                RLIMIT_NOFILE,
                RLIMIT_MEMLOCK,
                RLIMIT_AS,
            };
            if (resource < 0 || resource >= static_cast<int>(std::size(Resources))) {
                return fail(EINVAL);
            }
            const int result = checked(::getrlimit(Resources[resource], limit));
            for (auto* const value : {&limit->rlim_cur, &limit->rlim_max}) {
                if (*value == RLIM_INFINITY) {
                    *value = ~0ull; // “无限”在 Linux 上是全 1
                }
            }
            return result;
        }

        int resourceUsage(int who, ResourceUsage* usage) {
            rusage    host;
            const int result = checked(::getrusage(who, &host));
            if (result == 0) {
                usage->user   = {host.ru_utime.tv_sec, host.ru_utime.tv_usec};
                usage->system = {host.ru_stime.tv_sec, host.ru_stime.tv_usec};
                std::memcpy(usage->counters, &host.ru_maxrss, sizeof(usage->counters));
                usage->counters[0] /= 1024; // 占用内存的峰值，Linux 以 KB 计
            }
            return result;
        }
    } // namespace

    MemoryUsage memoryUsage() {
        std::uint64_t total = 0;
        std::size_t   size  = sizeof(total);
        ::sysctlbyname("hw.memsize", &total, &size, nullptr, 0);
        vm_statistics64_data_t statistics{};
        mach_msg_type_number_t count = HOST_VM_INFO64_COUNT;
        host_statistics64(mach_host_self(), HOST_VM_INFO64, reinterpret_cast<host_info64_t>(&statistics), &count);
        const std::uint64_t page   = getpagesize();
        const auto          free   = statistics.free_count * page;
        const auto          cached = statistics.external_page_count * page;
        return {total, free, cached, free + statistics.inactive_count * page};
    }

    std::string cpuFeatureNames() {
        std::string names;
        for (const auto& feature : Features) {
            names.append(names.empty() ? "" : " ").append(feature.name);
        }
        return names;
    }

    Symbols systemSymbols() {
        Symbols table{
            {"__system_property_get", address(systemProperty)},
            {"getauxval", address(auxiliaryValue)},
            {"gethostname", address(hostName)},
            {"getrlimit", address(resourceLimit)},
            {"getrusage", address(resourceUsage)},
            {"mallinfo", address(mallocInfo)},
            {"sysconf", address(configuration)},
            {"sysinfo", address(systemInfo)},
            {"uname", address(systemName)},
        };
        direct(table, "getpagesize getprogname");
        return table;
    }
} // namespace runtime::bionic
