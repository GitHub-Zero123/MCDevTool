// 用两个真正内置 Tracy（版本不同）的进程验证 native.cpu 的整条链路：各采各的，次数和耗时对得上，忙和退出都认得出来。
#include <cerrno>
#include <chrono>
#include <csignal>
#include <filesystem>
#include <iostream>
#include <set>
#include <string>
#include <thread>

#include <spawn.h>
#include <sys/wait.h>
#include <unistd.h>

#include <mcdk/performance/native_bridge_loader.hpp>
#include <mcdk/performance/profiler_service_factory.hpp>
#include <nlohmann/json.hpp>

extern char** environ;

namespace fs = std::filesystem;
using namespace mcdk::performance;
using namespace std::chrono_literals;

namespace {
    int failures = 0;

    void check(bool condition, const std::string& what) {
        if (!condition) {
            ++failures;
            std::cerr << "FAILED: " << what << '\n';
        }
    }

    class TracedProcess {
    public:
        TracedProcess(std::string program, std::string tag) {
            char* arguments[] = {program.data(), tag.data(), nullptr};
            if (posix_spawn(&mPid, arguments[0], nullptr, nullptr, arguments, environ) != 0) mPid = 0;
        }
        ~TracedProcess() { stop(); }
        TracedProcess(const TracedProcess&)            = delete;
        TracedProcess& operator=(const TracedProcess&) = delete;

        void stop() {
            if (mPid <= 0) return;
            ::kill(mPid, SIGKILL);
            while (::waitpid(mPid, nullptr, 0) < 0 && errno == EINTR) {}
            mPid = 0;
        }

        void signal(int number) const { ::kill(mPid, number); }

        [[nodiscard]] std::uint32_t pid() const { return static_cast<std::uint32_t>(mPid); }

    private:
        pid_t mPid = 0;
    };

    // 刚启动的进程过一会儿才开始监听。
    std::expected<NativeEndpoint, ProfilerError> waitForEndpoint(const NativeBridgeLoader& loader, std::uint32_t pid) {
        const auto deadline = std::chrono::steady_clock::now() + 10s;
        while (true) {
            auto endpoint = loader.discover(pid);
            if (endpoint || std::chrono::steady_clock::now() > deadline) return endpoint;
            std::this_thread::sleep_for(20ms);
        }
    }

    const nlohmann::json* findZone(const nlohmann::json& result, const std::string& name) {
        for (const auto& zone : result["zones"]) {
            if (zone["name"] == name) return &zone;
        }
        return nullptr;
    }

    void
    captureOne(NativeBridgeLoader& loader, const TracedProcess& process, const std::string& tag, const fs::path& root) {
        auto capture = loader.start(process.pid(), 1s, root / (tag + ".tracy"));
        check(capture.has_value(), tag + "：开始采集" + (capture ? "" : "：" + capture.error().message));
        if (!capture) return;

        bool       busy     = false;
        const auto deadline = std::chrono::steady_clock::now() + 20s;
        while (loader.status(*capture) != 4 && loader.status(*capture) != 5
               && std::chrono::steady_clock::now() < deadline) {
            const auto other = loader.discover(process.pid());
            busy             = busy || (!other && other.error().code == "TRACY_ENDPOINT_BUSY");
            std::this_thread::sleep_for(20ms);
        }
        check(busy, tag + "：采集期间报告端口已被占用");
        check(loader.status(*capture) == 4, tag + "：采集完成：" + loader.error(*capture));
        const auto text = loader.result(*capture);
        loader.release(*capture);
        const auto result = nlohmann::json::parse(text ? *text : std::string{}, nullptr, false);
        check(result.is_object(), tag + "：结果是合法的 JSON");
        if (!result.is_object()) return;

        check(result["processId"] == process.pid(), tag + "：数据来自指定的进程");
        std::set<std::string> names;
        for (const auto& zone : result["zones"]) names.insert(zone["name"].get<std::string>());
        check(
            names == std::set<std::string>{tag + ".branch", tag + ".leaf", "damagedName"},
            tag + "：只有自己的区段，坏名字换成函数名"
        );

        const auto* branch = findZone(result, tag + ".branch");
        const auto* leaf   = findZone(result, tag + ".leaf");
        if (branch == nullptr || leaf == nullptr) return;
        const auto calls        = branch->at("calls").get<double>();
        const auto milliseconds = [](const nlohmann::json& zone, const char* field) {
            return zone.at(field).get<double>() / 1e6;
        };
        // 首尾各可能有一次外层没有录全，里面的两次却录到了
        check(calls > 20 && std::abs(leaf->at("calls").get<double>() - calls * 2) <= 4, tag + "：调用次数是 1 比 2");
        check(leaf->at("sourceFile") == "/工程/" + tag + ".py" && leaf->at("sourceLine") == 20, tag + "：文件和行号");
        // 机器忙时只会更慢，所以只卡下限和相互关系
        check(milliseconds(*leaf, "meanNanoseconds") >= 0.5, tag + "：叶子函数的平均耗时");
        check(milliseconds(*branch, "meanNanoseconds") >= 1.3, tag + "：外层函数包含内层的耗时");
        const auto expected = milliseconds(*branch, "totalNanoseconds") - milliseconds(*leaf, "totalNanoseconds");
        const auto extra    = 4 * milliseconds(*leaf, "maximumNanoseconds"); // 首尾多录到的内层，最多四次
        check(
            std::abs(milliseconds(*branch, "selfNanoseconds") - expected) <= extra + 0.1,
            tag + "：自身耗时扣掉了内层"
        );
        check(fs::file_size(root / (tag + ".tracy")) > 0, tag + "：写出 .tracy 文件");
    }

