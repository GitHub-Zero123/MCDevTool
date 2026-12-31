#include "files.hpp"

#include <algorithm>
#include <array>
#include <bit>
#include <climits>

#include <dirent.h>
#include <fcntl.h>
#include <libgen.h>
#include <sys/mount.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <unistd.h>
#include <utime.h>

#include "../options.hpp"
#include "abi.hpp"
#include "events.hpp"
#include "topics.hpp"
#include "translate.hpp"

namespace runtime::bionic {
    namespace {
        // 没有列出的（O_LARGEFILE、O_DIRECT、O_NOATIME……）在苹果上没有对应，忽略不影响结果。
        constexpr Flag OpenFlags[]{
            {0x40, O_CREAT},
            {0x80, O_EXCL},
            {0x100, O_NOCTTY},
            {0x200, O_TRUNC},
            {0x400, O_APPEND},
            {0x800, O_NONBLOCK},
            {0x1000, O_DSYNC},
            {0x4000, O_DIRECTORY},
            {0x8000, O_NOFOLLOW},
            {0x80000, O_CLOEXEC},
            {0x101000, O_SYNC},
        };
        constexpr int Create = 0x40;

        // 引擎给出的相对路径有一部分是相对于 APK 的 assets，例如音乐：工作目录里没有时再到那里找。
        template <class Action>
        auto readAt(const char* path, Action action) {
            auto       result   = action(hostPath(path).c_str());
            const bool relative = path != nullptr && path[0] != '/' && path[0] != '\0';
            if (failed(result) && errno == ENOENT && relative) {
                result = action((options().gameDirectory / "assets" / path).c_str());
            }
            return checked(result);
        }

        // 内容放进管道：不碰磁盘，读完就没有。都远小于管道的容量。
        int openContent(const std::string& content) {
            int ends[2];
            if (::pipe(ends) != 0) {
                return checked(-1);
            }
            ::write(ends[1], content.data(), content.size());
            ::close(ends[1]);
            return ends[0];
        }

        int openPath(const char* path, int flags) { return openFile(path, flags, 0); }

        int hostDirectory(int descriptor) { return descriptor == -100 ? AT_FDCWD : descriptor; }

        int openAt(int directory, const char* path, int flags, unsigned mode) {
            return checked(
                ::openat(
                    hostDirectory(directory),
                    hostPath(path).c_str(),
                    hostFlags(OpenFlags, flags) | (flags & O_ACCMODE),
                    mode
                )
            );
        }

        ssize_t readFile(int descriptor, void* buffer, std::size_t size) {
            return isCounter(descriptor) ? readCounter(descriptor, buffer, size)
                                         : checked(::read(descriptor, buffer, size));
        }

        ssize_t writeFile(int descriptor, const void* buffer, std::size_t size) {
            return isCounter(descriptor) ? writeCounter(descriptor, buffer, size)
                                         : checked(::write(descriptor, buffer, size));
        }

        int closeFile(int descriptor) {
            closeCounter(descriptor);
            return checked(::close(descriptor));
        }

        // SQLite 用它锁住数据库的一段。字段的顺序和锁的编号两边都不同。
        int lockFile(int descriptor, int command, FileLock* lock) {
            constexpr std::array<short, 3> Types{F_RDLCK, F_WRLCK, F_UNLCK}; // 下标是安卓的编号
            if (lock->type < 0 || lock->type >= std::ssize(Types)) {
                return fail(EINVAL);
            }
            struct flock host{
                .l_start  = lock->start,
                .l_len    = lock->length,
                .l_pid    = lock->process,
                .l_type   = Types[lock->type],
                .l_whence = lock->origin,
            };
            const int result = checked(::fcntl(descriptor, command, &host));
            if (result == 0) {
                *lock = {
                    .type    = static_cast<std::int16_t>(std::ranges::find(Types, host.l_type) - Types.begin()),
                    .origin  = host.l_whence,
                    .start   = host.l_start,
                    .length  = host.l_len,
                    .process = host.l_pid,
                };
            }
            return result;
        }

