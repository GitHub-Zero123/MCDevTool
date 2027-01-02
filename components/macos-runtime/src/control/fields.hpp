#pragma once

#include <set>
#include <stdexcept>
#include <string>
#include <string_view>

#include "server.hpp"

namespace runtime {
    // 请求本身写错了，什么都还没有做。
    struct InvalidRequest : std::runtime_error {
        using std::runtime_error::runtime_error;
        int index = -1; // 出错的是第几个事件
    };

    // 严格地读一个 JSON 对象：类型、范围不对，或者多出不认识的字段，都抛 InvalidRequest。
    class Fields {
    public:
        Fields(const Json& object, std::string where);

        [[nodiscard]] bool has(std::string_view name) const { return mObject.contains(name); }
        double             number(std::string_view name, double low, double high);
        int                integer(std::string_view name, int low, int high);
        bool               boolean(std::string_view name);
        std::string        string(std::string_view name, std::size_t maxBytes = 64);
        const Json&        array(std::string_view name);
        const Json&        object(std::string_view name);
        // 字段都读完了。
        void end() const;

        [[noreturn]] void refuse(const std::string& reason) const;

    private:
        const Json*       find(std::string_view name);
        [[noreturn]] void expected(std::string_view name, const std::string& what) const;

        const Json&                        mObject;
        std::string                        mWhere;
        std::set<std::string, std::less<>> mSeen;
    };
} // namespace runtime
