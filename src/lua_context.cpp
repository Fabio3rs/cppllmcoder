#include "lua_context.hpp"
#include "agent_types.hpp"
#include "lua_values.hpp"

LuaContext::LuaContext() {
    // Abrimos apenas o essencial para economizar tokens e ganhar segurança
    lua.open_libraries(sol::lib::base, sol::lib::string, sol::lib::table,
                       sol::lib::math);

    setup_sandbox();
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
    std::function<std::expected<sol::object, std::string>(
        const ToolMetadata &, const ITool &, sol::variadic_args,
        sol::this_state)>
        invoker) {
    auto tools_tbl = lua.create_named_table("tools");
    sandbox_env["mcp"] = sol::nil;

    auto toolInvoker = [&](const ToolMetadata &meta, const ITool &) {
        const bool is_mcp = meta.name.starts_with("mcp.");
        auto bound_fn = [tool = registry.findTool(meta.name), meta, invoker,
                         is_mcp](sol::variadic_args va, sol::this_state s) {
            sol::variadic_results values;
            std::expected<sol::object, std::string> result;
            try {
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
            } else if (is_mcp) {
                values.push_back(sol::make_object(s, sol::nil));
                values.push_back(sol::make_object(s, result.error()));
            } else {
                values.push_back(sol::make_object(
                    s, "error: tool invocation failed - " + result.error()));
            }
            return values;
        };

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
                const auto dot = is_mcp && start > 4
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
    if (registry.findTool("mcp.list")) {
        lua_values::bindHelpers(sandbox_env["mcp"]);
        tools_tbl["mcp"] = sandbox_env["mcp"];
    }
}

std::expected<std::string, std::string>
LuaContext::execute(std::string_view code) {
    auto result = lua.safe_script(code, sandbox_env, sol::script_pass_on_error);

    if (!result.valid()) {
        sol::error err = result;
        return std::unexpected(err.what());
    }

    // Se o script retornar algo (ex: return "OK"), capturamos
    if (result.return_count() > 0) {
        sol::object returned = result.get<sol::object>();
        // Preserve the conventional Lua failure pair at the agent boundary.
        if (returned.get_type() == sol::type::nil &&
            result.return_count() == 2) {
            auto detail = result.get<sol::object>(1);
            if (detail.get_type() == sol::type::string)
                return std::unexpected(detail.as<std::string>());
        }
        if (returned.get_type() == sol::type::string) {
            return returned.as<std::string>();
        }

        auto serialized = luaObjectToJson(returned);
        if (!serialized) {
            return std::unexpected(serialized.error());
        }
        return *serialized;
    }

    return "Execução concluída com sucesso.";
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
