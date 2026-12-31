#include "files.hpp"

#include <charconv>
#include <format>

#include <libproc.h>
#include <mach/mach.h>
#include <pthread.h>
#include <unistd.h>

#include "../loader/loader.hpp"
#include "abi.hpp"
#include "system.hpp"
#include "threads.hpp"

namespace runtime::bionic {
    namespace {
        std::string cpuInfo() {
            // 编号写成常见的 Cortex-A76：引擎里的几个库按它挑选代码，不认识苹果的
            std::string text = "Processor\t: AArch64 Processor rev 0 (aarch64)\n";
            for (int core = 0; core < coreCount(); ++core) {
                text += std::format(
                    "processor\t: {}\nBogoMIPS\t: 48.00\nFeatures\t: {}\nCPU implementer\t: 0x41\n"
                    "CPU architecture: 8\nCPU variant\t: 0x1\nCPU part\t: 0xd0b\nCPU revision\t: 0\n\n",
                    core,
                    cpuFeatureNames()
                );
            }
            return text + "Hardware\t: Apple\n";
        }

        std::string memoryInfo() {
            const auto memory = memoryUsage();
            const auto line   = [](std::string_view name, std::uint64_t bytes) {
                return std::format("{:<16}{:>8} kB\n", name, bytes / 1024);
            };
            return line("MemTotal:", memory.total) + line("MemFree:", memory.free)
                 + line("MemAvailable:", memory.available) + line("Buffers:", 0) + line("Cached:", memory.cached)
                 + line("SwapTotal:", 0) + line("SwapFree:", 0);
        }

        // 只有各核心合计的一行，Tracy 用它画处理器占用。
        std::string cpuTimes() {
            host_cpu_load_info_data_t load{};
            mach_msg_type_number_t    count = HOST_CPU_LOAD_INFO_COUNT;
            host_statistics(mach_host_self(), HOST_CPU_LOAD_INFO, reinterpret_cast<host_info_t>(&load), &count);
            const auto& ticks = load.cpu_ticks;
            return std::format(
                "cpu  {} {} {} {} 0 0 0 0 0 0\n",
                ticks[CPU_STATE_USER],
                ticks[CPU_STATE_NICE],
                ticks[CPU_STATE_SYSTEM],
                ticks[CPU_STATE_IDLE]
            );
        }

        // 只列出安卓的库：读它的代码都是想知道一个地址属于哪个库。
        std::string memoryMap() {
            std::string text;
            for (const auto* const module : loader().modules()) {
                const auto headers = module->programHeaders();
                for (std::size_t offset = 0; offset < headers.size(); offset += sizeof(ProgramHeader)) {
                    const auto& header = *reinterpret_cast<const ProgramHeader*>(headers.data() + offset);
                    if (header.type != ProgramHeader::Load) {
                        continue;
                    }
                    constexpr std::uint64_t Page   = 0x4000;
                    const auto              begin  = module->base() + header.address;
                    text                          += std::format(
                        "{:x}-{:x} {}{}{}p {:08x} 00:00 0 {}\n",
                        begin & ~(Page - 1),
                        (begin + header.memorySize + Page - 1) & ~(Page - 1),
                        (header.flags & 4) != 0 ? 'r' : '-',
                        (header.flags & 2) != 0 ? 'w' : '-',
                        (header.flags & 1) != 0 ? 'x' : '-',
                        header.offset & ~(Page - 1),
                        module->path()
                    );
                }
            }
            return text;
        }

        std::optional<std::string> threadName(std::string_view id) {
            std::uint64_t number = 0;
            std::from_chars(id.data(), id.data() + id.size(), number);
            if (number == static_cast<std::uint64_t>(getpid())) {
                return std::string(getprogname()) + '\n'; // 主线程
            }
            proc_threadinfo info{};
            const int       size = proc_pidinfo(getpid(), PROC_PIDTHREADID64INFO, number, &info, sizeof(info));
            return size == sizeof(info) ? std::optional(std::string(info.pth_name) + '\n') : std::nullopt;
        }

        std::optional<std::string> cpuFile(std::string_view name) {
            const auto last = coreCount() - 1;
            if (name == "present" || name == "possible" || name == "online") {
                return std::format("0-{}\n", last);
            }
            if (name == "kernel_max") {
                return std::format("{}\n", last);
            }
            // cpu<编号>/……
            const auto item = name.substr(std::min(name.find('/'), name.size()));
            if (item == "/cpufreq/cpuinfo_max_freq") {
                return "3200000\n";
            }
            if (item == "/cpufreq/cpuinfo_min_freq") {
                return "600000\n";
            }
            if (item == "/topology/core_siblings_list") {
                return std::format("0-{}\n", last);
            }
            return item == "/topology/physical_package_id" ? std::optional<std::string>("0\n") : std::nullopt;
        }
    } // namespace

    std::optional<std::string> virtualFile(std::string_view path) {
        constexpr std::string_view Cpus  = "/sys/devices/system/cpu/";
        constexpr std::string_view Tasks = "/proc/self/task/";
        constexpr std::string_view Name  = "/comm";
        if (path.starts_with(Cpus)) {
            return cpuFile(path.substr(Cpus.size()));
        }
        if (path == "/proc/cpuinfo") {
            return cpuInfo();
        }
        if (path == "/proc/meminfo") {
            return memoryInfo();
        }
        if (path == "/proc/stat") {
            return cpuTimes();
        }
        if (path == "/proc/self/maps") {
            return memoryMap();
        }
        if (path.starts_with(Tasks) && path.ends_with(Name)) {
            return threadName(path.substr(Tasks.size(), path.size() - Tasks.size() - Name.size()));
        }
        return std::nullopt;
    }
} // namespace runtime::bionic
