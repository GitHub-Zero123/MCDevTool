#include "memory.hpp"

#include <cerrno>
#include <string>
#include <system_error>

#include <fcntl.h>
#include <libkern/OSCacheControl.h>
#include <mach/mach.h>
#include <pthread.h>
#include <sys/mman.h>
#include <unistd.h>

// 代码放在匿名内存里：先可读写，填好、改好之后去掉写、加上执行。苹果的规则（Porting just-in-time compilers to
// Apple silicon）是：没有签名的内存页只有 hardened runtime 才禁止运行；一页不能同时可写和可执行，对所有程序都一样。
// 这里从不同时要两样，所以用不着 MAP_JIT，程序也就不能带 hardened runtime 签名。
// 直接把库文件映射成可执行的，苹果没有说可以，省下的也不多：引擎的代码页有 93% 要改线程指针，改过的页本来就不能共用。
// 代码以外的只读数据占引擎的三分之一，那里才直接映射文件。
namespace runtime {
    namespace {
        void check(bool succeeded, const char* what) {
            if (!succeeded) throw std::system_error(errno, std::generic_category(), what);
        }
        void place(std::span<std::byte> pages, int protection, int flags, int descriptor, std::uint64_t offset) {
            void* const placed = ::mmap(
                pages.data(),
                pages.size(),
                protection,
                MAP_PRIVATE | MAP_FIXED | flags,
                descriptor,
                static_cast<off_t>(offset)
            );
            check(placed != MAP_FAILED, "mmap");
        }
    } // namespace

    LibraryFile::LibraryFile(const std::filesystem::path& path) : mHandle(::open(path.c_str(), O_RDONLY | O_CLOEXEC)) {
        check(mHandle >= 0, "打不开文件");
    }

    LibraryFile::~LibraryFile() { ::close(static_cast<int>(mHandle)); }

    void LibraryFile::read(std::span<std::byte> destination, std::uint64_t offset) const {
        while (!destination.empty()) {
            const auto count =
                ::pread(static_cast<int>(mHandle), destination.data(), destination.size(), static_cast<off_t>(offset));
            if (count < 0 && errno == EINTR) continue;
            if (count == 0) errno = EIO; // 文件不完整
            check(count > 0, "读取失败");
            destination  = destination.subspan(static_cast<std::size_t>(count));
            offset      += static_cast<std::uint64_t>(count);
        }
    }

    void LibraryFile::map(std::span<std::byte> pages, std::uint64_t offset) const {
        place(pages, PROT_READ, 0, static_cast<int>(mHandle), offset);
    }

    std::byte* reserveAddresses(std::size_t size) {
        void* const start = ::mmap(nullptr, size, PROT_NONE, MAP_PRIVATE | MAP_ANON, -1, 0);
        check(start != MAP_FAILED, "mmap");
        return static_cast<std::byte*>(start);
    }

    void allocate(std::span<std::byte> pages) { place(pages, PROT_READ | PROT_WRITE, MAP_ANON, -1, 0); }

    void makeWritable(std::span<std::byte> pages) {
        check(::mprotect(pages.data(), pages.size(), PROT_READ | PROT_WRITE) == 0, "mprotect");
    }

    void makeReadOnly(std::span<std::byte> pages) {
        check(::mprotect(pages.data(), pages.size(), PROT_READ) == 0, "mprotect");
    }

    void makeExecutable(std::span<std::byte> pages) {
        check(
            ::mprotect(pages.data(), pages.size(), PROT_READ | PROT_EXEC) == 0,
            "系统不允许执行装载的代码，程序不能带 hardened runtime 签名"
        );
    }

    void flushInstructions(std::span<const std::byte> code) {
        ::sys_icache_invalidate(const_cast<std::byte*>(code.data()), code.size());
    }

    bool readMemory(std::uintptr_t address, std::span<std::byte> destination) {
        vm_size_t  count = 0;
        const auto place = reinterpret_cast<vm_address_t>(destination.data());
        return ::vm_read_overwrite(mach_task_self(), address, destination.size(), place, &count) == KERN_SUCCESS
            && count == destination.size();
    }

    std::uint32_t threadSlot() {
        // 线程私有数据是一个数组，TPIDRRO_EL0 指向开头，键就是下标。
        static const auto slot = [] {
            pthread_key_t key{};
            check(::pthread_key_create(&key, nullptr) == 0, "pthread_key_create");
            return static_cast<std::uint32_t>(key * sizeof(void*));
        }();
        return slot;
    }
} // namespace runtime
