#include "agents/agent_action.hpp"
#include "cli_options.hpp"
#include "exe_path_utils.hpp"
#include "fs_tools.hpp"
#include "lua_context.hpp"
#include "mcp_tools.hpp"
#include "tool_registry.hpp"
#include <chrono>
#include <iostream>
#include <iterator>

int main(int argc, char **argv) try {
    constexpr std::array options{
        app::kWorkdirOption, app::kMcpStdioOption, app::kLuaMeteringOption,
#ifdef CPPLLMCODER_MCP_HTTP
        app::kMcpHttpOption,
#endif
        cli::OptionSpec<app::Options>{
            .long_name = "stats",
            .short_name = '\0',
            .takes_value = false,
            .value_name = "",
            .help =
                "Report Lua bytes, remote calls and elapsed time on stderr.",
            .long_help = "Excludes server startup and discovery.",
            .allowed_values = {},
            .apply = [](app::Options &cfg, std::string_view) {
                cfg.verbose = true;
            }}};

    cli::OptionParser<app::Options> parser(options);
    parser.with_examples(
        "  mcp_lua < examples/calculator.lua\n"
        "  mcp_lua --workdir examples < examples/files.lua\n"
        "  mcp_lua --mcp-stdio calc=/path/to/mcp_calculator < input.lua\n");
    auto parsed = parser.parse(argc, argv);
    if (!parsed.config) {
        if (parsed.status == cli::ParseStatus::Error)
            throw std::invalid_argument(parsed.error_message);
        if (parsed.status != cli::ParseStatus::ShowCompletion)
            std::cout << parser.generate_help(argv[0]);
        return 0;
    }

    const std::string input{std::istreambuf_iterator<char>(std::cin), {}};
    std::string_view code = Strutils::trim(input);
    AgentAction action;
    if (code.starts_with("<code>")) {
        action = AgentAction::parse(code);
        if (!action.has_code || code.substr(code.find("</code>")) != "</code>")
            throw std::invalid_argument(
                "Expected one non-empty <code>...</code> block");
        code = action.lua_code;
    }
    if (code.empty())
        throw std::invalid_argument("Expected Lua on stdin");

    auto &servers = parsed.config->mcp_servers;
    if (servers.empty())
        servers.emplace("calc", exe_path_utils::get_executable_dir() /
                                    "mcp_calculator");

    DefaultToolRegistry registry;
    if (parsed.config->workdir_explicit) {
        if (parsed.config->workdir.empty() ||
            !std::filesystem::is_directory(parsed.config->workdir))
            throw std::invalid_argument(
                "Expected an existing --workdir directory");
        registerFilesystemTools(registry, parsed.config->workdir);
    }
    registerMcpTools(registry, servers);
    LuaContext lua(parsed.config->lua_metering);
    std::size_t calls = 0, fs_calls = 0;
    lua.bindTools(registry, [&calls, &fs_calls](const ToolMetadata &meta,
                                                const ITool &tool,
                                                sol::variadic_args args,
                                                sol::this_state state) {
        if (meta.name.starts_with("fs."))
            ++fs_calls;
        else if (meta.name != "mcp.list")
            ++calls;
        return tool.invoke(args, state);
    });
    const auto start = std::chrono::steady_clock::now();
    const auto result = lua.execute(code);
    if (parsed.config->verbose) {
        const std::chrono::duration<double, std::milli> elapsed =
            std::chrono::steady_clock::now() - start;
        const auto &s = lua.lastStats();
        std::cerr << "lua_bytes=" << code.size() << " calls=" << calls
                  << " fs_calls=" << fs_calls
                  << " elapsed_ms=" << elapsed.count()
                  << " instructions=" << s.instructions
                  << " interval=" << s.interval
                  << " memory_bytes=" << s.memory
                  << " peak_memory_bytes=" << s.peak_memory
                  << " tool_us=" << s.tool_us << '\n';
    }
    if (!result)
        throw std::runtime_error(result.error());
    std::cout << *result << '\n';
    return 0;
} catch (const std::exception &ex) {
    std::cerr << ex.what() << '\n';
    return 1;
}
