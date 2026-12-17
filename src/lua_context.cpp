#include "lua_context.hpp"
#include "agent_types.hpp"
#include "fs_tools.hpp"
#include "lua_values.hpp"

#include <algorithm>
#include <chrono>

namespace {
using Clock = std::chrono::steady_clock;
using namespace std::chrono_literals;

struct ExecutionHook;
thread_local ExecutionHook *current = nullptr;

std::int64_t micros(Clock::duration duration) {
    return std::chrono::duration_cast<std::chrono::microseconds>(duration)
        .count();
}

// Wrap the existing allocator only during the user chunk. Lua supplies a
// type tag instead of an old size when allocating a fresh object.
struct ExecutionHook {
    lua_State *state;
    LuaStats &stats;
    const std::function<bool()> &cancelled;
    const LuaContext::Observer &observer;
    ExecutionHook *previous = current;
    lua_Hook hook = lua_gethook(state);
    int mask = lua_gethookmask(state);
    int count = lua_gethookcount(state);
    void *allocator_data = nullptr;
    lua_Alloc allocator = lua_getallocf(state, &allocator_data);
    Clock::time_point start = Clock::now();
    Clock::time_point next_update = start;
    int until_update = 4096;
    bool stopping = false;
    bool observing = true;

    static void *allocate(void *data, void *ptr, size_t old_size, size_t size) {
        auto &self = *static_cast<ExecutionHook *>(data);
        const auto old = ptr ? static_cast<std::int64_t>(old_size) : 0;
        auto *result = self.allocator(self.allocator_data, ptr, old_size, size);
        if (result || size == 0) {
            auto &s = self.stats;
            const auto delta = static_cast<std::int64_t>(size) - old;
            s.memory += delta;
            if (delta < 0)
                s.released_bytes -= delta;
            s.peak_memory = std::max(s.peak_memory, s.memory);
        }
        return result;
    }

    void publish(bool force) noexcept {
        const auto now = Clock::now();
        stats.elapsed_us = micros(now - start);
        if (observer && observing && (force || now >= next_update)) {
            next_update = now + 100ms;
            try {
                observer(stats);
            } catch (...) {
                // An observer failure must not unwind through the Lua hook.
                observing = false;
            }
        }
    }

    static void tick(lua_State *vm, lua_Debug *) {
        auto &self = *current;
        auto &s = self.stats;
        s.instructions += self.stopping ? 1 : s.interval;
        self.until_update -= s.interval;
        if (self.until_update <= 0 || self.stopping) {
            self.until_update = 4096;
            if (self.stopping || (self.cancelled && self.cancelled())) {
                self.stopping = true;
                // Sticky across pcall/xpcall, including their error handlers.
                lua_sethook(vm, tick, LUA_MASKCOUNT, 1);
                lua_pushliteral(vm, "turn cancelled");
                lua_error(vm);
            }
            if (self.observer)
                self.publish(false);
        }
    }

    ExecutionHook(lua_State *vm, LuaStats &output,
                  const std::function<bool()> &check,
                  const LuaContext::Observer &observe)
        : state(vm), stats(output), cancelled(check), observer(observe) {
        current = this;
        stats.running = true;
        stats.memory_before = stats.memory = stats.peak_memory =
            static_cast<std::int64_t>(lua_gc(vm, LUA_GCCOUNT)) * 1024 +
            lua_gc(vm, LUA_GCCOUNTB);
        lua_setallocf(vm, allocate, this);
        lua_sethook(vm, tick, LUA_MASKCOUNT, stats.interval);
        publish(true);
    }

    ~ExecutionHook() {
        lua_sethook(state, hook, mask, count);
        lua_setallocf(state, allocator, allocator_data);
        current = previous;
        stats.running = false;
        publish(true);
    }
};

struct ToolTimer {
    ExecutionHook *meter = current;
    Clock::time_point start = Clock::now();

    ToolTimer() {
        if (meter) {
            ++meter->stats.tool_calls;
            meter->publish(true);
        }
    }
    ~ToolTimer() {
        if (meter)
            meter->stats.tool_us += micros(Clock::now() - start);
    }
};
} // namespace

