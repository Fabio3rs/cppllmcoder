#include <gtest/gtest.h>
#include "llm/lua_protocol.hpp"
#include "cli_options.hpp"

namespace {
using Mode = app::ToolMode;
using Json = nlohmann::json;

Json chat(Json delta, Json reason = nullptr) {
    Json chunk;
    auto &choice = chunk["choices"][0];
    choice["delta"] = std::move(delta);
    choice["finish_reason"] = std::move(reason);
    return chunk;
}

Json callChunk(std::string type, std::string fragment, bool first) {
    Json call = {{"index",0}};
    if (first) {
        call["id"] = "call_1";
        call["type"] = type;
        call[type]["name"] = "lua";
    }
    call[type][type == "function" ? "arguments" : "input"] = fragment;
    return chat({{"tool_calls",Json::array({call})}});
}

Json historyFor(const llm::ModelReply &reply, Mode mode) {
    return Json::array({
        {{"role","assistant"},{"content",reply.code},
         {"native",{{"mode",static_cast<int>(mode)},{"call_id",reply.call_id},
                    {"output",reply.output}}}},
        {{"role","tool"},{"content","42"},{"native",{{"call_id",reply.call_id}}}}
    });
}

TEST(LuaProtocol, LegacyHasNoNativeTools) {
    auto req = llm::buildRequest({}, Json::array());
    EXPECT_FALSE(req.contains("tools"));
    EXPECT_TRUE(req.at("messages").empty());
    llm::LuaStream stream(Mode::Tagged);
    stream.append(chat({{"content","<code>return 42</code>"}}));
    EXPECT_EQ(stream.finish().text,"<code>return 42</code>");
}

TEST(LuaProtocol, ChatFragmentsAndUsageOnlyChunk) {
    for (auto mode : {Mode::ChatCustom, Mode::ChatFunction}) {
        app::Options opts;
        opts.tool_mode = mode;
        llm::LuaStream stream(mode);
        bool fn = mode == Mode::ChatFunction;
        std::string type = fn ? "function" : "custom";
        stream.append(callChunk(type, fn ? R"({"code":"return )" : "return ", true));
        stream.append(callChunk(type, fn ? R"(42"})" : "42", false));
        stream.append(chat(Json::object(), "tool_calls"));
        stream.append({{"choices",Json::array()}});
        auto reply = stream.finish();
        ASSERT_EQ(reply.code, "return 42");
        auto req = llm::buildRequest(opts, historyFor(reply,mode));
        EXPECT_EQ(req.at("tools")[0].at("type"),type);
        EXPECT_EQ(req.at("messages")[0].at("tool_calls")[0].at("id"),"call_1");
        EXPECT_EQ(req.at("messages")[1].at("tool_call_id"),"call_1");
    }
}

TEST(LuaProtocol, ResponsesUsesFinalSnapshotAndReplaysReasoning) {
    app::Options opts;
    opts.tool_mode = Mode::Responses;
    llm::LuaStream stream(opts.tool_mode);
    EXPECT_EQ(stream.append({{"type","response.custom_tool_call_input.delta"},
                             {"delta","return 42"}}), "return 42");
    stream.append({{"type","response.custom_tool_call_input.done"},{"input","return 42"}});
    auto event = Json::parse(R"({"type":"response.completed","response":{
        "status":"completed","output":[{"type":"reasoning","encrypted_content":"opaque"},
        {"type":"custom_tool_call","id":"ct_1","call_id":"call_1",
         "name":"lua","input":"return 42"}]}})");
    stream.append(event);
    auto result = stream.finish();
    EXPECT_EQ(result.code,"return 42");
    auto history = historyFor(result,opts.tool_mode);
    auto req = llm::buildRequest(opts,history);
    ASSERT_FALSE(req.contains("messages"));
    EXPECT_FALSE(req.contains("stream_options"));
    EXPECT_EQ(req["input"][0]["encrypted_content"],"opaque");
    EXPECT_EQ(req["input"][2]["type"],"custom_tool_call_output");
    EXPECT_EQ(req["input"][2]["call_id"],"call_1");
    EXPECT_EQ(req["input"][2]["output"],"42");
    history.erase(0);
    EXPECT_TRUE(llm::buildRequest(opts,history)["input"].empty());
}

TEST(LuaProtocol, PartialCallsAreNeverExecutable) {
    llm::LuaStream chat_stream(Mode::ChatCustom);
    chat_stream.append(callChunk("custom","return 42",true));
    chat_stream.append(chat(Json::object(),"length"));
    EXPECT_THROW(chat_stream.finish(),std::runtime_error);
    llm::LuaStream stream(Mode::Responses);
    stream.append({{"type","response.custom_tool_call_input.done"},{"input","return 42"}});
    EXPECT_THROW(stream.finish(),std::runtime_error);
}

TEST(LuaProtocol, NativeTextIsNeverParsedAsCode) {
    llm::LuaStream stream(Mode::ChatCustom);
    stream.append(chat({{"content","<code>return 42</code>"}},"stop"));
    EXPECT_TRUE(stream.finish().code.empty());
}

TEST(LuaProtocol, ModeFlag) {
    auto parser = app::create_parser();
    char program[] = "agent", flag[] = "--tool-mode", value[] = "responses";
    char *args[] = {program,flag,value};
    auto result = parser.parse(3,args);
    ASSERT_TRUE(result.config);
    EXPECT_EQ(result.config->tool_mode,Mode::Responses);
}
} // namespace
