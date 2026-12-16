#include "cli_options.hpp"
#include "lua_context.hpp"
#include "mcp_tools.hpp"
#include "tool_registry.hpp"
#include <gtest/gtest.h>

TEST(McpTools, NamedServersAndNativeValues) {
    constexpr std::string_view args[] = {"app", "--mcp-stdio",
                                         "one=" MOCK_MCP_SERVER, "--mcp-stdio",
                                         "two=" MOCK_MCP_SERVER};
    const auto parsed = app::create_parser().parse(args);
    ASSERT_TRUE(parsed.config) << parsed.error_message;
    DefaultToolRegistry registry;
    registerMcpTools(registry, parsed.config->mcp_stdio);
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
