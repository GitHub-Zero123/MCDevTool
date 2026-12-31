#include "loader.hpp"

#include "../log.hpp"
#include "code_patches.hpp"
#include "elf_image.hpp"
#include "memory.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <exception>
#include <format>
#include <mutex>
#include <new>
#include <stdexcept>
#include <thread>
#include <utility>

namespace runtime {
    namespace {
        using Segment = ElfImage::Segment;

        // 每个库后面留出的地址，放适配代码和缺少的函数的替身。系统在用到时才给内存。
        constexpr std::size_t StubSpace = 1 << 20;

        constexpr std::size_t pageStart(std::size_t address) { return address & ~(PageSize - 1); }
        constexpr std::size_t pageEnd(std::size_t address) { return pageStart(address + PageSize - 1); }

        // 几个线程分着做第 0 到 count - 1 份。
        void inParallel(std::size_t count, const std::function<void(std::size_t)>& work) {
            std::atomic<std::size_t> next{0};
            std::exception_ptr       failure;
            std::once_flag           failed;
            const auto               run = [&] {
                try {
                    for (std::size_t index = 0; (index = next++) < count;) work(index);
                } catch (...) {
                    std::call_once(failed, [&] { failure = std::current_exception(); });
                }
            };
            std::vector<std::thread> helpers;
            while (helpers.size() + 1 < std::min<std::size_t>(count, 4)) helpers.emplace_back(run);
            run();
            for (auto& helper : helpers) helper.join();
            if (failure) std::rethrow_exception(failure);
        }

        void missingFunctionCalled(const char* name) {
            fatal("Loader", std::format("引擎调用了没有实现的系统函数 {}", name));
        }

        // 谁都没有的函数用它代替：带着名字去上面那里。
        struct MissingFunction {
            std::uint32_t code[4]{0x58000080, 0x580000b0, 0xd61f0200, 0}; // LDR X0, name；LDR X16, handler；BR X16
            const char*   name;
            void (*handler)(const char*) = missingFunctionCalled;
        };

        class SystemLibrary final : public Module {
        public:
            SystemLibrary(std::string name, Symbols symbols) : mName(std::move(name)), mSymbols(std::move(symbols)) {}

            const std::string&         name() const override { return mName; }
            const std::string&         path() const override { return mPath; }
            std::uintptr_t             base() const override { return 0; }
            std::span<const std::byte> image() const override { return {}; }
            std::span<const std::byte> programHeaders() const override { return {}; }
            Nearest                    nearest(std::uintptr_t) const override { return {}; }
            void*                      symbol(std::string_view symbol) const override {
                const auto found = mSymbols.find(std::string(symbol));
                return found == mSymbols.end() ? nullptr : found->second;
            }
            const Symbols& symbols() const { return mSymbols; }

        private:
            std::string mName;
            std::string mPath;
            Symbols     mSymbols;
        };

        class Library final : public Module {
        public:
            // 映射、改写代码、代码的权限；符号留到依赖的库都在内存里之后。
            Library(std::string name, const std::filesystem::path& path)
            : mName(std::move(name)),
              mPath(path.string()),
              mImage(map(LibraryFile(path))) {}

            void link(const ElfImage::Scope& scope) {
                mImage.relocate(scope);
                for (const auto& segment : mImage.segments()) {
                    if (segment.type != Segment::ReadOnly) continue;
                    const auto first = pageStart(segment.address);
                    const auto last  = pageStart(segment.address + segment.memorySize); // 最后不足一页的还有别的数据
                    if (last > first) makeReadOnly({mImage.base() + first, last - first});
                }
                const auto stubs = std::as_writable_bytes(mStubs.words);
                flushInstructions(stubs.first(mStubs.used * 4));
                makeExecutable(stubs);
            }

            std::uintptr_t replacementFor(const char* missingFunction) {
                constexpr std::size_t Words = sizeof(MissingFunction) / 4;
                mStubs.used                 = (mStubs.used + 1) & ~std::size_t{1}; // 地址按 8 字节对齐
                if (mStubs.words.size() - mStubs.used < Words) throw std::runtime_error("缺少的系统函数太多");
                auto* const place  = mStubs.words.data() + mStubs.used;
                mStubs.used       += Words;
                return reinterpret_cast<std::uintptr_t>(new (place) MissingFunction{.name = missingFunction});
            }

