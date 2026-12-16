#include "lua_context.hpp"
#include "tool_registry.hpp"
#include <gtest/gtest.h>
#include <nlohmann/json.hpp>
#include <stdexcept>

class EchoTool : public ITool {
  public:
    ToolMetadata describe() const override {
        return ToolMetadata{
            .name = "echo",
            .description = "returns msg",
            .arguments = {},
            .usage_example = "",
            .returns = "string",
            .danger_tags = {},
            .is_sensitive = false,
            .always_show_in_prompt = false,
        };
    }

    ToolResult
    invoke(sol::variadic_args va, sol::this_state s) const override {
        sol::state_view lua(s);
        if (va.size() == 1 && va[0].is<sol::table>()) {
            sol::table tbl = va[0];
            if (tbl["msg"].valid()) {
                return tbl["msg"].get<sol::object>();
            }
        } else if (va.size() >= 1 && va[0].is<std::string>()) {
            return sol::make_object(lua, va[0].as<std::string>());
        }
        return std::unexpected("missing msg");
    }
};

TEST(LuaContextBinding, CallsRegisteredTool) {
    DefaultToolRegistry reg;
    reg.registerTool(std::make_shared<EchoTool>());

    LuaContext lua;
    lua.bindTools(reg);

    const auto res = lua.execute(R"lua(
        local out = tools.echo({ msg = "hello" })
        return out
    )lua");

    ASSERT_TRUE(res.has_value());
    EXPECT_EQ(*res, "hello");
}

TEST(LuaContextBinding, CallsRegisteredToolPositional) {
    DefaultToolRegistry reg;
    reg.registerTool(std::make_shared<EchoTool>());

    LuaContext lua;
    lua.bindTools(reg);

    const auto res = lua.execute(R"lua(
        local out = tools.echo("hi-positional")
        return out
    )lua");

    ASSERT_TRUE(res.has_value());
    EXPECT_EQ(*res, "hi-positional");
}

TEST(LuaContextBinding, ToolErrorPropagatesAsString) {
    class FailingTool : public ITool {
      public:
        ToolMetadata describe() const override {
            return ToolMetadata{
                .name = "fail",
                .description = "always fails",
                .arguments = {},
                .usage_example = "",
                .returns = "",
                .danger_tags = {},
                .is_sensitive = false,
                .always_show_in_prompt = false,
            };
        }
        ToolResult
        invoke(sol::variadic_args, sol::this_state) const override {
            return std::unexpected("boom");
        }
    };

    DefaultToolRegistry reg;
    reg.registerTool(std::make_shared<FailingTool>());

    LuaContext lua;
    lua.bindTools(reg);

    const auto res = lua.execute(R"lua(
        return tools.fail({})
    )lua");

    ASSERT_TRUE(res.has_value());
    EXPECT_NE(res->find("boom"), std::string::npos);
}

TEST(LuaContextBinding, InvokerCanDenyCall) {
    DefaultToolRegistry reg;
    reg.registerTool(std::make_shared<EchoTool>());

    LuaContext lua;
    lua.bindTools(reg,
                  [](const ToolMetadata &, const ITool &, sol::variadic_args,
                     sol::this_state) { return std::unexpected("denied"); });

    const auto res = lua.execute(R"lua(
        return tools.echo({ msg = "hello" })
    )lua");

    ASSERT_TRUE(res.has_value());
    EXPECT_NE(res->find("denied"), std::string::npos);
}

TEST(LuaContextBinding, ToolThrowIsCaught) {
    class ThrowingTool : public ITool {
      public:
        ToolMetadata describe() const override {
            return {.name = "thrower",
                    .description = "throws std::runtime_error",
                    .arguments = {},
                    .usage_example = "",
                    .returns = "",
                    .danger_tags = {},
                    .is_sensitive = false,
                    .always_show_in_prompt = false};
        }
        ToolResult
        invoke(sol::variadic_args, sol::this_state) const override {
            throw std::runtime_error("kaboom");
        }
    };

    DefaultToolRegistry reg;
    reg.registerTool(std::make_shared<ThrowingTool>());

    LuaContext lua;
    lua.bindTools(reg);

    const auto res = lua.execute(R"lua(
        return tools.thrower({})
    )lua");

    ASSERT_TRUE(res.has_value());
    EXPECT_NE(res->find("exception"), std::string::npos);
}

TEST(LuaContextSandbox, BlocksDofile) {
    LuaContext lua;
    const auto res = lua.execute(R"lua(
        return pcall(function() dofile('test_lua_context.cpp') end)
    )lua");

    ASSERT_TRUE(res.has_value());
    const auto values = nlohmann::json::parse(*res);
    ASSERT_EQ(values.size(), 2u);
    EXPECT_EQ(values.at(0), false);
    EXPECT_NE(values.at(1).get<std::string>().find("dofile"),
              std::string::npos);
}

