#include "result_builder.hpp"

#include <algorithm>
#include <cstdint>
#include <iomanip>
#include <sstream>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

#include "TracyWorker.hpp"

namespace mcdev::tracy_bridge {
namespace {

constexpr std::size_t MaximumThreads = 64;
constexpr std::size_t MaximumCallDepth = 64;
constexpr std::string_view DebugEnvironmentSource = "DEBUG_ENV_SCRIPT";

struct ZoneResult {
    struct Sample {
        std::int64_t start;
        std::int64_t duration;
    };

    std::string name;
    std::string sourceFile;
    std::uint32_t sourceLine;
    std::string threadId;
    std::string threadName;
    std::uint64_t calls;
    std::int64_t total;
    std::int64_t self;
    std::int64_t mean;
    std::int64_t maximum;
    std::vector<Sample> slowest;
};

struct CallNode {
    std::uint32_t id;
    std::int16_t sourceLocation;
    std::string name;
    std::string label;
    std::string sourceFile;
    std::uint32_t sourceLine;
    std::uint64_t calls = 0;
    std::int64_t total = 0;
    std::int64_t self = 0;
    std::int64_t maximum = 0;
    std::vector<CallNode> children;
};

struct ThreadResult {
    std::string id;
    std::string name;
    std::uint64_t calls = 0;
    std::int64_t total = 0;
    std::vector<CallNode> roots;
};

struct CallTreeState {
    std::size_t nodes = 0;
    std::size_t maximumNodes;
    std::uint32_t nextId = 0;
    bool truncated = false;
};

struct ZoneAggregate {
    std::uint64_t calls = 0;
    std::int64_t total = 0;
    std::int64_t self = 0;
    std::int64_t maximum = 0;
    std::vector<ZoneResult::Sample> slowest;
};

void addSlowestSample(ZoneAggregate& aggregate, std::int64_t start, std::int64_t duration) {
    constexpr std::size_t MaximumSamples = 3;
    if (duration <= 0) return;
    aggregate.slowest.push_back({start, duration});
    std::sort(aggregate.slowest.begin(), aggregate.slowest.end(), [](const auto& left, const auto& right) {
        return left.duration > right.duration;
    });
    if (aggregate.slowest.size() > MaximumSamples) aggregate.slowest.resize(MaximumSamples);
}

bool isIgnoredSourceFile(std::string_view sourceFile) {
    if (sourceFile == DebugEnvironmentSource) return true;
    if (!sourceFile.starts_with(DebugEnvironmentSource) || sourceFile.size() <= DebugEnvironmentSource.size()) {
        return false;
    }
    const auto separator = sourceFile[DebugEnvironmentSource.size()];
    return separator == '.' || separator == '/' || separator == '\\';
}

// Length of the valid UTF-8 sequence starting at index, or 0 when the bytes there are not UTF-8.
std::size_t utf8SequenceLength(std::string_view value, std::size_t index) {
    const auto byteAt = [&](std::size_t offset) {
        return index + offset < value.size() ? static_cast<unsigned char>(value[index + offset]) : 0u;
    };
    const auto isContinuation = [&](std::size_t offset) { return (byteAt(offset) & 0xc0) == 0x80; };
    const auto lead           = byteAt(0);
    if (lead < 0x80) return 1;
    if (lead >= 0xc2 && lead <= 0xdf) return isContinuation(1) ? 2 : 0;
    if (lead >= 0xe0 && lead <= 0xef) {
        const bool overlong  = lead == 0xe0 && byteAt(1) < 0xa0;
        const bool surrogate = lead == 0xed && byteAt(1) > 0x9f;
        return isContinuation(1) && isContinuation(2) && !overlong && !surrogate ? 3 : 0;
    }
    if (lead >= 0xf0 && lead <= 0xf4) {
        const bool overlong = lead == 0xf0 && byteAt(1) < 0x90;
        const bool tooLarge = lead == 0xf4 && byteAt(1) > 0x8f;
        return isContinuation(1) && isContinuation(2) && isContinuation(3) && !overlong && !tooLarge ? 4 : 0;
    }
    return 0;
}

bool isReadable(std::string_view value) {
    for (std::size_t index = 0; index < value.size();) {
        const auto length = utf8SequenceLength(value, index);
        if (length == 0 || static_cast<unsigned char>(value[index]) < 0x20) return false;
        index += length;
    }
    return true;
}

// The engine passes garbage bytes as the name of some zones. The function name next to them is intact.
std::string zoneLabel(tracy::Worker& worker, const tracy::SourceLocation& source, const char* name) {
    if (name && isReadable(name)) return name;
    const char* function = worker.GetString(source.function);
    return function ? function : "";
}

void appendJsonString(std::ostringstream& output, std::string_view value) {
    static constexpr char hex[] = "0123456789abcdef";
    output << '"';
    for (std::size_t index = 0; index < value.size();) {
        const auto length = utf8SequenceLength(value, index);
        if (length != 1) {
            // One undecodable byte would make the consumer reject the whole capture.
            if (length == 0) output << "\\ufffd";
            else output << value.substr(index, length);
            index += std::max<std::size_t>(1, length);
            continue;
        }
        const auto character = static_cast<unsigned char>(value[index++]);
        switch (character) {
        case '"': output << "\\\""; break;
        case '\\': output << "\\\\"; break;
        case '\b': output << "\\b"; break;
        case '\f': output << "\\f"; break;
        case '\n': output << "\\n"; break;
        case '\r': output << "\\r"; break;
        case '\t': output << "\\t"; break;
        default:
            if (character < 0x20) {
                output << "\\u00" << hex[character >> 4] << hex[character & 0x0f];
            } else {
                output << static_cast<char>(character);
            }
        }
    }
    output << '"';
}

template<typename Callback>
void forEachZone(const tracy::Vector<tracy::short_ptr<tracy::ZoneEvent>>& zones, Callback&& callback) {
    if (zones.is_magic()) {
        const auto& direct = *reinterpret_cast<const tracy::Vector<tracy::ZoneEvent>*>(&zones);
        for (const auto& zone : direct) callback(zone);
    } else {
        for (const auto& zone : zones) callback(*zone);
    }
}

std::int64_t zoneSelfTime(tracy::Worker& worker, const tracy::ZoneEvent& zone, std::int64_t duration) {
    std::int64_t childrenTotal = 0;
    if (zone.HasChildren()) {
        const auto& children = worker.GetZoneChildren(zone.Child());
        forEachZone(children, [&](const tracy::ZoneEvent& child) {
            childrenTotal += std::max<std::int64_t>(0, worker.GetZoneEnd(child) - child.Start());
        });
    }
    return std::max<std::int64_t>(0, duration - childrenTotal);
}

CallNode* findOrAddCallNode(
    tracy::Worker& worker,
    const tracy::ZoneEvent& zone,
    std::vector<CallNode>& siblings,
    CallTreeState& state
) {
    const auto sourceLocation = zone.SrcLoc();
    const char* rawName = worker.GetZoneName(zone);
    const std::string_view name = rawName ? rawName : "";
    const auto found = std::find_if(siblings.begin(), siblings.end(), [&](const CallNode& node) {
        return node.sourceLocation == sourceLocation && node.name == name;
    });
    if (found != siblings.end()) return &*found;
    if (state.nodes >= state.maximumNodes) {
        state.truncated = true;
        return nullptr;
    }

    const auto& source = worker.GetSourceLocation(sourceLocation);
    const char* rawFile = worker.GetString(source.file);
    siblings.push_back(CallNode{
        state.nextId++,
        sourceLocation,
        std::string(name),
        zoneLabel(worker, source, rawName),
        rawFile ? rawFile : "",
        source.line
    });
    ++state.nodes;
    return &siblings.back();
}

std::int64_t collectCallTreeZone(
    tracy::Worker& worker,
    const tracy::ZoneEvent& zone,
    std::vector<CallNode>* siblings,
    ThreadResult& thread,
    CallTreeState& state,
    std::size_t depth
) {
    const auto duration = std::max<std::int64_t>(0, worker.GetZoneEnd(zone) - zone.Start());
    const auto& source = worker.GetSourceLocation(zone.SrcLoc());
    const char* rawSourceFile = worker.GetString(source.file);
    if (isIgnoredSourceFile(rawSourceFile ? rawSourceFile : "")) {
        if (siblings && zone.HasChildren()) {
            const auto& children = worker.GetZoneChildren(zone.Child());
            forEachZone(children, [&](const tracy::ZoneEvent& child) {
                collectCallTreeZone(worker, child, siblings, thread, state, depth);
            });
        }
        return duration;
    }

    ++thread.calls;
    if (!siblings || depth >= MaximumCallDepth) {
        state.truncated = true;
        return duration;
    }
    CallNode* node = findOrAddCallNode(worker, zone, *siblings, state);
    if (!node) return duration;

    std::int64_t childrenTotal = 0;
    if (zone.HasChildren()) {
        const auto& children = worker.GetZoneChildren(zone.Child());
        forEachZone(children, [&](const tracy::ZoneEvent& child) {
            childrenTotal += collectCallTreeZone(
                worker,
                child,
                &node->children,
                thread,
                state,
                depth + 1
            );
        });
    }

    if (node) {
        ++node->calls;
        node->total += duration;
        node->self += std::max<std::int64_t>(0, duration - childrenTotal);
        node->maximum = std::max(node->maximum, duration);
    }
    return duration;
}

void sortCallNodes(std::vector<CallNode>& nodes) {
    std::sort(nodes.begin(), nodes.end(), [](const CallNode& left, const CallNode& right) {
        return left.total > right.total;
    });
    for (auto& node : nodes) sortCallNodes(node.children);
}

std::vector<ThreadResult> buildCallTree(
    tracy::Worker& worker,
    std::uint32_t maximumZones,
    bool& truncated
) {
    std::vector<const tracy::ThreadData*> sourceThreads;
    for (const auto* thread : worker.GetThreadData()) {
        if (thread && !thread->timeline.empty()) sourceThreads.push_back(thread);
    }
    std::sort(sourceThreads.begin(), sourceThreads.end(), [](const auto* left, const auto* right) {
        return left->count > right->count;
    });
    if (sourceThreads.size() > MaximumThreads) {
        sourceThreads.resize(MaximumThreads);
        truncated = true;
    }

    const auto maximumCallNodes = std::max<std::size_t>({
        sourceThreads.size(),
        maximumZones,
        maximumZones * 8ull
    });
    std::size_t remainingNodes = maximumCallNodes;
    std::uint32_t nextNodeId = 0;
    std::vector<ThreadResult> threads;
    threads.reserve(sourceThreads.size());
    for (std::size_t threadIndex = 0; threadIndex < sourceThreads.size(); ++threadIndex) {
        const auto* sourceThread = sourceThreads[threadIndex];
        const auto remainingThreads = sourceThreads.size() - threadIndex;
        // Reserve a fair share for every active thread instead of letting one busy pool exhaust the tree.
        const auto threadNodeBudget = std::max<std::size_t>(1, remainingNodes / remainingThreads);
        CallTreeState state{0, threadNodeBudget, nextNodeId, false};
        const char* rawName = worker.GetThreadName(sourceThread->id);
        ThreadResult thread{std::to_string(sourceThread->id), rawName ? rawName : ""};
        forEachZone(sourceThread->timeline, [&](const tracy::ZoneEvent& zone) {
            collectCallTreeZone(worker, zone, &thread.roots, thread, state, 0);
        });
        nextNodeId = state.nextId;
        remainingNodes -= state.nodes;
        truncated = truncated || state.truncated;
        if (thread.roots.empty()) continue;
        sortCallNodes(thread.roots);
        for (const auto& root : thread.roots) thread.total += root.total;
        threads.push_back(std::move(thread));
    }
    std::sort(threads.begin(), threads.end(), [](const ThreadResult& left, const ThreadResult& right) {
        return left.total > right.total;
    });
    return threads;
}

void appendCallNode(std::ostringstream& output, const CallNode& node) {
    output << "{\"id\":" << node.id << ",\"name\":";
    appendJsonString(output, node.label);
    output << ",\"sourceFile\":";
    appendJsonString(output, node.sourceFile);
    output << ",\"sourceLine\":" << node.sourceLine
           << ",\"calls\":" << node.calls
           << ",\"totalNanoseconds\":" << std::max<std::int64_t>(0, node.total)
           << ",\"selfNanoseconds\":" << std::max<std::int64_t>(0, node.self)
           << ",\"meanNanoseconds\":" << (node.calls == 0 ? 0 : node.total / static_cast<std::int64_t>(node.calls))
           << ",\"maximumNanoseconds\":" << std::max<std::int64_t>(0, node.maximum)
           << ",\"children\":[";
    for (std::size_t index = 0; index < node.children.size(); ++index) {
        if (index != 0) output << ',';
        appendCallNode(output, node.children[index]);
    }
    output << "]}";
}

} // namespace

std::string buildResultJson(
    tracy::Worker& worker,
    double capturedSeconds,
    std::uint32_t maximumZones,
    bool captureTruncated,
    std::string_view stopReason
) {
    std::vector<ZoneResult> zones;
    const auto& sourceZones = worker.GetSourceLocationZones();
    zones.reserve(maximumZones);
    std::uint64_t totalZones = 0;
    const auto smallestFirst = [](const ZoneResult& left, const ZoneResult& right) {
        return left.total > right.total;
    };
    const auto addZone = [&](ZoneResult result) {
        if (result.total <= 0) return;
        ++totalZones;
        if (maximumZones == 0 || (zones.size() == maximumZones && result.total <= zones.front().total)) {
            return;
        }
        if (zones.size() == maximumZones) {
            std::pop_heap(zones.begin(), zones.end(), smallestFirst);
            zones.back() = std::move(result);
            std::push_heap(zones.begin(), zones.end(), smallestFirst);
        } else {
            zones.push_back(std::move(result));
            std::push_heap(zones.begin(), zones.end(), smallestFirst);
        }
    };

    for (const auto& entry : sourceZones) {
        const auto& data = entry.second;
        if (data.total == 0 || data.zones.empty()) continue;
        const auto& source = worker.GetSourceLocation(entry.first);
        const auto name = zoneLabel(worker, source, source.name.active ? worker.GetString(source.name) : nullptr);
        const char* file = worker.GetString(source.file);
        if (isIgnoredSourceFile(file ? file : "")) continue;

        const auto makeZone = [&](std::uint16_t compressedThread, const ZoneAggregate& aggregate) {
            const auto threadId = worker.DecompressThread(compressedThread);
            const char* threadName = worker.GetThreadName(threadId);
            addZone(ZoneResult{
                name,
                file ? file : "",
                source.line,
                std::to_string(threadId),
                threadName ? threadName : "",
                aggregate.calls,
                aggregate.total,
                aggregate.self,
                aggregate.calls == 0 ? 0 : aggregate.total / static_cast<std::int64_t>(aggregate.calls),
                aggregate.maximum,
                aggregate.slowest
            });
        };

        if (data.threadCnt.size() == 1) {
            ZoneAggregate aggregate{
                static_cast<std::uint64_t>(data.zones.size()),
                data.total,
                data.selfTotal,
                data.max
            };
            for (const auto& zoneThread : data.zones) {
                const auto* zone = zoneThread.Zone();
                if (!zone) continue;
                addSlowestSample(
                    aggregate,
                    zone->Start(),
                    std::max<std::int64_t>(0, worker.GetZoneEnd(*zone) - zone->Start())
                );
            }
            makeZone(data.threadCnt.begin()->first, aggregate);
            continue;
        }

        std::unordered_map<std::uint16_t, ZoneAggregate> threadAggregates;
        threadAggregates.reserve(data.threadCnt.size());
        for (const auto& zoneThread : data.zones) {
            const auto* zone = zoneThread.Zone();
            if (!zone) continue;
            const auto duration = std::max<std::int64_t>(0, worker.GetZoneEnd(*zone) - zone->Start());
            auto& aggregate = threadAggregates[zoneThread.Thread()];
            ++aggregate.calls;
            aggregate.total += duration;
            aggregate.self += zoneSelfTime(worker, *zone, duration);
            aggregate.maximum = std::max(aggregate.maximum, duration);
            addSlowestSample(aggregate, zone->Start(), duration);
        }
        for (const auto& [thread, aggregate] : threadAggregates) makeZone(thread, aggregate);
    }

    std::sort(zones.begin(), zones.end(), [](const ZoneResult& left, const ZoneResult& right) {
        return left.total > right.total;
    });

    bool callTreeTruncated = false;
    auto threads = buildCallTree(worker, maximumZones, callTreeTruncated);
    std::ostringstream output;
    output << std::setprecision(15)
           << "{\"capturedSeconds\":" << capturedSeconds
           << ",\"processId\":" << worker.GetPid()
           << ",\"totalZones\":" << totalZones
           << ",\"truncated\":" << (captureTruncated || totalZones > zones.size() ? "true" : "false")
           << ",\"callTreeTruncated\":" << (callTreeTruncated ? "true" : "false")
           << ",\"stopReason\":";
    appendJsonString(output, stopReason);
    output << ",\"zones\":[";
    for (std::size_t index = 0; index < zones.size(); ++index) {
        if (index != 0) output << ',';
        const auto& zone = zones[index];
        output << "{\"id\":" << index << ",\"name\":";
        appendJsonString(output, zone.name);
        output << ",\"sourceFile\":";
        appendJsonString(output, zone.sourceFile);
        output << ",\"sourceLine\":" << zone.sourceLine << ",\"threadId\":";
        appendJsonString(output, zone.threadId);
        output << ",\"threadName\":";
        appendJsonString(output, zone.threadName);
        output << ",\"calls\":" << zone.calls
               << ",\"totalNanoseconds\":" << std::max<std::int64_t>(0, zone.total)
               << ",\"selfNanoseconds\":" << std::max<std::int64_t>(0, zone.self)
               << ",\"meanNanoseconds\":" << std::max<std::int64_t>(0, zone.mean)
               << ",\"maximumNanoseconds\":" << std::max<std::int64_t>(0, zone.maximum)
               << ",\"slowestCalls\":[";
        for (std::size_t sampleIndex = 0; sampleIndex < zone.slowest.size(); ++sampleIndex) {
            if (sampleIndex != 0) output << ',';
            output << "{\"startNanoseconds\":" << zone.slowest[sampleIndex].start
                   << ",\"durationNanoseconds\":" << zone.slowest[sampleIndex].duration << '}';
        }
        output << "]}";
    }
    output << "],\"threads\":[";
    for (std::size_t threadIndex = 0; threadIndex < threads.size(); ++threadIndex) {
        if (threadIndex != 0) output << ',';
        const auto& thread = threads[threadIndex];
        output << "{\"id\":";
        appendJsonString(output, thread.id);
        output << ",\"name\":";
        appendJsonString(output, thread.name);
        output << ",\"calls\":" << thread.calls
               << ",\"totalNanoseconds\":" << std::max<std::int64_t>(0, thread.total)
               << ",\"roots\":[";
        for (std::size_t rootIndex = 0; rootIndex < thread.roots.size(); ++rootIndex) {
            if (rootIndex != 0) output << ',';
            appendCallNode(output, thread.roots[rootIndex]);
        }
        output << "]}";
    }
    output << "]}";
    return output.str();
}

} // namespace mcdev::tracy_bridge
