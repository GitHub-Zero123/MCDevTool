#pragma once

#include <cstddef>
#include <cstdint>

#include <time.h>

// 安卓 arm64 的数据布局，照 AOSP 的 bionic
// 和内核头文件。这里只有和苹果不同的；其余的（addrinfo、tm、rlimit……）直接用系统的类型。
namespace runtime::bionic {
    struct Stat {
        std::uint64_t device;
        std::uint64_t inode;
        std::uint32_t mode;
        std::uint32_t links;
        std::uint32_t user;
        std::uint32_t group;
        std::uint64_t specialDevice;
        std::uint64_t padding1;
        std::int64_t  size;
        std::int32_t  blockSize;
        std::int32_t  padding2;
        std::int64_t  blocks;
        timespec      accessed;
        timespec      modified;
        timespec      changed;
        std::uint32_t unused[2];
    };
    static_assert(sizeof(Stat) == 128 && offsetof(Stat, mode) == 16 && offsetof(Stat, specialDevice) == 32);
    static_assert(offsetof(Stat, size) == 48 && offsetof(Stat, blocks) == 64 && offsetof(Stat, accessed) == 72);

    struct DirectoryEntry {
        std::uint64_t inode;
        std::int64_t  offset;
        std::uint16_t length;
        std::uint8_t  type;
        char          name[256];
    };
    static_assert(sizeof(DirectoryEntry) == 280 && offsetof(DirectoryEntry, type) == 18);
    static_assert(offsetof(DirectoryEntry, name) == 19);

    struct StatVfs {
        std::uint64_t blockSize;
        std::uint64_t fragmentSize;
        std::uint64_t blocks;
        std::uint64_t freeBlocks;
        std::uint64_t availableBlocks;
        std::uint64_t files;
        std::uint64_t freeFiles;
        std::uint64_t availableFiles;
        std::uint64_t id;
        std::uint64_t flags;
        std::uint64_t maximumName;
        std::uint32_t reserved[6];
    };
    static_assert(sizeof(StatVfs) == 112 && offsetof(StatVfs, id) == 64 && offsetof(StatVfs, maximumName) == 80);

    struct FileLock { // flock
        std::int16_t type;
        std::int16_t origin;
        std::int64_t start;
        std::int64_t length;
        std::int32_t process;
    };
    static_assert(sizeof(FileLock) == 32 && offsetof(FileLock, start) == 8 && offsetof(FileLock, process) == 24);

    struct TimeValue {
        std::int64_t seconds;
        std::int64_t microseconds; // 苹果的只有 32 位
    };
    static_assert(sizeof(TimeValue) == 16);

    // 开头两项之后与苹果的 rusage 相同，14 个 long。
    struct ResourceUsage {
        TimeValue    user;
        TimeValue    system;
        std::int64_t counters[14];
    };
    static_assert(sizeof(ResourceUsage) == 144 && offsetof(ResourceUsage, counters) == 32);

    struct EpollEvent {
        std::uint32_t events;
        std::uint64_t data;
    };
    static_assert(sizeof(EpollEvent) == 16 && offsetof(EpollEvent, data) == 8);

    struct MessageHeader {
        void*         name;
        std::uint32_t nameLength;
        void*         vectors;
        std::size_t   vectorCount;
        void*         control;
        std::size_t   controlLength;
        int           flags;
    };
    static_assert(sizeof(MessageHeader) == 56 && offsetof(MessageHeader, vectorCount) == 24);
    static_assert(offsetof(MessageHeader, controlLength) == 40 && offsetof(MessageHeader, flags) == 48);

    // 后面跟着数据，整条按 8 字节对齐。
    struct ControlHeader {
        std::size_t length;
        int         level;
        int         type;
    };
    static_assert(sizeof(ControlHeader) == 16 && offsetof(ControlHeader, type) == 12);