        int controlFile(int descriptor, int command, long argument) {
            constexpr int GetLock              = 5;
            constexpr int SetLock              = 6;
            constexpr int DuplicateCloseOnExec = 1030;
            switch (command) {
            case F_DUPFD:
            case F_GETFD:
            case F_SETFD:
                return checked(::fcntl(descriptor, command, argument)); // 编号两边相同
            case F_GETFL: {
                const int flags = checked(::fcntl(descriptor, F_GETFL));
                return flags < 0 ? flags : androidFlags(OpenFlags, flags) | (flags & O_ACCMODE);
            }
            case F_SETFL:
                return checked(::fcntl(descriptor, F_SETFL, hostFlags(OpenFlags, static_cast<int>(argument))));
            case GetLock:
                return lockFile(descriptor, F_GETLK, reinterpret_cast<FileLock*>(argument));
            case SetLock:
                return lockFile(descriptor, F_SETLK, reinterpret_cast<FileLock*>(argument));
            case DuplicateCloseOnExec:
                return checked(::fcntl(descriptor, F_DUPFD_CLOEXEC, argument));
            default:
                return fail(EINVAL);
            }
        }

        int fill(int result, const struct stat& host, Stat* stat) {
            if (result != 0) {
                return result;
            }
            *stat = {
                .device        = static_cast<std::uint64_t>(host.st_dev),
                .inode         = host.st_ino,
                .mode          = host.st_mode,
                .links         = host.st_nlink,
                .user          = host.st_uid,
                .group         = host.st_gid,
                .specialDevice = static_cast<std::uint64_t>(host.st_rdev),
                .padding1      = 0,
                .size          = host.st_size,
                .blockSize     = host.st_blksize,
                .padding2      = 0,
                .blocks        = host.st_blocks,
                .accessed      = host.st_atimespec,
                .modified      = host.st_mtimespec,
                .changed       = host.st_ctimespec,
                .unused        = {},
            };
            return 0;
        }

        int statPath(const char* path, Stat* result) {
            struct stat host;
            return fill(readAt(path, [&](const char* name) { return ::stat(name, &host); }), host, result);
        }
        int statLink(const char* path, Stat* result) {
            struct stat host;
            return fill(readAt(path, [&](const char* name) { return ::lstat(name, &host); }), host, result);
        }
        int statFile(int descriptor, Stat* result) {
            struct stat host;
            return fill(checked(::fstat(descriptor, &host)), host, result);
        }

        int statFileSystem(const char* path, StatVfs* result) {
            struct statfs host; // 苹果的 statvfs 只有 32 位的块数，大硬盘会溢出
            const int     error = readAt(path, [&](const char* name) { return ::statfs(name, &host); });
            if (error == 0) {
                *result = {
                    .blockSize       = host.f_bsize,
                    .fragmentSize    = host.f_bsize,
                    .blocks          = host.f_blocks,
                    .freeBlocks      = host.f_bfree,
                    .availableBlocks = host.f_bavail,
                    .files           = host.f_files,
                    .freeFiles       = host.f_ffree,
                    .availableFiles  = host.f_ffree,
                    .id              = std::bit_cast<std::uint64_t>(host.f_fsid),
                    .flags           = 0,
                    .maximumName     = NAME_MAX,
                    .reserved        = {},
                };
            }
            return error;
        }

        int accessPath(const char* path, int mode) {
            return readAt(path, [&](const char* name) { return ::access(name, mode); });
        }

        char* resolvePath(const char* path, char* resolved) {
            return readAt(path, [&](const char* name) { return ::realpath(name, resolved); });
        }

        // 引擎手里的 DIR*。
        struct Directory {
            DIR*           host;
            DirectoryEntry entry;
        };

        Directory* wrap(DIR* host) { return host == nullptr ? nullptr : new Directory{host, {}}; }

        Directory* openDirectory(const char* path) {
            return wrap(readAt(path, [](const char* name) { return ::opendir(name); }));
        }
        Directory* openDirectoryAt(int descriptor) { return wrap(checked(::fdopendir(descriptor))); }