TEST(LuaContextReturnTypes, MultipleResultsKeepOrderAndNilSlots) {
    LuaContext lua;
    const auto result = lua.execute(R"lua(
        local function values() return false,nil,{n=9007199254740993},nil end
        return "a,b",0,values()
    )lua");
    ASSERT_TRUE(result) << result.error();
    EXPECT_EQ(*result, R"(["a,b",0,false,null,{"n":9007199254740993},null])");
    EXPECT_EQ(lua.execute("return nil,nil").value(), "[null,null]");
    EXPECT_EQ(lua.execute("return nil,'text',nil").value(),
              R"([null,"text",null])");
    EXPECT_EQ(
        lua.execute("return pcall(function() return 42,false end)").value(),
        "[true,42,false]");
    EXPECT_EQ(lua.execute("return false,'ok'").value(), R"([false,"ok"])");
}

TEST(LuaContextReturnTypes, PreservesSingleValuesAndExplicitFailure) {
    LuaContext lua;
    EXPECT_EQ(lua.execute("return").value(), "Execução concluída com sucesso.");
    EXPECT_EQ(lua.execute("return 'hello'").value(), "hello");
    EXPECT_EQ(lua.execute("return nil").value(), "null");
    EXPECT_EQ(lua.execute("return false").value(), "false");
    const auto failure = lua.execute("return nil,'bad input'");
    ASSERT_FALSE(failure);
    EXPECT_EQ(failure.error(), "bad input");
}

TEST(LuaContextReturnTypes, RejectsInvalidLaterValuesAndReusesVm) {
    LuaContext lua;
    EXPECT_FALSE(lua.execute("return 1,function() end"));
    EXPECT_FALSE(lua.execute("return true,nil,0/0"));
    EXPECT_FALSE(lua.execute("local t={}; t.self=t; return 'ok',t"));
    EXPECT_EQ(lua.execute("return 1,2,3").value(), "[1,2,3]");
}

TEST(LuaContextReturnTypes, SerializesTables) {
    LuaContext lua;
    const auto res = lua.execute(R"lua(
        return { a = 1, b = { 2, 3 } }
    )lua");

    ASSERT_TRUE(res.has_value());
    EXPECT_EQ(*res, "{\"a\":1,\"b\":[2,3]}");
}

TEST(LuaContextReturnTypes, PreservesNumbersAndRejectsInvalidTables) {
    LuaContext lua;
    EXPECT_EQ(lua.execute("return 9007199254740993").value(), "9007199254740993");
    EXPECT_EQ(lua.execute("return 0.123456789").value(), "0.123456789");
    EXPECT_FALSE(lua.execute("return {[1.5]=1}"));
    EXPECT_FALSE(lua.execute("return {[math.huge]=true}"));
    EXPECT_FALSE(lua.execute("return {x=true,[2]=1}"));
    EXPECT_FALSE(lua.execute("return 0/0"));
    EXPECT_FALSE(lua.execute("local t={}; t.x=t; return t"));
    EXPECT_EQ(lua.execute("local t={}; return {t,t}").value(), "[{},{}]");
}

TEST(LuaSnapshots, RestoresLastGraphAndRejectsCorruptData) {
    std::optional<std::string> snapshot;
    auto save = [&](std::string_view state) { snapshot = state; };
    {
        LuaContext vm;
        ASSERT_TRUE(vm.enableSnapshots(save, std::nullopt));
        ASSERT_TRUE(vm.execute(R"lua(
            remove_me = "old"
            k = {}
            v = {[k]=true, [false]=0, [5]="sparse"}
            setmetatable(v,{__index=function(_,x) return x:upper() end})
            function factorial(n) return n==0 and 1 or n*factorial(n-1) end
            native = math.floor
        )lua"));
        ASSERT_TRUE(vm.execute("remove_me=nil; saved=false"));
        ASSERT_TRUE(snapshot);
    }
    LuaContext vm;
    auto restored = vm.enableSnapshots(save, snapshot);
    ASSERT_TRUE(restored) << restored.error();
    const auto result = vm.execute(R"lua(
        assert(remove_me==nil and saved==false and v[k] and v[false]==0)
        assert(v[5]=="sparse" and v.hello=="HELLO")
        return factorial(5),native(2.5)
    )lua");
    ASSERT_TRUE(result) << result.error();
    EXPECT_EQ(*result, "[120,2]");

    snapshot->back() ^= 1;
    LuaContext clean;
    EXPECT_FALSE(clean.enableSnapshots(save, snapshot));
    EXPECT_EQ(clean.execute("return v==nil and factorial==nil").value(), "true");
}