LuaContext::LuaContext(LuaMetering mode) : mode_(mode) {
    // Abrimos apenas o essencial para economizar tokens e ganhar segurança
    lua.open_libraries(sol::lib::base, sol::lib::string, sol::lib::table,
                       sol::lib::math);

    // Sol's default traceback only preserves string exceptions. Keep the
    // message of an uncaught Lua error object (including an MCP failure).
    sol::protected_function::set_default_handler(sol::make_object(
        lua, +[](lua_State *state) {
            const char *message = luaL_tolstring(state, 1, nullptr);
            luaL_traceback(state, state, message, 1);
            return 1;
        }));
    setup_sandbox();
    sandbox_env["_G"] = sandbox_env;
    auto vm = lua.create_table();
    vm.set_function("instructions",
                    [] { return current ? current->stats.instructions : 0; });
    vm.set_function("stats", [](sol::this_state state) {
        if (!current)
            return sol::state_view(state).create_table();
        auto s = current->stats;
        s.elapsed_us = micros(Clock::now() - current->start);
        return sol::state_view(state).create_table_with(
            "instructions", s.instructions, "interval", s.interval, "memory",
            s.memory, "memory_before", s.memory_before, "peak_memory",
            s.peak_memory, "released_bytes", s.released_bytes, "elapsed_us",
            s.elapsed_us, "tool_calls", s.tool_calls, "tool_us", s.tool_us,
            "ips", s.instructionsPerSecond());
    });
    sandbox_env["vm"] = vm;
    mcp_handles = lua.create_table();
}

void LuaContext::setup_sandbox() {
    // Removemos acesso ao SO e IO nativo do Lua
    lua["os"] = sol::nil;
    lua["io"] = sol::nil;
    lua["load"] = sol::nil;
    lua["package"] = sol::nil;
    lua["loadfile"] = sol::nil;
    lua["dofile"] = sol::nil;
    lua["collectgarbage"] = sol::nil;
    lua["require"] = sol::nil;

    // Isola o ambiente global visível aos scripts
    sandbox_env = sol::environment(lua, sol::create, lua.globals());
}

void LuaContext::bindTools(
    const ToolRegistry &registry,
    std::function<ToolResult(const ToolMetadata &, const ITool &,
                             sol::variadic_args, sol::this_state)>
        invoker) {
    auto tools_tbl = lua.create_named_table("tools");
    sandbox_env["mcp"] = sol::nil;
    sandbox_env["fs"] = sol::nil;
    const bool has_mcp = registry.findTool("mcp.list") != nullptr;
    mcp_errors = sol::nil;
    sync_mcp = sol::nil;
    bind_tool = [this, invoker, has_mcp](const ToolRegistry &source,
                                         const ToolMetadata &meta) {
        const bool is_mcp = meta.name.starts_with("mcp.");
        const bool checked_fs = has_mcp && meta.name.starts_with("fs.");
        auto bound_fn = [tool = source.findTool(meta.name), meta, invoker,
                         is_mcp,
                         checked_fs](sol::variadic_args va, sol::this_state s) {
            sol::variadic_results values;
            ToolResult result;
            try {
                ToolTimer timer;
                result =
                    invoker ? invoker(meta, *tool, va, s) : tool->invoke(va, s);
            } catch (const std::exception &ex) {
                result =
                    std::unexpected(std::string("exception: ") + ex.what());
            } catch (...) {
                result = std::unexpected("unknown exception");
            }
            if (result) {
                values.push_back(*result);
            } else if (is_mcp || checked_fs) {
                values.push_back(sol::make_object(s, sol::nil));
                auto &failure = result.error();
                if (meta.name == "mcp.list") {
                    values.push_back(sol::make_object(s, failure.message));
                } else {
                    auto detail = failure.details.valid()
                                      ? failure.details
                                      : sol::state_view(s).create_table();
                    detail["tool"] = meta.name;
                    detail["kind"] = checked_fs && failure.kind == "invocation"
                                         ? "filesystem"
                                         : failure.kind;
                    detail["message"] = failure.message;
                    values.push_back(detail);
                }
            } else {
                values.push_back(
                    sol::make_object(s, "error: tool invocation failed - " +
                                            result.error().message));
            }
            return values;
        };

        return sol::make_object(lua, sol::as_function(std::move(bound_fn)));
    };

    auto toolInvoker = [&](const ToolMetadata &meta, const ITool &) {
        if (has_mcp && meta.name.starts_with("mcp.") && meta.name != "mcp.list")
            return;
        auto bound_fn = bind_tool(registry, meta);
        // Always expose the flat name (e.g., "fs.read") for backwards
        // compatibility with existing Lua snippets.
        tools_tbl[meta.name] = bound_fn;

        // Also expose top-level functions (no dot) directly in the sandbox
        // environment so scripts can call done_task() without prefix.
        if (meta.name.find('.') == std::string::npos) {
            sandbox_env[meta.name] = bound_fn;
        }

        // Additionally, create nested tables when the tool name contains
        // dots so scripts can call tools.fs.read() OR fs.read().
        if (meta.name.find('.') == std::string::npos)
            return;

        auto build_nested = [&](sol::table root) {
            sol::table current = root;
            size_t start = 0;
            while (true) {
                // MCP tool names are opaque, including any embedded dots.
                const auto dot = meta.name.starts_with("mcp.") && start > 4
                                     ? std::string::npos
                                     : meta.name.find('.', start);
                const auto part = meta.name.substr(start, dot - start);

                if (dot == std::string::npos) {
                    // Final segment: bind the function.
                    current[part] = bound_fn;
                    break;
                }

                // Intermediate segment: ensure a table exists and descend.
                if (!current[part].valid() ||
                    current[part].get_type() != sol::type::table) {
                    sol::state_view st(current.lua_state());
                    current[part] = st.create_table();
                }
                current = current[part];
                start = dot + 1;
            }
        };

        build_nested(tools_tbl);   // tools.fs.read()
        build_nested(sandbox_env); // fs.read()
    };
    registry.forEach(toolInvoker);
    if (registry.findTool("fs.ls"))
        prepareFilesystemLua(lua);
    if (has_mcp) {
        std::tie(mcp_errors, sync_mcp) =
            lua_values::bindHelpers(sandbox_env["mcp"], tools_tbl, mcp_handles);
        refreshMcp(registry);
        tools_tbl["mcp"] = sandbox_env["mcp"];
        if (tools_tbl["fs"].valid())
            sandbox_env["fs"] = tools_tbl["fs"];
    }
}

