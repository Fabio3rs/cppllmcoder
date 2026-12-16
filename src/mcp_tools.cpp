#ifdef CPPLLMCODER_MCP
#include "mcp_tools.hpp"
#include "agent.hpp"
#include "cli_options.hpp"
#include "lua_values.hpp"
#include "tool_registry.hpp"
#include <algorithm>
#include <fcntl.h>
#include <mcp/stdio.hpp>
#ifdef CPPLLMCODER_MCP_HTTP
#include <mcp/http.hpp>
#endif
#include <spawn.h>
#include <sys/wait.h>
#include <system_error>
#include <thread>
#include <unistd.h>

namespace {
using namespace std::chrono_literals;

void check(int error) {
    if (error)
        throw std::system_error(error, std::generic_category(), "MCP stdio");
}

struct Pipe {
    int ends[2];
    Pipe() {
        if (pipe2(ends, O_CLOEXEC) < 0)
            check(errno);
    }
    Pipe(const Pipe &) = delete;
    ~Pipe() {
        for (int fd : ends)
            if (fd >= 0)
                close(fd);
    }
    void prepare(int parent_end) {
        if (fcntl(ends[parent_end], F_SETFL, O_NONBLOCK) < 0)
            check(errno);
    }
};

struct Actions {
    posix_spawn_file_actions_t actions;
    Actions() { check(posix_spawn_file_actions_init(&actions)); }
    ~Actions() { posix_spawn_file_actions_destroy(&actions); }
};

class Process {
    pid_t pid = -1;
    bool exited() const {
        int status;
        pid_t result;
        do {
            result = waitpid(pid, &status, WNOHANG);
        } while (result < 0 && errno == EINTR);
        return result != 0;
    }

  public:
    Pipe requests, replies;
    explicit Process(std::string path) {
        requests.prepare(1);
        replies.prepare(0);
        Actions setup;
        check(posix_spawn_file_actions_adddup2(&setup.actions, requests.ends[0],
                                               STDIN_FILENO));
        check(posix_spawn_file_actions_adddup2(&setup.actions, replies.ends[1],
                                               STDOUT_FILENO));
        check(posix_spawn_file_actions_addclosefrom_np(&setup.actions, 3));
        char *args[] = {path.data(), nullptr};
        check(posix_spawn(&pid, path.c_str(), &setup.actions, nullptr, args,
                          environ));
        close(std::exchange(requests.ends[0], -1));
        close(std::exchange(replies.ends[1], -1));
    }
    ~Process() {
        close(std::exchange(requests.ends[1], -1));
        for (int i = 0; i < 50; ++i) {
            if (exited())
                return;
            if (i == 25)
                kill(pid, SIGTERM);
            std::this_thread::sleep_for(10ms);
        }
        kill(pid, SIGKILL);
        while (waitpid(pid, nullptr, 0) < 0 && errno == EINTR) {
        }
    }
};

struct Server {
    std::optional<Process> process;
#ifdef CPPLLMCODER_MCP_HTTP
    std::unique_ptr<httplib::Client> http;
#endif
    mcp::Client client;

    mcp::ClientTransport connect(const std::string &endpoint) {
#ifdef CPPLLMCODER_MCP_HTTP
        if (endpoint.starts_with("http://") ||
            endpoint.starts_with("https://")) {
            const auto path =
                endpoint.find_first_of("/?", endpoint.find("://") + 3);
            mcp::HttpClientOptions options;
            if (path != endpoint.npos)
                options.path = (endpoint[path] == '?' ? "/mcp" : "") +
                               endpoint.substr(path);
            http = std::make_unique<httplib::Client>(endpoint.substr(0, path));
            if (!http->is_valid())
                throw std::invalid_argument("Invalid MCP HTTP endpoint");
            http->set_connection_timeout(5s);
            http->set_read_timeout(30s);
            http->set_write_timeout(30s);
            http->set_keep_alive(true);
            http->set_tcp_nodelay(true);
            return mcp::HttpClientTransport(*http, options).transport();
        }
#endif
        process.emplace(endpoint);
        auto transport = mcp::stdio_client_transport(process->replies.ends[0],
                                                     process->requests.ends[1]);
        // initialize() lacks CallOptions. Bound its blocking reads too, so a
        // silent executable cannot permanently occupy the cockpit worker.
        auto read = std::make_shared<decltype(transport.receive_controlled)>(
            std::move(transport.receive_controlled));
        transport.receive_controlled = [read](const auto &control) {
            return (*read)(control);
        };
        transport.receive = [read, deadline =
                                       std::chrono::steady_clock::now() + 10s] {
            mcp::ClientTransport::CallControl control;
            control.deadline = deadline;
            return (*read)(control);
        };
        return transport;
    }

