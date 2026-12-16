#pragma once

#include <nlohmann/json.hpp>
#include <sol/sol.hpp>
#include <utility>

namespace lua_values {
nlohmann::json toValue(const sol::object &obj);
sol::object fromValue(sol::state_view lua, const nlohmann::json &value);
sol::table arrayTable(sol::state_view lua);
std::pair<sol::table, sol::protected_function>
bindHelpers(sol::table mcp, sol::table tools, sol::table handles);
} // namespace lua_values
