cmake_minimum_required(VERSION 3.28)
project(cppllmcoder C CXX)

set(CMAKE_CXX_STANDARD 23)
set(CMAKE_C_STANDARD 23)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)

set(CMAKE_CXX_EXTENSIONS ON)
set(CMAKE_C_EXTENSIONS ON)

if (CMAKE_BUILD_TYPE STREQUAL "Debug")
    set(SHOULD_ENABLE_SANITIZERS ON)
else()
    set(SHOULD_ENABLE_SANITIZERS OFF)
endif()

option(ENABLE_TESTS "Enable tests" ON)
option(ENABLE_SANITIZERS "Enable sanitizers" ${SHOULD_ENABLE_SANITIZERS})

# Dependências
find_package(SQLite3 REQUIRED)
find_package(Lua 5.4 REQUIRED)
option(ENABLE_MCP "Enable the Linux MCP stdio client" OFF)
option(ENABLE_MCP_HTTP "Also enable MCP Streamable HTTP" OFF)
if(ENABLE_MCP_HTTP)
    set(ENABLE_MCP ON)
endif()
if(ENABLE_MCP)
    if(NOT CMAKE_SYSTEM_NAME STREQUAL "Linux")
        message(FATAL_ERROR "The MCP process adapter requires Linux")
    endif()
    option(FETCH_MCP "Build the pinned libmcp-cxx revision from source" OFF)
    if(FETCH_MCP)
        if(CMAKE_VERSION VERSION_LESS 3.25)
            message(FATAL_ERROR "FETCH_MCP requires CMake 3.25 or newer")
        endif()
        include(FetchContent)
        FetchContent_Declare(mcp_cpp
            GIT_REPOSITORY https://github.com/Fabio3rs/libmcp-cxx.git
            GIT_TAG b927ae5fd455c568efc7e941e2938c993b79dbed
            SYSTEM
        )
        set(MCP_ENABLE_HTTP ${ENABLE_MCP_HTTP})
        FetchContent_MakeAvailable(mcp_cpp)
    elseif(ENABLE_MCP_HTTP)
        find_package(mcp_cpp CONFIG REQUIRED COMPONENTS stdio http)
    else()
        find_package(mcp_cpp CONFIG REQUIRED COMPONENTS stdio)
    endif()
endif()

set(SOL2_TESTS OFF CACHE BOOL "" FORCE)
set(SOL2_EXAMPLES OFF CACHE BOOL "" FORCE)
set(SOL2_INTEROP_EXAMPLES OFF CACHE BOOL "" FORCE)
set(SOL2_DYNAMIC_LOADING_EXAMPLES OFF CACHE BOOL "" FORCE)
set(SOL2_SINGLE OFF CACHE BOOL "" FORCE)
set(SOL2_DOCS OFF CACHE BOOL "" FORCE)
set(SOL2_ENABLE_INSTALL OFF CACHE BOOL "" FORCE)
# set(FTXUI_BUILD_EXAMPLES ON CACHE BOOL "" FORCE)

set(FTXUI_ENABLE_INSTALL OFF CACHE BOOL "" FORCE)

add_subdirectory(vendor/sol2 SYSTEM)
add_subdirectory(vendor/openai-cpp SYSTEM)
add_subdirectory(vendor/FTXUI SYSTEM)
add_subdirectory(vendor/utf8proc SYSTEM)
include("vendor/cmake/build_sqlite-vec.cmake")

if (${CMAKE_CXX_COMPILER_ID} STREQUAL "GNU")
    message(STATUS "Setting G++ flags")
    add_compile_options(-Wall -Werror -Wextra -Wformat-security -Wconversion -Wsign-conversion -Wno-gnu -Wno-gnu-statement-expression)
elseif (${CMAKE_CXX_COMPILER_ID} STREQUAL "MSVC")
    message(STATUS "Setting MSVC flags")
    add_compile_options(/W4 /WX)
elseif (${CMAKE_CXX_COMPILER_ID} STREQUAL "Clang")
    message(STATUS "Setting Clang flags")
    add_compile_options(-Werror -Weverything -Wno-c++98-compat -Wno-c++98-compat-pedantic -Wno-padded -Wno-global-constructors -Wno-switch-default -Wno-unreachable-code-return -Wno-ctad-maybe-unsupported -Wno-exit-time-destructors -Wno-weak-vtables -Wno-documentation -Wno-documentation-unknown-command)
endif()

if(ENABLE_TESTS)
    include(CTest)
    enable_testing()
    find_package(GTest QUIET)
    if(GTest_FOUND)
        message(STATUS "GTest found, enabling tests")
        include(GoogleTest)
    else()
        message(WARNING "GTest not found, tests will be disabled. Install GTest to enable testing.")
        set(ENABLE_TESTS OFF)
    endif()
endif()

