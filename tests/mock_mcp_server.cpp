#include <iostream>
#include <nlohmann/json.hpp>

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
            result["structuredContent"] = params.at("arguments");
            result["isError"] = params.at("arguments").value("fail", false);
        } else {
            return 2;
        }
        std::cout << Json{{"jsonrpc", "2.0"},
                          {"id", request.at("id")},
                          {"result", result}}
                  << std::endl;
    }
}