            const std::string&         name() const override { return mName; }
            const std::string&         path() const override { return mPath; }
            std::uintptr_t             base() const override { return reinterpret_cast<std::uintptr_t>(mImage.base()); }
            std::span<const std::byte> image() const override { return {mImage.base(), mImage.size()}; }
            std::span<const std::byte> programHeaders() const override { return std::as_bytes(mImage.segments()); }
            void*                      symbol(std::string_view symbol) const override {
                const auto* found = mImage.find(ElfImage::Name(symbol));
                return found == nullptr ? nullptr : mImage.base() + found->value;
            }
            Nearest nearest(std::uintptr_t address) const override {
                const auto* found = mImage.containing(address);
                return found == nullptr ? Nearest{} : Nearest{mImage.nameOf(*found), mImage.addressOf(*found)};
            }

            const ElfImage&       elf() const { return mImage; }
            std::vector<Library*> dependencies;
            bool                  constructed = false;

        private:
            ElfImage map(const LibraryFile& file) {
                std::array<std::byte, 4096> start{};
                file.read(start, 0);
                const auto  segments = ElfImage::readSegments(start);
                const auto  size     = pageEnd(ElfImage::sizeInMemory(segments));
                auto* const base     = reserveAddresses(size + StubSpace);
                mStubs.words         = {reinterpret_cast<std::uint32_t*>(base + size), StubSpace / 4};
                for (const auto& segment : segments) {
                    if (segment.type != Segment::Load) continue;
                    if (segment.alignment % PageSize != 0) throw std::runtime_error("不能按 16 KB 分页");
                    const auto first = pageStart(segment.address);
                    if ((segment.flags & Segment::Write) != 0) {
                        allocate({base + first, pageEnd(segment.address + segment.memorySize) - first});
                        file.read({base + segment.address, segment.fileSize}, segment.offset);
                    } else {
                        const auto last = pageEnd(segment.address + segment.fileSize);
                        file.map({base + first, last - first}, segment.offset + first - segment.address);
                    }
                }
                ElfImage image(base, segments);
                for (const auto& segment : segments) {
                    const bool executable = (segment.flags & Segment::Execute) != 0;
                    if (segment.type == Segment::Load && executable) prepareCode(file, image, segment);
                }
                return image;
            }

            // 代码所在的页从文件换成自己的内存，读进来、改好、变成可执行。同一段里前面的只读数据仍由文件提供。
            void prepareCode(const LibraryFile& file, const ElfImage& image, const Segment& segment) {
                const auto        code  = std::as_writable_bytes(image.code());
                const auto        first = pageStart(static_cast<std::size_t>(code.data() - image.base()));
                const std::size_t end   = segment.address + segment.fileSize;
                const std::span   pages(image.base() + first, pageEnd(end) - first);
                allocate(pages);
                allocate(std::as_writable_bytes(mStubs.words));

                constexpr std::size_t Part  = 8 << 20;
                const auto            parts = (end - first + Part - 1) / Part;
                const auto            part  = [&](std::size_t index) {
                    return pages.subspan(index * Part, std::min(Part, end - first - index * Part));
                };
                std::vector<std::vector<const std::uint32_t*>> found(parts);
                inParallel(parts, [&](std::size_t index) {
                    const auto content = part(index);
                    file.read(content, segment.offset + first - segment.address + index * Part);
                    auto* const begin = std::max(content.data(), code.data());
                    found[index]      = patchInstructions(
                        {reinterpret_cast<std::uint32_t*>(begin),
                              static_cast<std::size_t>(content.data() + content.size() - begin) / 4}
                    );
                });
                std::vector<const std::uint32_t*> writers;
                for (const auto& some : found) writers.insert(writers.end(), some.begin(), some.end());
                const auto report = moveX18(image, writers, mStubs, threadSlot());
                if (!report.unsupported.empty()) {
                    logWarn(
                        "Loader",
                        "{} 里有 {} 处用到 x18 的指令没能改写，可能随机崩溃，第一处在 +{:#x}",
                        mName,
                        report.unsupported.size(),
                        reinterpret_cast<const std::byte*>(report.unsupported.front()) - image.base()
                    );
                }
                inParallel(parts, [&](std::size_t index) { flushInstructions(part(index)); });
                makeExecutable(pages);
            }

            std::string mName;
            std::string mPath;
            CodeSpace   mStubs;
            ElfImage    mImage;
        };

        void construct(Library& library) {
            if (std::exchange(library.constructed, true)) return;
            for (auto* dependency : library.dependencies) construct(*dependency);
            for (const auto function : library.elf().initializers()) reinterpret_cast<void (*)()>(function)();
        }
    } // namespace

    Loader* gLoader = nullptr;

    struct Loader::Impl {
        std::filesystem::path                directory;
        Symbols                              interposed;
        std::recursive_mutex                 mutex; // 构造函数里可能又装载别的库
        std::vector<std::unique_ptr<Module>> owned;
        // 查询不加锁，崩溃之后也能用：只往后添，写好了再增加个数。
        std::array<Module*, 128> modules{};
        std::atomic<std::size_t> count{0};

