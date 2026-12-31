#include "shutdown.hpp"

#include <array>
#include <string_view>
#include <vector>

#include <fcntl.h>
#include <libproc.h>
#include <sys/param.h>
#include <unistd.h>

#include "../options.hpp"

namespace runtime {
    bool worldOpen() {
        std::error_code error;
        // 系统给出的路径里链接都已解开。
        const auto worlds =
            std::filesystem::canonical(options().dataDirectory / "minecraftWorlds", error).string() + "/";
        if (error) return false;

        const int                size = ::proc_pidinfo(::getpid(), PROC_PIDLISTFDS, 0, nullptr, 0);
        std::vector<proc_fdinfo> files(static_cast<std::size_t>(size) / sizeof(proc_fdinfo));
        files.resize(
            static_cast<std::size_t>(::proc_pidinfo(::getpid(), PROC_PIDLISTFDS, 0, files.data(), size))
            / sizeof(proc_fdinfo)
        );
        for (const auto& file : files) {
            std::array<char, MAXPATHLEN> path{};
            if (file.proc_fdtype != PROX_FDTYPE_VNODE || ::fcntl(file.proc_fd, F_GETPATH, path.data()) != 0) continue;
            const std::string_view name = path.data();
            if (name.starts_with(worlds) && name.find("/db/", worlds.size()) != std::string_view::npos) return true;
        }
        return false;
    }
} // namespace runtime
