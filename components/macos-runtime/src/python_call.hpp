#pragma once

#include <string>

#include <nlohmann/json.hpp>

namespace runtime {
    // 让引擎求一个 Python 表达式的值，交给 Game::callPython。
    inline nlohmann::json pythonExpression(std::string expression) {
        return {
            {"module_name", "__builtin__"},
            {"func_name", "eval"},
            {"args", nlohmann::json::array({std::move(expression)})},
            {"use_instance", false},
        };
    }
} // namespace runtime
