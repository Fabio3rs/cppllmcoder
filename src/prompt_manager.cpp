#include "prompt_manager.hpp"
#include "agent.hpp"
#include <format>

std::string DefaultPromptManager::buildSystemPrompt(
    const Agent &agent) const {
    std::string_view head =
        R"(You are CPP-LLM-CODER. Use one Lua 5.4 block for related calls. Only return what the user needs.
Lua globals persist across blocks and turns of this live agent. Use local for temporary values. Restoring a session resumes the last available Lua checkpoint.
vm.stats() reports this block’s instructions, interval, memory (bytes), tool_calls and elapsed_us. vm.instructions() returns the sampled count.
Multiple returns become a JSON array. Return nil, "message" to report failure.
)";
    std::string_view tools_available = "Tools available (Lua functions):\n";

    auto chosen_tools = agent.get_tool_registry()->topKDocs("", 16);

    std::string prompt;
    prompt.reserve(head.size() + tools_available.size() +
                   chosen_tools.size() * 64);

    prompt = head;
    const auto mode = agent.get_options().tool_mode;
    if (mode == app::ToolMode::Tagged) {
        prompt += "<code>\n  local files = fs.ls(\".\")\n  return files[1]\n</code>\n\n";
    } else {
        prompt += "Call the single lua tool to execute code. The functions "
                  "below are available inside Lua. Use ordinary assistant text "
                  "for the final answer. Do not wrap code in tags or fences.\n";
        prompt += mode == app::ToolMode::ChatFunction
                      ? "Supply the Lua source in the code string argument.\n"
                      : "Send raw Lua source as the entire tool input.\n";
    }

    if (chosen_tools.size() > 0) {
        prompt += tools_available;
    }

    for (const auto &tool : chosen_tools) {
        prompt += tool.signature + " -- " + tool.brief + "\n";
    }

    if (mode == app::ToolMode::Tagged && !agent.get_options().supports_tool_role) {
        prompt +=
            std::format("\n{}\n{}\n{}", TOOL_RESPONSE_TAG_OPEN,
                        "The automated tool response will be inside this tags.",
                        TOOL_RESPONSE_TAG_CLOSE);
    }

    if (mode == app::ToolMode::Tagged)
        prompt += "\nNOTE: if DB is available, the runtime system will inject "
              "<id></id> on the end of the messages, for future tracking.\n";

    return prompt;
}
