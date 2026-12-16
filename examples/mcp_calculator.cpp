#include <cmath>
#include <expected>
#include <mcp/stdio.hpp>
#ifdef CPPLLMCODER_MCP_HTTP
#include <charconv>
#include <iostream>
#include <mcp/http.hpp>
#endif

struct DivisionByZero {};

template <> struct mcp::tool_error_traits<DivisionByZero> {
    static std::string message(DivisionByZero) { return "Division by zero"; }
    static mcp::ToolErrorDetails details(DivisionByZero) {
        return {"division_by_zero", "/b", {{"divisor", 0}}};
    }
};

namespace {
double checked(double value) {
    if (!std::isfinite(value))
        throw mcp::ToolError("Non-finite result");
    return value;
}
} // namespace

#ifdef CPPLLMCODER_MCP_HTTP
int main(int argc, char **argv) {
#else
int main() {
#endif
    auto server = std::make_shared<mcp::Server>("calculator", "1.0");
    server->tool("add", "Return a + b", mcp::args("a", "b"),
                 [](double a, double b) { return checked(a + b); });
    server->tool("subtract", "Return a - b", mcp::args("a", "b"),
                 [](double a, double b) { return checked(a - b); });
    server->tool("multiply", "Return a * b", mcp::args("a", "b"),
                 [](double a, double b) { return checked(a * b); });
    server->tool(
        "divide", "Return a / b", mcp::args("a", "b"),
        [](double a, double b) -> std::expected<double, DivisionByZero> {
            if (b == 0)
                return std::unexpected(DivisionByZero{});
            return checked(a / b);
        });
#ifdef CPPLLMCODER_MCP_HTTP
    if (argc != 1) {
        int port = 0;
        const std::string_view arg = argv[argc - 1];
        const auto [end, ec] = std::from_chars(arg.begin(), arg.end(), port);
        if (argc != 3 || std::string_view(argv[1]) != "--http" ||
            ec != std::errc{} || end != arg.end() || port < 0 || port > 65535) {
            std::cerr << "Usage: mcp_calculator [--http PORT]\n";
            return 2;
        }
        httplib::Server http;
        http.set_tcp_nodelay(true);
        mcp::HttpOptions options;
        options.access = mcp::HttpOptions::Access::InsecureLocalDevelopment;
        mcp::HttpTransport transport(server, options);
        transport.mount(http);
        if (port == 0)
            port = http.bind_to_any_port("127.0.0.1");
        else if (!http.bind_to_port("127.0.0.1", port))
            port = -1;
        if (port <= 0) {
            std::cerr << "Could not bind calculator to loopback\n";
            return 1;
        }
        std::cerr << "http://127.0.0.1:" << port << "/mcp" << std::endl;
        return http.listen_after_bind() ? 0 : 1;
    }
#endif
    return mcp::run_stdio(*server);
}
