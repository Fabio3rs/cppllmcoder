#ifdef CPPLLMCODER_MCP
#include "mcp_tools.hpp"
#include "agent_types.hpp"
#include "lua_values.hpp"
#include <fcntl.h>
#include <mcp/stdio.hpp>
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
    Process process;
    mcp::Client client;
    explicit Server(const std::string &path)
        : process(path),
          client(mcp::stdio_client_transport(process.replies.ends[0],
                                             process.requests.ends[1])) {
        (void)client.initialize("cppllmcoder", "0.1");
    }
};

class RemoteTool final : public ITool {
    std::shared_ptr<Server> server;
    std::string name;
    ToolMetadata meta;

  public:
    RemoteTool(std::shared_ptr<Server> connection, const std::string &alias,
               const mcp::RemoteTool &tool)
        : server(std::move(connection)), name(tool.name),
          meta{.name = "mcp." + alias + "." + name,
               .description = "MCP",
               .arguments = {{"args", "Named arguments", "table", false}},
               .returns = "MCP result table or nil, error",
               .is_sensitive = true} {}
    ToolMetadata describe() const override { return meta; }
    std::expected<sol::object, std::string>
    invoke(sol::variadic_args args, sol::this_state state) const override {
        try {
            if (args.size() > 1 || (args.size() && !args[0].is<sol::table>()))
                return std::unexpected(
                    "expected one named argument table or no arguments");
            auto input = args.size()
                             ? lua_values::toValue(args[0].as<sol::object>())
                             : mcp::Json::object();
            if (!input.is_object())
                return std::unexpected("MCP arguments must have string keys");
            mcp::CallOptions options;
            options.timeout = 30s;
            auto result =
                server->client.call_dynamic(name, std::move(input), options);
            return lua_values::fromValue(state, result);
        } catch (const std::exception &ex) {
            return std::unexpected(meta.name + ": " + ex.what());
        }
    }
};

class Catalog final : public ITool {
  public:
    mcp::Json servers = mcp::Json::object();
    ToolMetadata describe() const override {
        return {.name = "mcp.list",
                .description =
                    "Schemas by server/tool. mcp.server.tool(args) returns "
                    "a table (structuredContent, content) or nil, error.",
                .always_show_in_prompt = true};
    }
    std::expected<sol::object, std::string>
    invoke(sol::variadic_args args, sol::this_state state) const override {
        if (args.size())
            return std::unexpected("mcp.list expects no arguments");
        return lua_values::fromValue(state, servers);
    }
};
} // namespace

void registerMcpTools(ToolRegistry &registry,
                      const std::map<std::string, std::string> &servers) {
    auto catalog = std::make_shared<Catalog>();
    for (const auto &[alias, path] : servers) {
        try {
            auto server = std::make_shared<Server>(path);
            auto &tools = catalog->servers[alias] = mcp::Json::object();
            std::optional<std::string> cursor;
            int pages = 0;
            do {
                if (++pages > 64)
                    throw std::runtime_error("too many tools/list pages");
                auto page = server->client.list_tools(cursor);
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
    registry.registerTool(std::move(catalog));
}
#endif
