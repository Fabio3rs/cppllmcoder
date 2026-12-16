#include "lua_context.hpp"
#include <cstdio>
#include <format>

namespace {
// The codec runs outside the agent environment. Only the host passes in
// upvalue access and the binary loader. Neither is a sandbox global.
constexpr auto kCodec = R"lua(
return function(env, debug, loadBinary, handles, errors)
    local pack, unpack, dump = string.pack, string.unpack, string.dump
    local concat, sort, integer = table.concat, table.sort, math.type
    local header = "CPP-LUA-1"..dump(function() end,true):sub(1,31)
    local baseline, symbols, names = {}, {}, {}
    -- Host objects are rebound by name in the new VM, never copied.
    local function index(path, value)
        local kind = type(value)
        if kind ~= "table" and kind ~= "function" and kind ~= "userdata" then return end
        if names[value] then return end
        names[value], symbols[path] = path, value
        if kind ~= "table" then return end
        local keys = {}
        for k in next,value do
            if type(k)=="string" then keys[#keys+1]=k end
        end
        sort(keys)
        for _,k in ipairs(keys) do index(path..pack("s4",k),rawget(value,k)) end
    end
    index("env",env)
    index("base",_G)
    if env.mcp then
        index("compact",env.mcp())
        if env.fs then index("files",env.fs()) end
    end
    for key,v in next,env do baseline[key]=v end
    local function encode()
        local parts,seen,cells = {header},{},{}
        local size,objects,slots = #header,0,0
        local function emit(bytes)
            size = size + #bytes
            assert(size <= 16*1024*1024, "snapshot exceeds 16 MiB")
            parts[#parts+1] = bytes
        end
        local function write(v,depth)
            assert(depth <= 128, "snapshot graph too deep")
            local kind = type(v)
            if v == nil then emit("N")
            elseif kind == "boolean" then emit(v and "T" or "F")
            elseif kind == "number" then
                if integer(v)=="integer" then emit(pack("c1j","I",v))
                else emit(pack("c1n","D",v)) end
            elseif kind == "string" then emit(pack("c1s4","S",v))
            elseif names[v] and not handles[v] then emit(pack("c1s4","B",names[v]))
            elseif seen[v] then emit(pack("c1I4","R",seen[v]))
            else
                objects = objects + 1
                seen[v] = objects
                local handle = handles[v]
                if handle then
                    emit("H")
                    write(handle,depth+1)
                elseif kind == "table" then
                    emit(errors and errors[v] and "E" or "O")
                    for k,x in next,v do
                        write(k,depth+1)
                        write(x,depth+1)
                    end
                    emit("N")
                    write(debug.getmetatable(v),depth+1)
                elseif kind == "function" then
                    emit(pack("c1s4","L",dump(v)))
                    local i=1
                    while true do
                        local key,x = debug.getupvalue(v,i)
                        if not key then break end
                        local id = debug.upvalueid(v,i)
                        if cells[id] then emit(pack("I4",cells[id]))
                        else
                            slots = slots+1
                            cells[id] = slots
                            emit(pack("I4",slots))
                            write(x,depth+1)
                        end
                        i=i+1
                    end
                else error("cannot checkpoint "..kind) end
            end
        end
        local roots = {}
        for k,v in next,env do
            if not rawequal(v,baseline[k]) then roots[k]=v end
        end
        write(roots,0)
        return concat(parts)
    end
    local function restore(blob)
        assert(blob:sub(1,#header)==header,"incompatible Lua snapshot")
        local pos,objects,cells = #header+1,{},{}
        local function take(fmt)
            local v
            v,pos=unpack(fmt,blob,pos)
            return v
        end
        local function read(depth)
            assert(depth <= 128, "snapshot graph too deep")
            local tag=take("c1")
            if tag=="N" then return nil end
            if tag=="T" then return true end
            if tag=="F" then return false end
            if tag=="I" then return take("j") end
            if tag=="D" then return take("n") end
            if tag=="S" then return take("s4") end
            if tag=="B" then return (assert(symbols[take("s4")],"missing runtime binding")) end
            if tag=="R" then return (assert(objects[take("I4")],"bad snapshot reference")) end
            local id=#objects+1
            if tag=="H" then
                objects[id]=true
                local spec=read(depth+1)
                objects[id]=handles.resolve(spec)
            elseif tag=="O" or tag=="E" then
                local t={}
                objects[id]=t
                while true do
                    local k=read(depth+1)
                    if k==nil then break end
                    t[k]=read(depth+1)
                end
                debug.setmetatable(t,read(depth+1))
                if tag=="E" then errors[t]=true end
            elseif tag=="L" then
                local f=loadBinary(take("s4"))
                objects[id]=f
                local i=1
                while debug.getupvalue(f,i) do
                    local slot=take("I4")
                    local cell=cells[slot]
                    if cell then debug.upvaluejoin(f,i,cell[1],cell[2])
                    else
                        cells[slot]={f,i}
                        local value=read(depth+1)
                        debug.setupvalue(f,i,value)
                    end
                    i=i+1
                end
            else error("unknown snapshot tag") end
            return objects[id]
        end
        -- Decode the whole graph before publishing any user globals.
        local roots=read(0)
        assert(type(roots)=="table" and pos==#blob+1,"invalid snapshot")
        for k,v in next,roots do rawset(env,k,v) end
    end
    return encode,restore
end
)lua";

int loadBinary(lua_State *state) {
    size_t size = 0;
    const char *data = luaL_checklstring(state, 1, &size);
    if (luaL_loadbufferx(state, data, size, "@snapshot", "b") != LUA_OK)
        return lua_error(state);
    return 1;
}

// Detect accidental corruption before giving any bytes to the Lua loader.
// As with executable code, the local database must be trusted.
std::string checksum(std::string_view bytes) {
    uint32_t a = 1, b = 0;
    for (char byte : bytes) {
        a = (a + static_cast<unsigned char>(byte)) % 65521U;
        b = (b + a) % 65521U;
    }
    return std::format("{:08x}", (b << 16) | a);
}
} // namespace

std::expected<void, std::string>
LuaContext::enableSnapshots(std::function<void(std::string_view)> save,
                            const std::optional<std::string> &previous) {
    sol::stack_guard guard(lua);
    luaopen_debug(lua.lua_state());
    sol::table debug(lua.lua_state(), -1);
    lua_pop(lua.lua_state(), 1);
    auto factory =
        lua.script(kCodec, "@snapshot.lua").get<sol::protected_function>();
    auto codec =
        factory(sandbox_env, debug, &loadBinary, mcp_handles, mcp_errors);
    if (!codec.valid())
        return std::unexpected(sol::error(codec).what());
    auto encode = codec.get<sol::protected_function>();
    checkpoint = [encode, save = std::move(save)] {
        try {
            auto result = encode();
            if (!result.valid())
                throw sol::error(result);
            auto bytes = result.get<std::string_view>();
            save(checksum(bytes) + std::string(bytes));
        } catch (const std::exception &ex) {
            std::fprintf(stderr, "[agent] Lua snapshot not saved: %s\n",
                         ex.what());
        }
    };
    if (previous) {
        std::string_view bytes(*previous);
        if (bytes.size() < 8 || checksum(bytes.substr(8)) != bytes.substr(0, 8))
            return std::unexpected("invalid Lua snapshot checksum");
        auto restore = codec.get<sol::protected_function>(1);
        auto restored = restore(bytes.substr(8));
        if (!restored.valid())
            return std::unexpected(sol::error(restored).what());
    }
    return {};
}