    // ioctl(SIOCGIF…) 的参数，地址是安卓的 sockaddr_in。
    struct InterfaceRequest {
        char name[16];
        union {
            std::byte    address[16];
            std::int16_t flags;
            std::byte    unused[24];
        };
    };
    static_assert(sizeof(InterfaceRequest) == 40 && offsetof(InterfaceRequest, address) == 16);

    struct InterfaceList {
        int               length; // 字节数，进来是容量，出去是用掉的
        InterfaceRequest* requests;
    };
    static_assert(sizeof(InterfaceList) == 16 && offsetof(InterfaceList, requests) == 8);

    struct SignalAction {
        int           flags;
        void*         handler;
        std::uint64_t mask;
        void*         restorer;
    };
    static_assert(sizeof(SignalAction) == 32 && offsetof(SignalAction, handler) == 8);
    static_assert(offsetof(SignalAction, mask) == 16);

    struct ThreadAttributes {
        std::uint32_t flags;
        void*         stack;
        std::size_t   stackSize;
        std::size_t   guardSize;
        std::int32_t  policy;
        std::int32_t  priority;
        std::byte     reserved[16];
    };
    static_assert(sizeof(ThreadAttributes) == 56 && offsetof(ThreadAttributes, stackSize) == 16);

    struct SystemInfo {
        std::int64_t  uptime;
        std::uint64_t loads[3]; // 定点数，1 是 65536
        std::uint64_t totalMemory;
        std::uint64_t freeMemory;
        std::uint64_t sharedMemory;
        std::uint64_t bufferMemory;
        std::uint64_t totalSwap;
        std::uint64_t freeSwap;
        std::uint16_t processes;
        std::uint64_t totalHigh;
        std::uint64_t freeHigh;
        std::uint32_t unit;
    };
    static_assert(sizeof(SystemInfo) == 112 && offsetof(SystemInfo, processes) == 80);
    static_assert(offsetof(SystemInfo, unit) == 104);

    struct SystemName {
        char system[65];
        char node[65];
        char release[65];
        char version[65];
        char machine[65];
        char domain[65];
    };
    static_assert(sizeof(SystemName) == 390);

    struct MallocInfo {
        std::size_t arena;
        std::size_t freeChunks;
        std::size_t unused1;
        std::size_t mappedChunks;
        std::size_t mappedBytes;
        std::size_t unused2;
        std::size_t unused3;
        std::size_t usedBytes;
        std::size_t freeBytes;
        std::size_t unused4;
    };
    static_assert(sizeof(MallocInfo) == 80 && offsetof(MallocInfo, usedBytes) == 56);

    struct Password {
        char*         name;
        char*         password;
        std::uint32_t user;
        std::uint32_t group;
        char*         description;
        char*         directory;
        char*         shell;
    };
    static_assert(sizeof(Password) == 48 && offsetof(Password, directory) == 32);

    struct ProgramHeader { // Elf64_Phdr
        static constexpr std::uint32_t Load = 1;

        std::uint32_t type;
        std::uint32_t flags; // 1 可执行，2 可写，4 可读
        std::uint64_t offset;
        std::uint64_t address;
        std::uint64_t physicalAddress;
        std::uint64_t fileSize;
        std::uint64_t memorySize;
        std::uint64_t alignment;
    };
    static_assert(sizeof(ProgramHeader) == 56 && offsetof(ProgramHeader, memorySize) == 40);

    struct ModuleInfo { // dl_phdr_info
        std::uintptr_t base;
        const char*    name;
        const void*    programHeaders;
        std::uint16_t  programHeaderCount;
        std::uint64_t  added;
        std::uint64_t  removed;
        std::size_t    tlsModule;
        void*          tlsData;
    };
    static_assert(sizeof(ModuleInfo) == 64 && offsetof(ModuleInfo, programHeaderCount) == 24);
    static_assert(offsetof(ModuleInfo, added) == 32);
} // namespace runtime::bionic
