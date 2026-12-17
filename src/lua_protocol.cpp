#include "llm/lua_protocol.hpp"
#include <stdexcept>
#include <utility>

namespace llm {
using Json = nlohmann::json;
using Mode = app::ToolMode;

namespace {
constexpr auto description = "Execute one Lua 5.4 script in the persistent agent VM.";

std::string stringField(const Json &obj, const char *key) {
    const auto it = obj.find(key);
    return it == obj.end() || it->is_null() ? std::string{} : it->get<std::string>();
}

void setOnce(std::string &field, const std::string &value) {
    if (value.empty()) return;
    if (!field.empty() && field != value)
        throw std::runtime_error("Conflicting streamed tool call metadata");
    field = value;
}

Json declaration(Mode mode) {
    if (mode == Mode::ChatFunction) {
        Json params = {{"type", "object"}, {"required", {"code"}},
                       {"properties", {{"code", {{"type", "string"}}}}},
                       {"additionalProperties", false}};
        return {{"type", "function"}, {"function", {{"name", "lua"},
                 {"description", description}, {"parameters", params}}}};
    }
    Json tool = {{"name", "lua"}, {"description", description},
                 {"format", {{"type", "text"}}}};
    if (mode == Mode::ChatCustom)
        return {{"type", "custom"}, {"custom", tool}};
    tool["type"] = "custom";
    return tool;
}
} // namespace

Json buildRequest(const app::Options &options, const Json &history) {
    const auto mode = options.tool_mode;
    const bool responses = mode == Mode::Responses;
    Json req = {{"model", options.model}, {"stream", true}};
    if (responses) {
        req["store"] = false;
        req["include"] = {"reasoning.encrypted_content"};
    } else {
        req["stream_options"] = {{"include_usage", true}};
    }
    auto &items = req[responses ? "input" : "messages"] = Json::array();
    if (mode != Mode::Tagged) {
        req["tools"] = Json::array({declaration(mode)});
        req["parallel_tool_calls"] = false;
    }

    // Keep the cache aligned with SQLite (one slot per message). Expand
    // protocol items only here. A truncated or interrupted pair must never
    // leave an orphan call or an orphan output in the provider request.
    for (std::size_t i = 0; i < history.size(); ++i) {
        const auto &msg = history[i];
        const auto &role = msg.at("role");
        if (msg.contains("native")) {
            if (role != "assistant" || i + 1 >= history.size()) continue;
            const auto &next = history[i + 1];
            const auto &meta = msg.at("native");
            if (next.at("role") != "tool" || !next.contains("native") ||
                next.at("native").at("call_id") != meta.at("call_id"))
                continue;
            ++i;
            if (meta.at("mode") != static_cast<int>(mode)) {
                // A restored session may have changed providers.
                items.push_back({{"role","assistant"},{"content",msg.at("content")}});
                items.push_back({{"role","user"},{"content","Previous Lua result: " +
                    next.at("content").get<std::string>()}});
            } else if (responses) {
                for (const auto &item : meta.at("output")) items.push_back(item);
                items.push_back({{"type","custom_tool_call_output"},
                                 {"call_id",meta.at("call_id")},{"output",next.at("content")}});
            } else {
                items.push_back(meta.at("output"));
                items.push_back({{"role","tool"},{"tool_call_id",meta.at("call_id")},
                                 {"content",next.at("content")}});
            }
        } else if (mode != Mode::Tagged && role == "tool") {
            items.push_back({{"role","user"},{"content","Previous Lua result: " +
                msg.at("content").get<std::string>()}});
        } else {
            items.push_back(msg);
        }
    }
    return req;
}

std::string LuaStream::append(const Json &chunk) {
    if (mode_ == Mode::Responses) {
        const auto event = chunk.at("type").get<std::string>();
        if (event == "response.output_text.delta" || event == "response.refusal.delta") {
            auto piece = chunk.at("delta").get<std::string>();
            reply_.text += piece;
            return piece;
        }
        if (event == "response.custom_tool_call_input.delta")
            return chunk.at("delta").get<std::string>();
        if (event != "response.completed") return {};
        // Deltas are only for display. The terminal snapshot is authoritative,
        // including any reasoning items preceding the custom tool call.
        const auto &response = chunk.at("response");
        if (response.at("status") != "completed" || !response.at("output").is_array())
            throw std::runtime_error("Incomplete Responses snapshot");
        reply_.output = response.at("output");
        reply_.text.clear();
        for (const auto &item : reply_.output) {
            const auto &kind = item.at("type");
            if (kind == "message") {
                for (const auto &part : item.at("content"))
                    reply_.text += stringField(part, "text") + stringField(part, "refusal");
            } else if (kind == "custom_tool_call") {
                if (saw_call_ || item.at("name") != "lua" ||
                    item.value("status", "completed") != "completed")
                    throw std::runtime_error("Expected a single complete Lua call");
                saw_call_ = true;
                reply_.call_id = item.at("call_id").get<std::string>();
                reply_.code = item.at("input").get<std::string>();
            } else if (kind != "reasoning") {
                throw std::runtime_error("Unexpected Responses output item");
            }
        }
        reply_.completed = true;
        return {};
    }

    if (!chunk.contains("choices") || chunk.at("choices").empty()) return {};
    const auto &choice = chunk.at("choices").at(0);
    setOnce(finish_reason_, stringField(choice, "finish_reason"));
    if (!choice.contains("delta")) return {};
    const auto &delta = choice.at("delta");
    auto piece = stringField(delta, "content");
    reply_.text += piece;
    if (mode_ == Mode::Tagged || !delta.contains("tool_calls")) return piece;
    for (const auto &call : delta.at("tool_calls")) {
        if (call.at("index") != 0)
            throw std::runtime_error("Parallel Lua calls are disabled");
        saw_call_ = true;
        setOnce(reply_.call_id, stringField(call, "id"));
        setOnce(type_, stringField(call, "type"));
        const bool fn = mode_ == Mode::ChatFunction;
        const char *key = fn ? "function" : "custom";
        if (!call.contains(key)) continue;
        const auto &payload = call.at(key);
        setOnce(name_, stringField(payload, "name"));
        auto fragment = stringField(payload, fn ? "arguments" : "input");
        input_ += fragment;
        piece += fragment;
    }
    return piece;
}

ModelReply LuaStream::finish() {
    if (mode_ == Mode::Responses) {
        if (!reply_.completed) throw std::runtime_error("Missing response.completed");
    } else {
        if (saw_call_) {
            const bool fn = mode_ == Mode::ChatFunction;
            if (finish_reason_ != "tool_calls" || name_ != "lua" ||
                type_ != (fn ? "function" : "custom"))
                throw std::runtime_error("Invalid or incomplete Lua call");
            reply_.code = fn ? Json::parse(input_).at("code").get<std::string>() : input_;
            Json call = {{"id",reply_.call_id},{"type",type_},
                         {type_,{{"name",name_},{fn ? "arguments" : "input",input_}}}};
            reply_.output = {{"role","assistant"},{"content",reply_.text},
                             {"tool_calls",Json::array({call})}};
        } else if (finish_reason_ != "stop" &&
                   !(mode_ == Mode::Tagged && finish_reason_.empty())) {
            throw std::runtime_error("Incomplete chat response: " + finish_reason_);
        }
        reply_.completed = true;
    }
    if (saw_call_ && (reply_.call_id.empty() || reply_.code.empty()))
        throw std::runtime_error("Missing Lua input or call ID");
    return std::move(reply_);
}
} // namespace llm