    nlohmann::json finish(NativeBridgeLoader& loader, NativeCaptureHandle& capture) {
        const auto deadline = std::chrono::steady_clock::now() + 20s;
        while (loader.status(capture) != 4 && loader.status(capture) != 5
               && std::chrono::steady_clock::now() < deadline) {
            std::this_thread::sleep_for(20ms);
        }
        const auto text = loader.result(capture);
        loader.release(capture);
        return nlohmann::json::parse(text ? *text : std::string{}, nullptr, false);
    }

    // 上一次采集时开始的区段，这一次才结束：照样采满。
    void captureAcross(NativeBridgeLoader& loader, const TracedProcess& process, const fs::path& root) {
        auto before = loader.start(process.pid(), 1s, root / "before.tracy");
        if (before) {
            while (loader.status(*before) == 1) std::this_thread::sleep_for(10ms);
            std::this_thread::sleep_for(200ms);
            process.signal(SIGUSR1);
            (void)finish(loader, *before);
        }
        auto after = loader.start(process.pid(), 1s, root / "after.tracy");
        check(before && after, "连着采集两次");
        if (!after) return;
        while (loader.status(*after) == 1) std::this_thread::sleep_for(10ms);
        std::this_thread::sleep_for(200ms);
        process.signal(SIGUSR2);
        const auto result = finish(loader, *after);
        check(
            result.is_object() && result["stopReason"] == "" && result["capturedSeconds"].get<double>() > 0.9,
            "上一次采集时开始的区段结束了，这一次照样采满"
        );
    }

    // 经过完整的服务：状态如实、能提前停止、结果可查询。
    void captureThroughService(const TracedProcess& process, const fs::path& root) {
        auto service = createProfilerService({
            .executeCode          = {},
            .currentGameProcessId = [&process] { return process.pid(); },
            .storageRoot          = root / "profiles",
            .executableDirectory  = MCDEV_TEST_MCDK_DIR,
        });
        check(service.has_value(), "建立分析服务");
        if (!service) return;
        const auto started = (*service)->start(StartRequest{.kind = ProfilerKind::NativeCpu, .duration = 60s});
        check(started.has_value(), "经服务开始采集" + (started ? std::string{} : "：" + started.error().message));
        if (started) {
            std::this_thread::sleep_for(700ms);
            const auto running = (*service)->status(started->id);
            check(running && running->state == JobState::Running, "采集期间状态是 running");
            (void)(*service)->stop(started->id);
            const auto  deadline = std::chrono::steady_clock::now() + 10s;
            JobSnapshot last;
            while (last.state != JobState::Completed && last.state != JobState::Failed
                   && std::chrono::steady_clock::now() < deadline) {
                std::this_thread::sleep_for(20ms);
                if (const auto current = (*service)->status(started->id)) last = *current;
            }
            check(last.state == JobState::Completed, "提前停止后保留结果：" + last.statusMessage);
            const auto page =
                (*service)->query(QueryRequest{.jobId = started->id, .view = "hotspots", .filter = "leaf"});
            check(page && page->records.size() == 1, "按名字查得到函数");
        }
        (*service)->shutdown();
    }
} // namespace

int main() {
    const auto root = fs::temp_directory_path() / ("mcdk-capture-test-" + std::to_string(::getpid()));
    fs::create_directories(root);
    {
        NativeBridgeLoader loader(MCDEV_TEST_MCDK_DIR);
        check(loader.initialize().has_value(), "装载采集组件：" + loader.availabilityReason());

        TracedProcess first(MCDEV_TEST_TRACED_PROCESS_69, "alpha");
        TracedProcess second(MCDEV_TEST_TRACED_PROCESS_83, "beta");
        const auto    a = waitForEndpoint(loader, first.pid());
        const auto    b = waitForEndpoint(loader, second.pid());
        check(a && b && a->port != b->port, "两个进程各有自己的端口");
        if (a && b) {
            captureOne(loader, first, "alpha", root);
            captureOne(loader, second, "beta", root);
            captureOne(loader, first, "alpha", root); // 断开后能再次采集
            captureAcross(loader, first, root);
            captureAcross(loader, second, root);

            captureThroughService(second, root);

            check(loader.validateProcess(*a), "认得还在运行的进程");
            first.stop();
            const auto gone = loader.discover(a->pid);
            check(
                !loader.validateProcess(*a) && !gone && gone.error().code == "GAME_PROCESS_UNAVAILABLE",
                "进程退出后不再认它"
            );

            // 采集到一半游戏退出：不能卡住，采到的部分照样可用。
            auto capture = loader.start(second.pid(), 30s, root / "exited.tracy");
            check(capture.has_value(), "对第二个进程再次采集");
            if (capture) {
                std::this_thread::sleep_for(500ms);
                second.stop();
                const auto deadline = std::chrono::steady_clock::now() + 10s;
                while (loader.status(*capture) != 4 && std::chrono::steady_clock::now() < deadline)
                    std::this_thread::sleep_for(20ms);
                const auto text   = loader.result(*capture);
                const auto result = nlohmann::json::parse(text ? *text : std::string{}, nullptr, false);
                check(result.is_object() && findZone(result, "beta.leaf") != nullptr, "游戏中途退出时保留已采到的数据");
                check(result.is_object() && result["stopReason"] != "", "并说明是提前结束的");
                loader.release(*capture);
            }
        }
    }
    fs::remove_all(root);
    std::cout << (failures == 0 ? "all passed\n" : "some checks failed\n");
    return failures == 0 ? 0 : 1;
}
