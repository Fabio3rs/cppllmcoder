#include <gtest/gtest.h>

#include "fs_tools.hpp"
#include "lua_context.hpp"
#ifdef CPPLLMCODER_MCP
#include "mcp_tools.hpp"
#endif
#include "tool_registry.hpp"

#include <chrono>
#include <filesystem>
#include <fstream>
#include <nlohmann/json.hpp>
#include <string>

namespace {
using nlohmann::json;
namespace fs = std::filesystem;

fs::path make_temp_tree() {
    const auto nonce =
        std::chrono::steady_clock::now().time_since_epoch().count();
    auto base = fs::temp_directory_path() /
                fs::path("cppllmcoder-fs-" + std::to_string(nonce));
    fs::create_directories(base / "sub");
    std::ofstream(base / "a.txt") << "abc";
    std::ofstream(base / "sub" / "b.txt") << "def";
    // best-effort symlink; ignore failure on platforms that require elevation
    std::error_code ec;
    fs::create_symlink(base / "a.txt", base / "link_outside", ec);
    return base;
}

json exec_json(LuaContext &ctx, std::string_view code) {
    auto res = ctx.execute(code);
    EXPECT_TRUE(res.has_value()) << res.error();
    return json::parse(*res);
}

TEST(FsTools, LsBasicDepth) {
    const auto root = make_temp_tree();
    auto reg = std::make_shared<DefaultToolRegistry>();
    registerFilesystemTools(*reg, root.string(), 8192);
    LuaContext lua;
    lua.bindTools(*reg);

    const auto j = exec_json(lua, "return tools.fs.ls({dir='.', depth=1})");
    ASSERT_EQ(j.size(), 2u);
    EXPECT_EQ(j[0]["name"], "a.txt");
    EXPECT_EQ(j[0]["kind"], "file");
    EXPECT_EQ(j[1]["name"], "sub");
    EXPECT_EQ(j[1]["kind"], "dir");

    fs::remove_all(root);
}

TEST(FsTools, LsPositionalCall) {
    const auto root = make_temp_tree();
    auto reg = std::make_shared<DefaultToolRegistry>();
    registerFilesystemTools(*reg, root.string(), 8192);
    LuaContext lua;
    lua.bindTools(*reg);

    const auto j = exec_json(lua, "return tools.fs.ls('.', 1, true, true)");
    ASSERT_EQ(j.size(), 2u);
    EXPECT_EQ(j[0]["name"], "a.txt");
    EXPECT_EQ(j[1]["name"], "sub");

    fs::remove_all(root);
}

TEST(FsTools, LsGlobalTableFs) {
    const auto root = make_temp_tree();
    auto reg = std::make_shared<DefaultToolRegistry>();
    registerFilesystemTools(*reg, root.string(), 8192);
    LuaContext lua;
    lua.bindTools(*reg);

    auto res = lua.execute("return fs.ls('.', 1, true, true)");
    ASSERT_TRUE(res.has_value()) << res.error();
    auto j = json::parse(*res);
    ASSERT_EQ(j.size(), 2u);
    EXPECT_EQ(j[0]["name"], "a.txt");
    EXPECT_EQ(j[1]["name"], "sub");

    fs::remove_all(root);
}

TEST(FsTools, SizeAndRead) {
    const auto root = make_temp_tree();
    auto reg = std::make_shared<DefaultToolRegistry>();
    registerFilesystemTools(*reg, root.string(), 4); // small limit
    LuaContext lua;
    lua.bindTools(*reg);

    const auto size_j = exec_json(lua, "return tools.fs.size('a.txt')");
    EXPECT_EQ(size_j.get<int>(), 3);

    const auto read_j = exec_json(
        lua, "return tools.fs.read({path='a.txt', offset=1, max_bytes=8})");
    EXPECT_EQ(read_j["data"], "bc");
    EXPECT_EQ(read_j["bytes_read"], 2);
    EXPECT_TRUE(read_j["eof"].get<bool>());

    fs::remove_all(root);
}

TEST(FsTools, BlocksTraversal) {
    const auto root = make_temp_tree();
    auto reg = std::make_shared<DefaultToolRegistry>();
    registerFilesystemTools(*reg, root.string(), 8192);
    LuaContext lua;
    lua.bindTools(*reg);

    auto res = lua.execute("return tools.fs.read('../etc/passwd')");
    ASSERT_TRUE(res.has_value());
    EXPECT_NE(res->find("path escapes root"), std::string::npos);

    fs::remove_all(root);
}

TEST(FsTools, SymlinkListedButNotFollowed) {
    const auto root = make_temp_tree();
    if (!fs::is_symlink(root / "link_outside")) {
        GTEST_SKIP() << "symlink creation not supported on this platform";
    }
    auto reg = std::make_shared<DefaultToolRegistry>();
    registerFilesystemTools(*reg, root.string(), 8192);
    LuaContext lua;
    lua.bindTools(*reg);

    auto res = lua.execute(
        "return tools.fs.ls({dir='.', depth=2, include_symlinks=true})");
    ASSERT_TRUE(res.has_value());
    auto j = json::parse(*res);

    bool saw_symlink = false;
    for (const auto &row : j) {
        if (row.value("kind", "") == "symlink") {
            saw_symlink = true;
        }
    }
    EXPECT_TRUE(saw_symlink);

    fs::remove_all(root);
}

TEST(FsTools, LsWithCustomInvokerForwardsArgs) {
    const auto root = make_temp_tree();
    auto reg = std::make_shared<DefaultToolRegistry>();
    registerFilesystemTools(*reg, root.string(), 8192);

    LuaContext lua;
    auto forwarding_invoker =
        [](const ToolMetadata &meta, const ITool &tool, sol::variadic_args va,
           sol::this_state s) -> ToolResult {
        (void)meta;
        return tool.invoke(va, s);
    };
    lua.bindTools(*reg, forwarding_invoker);

    auto res = lua.execute("return fs.ls('.', 1, true, true)");
    ASSERT_TRUE(res.has_value()) << res.error();
    auto j = json::parse(*res);
    ASSERT_EQ(j.size(), 2u);
    EXPECT_EQ(j[0]["name"], "a.txt");
    EXPECT_EQ(j[1]["name"], "sub");

    fs::remove_all(root);
}

TEST(FsTools, LsWithInvokerThatBuildsPreview) {
    const auto root = make_temp_tree();
    auto reg = std::make_shared<DefaultToolRegistry>();
    registerFilesystemTools(*reg, root.string(), 8192);

    LuaContext lua;
    auto invoker =
        [](const ToolMetadata &meta, const ITool &tool, sol::variadic_args va,
           sol::this_state s) -> ToolResult {
        (void)meta;
        // Mimic Agent's preview step (stack must remain balanced)
        auto preview = LuaContext::luaVariadicToJson(va, s);
        EXPECT_TRUE(preview.has_value()) << preview.error();
        EXPECT_FALSE(preview->empty());
        return tool.invoke(va, s);
    };
    lua.bindTools(*reg, invoker);

    auto res = lua.execute("return fs.ls('.', 1, true, true)");
    ASSERT_TRUE(res.has_value()) << res.error();
    auto j = json::parse(*res);
    ASSERT_EQ(j.size(), 2u);
    EXPECT_EQ(j[0]["name"], "a.txt");
    EXPECT_EQ(j[1]["name"], "sub");

    fs::remove_all(root);
}

} // namespace