if(ENABLE_SANITIZERS)
    # Common sanitizer flags for better security and debugging
    message(STATUS "Enabling sanitizers")
    set(SANITIZER_FLAGS
        -fno-omit-frame-pointer
        -fsanitize=address
        -fsanitize=alignment
        -fsanitize=bool
        -fsanitize=bounds
        -fsanitize=enum
        -fsanitize=float-cast-overflow
        -fsanitize=float-divide-by-zero
        -fsanitize=integer-divide-by-zero
        -fsanitize=leak
        -fsanitize=nonnull-attribute
        -fsanitize=pointer-compare
        -fsanitize=pointer-overflow
        -fsanitize=pointer-subtract
        -fsanitize=return
        -fsanitize=returns-nonnull-attribute
        -fsanitize=shift
        -fsanitize=signed-integer-overflow
        -fsanitize=undefined
        -fsanitize=unreachable
        -fsanitize=vla-bound
        -fsanitize=vptr
        -g
    )
    
    add_compile_options(${SANITIZER_FLAGS})
    add_link_options(${SANITIZER_FLAGS})

    if (${CMAKE_CXX_COMPILER_ID} STREQUAL "Clang")
        message(STATUS "Setting Clang-specific sanitizer flags")
        add_compile_options(-fsanitize=implicit-conversion -fsanitize=unsigned-integer-overflow)
        add_link_options(-fsanitize=implicit-conversion -fsanitize=unsigned-integer-overflow)
    endif()
endif()

# Add the include directory.
include_directories(include)

# Enable precompiled headers if supported
if(CMAKE_VERSION VERSION_GREATER_EQUAL "3.16")
    # Modern CMake precompiled header support
    set(PCH_HEADER "include/stdafx.hpp")
    if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/${PCH_HEADER}")
        message(STATUS "Using precompiled header: ${PCH_HEADER}")
        # We'll set this after creating the targets
    endif()
endif()

# Function to filter out excluded files.
function(filter_out excluded output)
    set(result "")
    foreach(file ${${output}})
        if(NOT "${file}" IN_LIST ${excluded})
            list(APPEND result ${file})
        endif()
    endforeach()
    set(${output} "${result}" PARENT_SCOPE)
endfunction()

# Gather all source files.
file(GLOB_RECURSE SOURCES "${CMAKE_CURRENT_SOURCE_DIR}/src/*.cpp")
set(EXCLUDE_FILES "${CMAKE_CURRENT_SOURCE_DIR}/src/main.cpp")
filter_out(EXCLUDE_FILES SOURCES)

message(STATUS "Sources: ${SOURCES}")

add_library(cppllmcoder_lib STATIC ${SOURCES})
target_include_directories(cppllmcoder_lib SYSTEM PUBLIC ${LUA_INCLUDE_DIR})
target_link_libraries(cppllmcoder_lib PUBLIC SQLite::SQLite3 sqlite_vec ${LUA_LIBRARIES} sol2::sol2 openai-cpp ftxui::screen
    ftxui::dom
    ftxui::component
    utf8proc
)
if(ENABLE_MCP)
    # Keep nlohmann::json ABI consistent across consumers of agent.hpp.
    target_link_libraries(cppllmcoder_lib PUBLIC mcp::stdio)
    target_compile_definitions(cppllmcoder_lib PUBLIC CPPLLMCODER_MCP)

    if(ENABLE_MCP_HTTP)
        target_link_libraries(cppllmcoder_lib PUBLIC mcp::http)
        target_compile_definitions(cppllmcoder_lib PUBLIC CPPLLMCODER_MCP_HTTP)
    endif()

    add_executable(mcp_calculator examples/mcp_calculator.cpp)
    target_link_libraries(mcp_calculator PRIVATE mcp::stdio)
    if(ENABLE_MCP_HTTP)
        target_link_libraries(mcp_calculator PRIVATE mcp::http)
        target_compile_definitions(mcp_calculator PRIVATE CPPLLMCODER_MCP_HTTP)
    endif()
    add_executable(mcp_lua examples/mcp_lua.cpp)
    target_link_libraries(mcp_lua PRIVATE cppllmcoder_lib)
    add_dependencies(mcp_lua mcp_calculator)
endif()
add_executable(cppllmcoder "src/main.cpp")
target_link_libraries(cppllmcoder cppllmcoder_lib)

# Set up precompiled headers if supported and available
if(CMAKE_VERSION VERSION_GREATER_EQUAL "3.16" AND EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/include/stdafx.hpp")
    target_precompile_headers(cppllmcoder_lib PRIVATE "include/stdafx.hpp")
    target_precompile_headers(cppllmcoder REUSE_FROM cppllmcoder_lib)
    message(STATUS "Precompiled headers enabled for faster compilation")
endif()

if(ENABLE_TESTS AND GTest_FOUND)
    add_subdirectory(tests)
endif()