        DirectoryEntry* readDirectory(Directory* directory) {
            errno                    = 0;
            const dirent* const host = ::readdir(directory->host);
            if (host == nullptr) {
                if (errno != 0) { // 为 0 是读完了
                    fail(errno);
                }
                return nullptr;
            }
            auto& entry  = directory->entry;
            entry.inode  = host->d_ino;
            entry.offset = 0;
            entry.length = sizeof(entry);
            entry.type   = host->d_type; // 编号两边相同
            ::strlcpy(entry.name, host->d_name, sizeof(entry.name));
            return &entry;
        }

        void rewindDirectory(Directory* directory) { ::rewinddir(directory->host); }

        int closeDirectory(Directory* directory) {
            const int result = checked(::closedir(directory->host));
            delete directory;
            return result;
        }

        // 只有一个路径、其余参数不用换算的函数。
        template <auto Function, class... A>
        auto onPath(const char* path, A... arguments) {
            return checked(Function(hostPath(path).c_str(), arguments...));
        }
        template <auto Function>
        int onPaths(const char* from, const char* to) {
            return checked(Function(hostPath(from).c_str(), hostPath(to).c_str()));
        }

        int changeModeAt(int directory, const char* path, unsigned mode, int) {
            return checked(::fchmodat(hostDirectory(directory), hostPath(path).c_str(), mode, 0));
        }

        int removeAt(int directory, const char* path, int flags) {
            constexpr int Directory = 0x200;
            return checked(
                ::unlinkat(
                    hostDirectory(directory),
                    hostPath(path).c_str(),
                    (flags & Directory) != 0 ? AT_REMOVEDIR : 0
                )
            );
        }

        int setTimesAt(int directory, const char* path, const timespec* times, int flags) {
            constexpr Flag Special[]{{(1 << 30) - 1, UTIME_NOW}, {(1 << 30) - 2, UTIME_OMIT}};
            constexpr int  NoFollow = 0x100;
            timespec       host[2]{};
            for (int index = 0; times != nullptr && index < 2; ++index) {
                host[index]        = times[index];
                const auto special = std::ranges::find(Special, times[index].tv_nsec, &Flag::android);
                if (special != std::end(Special)) {
                    host[index].tv_nsec = special->host;
                }
            }
            return checked(
                ::utimensat(
                    hostDirectory(directory),
                    hostPath(path).c_str(),
                    times == nullptr ? nullptr : host,
                    (flags & NoFollow) != 0 ? AT_SYMLINK_NOFOLLOW : 0
                )
            );
        }

        // Linux 的 sendfile 能在两个文件之间复制，libc++ 的 copy_file 用它；苹果的只能发到套接字。
        ssize_t copyFile(int output, int input, off_t* offset, std::size_t count) {
            std::array<char, 1 << 16> buffer;
            std::size_t               copied = 0;
            while (copied < count) {
                const auto wanted = std::min(count - copied, buffer.size());
                const auto got    = offset == nullptr ? ::read(input, buffer.data(), wanted)
                                                      : ::pread(input, buffer.data(), wanted, *offset);
                if (got <= 0) {
                    return got < 0 && copied == 0 ? checked(got) : static_cast<ssize_t>(copied);
                }
                for (ssize_t done = 0; done < got;) {
                    const auto written = ::write(output, buffer.data() + done, got - done);
                    if (written < 0) {
                        return checked(written);
                    }
                    done += written;
                }
                copied += got;
                if (offset != nullptr) {
                    *offset += got;
                }
            }
            return static_cast<ssize_t>(copied);
        }

        // 这里没有挂载表。Tracy 从里面找内核的跟踪接口，找不到就不用它。
        FILE* openMounts(const char*, const char*) {
            fail(ENOENT);
            return nullptr;
        }
        void* nextMount(FILE*) { return nullptr; }
        int   closeMounts(FILE*) { return 1; }

        long pathLimit(const char* path, int name) {
            constexpr int Known = 6; // 1 到 6（LINK_MAX……PIPE_BUF）的编号两边相同
            return name < 1 || name > Known ? fail(EINVAL) : onPath<::pathconf>(path, name);
        }
    } // namespace