void LuaContext::refreshMcp(const ToolRegistry &registry) {
    if (!sync_mcp.valid())
        throw std::logic_error("MCP bindings unavailable");
    auto servers = lua.create_table();
    auto scalars = lua.create_table();
    for (const auto &meta : registry.listMetadata()) {
        if (!meta.name.starts_with("mcp.") || meta.name == "mcp.list")
            continue;
        const auto dot = meta.name.find('.', 4);
        const auto alias = meta.name.substr(4, dot - 4);
        if (!servers[alias].valid())
            servers[alias] = lua.create_table();
        servers[alias][meta.name.substr(dot + 1)] = bind_tool(registry, meta);
        if (meta.unwrap_scalar)
            scalars[meta.name] = true;
    }
    auto result = sync_mcp(servers, scalars);
    if (!result.valid())
        throw sol::error(result);
}

std::expected<std::string, std::string>
LuaContext::execute(std::string_view code,
                    const std::function<bool()> &cancelled,
                    const Observer &observe) {
    stats_ = {};
    stats_.interval = static_cast<int>(mode_);
    if (cancelled && cancelled())
        return std::unexpected("turn cancelled");
    auto result = [&] {
        ExecutionHook hook(lua, stats_, cancelled, observe);
        return lua.safe_script(code, sandbox_env, sol::script_pass_on_error);
    }();

    if (checkpoint)
        checkpoint();
    if (cancelled && cancelled())
        return std::unexpected("turn cancelled");
    if (!result.valid()) {
        sol::error err = result;
        return std::unexpected(err.what());
    }

    const int count = result.return_count();
    if (count == 0)
        return "Execução concluída com sucesso.";

    const auto first = result.get<sol::object>();
    if (count == 1) {
        if (first.get_type() == sol::type::string)
            return first.as<std::string>();
        return luaObjectToJson(first);
    }

    // Only the explicit nil,error pair signals failure. A pcall status
    // (including false) is a normal return value alongside its payload.
    if (count == 2 && first.get_type() == sol::type::nil) {
        const auto detail = result.get<sol::object>(1);
        if (detail.get_type() == sol::type::string)
            return std::unexpected(detail.as<std::string>());
        if (detail.get_type() == sol::type::table && mcp_errors.valid() &&
            mcp_errors.raw_get_or(detail, false)) {
            auto json = luaObjectToJson(detail);
            return std::unexpected(json ? *json : json.error());
        }
    }

    // Sol's variadic view has an inclusive upper bound. Use the actual
    // return count so trailing nils survive without building a Lua table.
    const int start = result.stack_index();
    auto *state = result.lua_state();
    return luaVariadicToJson({state, start, start + count - 1}, state);
}

std::expected<std::string, std::string>
LuaContext::luaObjectToJson(const sol::object &obj) {
    try {
        return lua_values::toValue(obj).dump();
    } catch (const std::exception &ex) {
        return std::unexpected(ex.what());
    }
}

std::expected<std::string, std::string>
LuaContext::luaVariadicToJson(sol::variadic_args va, sol::this_state s) {
    sol::state_view lua(s);
    sol::stack_guard guard(lua); // keep stack balanced while we inspect args
    try {
        std::string json = "[";
        bool first = true;
        for (auto v : va) {
            sol::object obj(v.lua_state(), v.stack_index());
            auto item = luaObjectToJson(obj);
            if (!item) {
                return std::unexpected(item.error());
            }
            if (!first) {
                json += ",";
            }
            first = false;
            json += *item;
        }
        json += "]";
        return json;
    } catch (const std::exception &ex) {
        return std::unexpected(std::string{"variadic_to_json exception: "} +
                               ex.what());
    }
}
