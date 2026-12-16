#pragma once

#include <nlohmann/json.hpp>
#include <sol/sol.hpp>

namespace lua_values {
nlohmann::json toValue(const sol::object &obj);
sol::object fromValue(sol::state_view lua, const nlohmann::json &value);
sol::table arrayTable(sol::state_view lua);
void bindHelpers(sol::table mcp);
} // namespace lua_values
