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

std::pair<sol::table, sol::protected_function>
bindHelpers(sol::table mcp, sol::table tools, sol::table handles) {
    mcp["null"] = sol::lightuserdata_value(&null_token);
    mcp.set_function("array", [](sol::this_state s) { return arrayTable(s); });

    // Raise only after the C++ invoker has returned. Both APIs share the
    // same consent, logging and serialization path, including nested calls.
    sol::state_view lua(mcp.lua_state());
    constexpr auto source = R"lua(
        -- Identity survives pcall and rethrow. A data object with identical
        -- fields is still data, even if its schema permits arbitrary keys.
        local errors = setmetatable({}, {__mode="k"})
        local failure = {__tostring = function(e)
            if e.message:sub(1,#e.tool+2) == e.tool..": " then return e.message end
            return e.tool..": "..e.message
        end}
        local function raise(e)
            errors[e] = true
            error(setmetatable(e, failure), 0)
        end
        local function propagate(...)
            for i=1,select("#",...) do
                local arg = select(i,...)
                if errors[arg] then error(arg, 0) end
            end
        end
        local function checkTable(t,seen,depth)
            if errors[t] then error(t,0) end
            -- Leave cycles and excessive nesting to the JSON converter.
            if depth >= 32 or (seen and seen[t]) then return end
            for _,v in next,t do
                if type(v) == "table" then
                    seen = seen or {}
                    seen[t] = true
                    checkTable(v,seen,depth+1)
                end
            end
        end
        local function unpackResult(r, scalar)
            local x = r.structuredContent
            if x ~= nil then
                if scalar and type(x) == "table" and next(x) == "value"
                   and next(x, "value") == nil then return x.value end
                return x
            end
            local blocks = r.content
            if blocks and #blocks == 1 and blocks[1].type == "text" then
                return blocks[1].text
            end
            return blocks
        end
        local function rawCall(call)
            return function(...)
                local r,e = call(...)
                if r == nil then return nil,e.message end
                return r
            end
        end
        local scalars = {}
        local function checkedCall(call, receiver, key, filesystem)
            local function invoke(...)
                propagate(...)
                local args = ...
                if type(args)=="table" then checkTable(args,nil,0) end
                local r,e = call(...)
                if r == nil then raise(e) end
                if filesystem then return r end
                return unpackResult(r, scalars[key])
            end
            return function(...)
                if (...) == receiver then return invoke(select(2,...)) end
                return invoke(...)
            end
        end
        local function legacyFs(call)
            return function(...)
                local r,e = call(...)
                if r == nil then return "error: tool invocation failed - "..e.message end
                return r
            end
        end
        local function positional(handles, proxy, alias, ...)
            local fields,seen = table.pack(...),{}
            if fields.n == 0 then return proxy end
            local prefix = "mcp."..alias
            for i=1,fields.n do
                local key = fields[i]
                if type(key) ~= "string" or key == "" or seen[key] then
                    raise{kind="arguments", tool=prefix, message="Expected distinct field names"}
                end
                seen[key] = true
            end
            local view = {}
            handles[view] = {alias,fields}
            return setmetatable(view, {__index=function(cache,name)
                local function invoke(...)
                    local call = proxy[name]
                    if (...) == cache then return invoke(select(2,...)) end
                    if fields.n > 1 and select("#",...) == 1 and type(...) == "table" then
                        return call(...)
                    end
                    -- A final Lua expression may expand to nil, err.
                    propagate(...)
                    if select("#",...) ~= fields.n then
                        raise{kind="arguments", tool=prefix.."."..name,
                              message="Expected "..fields.n.." arguments"}
                    end
                    local args = {}
                    for i=1,fields.n do args[fields[i]] = select(i,...) end
                    return call(args)
                end
                handles[invoke] = {alias,fields,name}
                cache[name] = invoke
                return invoke
            end})
        end
        -- Only catch errors created by this binding. A Lua programming
        -- error must not be silently mistaken for a recoverable MCP failure.
        local function finish(ok, ...)
            if ok then return ... end
            local err = ...
            if errors[err] then return nil, err end
            error(err, 0)
        end
        return function(mcp, tools, handles)
            setmetatable(handles, {__mode="k"})
            local compact,files = {},nil
            if tools.fs then
                files = {}
                for name,call in pairs(tools.fs) do
                    files[name] = checkedCall(call,files,nil,true)
                    tools.fs[name] = legacyFs(call)
                    tools["fs."..name] = tools.fs[name]
                end
                setmetatable(tools.fs,{__call=function() return files end})
            end
            -- Saved functions reference a dispatch table, never an old client.
            local active, views = {}, {}
            local function view(alias)
                if views[alias] then return views[alias] end
                local server, proxy = {}, {}
                local pair = {server,proxy}
                views[alias] = pair
                handles[server], handles[proxy] = {alias,"raw"}, {alias,"compact"}
                setmetatable(server, {__call=function(_, ...)
                    return positional(handles, proxy, alias, ...)
                end})
                setmetatable(proxy, {__index=function(_,name)
                    return function()
                        raise{kind="unknown_tool", tool="mcp."..alias.."."..tostring(name),
                              message="Unknown MCP tool"}
                    end
                end})
                return pair
            end
            local function wrappers(alias,name)
                local key = "mcp."..alias.."."..name
                local function dispatch(...)
                    local server = active[alias]
                    if server and server[name] then return server[name](...) end
                    return nil,{kind=server and "unknown_tool" or "unknown_server",
                                tool=key,message="MCP binding unavailable"}
                end
                local raw = rawCall(dispatch)
                local checked = checkedCall(dispatch,view(alias)[2],key,false)
                handles[raw], handles[checked] = {alias,"raw",name}, {alias,"compact",name}
                return raw,checked
            end
            handles.resolve = function(spec)
                local alias,mode,name = spec[1],spec[2],spec[3]
                local pair = view(alias)
                if type(mode)=="table" then
                    local p = positional(handles,pair[2],alias,table.unpack(mode))
                    return name and p[name] or p
                end
                local t = pair[mode=="raw" and 1 or 2]
                if not name then return t end
                if rawget(t,name) then return t[name] end
                local raw,checked = wrappers(alias,name)
                return mode=="raw" and raw or checked
            end
            local function sync(servers,scalarKeys)
                for alias,old in next,active do
                    local pair = view(alias)
                    for name in next,old do
                        if not servers[alias] or not servers[alias][name] then
                            rawset(pair[1],name,nil)
                            rawset(pair[2],name,nil)
                            rawset(tools,"mcp."..alias.."."..name,nil)
                        end
                    end
                    if not servers[alias] then
                        rawset(mcp,alias,nil)
                        rawset(compact,alias,nil)
                    end
                end
                for alias,server in next,servers do
                    local pair = view(alias)
                    rawset(mcp,alias,pair[1])
                    rawset(compact,alias,pair[2])
                    for name in next,server do
                        if not active[alias] or not active[alias][name] then
                            local raw,checked = wrappers(alias,name)
                            rawset(pair[1],name,raw)
                            rawset(pair[2],name,checked)
                            rawset(tools,"mcp."..alias.."."..name,raw)
                        end
                    end
                end
                active,scalars = servers,scalarKeys
            end
            setmetatable(compact, {__index=function(_,alias)
                raise{kind="unknown_server", tool="mcp."..tostring(alias),
                      message="Unknown MCP server"}
            end})
            setmetatable(mcp, {__call=function(_, fn)
                if fn == nil then return compact end
                return finish(pcall(fn, compact, files))
            end})
            return errors,sync
        end
    )lua";
    auto install =
        lua.script(source, "@mcp.lua").get<sol::protected_function>();
    auto result = install(mcp, tools, handles);
    if (!result.valid())
        throw sol::error(result);
    return {result.get<sol::table>(), result.get<sol::protected_function>(1)};
}
} // namespace lua_values
