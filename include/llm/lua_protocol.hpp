#pragma once

#include "options.hpp"
#include <nlohmann/json.hpp>
#include <string>

namespace llm {

struct ModelReply {
    std::string text;
    std::string code;
    std::string call_id;
    // Exact assistant message or Responses output items for local replay.
    nlohmann::json output;
    bool completed = false;
};

// One instance per HTTP attempt. Never execute code from a delta.
class LuaStream {
  public:
    explicit LuaStream(app::ToolMode mode) : mode_(mode) {}
    std::string append(const nlohmann::json &chunk);
    ModelReply finish();

  private:
    app::ToolMode mode_;
    ModelReply reply_;
    std::string name_, type_, input_, finish_reason_;
    bool saw_call_ = false;
};

nlohmann::json buildRequest(const app::Options &options,
                            const nlohmann::json &history);

} // namespace llm
