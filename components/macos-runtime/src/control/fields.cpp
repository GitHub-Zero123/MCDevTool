#include "fields.hpp"

#include <format>

namespace runtime {
    Fields::Fields(const Json& object, std::string where) : mObject(object), mWhere(std::move(where)) {
        if (!object.is_object()) throw InvalidRequest(mWhere + " must be an object");
    }

    double Fields::number(std::string_view name, double low, double high) {
        const auto* const value = find(name);
        if (value == nullptr || !value->is_number() || !(value->get<double>() >= low && value->get<double>() <= high)) {
            expected(name, std::format("a number from {} to {}", low, high));
        }
        return value->get<double>();
    }

    int Fields::integer(std::string_view name, int low, int high) {
        const auto* const value = find(name);
        if (value == nullptr || !value->is_number_integer() || value->get<double>() < low
            || value->get<double>() > high) {
            expected(name, std::format("an integer from {} to {}", low, high));
        }
        return value->get<int>();
    }

    bool Fields::boolean(std::string_view name) {
        const auto* const value = find(name);
        if (value == nullptr || !value->is_boolean()) expected(name, "true or false");
        return value->get<bool>();
    }

    std::string Fields::string(std::string_view name, std::size_t maxBytes) {
        const auto* const value = find(name);
        if (value == nullptr || !value->is_string() || value->get_ref<const std::string&>().empty()
            || value->get_ref<const std::string&>().size() > maxBytes) {
            expected(name, std::format("a string of 1 to {} bytes", maxBytes));
        }
        return value->get<std::string>();
    }

    const Json& Fields::array(std::string_view name) {
        const auto* const value = find(name);
        if (value == nullptr || !value->is_array()) expected(name, "an array");
        return *value;
    }

    const Json& Fields::object(std::string_view name) {
        const auto* const value = find(name);
        if (value == nullptr || !value->is_object()) expected(name, "an object");
        return *value;
    }

    void Fields::end() const {
        for (const auto& [name, value] : mObject.items()) {
            if (!mSeen.contains(name)) refuse("has an unknown field \"" + name + "\"");
        }
    }

    void Fields::refuse(const std::string& reason) const { throw InvalidRequest(mWhere + " " + reason); }

    const Json* Fields::find(std::string_view name) {
        mSeen.emplace(name);
        const auto found = mObject.find(name);
        return found == mObject.end() ? nullptr : &*found;
    }

    void Fields::expected(std::string_view name, const std::string& what) const {
        throw InvalidRequest(std::format("{}.{} must be {}", mWhere, name, what));
    }
} // namespace runtime
