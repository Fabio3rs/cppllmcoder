#pragma once
#include "agent_types.hpp"
#include "lua_stats.hpp"
#include <expected>
#include <functional>
#include <optional>
#include <sol/sol.hpp>
#include <string>
#include <string_view>

class LuaContext {
  public:
    explicit LuaContext(LuaMetering mode = LuaMetering::Normal);
    using Observer = std::function<void(const LuaStats &)>;
    const LuaStats &lastStats() const { return stats_; }
    ~LuaContext() = default;

    // Executa um bloco de código vindo do LLM
    std::expected<std::string, std::string>
    execute(std::string_view code, const std::function<bool()> &cancelled = {},
            const Observer &observe = {});

    // Update MCP dispatch without replacing the environment or its globals.
    void refreshMcp(const ToolRegistry &registry);

    // Configure once after binding tools, before running user code.
    std::expected<void, std::string>
    enableSnapshots(std::function<void(std::string_view)> save,
                    const std::optional<std::string> &previous);

    // Faz o binding dinâmico das ferramentas do registro para a tabela Lua.
    // invoker permite que o Agent intercepte consentimento/log antes de chamar
    // a ferramenta; se nulo, chama tool.invoke diretamente.
    void
    bindTools(const ToolRegistry &registry,
              std::function<ToolResult(const ToolMetadata &, const ITool &,
                                       sol::variadic_args, sol::this_state)>
                  invoker = {});

    // Serialização simples de argumentos Lua -> JSON (restrita, mas suficiente
    // para logging/consent e diagnósticos).
    static std::expected<std::string, std::string>
    luaObjectToJson(const sol::object &obj);

    // Serializa variadic_args como array JSON (limitado a tipos simples),
    // reaproveitando luaObjectToJson para cada elemento.
    static std::expected<std::string, std::string>
    luaVariadicToJson(sol::variadic_args va, sol::this_state s);

  private:
    LuaMetering mode_;
    LuaStats stats_;
    sol::state lua;
    sol::environment sandbox_env;
    sol::table mcp_errors; // Weak keys, shared with the compact Lua wrappers.

    std::function<void()> checkpoint;
    sol::table mcp_handles;
    sol::protected_function sync_mcp;
    std::function<sol::object(const ToolRegistry &, const ToolMetadata &)>
        bind_tool;

    // Injeção de dependências (Tools)
    void setup_sandbox();
};
