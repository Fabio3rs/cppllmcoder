#include "lua_values.hpp"
#include <cmath>
#include <limits>
#include <stdexcept>
#include <unordered_set>

namespace lua_values {
namespace {
using Json = nlohmann::json;
constexpr int kMaxDepth = 32;
char null_token;

bool isInteger(const sol::object &obj) {
    auto *state = obj.lua_state();
    obj.push();
    const bool integer = lua_isinteger(state, -1);
    lua_pop(state, 1);
    return integer;
}

Json convert(const sol::object &obj, std::unordered_set<const void *> &path,
             int depth) {
    if (depth > kMaxDepth)
        throw std::invalid_argument("maximum Lua table depth exceeded");
    switch (obj.get_type()) {
    case sol::type::nil:
        return nullptr;
    case sol::type::lightuserdata:
        if (obj.as<void *>() == &null_token)
            return nullptr;
        break;
    case sol::type::number: {
        if (isInteger(obj))
            return obj.as<lua_Integer>();
        const auto number = obj.as<double>();
        if (!std::isfinite(number))
            throw std::invalid_argument("non-finite Lua number");
        return number;
    }
    case sol::type::boolean:
        return obj.as<bool>();
    case sol::type::string:
        return obj.as<std::string>();
    case sol::type::table: {
        const auto table = obj.as<sol::table>();
        if (!path.insert(table.pointer()).second)
            throw std::invalid_argument("cycle detected in Lua table");
        size_t count = 0;
        size_t max_index = 0;
        bool has_fields = false;
        for (const auto &[key, value] : table) {
            ++count;
            if (key.get_type() == sol::type::string) {
                has_fields = true;
                continue;
            }
            if (key.get_type() != sol::type::number || !isInteger(key) ||
                key.as<lua_Integer>() < 1)
                throw std::invalid_argument("invalid Lua table key");
            max_index =
                std::max(max_index, static_cast<size_t>(key.as<lua_Integer>()));
        }
        auto mt = table.get<sol::object>(sol::metatable_key);
        const bool array =
            max_index != 0 ||
            (mt.is<sol::table>() &&
             mt.as<sol::table>().raw_get_or("__mcp_array", false));
        if (array && (has_fields || max_index != count))
            throw std::invalid_argument("sparse or mixed Lua array");
        Json result = array ? Json::array() : Json::object();
        for (const auto &[key, value] : table) {
            auto item = convert(value, path, depth + 1);
            if (!array)
                result[key.as<std::string>()] = std::move(item);
            else
                result[static_cast<size_t>(key.as<lua_Integer>() - 1)] =
                    std::move(item);
        }
        path.erase(table.pointer());
        return result;
    }
    default:
        break;
    }
    throw std::invalid_argument("unsupported Lua value");
}

sol::object toLua(sol::state_view lua, const Json &value, int depth) {
    if (depth > kMaxDepth)
        throw std::invalid_argument("maximum MCP result depth exceeded");
    if (value.is_null())
        return sol::make_object(lua, sol::lightuserdata_value(&null_token));
    if (value.is_boolean())
        return sol::make_object(lua, value.get<bool>());
    if (value.is_string())
        return sol::make_object(lua, value.get_ref<const std::string &>());
    if (value.is_number_unsigned() &&
        value.get<uint64_t>() > std::numeric_limits<lua_Integer>::max())
        throw std::invalid_argument("MCP integer exceeds Lua range");
    if (value.is_number_integer())
        return sol::make_object(lua, value.get<lua_Integer>());
    if (value.is_number_float())
        return sol::make_object(lua, value.get<double>());
    auto table = value.is_array() ? arrayTable(lua) : lua.create_table();
    size_t index = 1;
    for (auto it = value.begin(); it != value.end(); ++it) {
        auto item = toLua(lua, *it, depth + 1);
        if (value.is_array())
            table.raw_set(index++, item);
        else
            table.raw_set(it.key(), item);
    }
    return table;
}
} // namespace

sol::table arrayTable(sol::state_view lua) {
    auto table = lua.create_table();
    auto mt = lua.create_table();
    mt["__mcp_array"] = true;
    table[sol::metatable_key] = mt;
    return table;
}

Json toValue(const sol::object &obj) {
    std::unordered_set<const void *> path;
    return convert(obj, path, 0);
}

sol::object fromValue(sol::state_view lua, const Json &value) {
    return toLua(lua, value, 0);
}

void bindHelpers(sol::table mcp) {
    mcp["null"] = sol::lightuserdata_value(&null_token);
    mcp.set_function("array", [](sol::this_state s) { return arrayTable(s); });
}
} // namespace lua_values