    std::string hostPath(const char* path) {
        constexpr std::string_view Internal = "/data/data/";
        const std::string_view     view     = path == nullptr ? "" : path;
        if (!view.starts_with(Internal)) {
            return std::string(view);
        }
        const auto package = view.find('/', Internal.size());
        const auto rest    = package == std::string_view::npos ? "" : view.substr(package + 1);
        return (options().dataDirectory / rest).string();
    }

    int openFile(const char* path, int flags, unsigned mode) {
        if (path == nullptr) {
            return fail(EFAULT);
        }
        if (const auto content = virtualFile(path)) {
            return openContent(*content);
        }
        const int  host   = hostFlags(OpenFlags, flags) | (flags & O_ACCMODE);
        const auto action = [&](const char* name) { return ::open(name, host, mode); };
        return (flags & Create) != 0 ? checked(action(hostPath(path).c_str())) : readAt(path, action);
    }

    Symbols fileSymbols() {
        // 苹果默认一个程序只能同时打开 256 个文件，安卓是 32768；资源包和存档（LevelDB）很快就超过
        rlimit limit;
        ::getrlimit(RLIMIT_NOFILE, &limit);
        limit.rlim_cur = std::min<rlim_t>(limit.rlim_max, OPEN_MAX);
        ::setrlimit(RLIMIT_NOFILE, &limit);
        Symbols table{
            {"__open_2", address(openPath)},
            {"__pread64_chk", adapted<::pread>()},
            {"__read_chk", address(readFile)},
            {"__umask_chk", address(::umask)},
            {"access", address(accessPath)},
            {"chdir", address(onPath<::chdir>)},
            {"chmod", address(onPath<::chmod, mode_t>)},
            {"close", address(closeFile)},
            {"closedir", address(closeDirectory)},
            {"dup", adapted<::dup>()},
            {"dup2", adapted<::dup2>()},
            {"endmntent", address(closeMounts)},
            {"fchmod", adapted<::fchmod>()},
            {"fchmodat", address(changeModeAt)},
            {"fchown", adapted<::fchown>()},
            {"fcntl", address(controlFile)},
            {"fdopendir", address(openDirectoryAt)},
            {"fstat", address(statFile)},
            {"fstat64", address(statFile)},
            {"fsync", adapted<::fsync>()},
            {"ftruncate", adapted<::ftruncate>()},
            {"getcwd", adapted<::getcwd>()},
            {"getmntent", address(nextMount)},
            {"isatty", adapted<::isatty>()},
            {"link", address(onPaths<::link>)},
            {"lseek", adapted<::lseek>()},
            {"lstat", address(statLink)},
            {"mkdir", address(onPath<::mkdir, mode_t>)},
            {"open", address(openFile)},
            {"openat", address(openAt)},
            {"opendir", address(openDirectory)},
            {"pathconf", address(pathLimit)},
            {"pipe", adapted<::pipe>()},
            {"pread", adapted<::pread>()},
            {"pwrite", adapted<::pwrite>()},
            {"read", address(readFile)},
            {"readdir", address(readDirectory)},
            {"readlink", address(onPath<::readlink, char*, std::size_t>)},
            {"realpath", address(resolvePath)},
            {"remove", address(onPath<::remove>)},
            {"rename", address(onPaths<::rename>)},
            {"rewinddir", address(rewindDirectory)},
            {"rmdir", address(onPath<::rmdir>)},
            {"sendfile", address(copyFile)},
            {"setmntent", address(openMounts)},
            {"stat", address(statPath)},
            {"statvfs", address(statFileSystem)},
            {"symlink", address(onPaths<::symlink>)},
            {"truncate", address(onPath<::truncate, off_t>)},
            {"unlink", address(onPath<::unlink>)},
            {"unlinkat", address(removeAt)},
            {"utime", address(onPath<::utime, const utimbuf*>)},
            {"utimensat", address(setTimesAt)},
            {"utimes", address(onPath<::utimes, const timeval*>)},
            {"write", address(writeFile)},
        };
        direct(table, "basename ttyname");
        return table;
    }
} // namespace runtime::bionic
