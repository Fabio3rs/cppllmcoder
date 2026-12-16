#include <iostream>
#include <nlohmann/json.hpp>
#include <unistd.h>

int main() {
    using Json = nlohmann::json;
    std::string line;
    while (std::getline(std::cin, line)) {
        const auto request = Json::parse(line);
        if (!request.contains("id"))
            continue;
        Json result;
        const auto &method = request.at("method");
        if (method == "initialize") {
            result = {{"protocolVersion", "2025-11-25"},
                      {"capabilities", {{"tools", Json::object()}}},
                      {"serverInfo", {{"name", "fixture"}, {"version", "1"}}}};
        } else if (method == "tools/list") {
            const bool first =
                !request.value("params", Json::object()).contains("cursor");
            Json tool = {{"name", first ? "echo" : "test.with-dots"},
                         {"inputSchema", {{"type", "object"}}}};
            result["tools"] = Json::array({tool});
            if (first)
                result["nextCursor"] = "page2";
        } else if (method == "tools/call") {
            const auto &params = request.at("params");
            result["content"] =
                Json::array({{{"type", "text"}, {"text", params.at("name")}}});
            const auto &args = params.at("arguments");
            if (args.value("rpc_error", false)) {
                Json error = {{"code", -32602},
                              {"message", "Invalid input"},
                              {"data", {{"field", "count"}}}};
                std::cout << Json{{"jsonrpc", "2.0"},
                                  {"id", request.at("id")},
                                  {"error", error}}
                          << std::endl;
                continue;
            }
            if (!args.value("text_only", false))
                result["structuredContent"] = args;
            if (args.value("include_pid", false))
                result["structuredContent"]["pid"] = getpid();
            if (args.value("multiple", false))
                result["content"].push_back(
                    {{"type", "text"}, {"text", "second"}});
            result["isError"] = args.value("fail", false);
        } else {
            return 2;
        }
        std::cout << Json{{"jsonrpc", "2.0"},
                          {"id", request.at("id")},
                          {"result", result}}
                  << std::endl;
    }
}