        void add(std::unique_ptr<Module> module) {
            if (count == modules.size()) throw std::runtime_error("装载的库太多");
            modules[count] = module.get();
            owned.push_back(std::move(module));
            ++count;
        }
        std::span<Module* const> all() const { return {modules.data(), count.load()}; }
    };

    Loader::Loader(std::filesystem::path libraryDirectory) : mImpl(std::make_unique<Impl>()) {
        mImpl->directory = std::move(libraryDirectory);
        gLoader          = this;
    }

    Loader::~Loader() { gLoader = nullptr; }

    Loader& loader() { return *gLoader; }

    void Loader::provide(std::string name, Symbols symbols) {
        mImpl->add(std::make_unique<SystemLibrary>(std::move(name), std::move(symbols)));
    }

    void Loader::interpose(Symbols symbols) { mImpl->interposed.merge(symbols); }

    Module& Loader::load(std::string_view name) {
        const std::lock_guard lock(mImpl->mutex);
        if (auto* known = find(name)) return *known;

        const auto                            started = std::chrono::steady_clock::now();
        std::vector<std::unique_ptr<Library>> fresh; // 全部成功之后才登记
        const auto                            require = [&](std::string_view wanted) -> Library* {
            const std::string file(wanted.substr(wanted.rfind('/') + 1));
            if (auto* known = find(file)) return dynamic_cast<Library*>(known); // 系统库在这里得到空指针
            const auto opened = std::ranges::find(fresh, file, [](const auto& library) { return library->name(); });
            if (opened != fresh.end()) return opened->get();
            try {
                return fresh.emplace_back(std::make_unique<Library>(file, mImpl->directory / file)).get();
            } catch (const std::exception& error) {
                throw std::runtime_error(std::format("无法装载 {}：{}", file, error.what()));
            }
        };
        // 根库和它依赖的库，广度优先。已经装好的也算，它们提供符号，自己不再重定位。
        std::vector group{require(name)};
        for (std::size_t index = 0; index < group.size(); ++index) {
            auto& library = *group[index];
            library.dependencies.clear();
            for (const auto needed : library.elf().needed()) {
                auto* const dependency = require(needed);
                if (dependency == nullptr) continue;
                library.dependencies.push_back(dependency);
                if (std::ranges::find(group, dependency) == group.end()) group.push_back(dependency);
            }
        }

        Library*                 linking = nullptr;
        std::vector<std::string> missing;
        ElfImage::Scope          scope{
                     .interposed      = mImpl->interposed,
                     .libraries       = {},
                     .system          = {},
                     .missingFunction = [&](const char* function) {
                missing.emplace_back(function);
                return linking->replacementFor(function);
            },
        };
        for (const auto* library : group) scope.libraries.push_back(&library->elf());
        for (const auto* module : mImpl->all()) {
            if (const auto* system = dynamic_cast<const SystemLibrary*>(module))
                scope.system.push_back(&system->symbols());
        }
        for (const auto& library : fresh) {
            linking = library.get();
            try {
                library->link(scope);
            } catch (const std::exception& error) {
                throw std::runtime_error(std::format("无法装载 {}：{}", library->name(), error.what()));
            }
        }
        if (!missing.empty()) {
            std::string names;
            for (const auto& function : missing) names += (names.empty() ? "" : "、") + function;
            logWarn("Loader", "还没有实现的系统函数，引擎调用到时会退出：{}", names);
        }
        logInfo(
            "Loader",
            "装载 {}，连同依赖共 {} 个库，用时 {} 毫秒",
            group.front()->name(),
            fresh.size(),
            std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - started).count()
        );
        for (auto& library : fresh) mImpl->add(std::move(library));
        return *group.front();
    }

    void Loader::initialize() {
        const std::lock_guard lock(mImpl->mutex);
        for (std::size_t index = 0; index < mImpl->count; ++index) { // 构造函数里装载的库会排到后面
            if (auto* library = dynamic_cast<Library*>(mImpl->modules[index])) construct(*library);
        }
    }

    Module* Loader::find(std::string_view name) const {
        const auto all   = mImpl->all();
        const auto found = std::ranges::find(all, name.substr(name.rfind('/') + 1), [](const auto* module) {
            return std::string_view(module->name());
        });
        return found == all.end() ? nullptr : *found;
    }

    Module* Loader::containing(const void* address) const {
        for (auto* module : mImpl->all()) {
            const auto offset = reinterpret_cast<std::uintptr_t>(address) - module->base();
            if (module->base() != 0 && offset < pageEnd(module->image().size()) + StubSpace) return module;
        }
        return nullptr;
    }

    std::vector<Module*> Loader::modules() const {
        const auto all = mImpl->all();
        return {all.begin(), all.end()};
    }
} // namespace runtime
