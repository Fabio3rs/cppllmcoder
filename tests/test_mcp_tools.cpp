#include "agent.hpp"
#include "cli_options.hpp"
#include "fs_tools.hpp"
#include "lua_context.hpp"
#include "mcp_tools.hpp"
#include "tool_registry.hpp"
#include <algorithm>
#include <gtest/gtest.h>
#include <nlohmann/json.hpp>

TEST(McpTools, LiveManagementPreservesVmAndReplacesOnlySelectedServer) {
    app::Options opts;
    opts.db_path = ":memory:";
    auto registry = std::make_shared<DefaultToolRegistry>();
    registerMcpTools(*registry, {});
    Agent agent(opts, registry, nullptr, nullptr, nullptr, nullptr);
    auto &vm = agent.get_lua_context();
    ASSERT_TRUE(vm.execute("m=mcp(); list=mcp.list; total=40"));
    manageMcp(agent, "add one=" MOCK_MCP_SERVER);
    manageMcp(agent, "add two=" MOCK_MCP_SERVER);
    auto run = [&](std::string_view code) {
        auto result = vm.execute(code);
        EXPECT_TRUE(result) << result.error();
    };
    run(R"lua(
        echo=m.one.echo
        raw=mcp.one.echo
        function pid(f) return f{include_pid=true}.pid end
        first=pid(echo)
        second=pid(m.two.echo)
        assert(first~=second and list().one.echo)
    )lua");
    EXPECT_THROW(manageMcp(agent, "add one=" MOCK_MCP_SERVER),
                 std::invalid_argument);
    EXPECT_THROW(manageMcp(agent, "update one=/missing-mcp-executable"),
                 std::runtime_error);
    EXPECT_THROW(manageMcp(agent, "update missing=" MCP_CALCULATOR),
                 std::invalid_argument);
    EXPECT_THROW(manageMcp(agent, "delete missing"), std::invalid_argument);
    EXPECT_THROW(manageMcp(agent, "add list=" MCP_CALCULATOR),
                 std::invalid_argument);
    EXPECT_EQ(agent.get_options().mcp_servers.at("one"), MOCK_MCP_SERVER);
    run("assert(pid(echo)==first)");
    manageMcp(agent, "restart one");
    run(R"lua(
        assert(pid(echo)~=first and pid(m.two.echo)==second)
        assert(raw{include_pid=true}.structuredContent.pid==pid(echo))
    )lua");
    manageMcp(agent, "update one=" MCP_CALCULATOR);
    EXPECT_FALSE(registry->findTool("mcp.one.echo"));
    EXPECT_TRUE(registry->findTool("mcp.one.add"));
    run(R"lua(
        assert(list().one.add and not list().one.echo and not tools["mcp.one.echo"])
        local ok,e=pcall(echo,{})
        assert(not ok and e.kind=="unknown_tool")
        assert(raw{}==nil)
        calc=mcp.one("a","b")
        plus=calc.add
        assert(plus(total,2)==42)
    )lua");
    manageMcp(agent, "delete one");
    run(R"lua(
        assert(not mcp.one and not list().one and not tools["mcp.one.add"])
        local ok,e=pcall(plus,total,2)
        assert(not ok and e.kind=="unknown_tool")
        assert(pid(m.two.echo)==second)
    )lua");
    manageMcp(agent, "add one=" MCP_CALCULATOR);
    run("assert(plus(total,2)==42 and calc.multiply(6,7)==42)");
    manageMcp(agent, "delete one");
    manageMcp(agent, "delete two");
    run("assert(next(list())==nil and total==40)");
}