    explicit Server(const std::string &endpoint) : client(connect(endpoint)) {
        // Negotiate the same protocol on both transports so scalar results
        // have the same structuredContent shape in Lua.
        (void)client.initialize("cppllmcoder", "0.1");
    }
#ifdef CPPLLMCODER_MCP_HTTP
    ~Server() {
        if (http) {
            try {
                (void)client.close();
            } catch (const std::exception &) {
                // Session cleanup is best effort when the peer has gone away.
            }
        }
    }
#endif
};

std::string errorKind(mcp::CallError::Kind kind) {
    using enum mcp::CallError::Kind;
    switch (kind) {
    case transport:
        return "transport";
    case protocol:
        return "protocol";
    case rpc:
        return "rpc";
    case tool:
        return "tool";
    case invalid_result:
        return "invalid_result";
    case binding:
        return "binding";
    case legacy_endpoint:
        return "legacy_endpoint";
    case cancelled:
        return "cancelled";
    case timeout:
        return "timeout";
    case authentication:
        return "authentication";
    case authorization:
        return "authorization";
    case response_too_large:
        return "response_too_large";
    case unavailable:
        return "unavailable";
    }
    return "mcp";
}

const mcp::Json &field(const mcp::Json &obj, const char *name) {
    static const mcp::Json missing;
    auto it = obj.find(name);
    return it == obj.end() ? missing : *it;
}

std::string schemaType(const mcp::Json &schema) {
    const auto &type = field(schema, "type");
    for (const auto *name :
         {"number", "integer", "string", "boolean", "null", "array", "object"})
        if (type == name)
            return name;
    return "any";
}

ToolMetadata metadata(const std::string &alias, const mcp::RemoteTool &tool) {
    ToolMetadata meta{.name = "mcp." + alias + "." + tool.name,
                      .description = "MCP",
                      .is_sensitive = true};
    const auto &input = field(tool.descriptor, "inputSchema");
    const auto &required = field(input, "required");
    const auto &props = field(input, "properties");
    if (props.is_object()) {
        for (auto &[key, schema] : props.items()) {
            const bool mandatory = required.is_array() &&
                                   std::find(required.begin(), required.end(),
                                             key) != required.end();
            meta.arguments.push_back({key, "", schemaType(schema), mandatory});
        }
    }
    const auto &output = field(tool.descriptor, "outputSchema");
    const auto &fields = field(output, "properties");
    meta.returns = schemaType(output);
    if (fields.size() == 1 && fields.contains("value")) {
        const auto type = schemaType(fields.at("value"));
        if (type != "object" && type != "array" && type != "any") {
            meta.unwrap_scalar = true;
            meta.returns = type;
        }
    }
    return meta;
}

class RemoteTool final : public ITool {
    std::weak_ptr<Server> connection_;
    std::string name;
    ToolMetadata meta;

  public:
    RemoteTool(std::shared_ptr<Server> connection, const std::string &alias,
               const mcp::RemoteTool &tool)
        : connection_(connection), name(tool.name),
          meta(metadata(alias, tool)) {}
    ToolMetadata describe() const override { return meta; }
    ToolResult invoke(sol::variadic_args args,
                      sol::this_state state) const override {
        auto server = connection_.lock();
        if (!server)
            return std::unexpected(
                ToolFailure("MCP server closed", "unavailable"));
        mcp::Json input;
        try {
            if (args.size() > 1 || (args.size() && !args[0].is<sol::table>()))
                throw std::invalid_argument(
                    "expected one named argument table or no arguments");
            input = args.size() ? lua_values::toValue(args[0].as<sol::object>())
                                : mcp::Json::object();
            if (!input.is_object())
                throw std::invalid_argument(
                    "MCP arguments must have string keys");
        } catch (const std::exception &ex) {
            return std::unexpected(ToolFailure(ex.what(), "arguments"));
        }
        try {
            mcp::CallOptions options;
            options.timeout = 30s;
            auto result =
                server->client.call_dynamic(name, std::move(input), options);
            return lua_values::fromValue(state, result);
        } catch (const mcp::CallError &ex) {
            ToolFailure failure(meta.name + ": " + ex.what(),
                                errorKind(ex.kind()));
            auto details = sol::state_view(state).create_table();
            if (auto code = ex.code())
                details["code"] = *code;
            if (auto path = ex.error_path())
                details["path"] = *path;
            if (!ex.data().is_null()) {
                try {
                    if (auto domain = ex.tool_error_details()) {
                        details["code"] = domain->code;
                        details["data"] =
                            lua_values::fromValue(state, domain->details);
                    } else {
                        details["data"] =
                            lua_values::fromValue(state, ex.data());
                    }
                } catch (const std::invalid_argument &) {
                    // A diagnostic outside Lua's numeric/depth limits must
                    // never obscure the original error.
                    details["data_omitted"] = true;
                }
            }
            failure.details = std::move(details);
            return std::unexpected(std::move(failure));
        } catch (const std::invalid_argument &ex) {
            return std::unexpected(
                ToolFailure(meta.name + ": " + ex.what(), "invalid_result"));
        } catch (const std::exception &ex) {
            return std::unexpected(meta.name + ": " + ex.what());
        }
    }
};

class Catalog final : public ITool {
  public:
    // The catalog owns each connection, including servers with zero tools.
    // Lua closures may survive until GC and must not delay shutdown.
    std::map<std::string, std::shared_ptr<Server>> connections;
    mcp::Json servers = mcp::Json::object();
    ToolMetadata describe() const override {
        return {.name = "mcp.list",
                .description =
                    "Schemas by server/tool. local m=mcp() for native values. "
                    "mcp.server('x','y') maps positional arguments. "
                    "mcp(function(m,fs) ... end) returns nil,e on the first "
                    "compact MCP or filesystem error (fs if available). "
                    "Use pcall(m.server.tool,{...}) for ok,value or false,e "
                    "(e.kind, e.tool, e.message, optional code/path/data). "
                    "Raw mcp.server.tool{...} returns MCP result or nil,error.",
                .always_show_in_prompt = true};
    }
    ToolResult invoke(sol::variadic_args args,
                      sol::this_state state) const override {
        if (args.size())
            return std::unexpected("mcp.list expects no arguments");
        return lua_values::fromValue(state, servers);
    }
};
void discover(ToolRegistry &registry, Catalog &catalog,
              const std::string &alias, const std::string &endpoint) {
    try {
        auto server = std::make_shared<Server>(endpoint);
        catalog.connections.insert_or_assign(alias, server);
        auto &tools = catalog.servers[alias] = mcp::Json::object();
        std::optional<std::string> cursor;
        int pages = 0;
        mcp::CallOptions discovery;
        discovery.deadline = std::chrono::steady_clock::now() + 30s;
        do {
            if (++pages > 64)
                throw std::runtime_error("too many tools/list pages");
            auto page = server->client.list_tools(cursor, discovery);
            for (const auto &tool : page.tools) {
                if (tools.contains(tool.name))
                    throw std::runtime_error("duplicate tool " + tool.name);
                tools[tool.name] = tool.descriptor;
                registry.registerTool(
                    std::make_shared<RemoteTool>(server, alias, tool));
            }
            cursor = page.next_cursor;
        } while (cursor);
    } catch (const std::exception &ex) {
        throw std::runtime_error("MCP " + alias + ": " + ex.what());
    }
}

} // namespace

