#include <algorithm>
#include <bit>
#include <cstdlib>
#include <cstring>

#include <malloc/malloc.h>
#include <sys/mman.h>

#include "topics.hpp"
#include "translate.hpp"

namespace runtime::bionic {
    namespace {
        // 没有列出的（MAP_POPULATE、MAP_STACK……）只是给 Linux 的提示。
        constexpr Flag MapFlags[]{
            {0x1, MAP_SHARED},
            {0x2, MAP_PRIVATE},
            {0x10, MAP_FIXED},
            {0x20, MAP_ANON},
            {0x4000, MAP_NORESERVE},
        };

        void* mapMemory(void* address, std::size_t size, int protection, int flags, int descriptor, off_t offset) {
            const int   host = hostFlags(MapFlags, flags);
            void* const result =
                ::mmap(address, size, protection, host, (host & MAP_ANON) != 0 ? -1 : descriptor, offset);
            if (result == MAP_FAILED) {
                fail(errno);
            }
            return result;
        }

        // V8 只在一处用它，失败时有别的办法。
        void* moveMemory(void*, std::size_t, std::size_t, int, void*) {
            fail(ENOSYS);
            return MAP_FAILED;
        }

        int adviseMemory(void* address, std::size_t size, int advice) {
            constexpr int DontNeed = 4;
            constexpr int Free     = 8;
            // 引擎用这两种把内存还给系统，之后都会重新写过；苹果的 DONTNEED 不还，要用 FREE
            if (advice == DontNeed || advice == Free) {
                return checked(::madvise(address, size, MADV_FREE));
            }
            return advice < DontNeed ? checked(::madvise(address, size, advice)) : fail(EINVAL); // 0 到 3 两边相同
        }

        void* alignedMemory(std::size_t alignment, std::size_t size) {
            void*     result = nullptr;
            const int error  = ::posix_memalign(&result, std::bit_ceil(std::max(alignment, sizeof(void*))), size);
            return error == 0 ? result : (fail(error), nullptr);
        }

        // 引擎从不调用，只看它在不在，由此判断系统够不够新。
        int createMemoryFile(const char*, unsigned) { return fail(ENOSYS); }

        const void* findLast(const void* memory, int byte, std::size_t size) {
            const auto* const begin = static_cast<const unsigned char*>(memory);
            while (size-- > 0) {
                if (begin[size] == static_cast<unsigned char>(byte)) {
                    return begin + size;
                }
            }
            return nullptr;
        }

        const char* errorText(int error) { return std::strerror(hostError(error)); }
        int errorTextTo(int error, char* text, std::size_t size) { return ::strerror_r(hostError(error), text, size); }
    } // namespace

    Symbols memorySymbols() {
        Symbols table{
            // 编译器知道缓冲区大小时用的版本，多出来的参数是那个大小，不看。苹果的同名函数不能用：
            // 它们在来源和目标重叠时也终止程序，安卓的不会
            {"__memcpy_chk", address(::memcpy)},
            {"__memmove_chk", address(::memmove)},
            {"__memset_chk", address(::memset)},
            {"__strcat_chk", address(::strcat)},
            {"__strchr_chk", address(static_cast<char* (*)(const char*, int)>(::strchr))},
            {"__strcpy_chk", address(::strcpy)},
            {"__strlcpy_chk", address(::strlcpy)},
            {"__strlen_chk", address(::strlen)},
            {"__strncpy_chk", address(::strncpy)},
            {"__strncpy_chk2", address(::strncpy)},
            {"madvise", address(adviseMemory)},
            {"malloc_usable_size", address(::malloc_size)},
            {"memalign", address(alignedMemory)},
            {"memfd_create", address(createMemoryFile)},
            {"memrchr", address(findLast)},
            {"mmap", address(mapMemory)},
            {"mprotect", adapted<::mprotect>()},
            {"mremap", address(moveMemory)},
            {"munmap", adapted<::munmap>()},
            {"strerror", address(errorText)},
            {"strerror_r", address(errorTextTo)},
        };
        direct(
            table,
            "arc4random_buf bsearch calloc div fnmatch free getentropy lldiv malloc memchr memcmp memcpy memmove "
            "memset posix_memalign qsort rand realloc srand strcasecmp strcat strchr strcmp strcpy strcspn strdup "
            "strlcpy strlen strncasecmp strncat strncmp strncpy strnlen strpbrk strrchr strspn strstr strtok strtok_r"
        );
        return table;
    }
} // namespace runtime::bionic