TEST(McpTools, RestoredFunctionsWaitForRuntimeServer) {
    std::optional<std::string> snapshot;
    {
        DefaultToolRegistry registry;
        registerMcpTools(registry, {{"calc", MCP_CALCULATOR}});
        LuaContext vm;
        vm.bindTools(registry);
        ASSERT_TRUE(vm.enableSnapshots(
            [&](std::string_view data) { snapshot = data; }, std::nullopt));
        ASSERT_TRUE(vm.execute(R"lua(
            plus=mcp.calc("a","b").add
            named=mcp().calc.add
            raw=mcp.calc.add
            total=40
        )lua"));
    }
    ASSERT_TRUE(snapshot);
    app::Options opts;
    opts.db_path = ":memory:";
    auto registry = std::make_shared<DefaultToolRegistry>();
    registerMcpTools(*registry, {});
    Agent agent(opts, registry, nullptr, nullptr, nullptr, nullptr);
    auto &vm = agent.get_lua_context();
    const auto restored = vm.enableSnapshots([](std::string_view) {}, snapshot);
    ASSERT_TRUE(restored) << restored.error();
    ASSERT_TRUE(vm.execute(R"lua(
        assert(total==40 and not mcp.calc)
        local ok,e=pcall(named,{a=1,b=2})
        assert(not ok and e.kind=="unknown_server")
    )lua"));
    manageMcp(agent, "add calc=" MCP_CALCULATOR);
    auto result = vm.execute(R"lua(
        assert(named{a=total,b=2}==42)
        assert(raw{a=total,b=2}.structuredContent.value==42)
        return plus(total,2)
    )lua");
    ASSERT_TRUE(result) << result.error();
    EXPECT_EQ(std::stod(*result), 42);
}

TEST(McpTools, NamedServersAndNativeValues) {
    constexpr std::string_view args[] = {"app", "--mcp-stdio",
                                         "one=" MOCK_MCP_SERVER, "--mcp-stdio",
                                         "two=" MOCK_MCP_SERVER};
    const auto parsed = app::create_parser().parse(args);
    ASSERT_TRUE(parsed.config) << parsed.error_message;
    DefaultToolRegistry registry;
    registerMcpTools(registry, parsed.config->mcp_servers);
    LuaContext lua;
    lua.bindTools(registry);
    const auto result = lua.execute(R"lua(
        assert(mcp.list().two.echo.inputSchema.type == "object")
        local r = assert(mcp.one.echo({id=9007199254740993, nested={false, mcp.null, 3.5},
                                       empty=mcp.array(), obj={}}))
        local v = r.structuredContent
        assert(v.id == 9007199254740993 and math.type(v.id) == "integer")
        assert(v.nested[1] == false and v.nested[2] == mcp.null and v.nested[3] == 3.5)
        local b = assert(tools.mcp.two["test.with-dots"](v))
        assert(b.content[1].text == "test.with-dots")
        return b.structuredContent
    )lua");
    ASSERT_TRUE(result) << result.error();
    EXPECT_EQ(
        *result,
        R"({"empty":[],"id":9007199254740993,"nested":[false,null,3.5],"obj":{}})");
}

TEST(McpTools, ErrorsAndConsent) {
    DefaultToolRegistry registry;
    registerMcpTools(registry, {{"demo", MOCK_MCP_SERVER}});
    LuaContext lua;
    lua.bindTools(registry);
    auto result = lua.execute(R"lua(
        local cycle = {}
        cycle.loop = cycle
        for _, args in ipairs({cycle, {[3]=true}, {bad=function() end}, {1}, {fail=true}}) do
            local value, err = mcp.demo.echo(args)
            assert(value == nil and type(err) == "string", tostring(err))
        end
        return assert(mcp.demo.echo()).content[1].text
    )lua");
    ASSERT_TRUE(result) << result.error();
    EXPECT_EQ(*result, "echo");
    lua.bindTools(registry, [](const ToolMetadata &meta, const ITool &,
                               sol::variadic_args, sol::this_state) {
        EXPECT_TRUE(meta.is_sensitive);
        EXPECT_EQ(meta.name, "mcp.demo.echo");
        return std::unexpected("denied");
    });
    result =
        lua.execute("local r,e = mcp.demo.echo({}); assert(r==nil); return e");
    ASSERT_TRUE(result) << result.error();
    EXPECT_EQ(*result, "denied");
    result = lua.execute("return mcp.demo.echo()");
    ASSERT_FALSE(result);
    EXPECT_EQ(result.error(), "denied");
}

TEST(McpTools, InvalidConfiguration) {
    constexpr std::string_view duplicate[] = {"app", "--mcp-stdio", "a=/a",
                                              "--mcp-stdio", "a=/b"};
    constexpr std::string_view invalid[] = {"app", "--mcp-stdio", "x.y=/b"};
    EXPECT_EQ(app::create_parser().parse(duplicate).status,
              cli::ParseStatus::Error);
    EXPECT_EQ(app::create_parser().parse(invalid).status,
              cli::ParseStatus::Error);
}

TEST(McpTools, ChainsCalculatorAcrossServersInOneBlock) {
    DefaultToolRegistry registry;
    registerMcpTools(registry,
                     {{"calc", MCP_CALCULATOR}, {"other", MCP_CALCULATOR}});
    LuaContext lua;
    lua.bindTools(registry);
    const auto result = lua.execute(R"lua(
        local catalog = assert(mcp.list())
        assert(catalog.calc.add.inputSchema.properties.a.type == "number")
        local sum = assert(mcp.calc.add{a = 10, b = 0.5}).structuredContent.value
        local product = assert(mcp.other.multiply{a = sum, b = 4})
        return product.structuredContent.value
    )lua");
    ASSERT_TRUE(result) << result.error();
    EXPECT_EQ(std::stod(*result), 42);
}

TEST(McpTools, CalculatorCanRecoverWithinBlock) {
    DefaultToolRegistry registry;
    registerMcpTools(registry, {{"calc", MCP_CALCULATOR}});
    LuaContext lua;
    lua.bindTools(registry);
    const auto result = lua.execute(R"lua(
        local r, err = mcp.calc.divide{a = 5, b = 0}
        assert(r == nil and type(err) == "string", tostring(err))
        return assert(mcp.calc.divide{a = 5, b = 2}).structuredContent.value
    )lua");
    ASSERT_TRUE(result) << result.error();
    EXPECT_EQ(*result, "2.5");
}

TEST(McpTools, CompactCallsPreserveSchemaAndRawAccess) {
    DefaultToolRegistry registry;
    registerMcpTools(registry,
                     {{"demo", MOCK_MCP_SERVER}, {"calc", MCP_CALCULATOR}});
    const auto docs = registry.topKDocs("", 16);
    EXPECT_TRUE(std::ranges::any_of(docs, [](const ToolDocView &doc) {
        return doc.signature == "m.calc.subtract{a:number,b:number} -> number";
    }));
    EXPECT_TRUE(std::ranges::any_of(docs, [](const ToolDocView &doc) {
        return doc.signature.starts_with(R"(m.demo["test.with-dots"])");
    }));
    LuaContext lua;
    lua.bindTools(registry);
    auto result = lua.execute(R"lua(
        local m = mcp()
        local echo = m.demo.echo
        assert(echo{value=false}.value == false)
        assert(echo{value=mcp.null}.value == mcp.null)
        assert(echo{text_only=true} == "echo")
        assert(echo{text_only=true,multiple=true}[2].text == "second")
        assert(m.demo["test.with-dots"]{value=5, other=9}.other == 9)
        assert(tools["mcp.calc.add"]{a=1,b=2}.structuredContent.value == 3)
        local c = mcp.calc("b","a")
        assert(c.subtract(2,10) == 8)
        return m.calc.add{a=c.multiply(4,10), b=2}
    )lua");
    ASSERT_TRUE(result) << result.error();
    EXPECT_EQ(*result, "42.0");
}

TEST(McpTools, CatchesStructuredErrorsAndRecoversInLua) {
    DefaultToolRegistry registry;
    registerMcpTools(registry,
                     {{"demo", MOCK_MCP_SERVER}, {"calc", MCP_CALCULATOR}});
    LuaContext lua;
    lua.bindTools(registry);
    auto result = lua.execute(R"lua(
        local m = mcp()
        local c = mcp.calc("a","b")
        local function check(kind, f, ...)
            local ok,e = pcall(f,...)
            assert(not ok and type(e)=="table" and e.kind==kind, tostring(e))
            assert(type(e.message)=="string" and tostring(e):find(e.tool,1,true))
            return e
        end
        local cycle = {}
        cycle.loop = cycle
        check("arguments", m.demo.echo, cycle)
        check("arguments", c.divide, 5)
        check("arguments", mcp.calc, "a","a")
        check("unknown_tool", m.demo.no_such_tool)
        check("unknown_server", function() return m.missing.echo{} end)
        local rpc = check("rpc", m.demo.echo, {rpc_error=true})
        assert(rpc.code == -32602 and rpc.data.field == "count")
        local domain = check("tool", c.divide, 84, 0)
        assert(domain.code == "division_by_zero" and domain.path == "/b" and domain.data.divisor == 0)
        local ok,kind = xpcall(c.divide,function(e) return e.kind end, 10,0)
        assert(not ok and kind=="tool")
        return c.divide(84,2)
    )lua");
    ASSERT_TRUE(result) << result.error();
    EXPECT_EQ(*result, "42.0");
    result = lua.execute("return mcp().calc.divide{a=1,b=0}");
    ASSERT_FALSE(result);
    EXPECT_NE(result.error().find("mcp.calc.divide: Division by zero"),
              std::string::npos);
    result = lua.execute(
        "local _,e=pcall(mcp().demo.echo,{rpc_error=true}); return nil,e");
    ASSERT_FALSE(result);
    EXPECT_NE(result.error().find(R"("code":-32602)"), std::string::npos);
}

TEST(McpTools, ShortCircuitsCompositionAtFirstFailure) {
    DefaultToolRegistry registry;
    registerMcpTools(registry, {{"calc", MCP_CALCULATOR}});
    LuaContext lua;
    std::vector<std::string> calls;
    lua.bindTools(registry,
                  [&](const ToolMetadata &meta, const ITool &tool,
                      sol::variadic_args args, sol::this_state state) {
                      calls.push_back(meta.name);
                      return tool.invoke(args, state);
                  });
    auto result = lua.execute(R"lua(
        local c = mcp.calc("a","b")
        local function compute(n)
            return mcp(function(m)
                local total = m.calc.multiply{a=21,b=4}
                local x = c.add(1, c.divide(total,n))
                return x, false
            end)
        end
        local value,err = compute(0)
        assert(value == nil and err.kind=="tool" and err.code=="division_by_zero")
        local answer,flag = compute(2)
        assert(flag == false)
        return answer
    )lua");
    ASSERT_TRUE(result) << result.error();
    EXPECT_EQ(*result, "43.0");
    EXPECT_EQ(calls,
              (std::vector<std::string>{"mcp.calc.multiply", "mcp.calc.divide",
                                        "mcp.calc.multiply", "mcp.calc.divide",
                                        "mcp.calc.add"}));
    result = lua.execute(R"lua(
        return mcp(function(m) return m.calc.divide{a=1,b=0} end)
    )lua");
    ASSERT_FALSE(result);
    EXPECT_NE(result.error().find(R"("code":"division_by_zero")"),
              std::string::npos);
    result = lua.execute(R"lua(
        return mcp(function() error("lua bug") end)
    )lua");
    ASSERT_FALSE(result);
    EXPECT_NE(result.error().find("lua bug"), std::string::npos);
}

TEST(McpTools, PropagatesCapturedErrorsBeforeInvokingOuterTool) {
    DefaultToolRegistry registry;
    registerMcpTools(registry,
                     {{"calc", MCP_CALCULATOR}, {"demo", MOCK_MCP_SERVER}});
    LuaContext lua;
    std::vector<std::string> calls;
    lua.bindTools(registry,
                  [&](const ToolMetadata &meta, const ITool &tool,
                      sol::variadic_args args, sol::this_state state) {
                      calls.push_back(meta.name);
                      return tool.invoke(args, state);
                  });
    auto result = lua.execute(R"lua(
        local calc = mcp.calc("a","b")
        local ok,err = pcall(calc.divide,84,0)
        assert(not ok and err.code=="division_by_zero")
        local value,e = mcp(function() return calc.add(1,err) end)
        assert(value==nil and rawequal(e,err))
        local function pair() return nil,err end
        ok,e = pcall(function() return calc.add(1,pair()) end)
        assert(not ok and rawequal(e,err))
        ok,e = pcall(mcp().calc.add,{a=err,b=2})
        assert(not ok and rawequal(e,err))
        local copy = {}
        for k,v in pairs(err) do copy[k]=v end
        assert(mcp().demo.echo(copy).code=="division_by_zero")
        return calc.add(1,2)
    )lua");
    ASSERT_TRUE(result) << result.error();
    EXPECT_EQ(*result, "3.0");
    EXPECT_EQ(calls, (std::vector<std::string>{
                         "mcp.calc.divide", "mcp.demo.echo", "mcp.calc.add"}));
    result = lua.execute(R"lua(return nil,{kind="tool",message="data"})lua");
    ASSERT_TRUE(result) << result.error();
    EXPECT_EQ(*result, R"([null,{"kind":"tool","message":"data"}])");
}

TEST(McpTools, ReturnsPcallStatusAndStructuredPayload) {
    DefaultToolRegistry registry;
    registerMcpTools(registry, {{"calc", MCP_CALCULATOR}});
    LuaContext lua;
    lua.bindTools(registry);
    const auto failure =
        lua.execute("return pcall(mcp().calc.divide,{a=84,b=0})");
    ASSERT_TRUE(failure) << failure.error();
    const auto values = nlohmann::json::parse(*failure);
    ASSERT_EQ(values.size(), 2u);
    EXPECT_EQ(values.at(0), false);
    EXPECT_EQ(values.at(1).at("code"), "division_by_zero");
    EXPECT_EQ(values.at(1).at("tool"), "mcp.calc.divide");
    const auto success =
        lua.execute("return pcall(mcp().calc.divide,{a=84,b=2})");
    ASSERT_TRUE(success) << success.error();
    EXPECT_EQ(*success, "[true,42.0]");
}

TEST(McpTools, CompactCallsUseInvokerAndPreserveFalse) {
    DefaultToolRegistry registry;
    registerMcpTools(registry, {{"calc", MCP_CALCULATOR}});
    LuaContext lua;
    int calls = 0;
    lua.bindTools(
        registry,
        [&](const ToolMetadata &meta, const ITool &, sol::variadic_args args,
            sol::this_state state) -> ToolResult {
            EXPECT_EQ(meta.name, "mcp.calc.divide");
            const auto preview = LuaContext::luaVariadicToJson(args, state);
            EXPECT_EQ(preview.value_or(""), R"([{"a":4,"b":2}])");
            if (++calls == 1)
                return std::unexpected(ToolFailure("denied", "consent"));
            sol::state_view vm(state);
            return vm.create_table_with("structuredContent",
                                        vm.create_table_with("value", false));
        });
    auto result = lua.execute(R"lua(
        local c=mcp.calc("a","b")
        local ok,e=pcall(c.divide,4,2)
        assert(not ok and e.kind=="consent" and e.message=="denied")
        return c.divide(4,2)
    )lua");
    ASSERT_TRUE(result) << result.error();
    EXPECT_EQ(*result, "false");
    EXPECT_EQ(calls, 2);
}

#ifdef CPPLLMCODER_MCP_HTTP
#include <mcp/http.hpp>
#include <thread>

TEST(McpTools, RejectsInvalidHttpConfiguration) {
    constexpr std::string_view duplicate[] = {
        "app", "--mcp-http", "a=http://localhost/mcp", "--mcp-stdio", "a=/a"};
    EXPECT_EQ(app::create_parser().parse(duplicate).status,
              cli::ParseStatus::Error);
    for (auto endpoint :
         {"a=/bin/example", "a=http:///mcp", "list=http://host",
          "a=http://user@host/mcp", "a=http://host/#fragment"}) {
        const std::string_view args[] = {"app", "--mcp-http", endpoint};
        EXPECT_EQ(app::create_parser().parse(args).status,
                  cli::ParseStatus::Error);
    }
}

TEST(McpTools, ChainsStreamableHttpAndStdio) {
    auto rpc = std::make_shared<mcp::Server>("test", "1");
    rpc->tool("twice", "Double a number", mcp::args("n"), [](double n) {
        if (n < 0)
            throw mcp::ToolError("negative");
        return 2 * n;
    });
    mcp::HttpOptions options;
    options.access = mcp::HttpOptions::Access::InsecureLocalDevelopment;
    mcp::HttpTransport transport(rpc, options);
    httplib::Server http;
    transport.mount(http, "/custom/mcp");
    const int port = http.bind_to_any_port("127.0.0.1");
    ASSERT_GT(port, 0);
    std::jthread listener([&](std::stop_token stop) {
        std::stop_callback shutdown(stop, [&] { http.stop(); });
        http.listen_after_bind();
    });
    http.wait_until_ready();

    const auto url =
        "remote=http://127.0.0.1:" + std::to_string(port) + "/custom/mcp";
    const std::string_view args[] = {"app", "--mcp-http", url, "--mcp-stdio",
                                     "calc=" MCP_CALCULATOR};
    auto parsed = app::create_parser().parse(args);
    ASSERT_TRUE(parsed.config) << parsed.error_message;
    DefaultToolRegistry registry;
    registerMcpTools(registry, parsed.config->mcp_servers);
    LuaContext lua;
    lua.bindTools(registry);
    const auto result = lua.execute(R"lua(
        assert(mcp.list().remote.twice.inputSchema.properties.n)
        local twice = mcp.remote.twice
        local r, err = twice{n=-1}
        assert(not r and err:find("negative"), err)
        local m = mcp()
        local ok,e = pcall(m.remote.twice,{n=-1})
        assert(not ok and e.kind=="tool" and e.tool=="mcp.remote.twice")
        local b = m.calc.add{a=m.remote.twice{n=10},b=1}
        return m.remote.twice{n=b}
    )lua");
    ASSERT_TRUE(result) << result.error();
    EXPECT_EQ(std::stod(*result), 42);

    app::Options opts;
    opts.db_path = ":memory:";
    auto live = std::make_shared<DefaultToolRegistry>();
    registerMcpTools(*live, {});
    Agent agent(opts, live, nullptr, nullptr, nullptr, nullptr);
    manageMcp(agent, "add " + url);
    ASSERT_TRUE(agent.get_lua_context().execute("twice=mcp().remote.twice"));
    manageMcp(agent, "restart remote");
    auto value = agent.get_lua_context().execute("return twice{n=21}");
    ASSERT_TRUE(value) << value.error();
    EXPECT_EQ(std::stod(*value), 42);
    manageMcp(agent, "delete remote");
}
#endif

TEST(McpTools, CheckpointRebindsLiveToolsWithoutReplayingCalls) {
    std::optional<std::string> snapshot;
    auto save = [&](std::string_view state) { snapshot = state; };
    {
        DefaultToolRegistry tools;
        registerFilesystemTools(tools, CMAKE_SOURCE_DIR);
        registerMcpTools(tools, {{"calc", MCP_CALCULATOR}});
        LuaContext vm;
        vm.bindTools(tools);
        ASSERT_TRUE(vm.enableSnapshots(save, std::nullopt));
        const auto result = vm.execute(R"lua(
            calc = mcp.calc("a","b")
            plus = calc.add
            named = mcp().calc
            files = fs()
            listing = files.ls("examples")
            empty = mcp.array()
            null = mcp.null
            _,failure = pcall(calc.divide,1,0)
            total = plus(20,22)
        )lua");
        ASSERT_TRUE(result) << result.error();
        ASSERT_TRUE(snapshot);
    }
    DefaultToolRegistry tools;
    registerFilesystemTools(tools, CMAKE_SOURCE_DIR);
    registerMcpTools(tools, {{"calc", MCP_CALCULATOR}});
    int calls = 0;
    LuaContext vm;
    vm.bindTools(tools, [&](const ToolMetadata &, const ITool &tool,
                            sol::variadic_args args, sol::this_state state) {
        ++calls;
        return tool.invoke(args, state);
    });
    auto restored = vm.enableSnapshots(save, snapshot);
    ASSERT_TRUE(restored) << restored.error();
    EXPECT_EQ(calls, 0);
    const auto result = vm.execute(R"lua(
        assert(null==mcp.null and tostring(listing[1])==listing[1].name)
        assert(files.size(listing[1].relpath)==listing[1].size)
        local ok,e = pcall(plus,1,failure)
        assert(not ok and rawequal(e,failure))
        return total,plus(1,2),calc.multiply(3,4),named.add{a=1,b=3},empty
    )lua");
    ASSERT_TRUE(result) << result.error();
    EXPECT_EQ(*result, "[42.0,3.0,12.0,4.0,[]]");
    EXPECT_EQ(calls, 4);
}