void registerMcpTools(ToolRegistry &registry,
                      const std::map<std::string, std::string> &servers) {
    auto catalog = std::make_shared<Catalog>();
    for (const auto &[alias, endpoint] : servers) {
        discover(registry, *catalog, alias, endpoint);
    }
    registry.registerTool(std::move(catalog));
}

std::string manageMcp(Agent &agent, std::string_view command) {
    const auto space = command.find(' ');
    const auto action = command.substr(0, space);
    const auto arg =
        space == command.npos ? std::string_view{} : command.substr(space + 1);
    const bool configure = action == "add" || action == "update";
    if (arg.empty() || arg.find_first_of("\r\n\0", 0, 3) != arg.npos ||
        (!configure && action != "restart" && action != "delete"))
        throw std::invalid_argument(
            "Use /mcp add|update name=endpoint or /mcp restart|delete name");

    auto endpoints = agent.get_options().mcp_servers;
    std::string alias(arg);
    if (configure) {
        app::Options parsed;
        const auto endpoint = arg.substr(arg.find('=') + 1);
        const bool http =
            endpoint.starts_with("http://") || endpoint.starts_with("https://");
#ifndef CPPLLMCODER_MCP_HTTP
        if (http)
            throw std::invalid_argument("Rebuild with ENABLE_MCP_HTTP=ON");
#endif
        app::addMcpServer(parsed, arg, http);
        alias = parsed.mcp_servers.begin()->first;
        if (action == "add" && endpoints.contains(alias))
            throw std::invalid_argument("MCP already exists: " + alias);
        if (action == "update" && !endpoints.contains(alias))
            throw std::invalid_argument("Unknown MCP: " + alias);
        endpoints[alias] = parsed.mcp_servers.at(alias);
    } else if (!endpoints.contains(alias)) {
        throw std::invalid_argument("Unknown MCP name");
    }

    auto registry = std::dynamic_pointer_cast<DefaultToolRegistry>(
        agent.get_tool_registry());
    if (!registry)
        throw std::logic_error("MCP requires the default tool registry");
    auto catalog =
        std::dynamic_pointer_cast<Catalog>(registry->findTool("mcp.list"));
    if (!catalog)
        throw std::logic_error("MCP catalog unavailable");

    // Stage discovery separately. Keep the original catalog object because
    // Lua code can retain mcp.list itself across turns.
    auto staged = *registry;
    staged.removeToolsWithPrefix("mcp." + alias + ".");
    Catalog next = *catalog;
    if (action == "delete") {
        endpoints.erase(alias);
        next.servers.erase(alias);
        next.connections.erase(alias);
    } else {
        discover(staged, next, alias, endpoints.at(alias));
    }

    agent.get_lua_context().refreshMcp(staged);
    *registry = std::move(staged);
    catalog->servers.swap(next.servers);
    catalog->connections.swap(next.connections);
    agent.get_options().mcp_servers.swap(endpoints);
    agent.refreshToolPrompt();
    return "MCP " + alias + (action == "delete" ? " removed" : " ready");
}
#endif
