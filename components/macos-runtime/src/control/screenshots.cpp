#include "screenshots.hpp"

#include <algorithm>
#include <fstream>
#include <memory>
#include <system_error>

#include "fields.hpp"

namespace runtime {
    namespace {
        constexpr auto CaptureLimit = std::chrono::seconds(5);
        constexpr auto KeepTime     = std::chrono::seconds(30);

        // 编号会变成文件名。
        bool isRequestId(const std::string& id) {
            return id.size() == 32 && id.find_first_not_of("0123456789abcdef") == std::string::npos;
        }
    } // namespace

    Json Screenshots::request(const Json& params) {
        try {
            Fields     fields(params, "params");
            const auto op = fields.string("op");
            const auto id = fields.string("request_id");
            fields.end();
            if (!isRequestId(id)) fields.refuse("must have 32 hexadecimal digits in request_id");
            if (op == "capture") return capture(id);
            if (op != "poll" && op != "release") fields.refuse("must have the op capture, poll or release");
            auto answer = describe(id);
            if (op == "release") forget(id);
            return answer;
        } catch (const InvalidRequest& error) {
            return failure("invalid_request", error.what());
        }
    }

    Json Screenshots::capture(const std::string& id) {
        if (mShots.contains(id)) return describe(id);
        if (!mCurrent.empty()) return failure("busy", "Another screenshot is being taken");
        mCurrent       = id;
        mShots[id]     = {};
        mWanted        = true;
        const auto now = Loop::Clock::now();
        mLoop.postAt(now + CaptureLimit, [this, id] {
            if (mCurrent != id) return;
            mWanted          = false;
            mShots[id].state = "failed";
            mShots[id].code  = "capture_timeout";
            mCurrent.clear();
        });
        mLoop.postAt(now + KeepTime, [this, id] { forget(id); });
        return describe(id);
    }

    void Screenshots::frame() {
        if (!mWanted.exchange(false)) return;
        const auto frame = std::make_shared<Frame>(readFrame());
        const auto time  = Loop::Clock::now().time_since_epoch() / std::chrono::nanoseconds(1);
        mLoop.post([this, frame, time] { store(*frame, time); });
    }

    void Screenshots::store(const Frame& frame, std::int64_t time) {
        if (mCurrent.empty()) return; // 等得太久，已经不要了
        auto&         shot = mShots[mCurrent];
        std::ofstream output(file(mCurrent), std::ios::binary);
        output.write(reinterpret_cast<const char*>(frame.pixels.data()), std::ssize(frame.pixels));
        shot = output.flush() ? Shot{"completed", {}, frame.width, frame.height, time} : Shot{"failed", "write_failed"};
        mCurrent.clear();
    }

    void Screenshots::forget(const std::string& id) {
        if (mCurrent == id) {
            mWanted = false;
            mCurrent.clear();
        }
        std::error_code ignored;
        std::filesystem::remove(file(id), ignored);
        mShots.erase(id);
    }

    Json Screenshots::describe(const std::string& id) const {
        const auto found = mShots.find(id);
        if (found == mShots.end()) return failure("unknown_request", "There is no screenshot with this request_id");
        const auto& shot = found->second;
        Json        answer{{"protocol", 1}, {"request_id", id}, {"state", shot.state}};
        if (!shot.code.empty()) {
            answer["code"] = shot.code;
        } else if (shot.time != 0) {
            answer.update({{"width", shot.width}, {"height", shot.height}, {"source_time_ns", shot.time}});
        }
        return answer;
    }

    std::filesystem::path Screenshots::file(const std::string& id) const {
        return mDirectory / ("screenshot-" + id + ".rgba");
    }
} // namespace runtime
