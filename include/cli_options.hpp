#pragma once

#include "cli/option_parser_decls.hpp"
#include "cli/option_parser_impl.hpp"
#include "options.hpp"
#include <array>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>

namespace app {

#ifdef CPPLLMCODER_MCP
inline void addMcpServer(Options &cfg, std::string_view val, bool http) {
    const auto eq = val.find('=');
    const auto name = val.substr(0, eq);
    constexpr std::string_view letters =
        "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ_";
    if (eq == val.npos || name.empty() || !letters.contains(name.front()) ||
        name.find_first_not_of("abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTU"
                               "VWXYZ_0123456789") != name.npos ||
        name == "list" || name == "array" || name == "null")
        throw std::invalid_argument(
            "Nome de servidor MCP inválido ou reservado");

    const auto endpoint = val.substr(eq + 1);
    if (http) {
        const auto start = endpoint.starts_with("https://") ? 8u : 7u;
        if ((!endpoint.starts_with("http://") &&
             !endpoint.starts_with("https://")) ||
            endpoint.size() <= start ||
            endpoint.find_first_of("/?:", start) == start ||
            endpoint.find_first_of("@", start) <
                endpoint.find_first_of("/?", start) ||
            endpoint.find_first_of(" #\\\t\r\n") != endpoint.npos)
            throw std::invalid_argument(
                "Use --mcp-http nome=http://host:porta/mcp");
    } else if (!endpoint.starts_with('/')) {
        throw std::invalid_argument("Use --mcp-stdio nome=/caminho/absoluto");
    }
    if (!cfg.mcp_servers.emplace(name, endpoint).second)
        throw std::invalid_argument("Nome de servidor MCP duplicado");
}

inline constexpr cli::OptionSpec<Options> kMcpStdioOption{
    .long_name = "mcp-stdio",
    .short_name = '\0',
    .takes_value = true,
    .value_name = "<nome=/path>",
    .help = "Habilita um servidor MCP via stdio.",
    .long_help = "Repita nome=/caminho/absoluto para cada executável "
                 "confiável, sem argumentos.",
    .allowed_values = {},
    .apply = [](Options &cfg, std::string_view val) {
        addMcpServer(cfg, val, false);
    }};
#ifdef CPPLLMCODER_MCP_HTTP
inline constexpr cli::OptionSpec<Options> kMcpHttpOption{
    .long_name = "mcp-http",
    .short_name = '\0',
    .takes_value = true,
    .value_name = "<nome=URL>",
    .help = "Habilita um servidor MCP via Streamable HTTP.",
    .long_help = "Repita nome=http://host:porta/mcp para cada servidor.",
    .allowed_values = {},
    .apply = [](Options &cfg, std::string_view val) {
        addMcpServer(cfg, val, true);
    }};
#endif
#endif

inline constexpr cli::OptionSpec<Options> kWorkdirOption{
    .long_name = "workdir",
    .short_name = 'w',
    .takes_value = true,
    .value_name = "<dir>",
    .help = "Diretório de análise.",
    .long_help = "O diretório raiz onde o agente terá permissão para ler e "
                 "listar arquivos via FS tools.",
    .allowed_values = {},
    .apply =
        [](Options &cfg, std::string_view val) {
            cfg.workdir = std::string(val);
            cfg.workdir_explicit = true;
        },
    .required = false};

inline constexpr cli::OptionSpec<Options> kLuaMeteringOption{
    .long_name = "lua-metering",
    .short_name = '\0',
    .takes_value = true,
    .value_name = "<normal|profiling|precise>",
    .help = "Telemetria de instruções Lua (padrão normal).",
    .long_help = "Amostra a cada 4096, 128 ou 1 instrução, respectivamente.",
    .allowed_values = {},
    .apply = [](Options &cfg, std::string_view value) {
        if (value == "normal")
            cfg.lua_metering = LuaMetering::Normal;
        else if (value == "profiling")
            cfg.lua_metering = LuaMetering::Profiling;
        else if (value == "precise")
            cfg.lua_metering = LuaMetering::Precise;
        else
            throw std::invalid_argument("Invalid --lua-metering");
    }};

inline constexpr auto OPTION_SPECS = std::to_array<cli::OptionSpec<Options>>({
    kLuaMeteringOption,
#ifdef CPPLLMCODER_MCP
    kMcpStdioOption,
#ifdef CPPLLMCODER_MCP_HTTP
    kMcpHttpOption,
#endif
#endif
    {
        .long_name = "verbose",
        .short_name = 'v',
        .takes_value = false,
        .value_name = "",
        .help = "Habilita logs detalhados.",
        .long_help = "Exibe logs detalhados de execução da VM Lua, queries SQL e chamadas de API do LLM.",
        .allowed_values = {}, // Span vazio = qualquer valor
        .apply = [](Options &cfg, std::string_view) { cfg.verbose = true; },
        .required = false
    },
    {
        .long_name = "db",
        .short_name = 'd',
        .takes_value = true,
        .value_name = "<path>",
        .help = "Caminho do banco SQLite.",
        .long_help = "Define onde o 'cérebro' do agente (memória de longo prazo e vetores) será armazenado.",
        .allowed_values = {},
        .apply = [](Options &cfg, std::string_view val) { cfg.db_path = std::string(val); },
        .required = false
    },
    kWorkdirOption,
    {
        .long_name = "model",
        .short_name = 'm',
        .takes_value = true,
        .value_name = "<name>",
        .help = "Nome do modelo LLM.",
        .long_help = "Especifica qual modelo do Ollama deve ser utilizado para geração de código Lua.",
        .allowed_values = {},
        .apply = [](Options &cfg, std::string_view val) { cfg.model = std::string(val); },
        .required = false
    },
    {
        .long_name = "endpoint",
        .short_name = 'e',
        .takes_value = true,
        .value_name = "<url>",
        .help = "URL da API do Ollama.",
        .long_help = "Endpoint HTTP compatível com OpenAI (default: local Ollama em 11434).",
        .allowed_values = {},
        .apply = [](Options &cfg, std::string_view val) { cfg.endpoint = std::string(val); },
        .required = false
    },
    {
        .long_name = "max-steps",
        .short_name = 's',
        .takes_value = true,
        .value_name = "<n>",
        .help = "Limite de iterações.",
        .long_help = "Número máximo de ciclos de 'Pensamento-Ação-Observação' antes de interromper o agente.",
        .allowed_values = {},
        .apply = [](Options &cfg, std::string_view val) { cfg.max_iterations = std::stoi(std::string(val)); },
        .required = false
    },
    {
        .long_name = "yes",
        .short_name = 'y',
        .takes_value = false,
        .value_name = "",
        .help = "Auto-aprovar scripts Lua.",
        .long_help = "Executa blocos <code> gerados pelo LLM imediatamente sem pedir confirmação do usuário.",
        .allowed_values = {},
        .apply = [](Options &cfg, std::string_view) { cfg.auto_approve = true; },
        .required = false
    },
    {
        .long_name = "version",
        .short_name = 'V',
        .takes_value = false,
        .value_name = "",
        .help = "Mostra versão.",
        .long_help = "Exibe a versão atual do cppllmcoder e informações de build.",
        .allowed_values = {},
        .apply = [](Options &cfg, std::string_view) { cfg.version = true; },
        .required = false
    },
    {
        .long_name = "tool-mode",
        .short_name = '\0',
        .takes_value = true,
        .value_name = "<tagged|chat-function|chat-custom|responses>",
        .help = "Formato do prompt e do transporte Lua.",
        .long_help = "tagged usa <code>. chat-function e chat-custom usam Chat Completions. responses usa uma Custom Tool na Responses API.",
        .allowed_values = {},
        .apply = [](Options &cfg, std::string_view val) {
            if (val == "tagged") cfg.tool_mode = ToolMode::Tagged;
            else if (val == "chat-function") cfg.tool_mode = ToolMode::ChatFunction;
            else if (val == "chat-custom") cfg.tool_mode = ToolMode::ChatCustom;
            else if (val == "responses") cfg.tool_mode = ToolMode::Responses;
            else throw std::invalid_argument("Invalid --tool-mode");
        },
        .required = false
    },
    {
        .long_name = "supports_tool_role",
        .short_name = 't',
        .takes_value = true,
        .value_name = "<true|false>",
        .help = "Habilita o envio de role=tool para o modelo.",
        .long_help = "Habilita o envio de role=tool para o modelo. Somente no modo tagged. Use false para enviar observações como mensagens user.",
        .allowed_values = {},
        .apply = [](Options &cfg, std::string_view val) {
            cfg.supports_tool_role = (val == "true") || (val == "1");
        },
        .required = false
    },
    {
        .long_name = "list-sessions",
        .short_name = '\0',
        .takes_value = false,
        .value_name = "",
        .help = "Lista sessões salvas e sai.",
        .long_help = "Mostra sessões persistidas no banco junto com contagem de mensagens.",
        .allowed_values = {},
        .apply = [](Options &cfg, std::string_view) { cfg.list_sessions = true; },
        .required = false
    },
    {
        .long_name = "restore-session",
        .short_name = '\0',
        .takes_value = true,
        .value_name = "<id>",
        .help = "Restaura uma sessão existente.",
        .long_help = "Carrega histórico e parâmetros de uma sessão persistida para continuar a conversa.",
        .allowed_values = {},
        .apply = [](Options &cfg, std::string_view val) {
            cfg.restore_session_id = std::string(val);
            cfg.session_id_override = cfg.restore_session_id;
            cfg.restore_history = true;
        },
        .required = false
    }
});

inline cli::OptionParser<Options> create_parser() {
    return cli::OptionParser<Options>(OPTION_SPECS)
        .with_description(
            "CPP-LLM-CODER: Agente terminal para análise técnica e reversa.")
        .with_examples("  cppllmcoder -w ./binaries -m qwen2.5-coder:7b\n"
                       "  cppllmcoder --db ./brain.db --yes\n");
}

} // namespace app
