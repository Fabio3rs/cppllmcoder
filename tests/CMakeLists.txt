
add_executable(cppllmcoder_tests
    test.cpp
    test_agent_tool_parse.cpp
    test_tool_registry.cpp
    test_lua_context.cpp
    test_schema.cpp
    test_session.cpp
    test_sqlite3raii.cpp
    test_brain_store.cpp
    test_chat_stream.cpp
    test_lua_protocol.cpp
    test_cockpit.cpp
    test_agent_run_step.cpp
    test_fs_tools.cpp
    test_db_tools.cpp
    test_utf8_text.cpp
    test_retry_policy.cpp
    test_agent_driver.cpp
    test_agent_runtime.cpp
)
target_compile_definitions(cppllmcoder_tests PRIVATE "CMAKE_SOURCE_DIR=\"${CMAKE_SOURCE_DIR}\"")
target_link_libraries(cppllmcoder_tests cppllmcoder_lib GTest::GTest GTest::Main)
# Use the SDK's httplib consistently across all translation units in HTTP builds.
if(NOT ENABLE_MCP_HTTP)
    target_include_directories(cppllmcoder_tests SYSTEM PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR}/vendor/cpp-httplib
    )
endif()
# Mock server for OpenAI-compatible endpoints (chat, embeddings, models)
target_sources(cppllmcoder_tests PRIVATE
    mock_openai_server.cpp
)
# Keeping cpp-httplib header-only for now to avoid optional TLS/zip deps; if we need
# those features later, swap this for add_subdirectory(vendor/cpp-httplib) and link
# httplib::httplib.
gtest_discover_tests(cppllmcoder_tests TEST_LIST allTests PROPERTIES
    ENVIRONMENT "LSAN_OPTIONS=detect_leaks=0:suppressions=${CMAKE_SOURCE_DIR}/lsan.supp"
    DISCOVERY_MODE PRE_TEST)

if(ENABLE_MCP)
    add_executable(mock_mcp_server mock_mcp_server.cpp)
    target_link_libraries(mock_mcp_server PRIVATE mcp::stdio)
    target_sources(cppllmcoder_tests PRIVATE test_mcp_tools.cpp)
    target_compile_definitions(cppllmcoder_tests PRIVATE
        MCP_CALCULATOR="$<TARGET_FILE:mcp_calculator>"
        MOCK_MCP_SERVER="$<TARGET_FILE:mock_mcp_server>")
    add_dependencies(cppllmcoder_tests mock_mcp_server mcp_calculator)
endif()