#ifdef CPPLLMCODER_MCP
TEST(FsTools, ComposeReadOnlyCallsWithMcpAndRecover) {
    DefaultToolRegistry registry;
    registerFilesystemTools(registry, CMAKE_SOURCE_DIR, 16);
    registerMcpTools(registry,
                     {{"calc", MCP_CALCULATOR}, {"demo", MOCK_MCP_SERVER}});
    LuaContext lua;
    std::vector<std::string> remote;
    lua.bindTools(registry,
                  [&](const ToolMetadata &meta, const ITool &tool,
                      sol::variadic_args args, sol::this_state state) {
                      if (meta.name.starts_with("mcp."))
                          remote.push_back(meta.name);
                      return tool.invoke(args, state);
                  });
    auto result = lua.execute(R"lua(
        local c = mcp.calc("a","b")
        local f = fs()
        assert(not f.write and not fs.write and not tools.fs.write)
        local path = "CMakeLists.txt"
        local missing = path.."/missing"
        local r,e = mcp(function(m,files)
            return m.calc.add{a=files.size(missing), b=1}
        end)
        assert(r == nil and e.kind=="filesystem" and e.tool=="fs.size")
        local ok,again = pcall(mcp().demo.echo,{nested={e}})
        assert(not ok and rawequal(e,again))
        assert(type(fs.read(missing))=="string")
        local _,outside = pcall(f.read,"../outside")
        assert(outside.kind=="filesystem" and outside.tool=="fs.read")
        local found = false
        for _,entry in ipairs(f:ls(".")) do
            if entry.relpath == path then found = true end
        end
        assert(found)
        local limit = c:divide(16,2)
        local part = f:read{path=path, max_bytes=limit}
        assert(part.bytes_read==8 and part.data=="cmake_mi")
        local echo = mcp().demo:echo{data=part.data}
        assert(echo.data == part.data)
        for _,bad in ipairs({1.5, -1, math.huge, 1e30, "8", false}) do
            local success,err = pcall(f.read,{path=path,max_bytes=bad})
            assert(not success and err.message:find("max_bytes"))
            success,err = pcall(f.read,path,0,bad)
            assert(not success and err.message:find("max_bytes"))
        end
        local tail = f.read(path,limit,100)
        assert(tail.bytes_read == 16)
        return c:add{a=#echo.data,b=tail.bytes_read}
    )lua");
    ASSERT_TRUE(result) << result.error();
    EXPECT_EQ(*result, "24.0");
    EXPECT_EQ(remote, (std::vector<std::string>{
                          "mcp.calc.divide", "mcp.demo.echo", "mcp.calc.add"}));
}
#endif
