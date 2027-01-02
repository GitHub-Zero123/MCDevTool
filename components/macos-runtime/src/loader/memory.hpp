#pragma once

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <span>

// 装载器向系统要的几样东西。单独分出来，装载器的其余部分就能在没有 Mac 的机器上拿真正的库测试。
namespace runtime {
    constexpr std::size_t PageSize = 0x4000; // Apple 芯片的内存页

    class LibraryFile {
    public:
        explicit LibraryFile(const std::filesystem::path& path);
        ~LibraryFile();
        LibraryFile(const LibraryFile&)            = delete;
        LibraryFile& operator=(const LibraryFile&) = delete;

        void read(std::span<std::byte> destination, std::uint64_t offset) const; // 几个线程可以同时读
        // 把文件的内容只读地放到 pages 处。同时开几个游戏时这些页共用一份，内存紧张时系统可以直接丢掉。
        void map(std::span<std::byte> pages, std::uint64_t offset) const;

    private:
        std::intptr_t mHandle;
    };

    // 占下一段连续的地址，还不能访问。装载的库一直留着，所以没有释放。
    std::byte* reserveAddresses(std::size_t size);
    void       allocate(std::span<std::byte> pages);     // 变成全零、可读写的内存，原来的内容丢掉
    void       makeWritable(std::span<std::byte> pages); // 可读写，不可执行
    void       makeReadOnly(std::span<std::byte> pages);
    void       makeExecutable(std::span<std::byte> pages); // 之后可读、可执行、不可写
    // 写完代码、执行之前要做。和权限分开，因为它要逐行走完整段代码，值得几个线程分着做。
    void flushInstructions(std::span<const std::byte> code);
    // 地址可能是坏的，由内核来读，读不到只是失败。不分配内存、不加锁，信号处理函数里也能用。
    bool readMemory(std::uintptr_t address, std::span<std::byte> destination);

    // 每个线程自己的 8 个字节，在 TPIDRRO_EL0 之后多远。
    std::uint32_t threadSlot();
} // namespace runtime
