cmake_minimum_required(VERSION 3.20)

project(ChatServer LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

if(NOT MSVC)
    message(FATAL_ERROR "UUchat server code requires MSVC; select the matching Visual Studio generator")
endif()

# 与 GateServer 使用相同的编译器和 Boost 头文件，中文注释按 UTF-8 解析。
add_compile_options(/utf-8)

set(UUCHAT_BOOST_ROOT "" CACHE PATH
    "Boost 1.91.0 source root")
set(UUCHAT_JSON_INCLUDE_DIR "" CACHE PATH
    "Directory containing nlohmann/json.hpp")
set(UUCHAT_VCPKG_ROOT "" CACHE PATH
    "vcpkg root containing the existing x64-windows packages")
foreach(required_path IN ITEMS UUCHAT_BOOST_ROOT UUCHAT_JSON_INCLUDE_DIR UUCHAT_VCPKG_ROOT)
    if("${${required_path}}" STREQUAL "")
        message(FATAL_ERROR "Set -D${required_path}=... to the dependency location on this computer")
    endif()
endforeach()
list(PREPEND CMAKE_PREFIX_PATH "${UUCHAT_VCPKG_ROOT}/installed/x64-windows")

if(NOT EXISTS "${UUCHAT_BOOST_ROOT}/boost/asio.hpp")
    message(FATAL_ERROR "Boost headers not found: ${UUCHAT_BOOST_ROOT}")
endif()

# 复用 GateServer 的 JSON 头文件；认证模块单独链接已有 Redis 依赖。
if(NOT EXISTS "${UUCHAT_JSON_INCLUDE_DIR}/nlohmann/json.hpp")
    message(FATAL_ERROR "nlohmann/json.hpp not found: ${UUCHAT_JSON_INCLUDE_DIR}")
endif()

add_subdirectory(../common/auth auth)
add_subdirectory(../common/mysql mysql)
find_package(spdlog CONFIG REQUIRED)

add_subdirectory(../common/status status)

add_executable(ChatServer
    include/AsioThreadPool.h
    include/FriendStore.h
    include/LogicContext.h
    include/LogicRouter.h
    include/MessageDispatcher.h
    include/MessageRelay.h
    include/MessageStore.h
    include/SessionLease.h
    include/NodeLease.h
    include/Server.h
    include/Session.h
    include/WriteTransaction.h
    include/UserDirectory.h
    src/AsioThreadPool.cpp
    src/FriendStore.cpp
    src/LogicContext.cpp
    src/LogicRouter.cpp
    src/MessageDispatcher.cpp
    src/MessageRelay.cpp
    src/MessageStore.cpp
    src/SessionLease.cpp
    src/NodeLease.cpp
    src/Server.cpp
    src/Session.cpp
    src/WriteTransaction.cpp
    src/UserDirectory.cpp
    src/main.cpp
)

target_include_directories(ChatServer PRIVATE
    "${CMAKE_CURRENT_SOURCE_DIR}/include"
    "${UUCHAT_BOOST_ROOT}"
    "${UUCHAT_JSON_INCLUDE_DIR}"
)

target_compile_definitions(ChatServer PRIVATE
    BOOST_ERROR_CODE_HEADER_ONLY
    BOOST_SYSTEM_NO_DEPRECATED
    _WIN32_WINNT=0x0601
    NOMINMAX
)

target_link_libraries(ChatServer PRIVATE ws2_32 mswsock)
target_link_libraries(ChatServer PRIVATE spdlog::spdlog_header_only)
target_link_libraries(ChatServer PRIVATE UuchatMysql)
uuchat_link_auth(ChatServer)
uuchat_link_status(ChatServer)

add_library(ChatProtocol STATIC
    include/MessageProtocol.h
    src/MessageProtocol.cpp
)

target_include_directories(ChatProtocol
    PUBLIC
        "${CMAKE_CURRENT_SOURCE_DIR}/include"
)

# Session 使用既有增量解码器，链接库同时取得其 PUBLIC 头文件路径。
target_link_libraries(ChatServer PRIVATE ChatProtocol)

target_compile_definitions(ChatProtocol
    PRIVATE
        _WIN32_WINNT=0x0601
)

add_executable(ChatProtocolTest
    tests/MessageProtocolTest.cpp
)

target_link_libraries(ChatProtocolTest PRIVATE ChatProtocol)

enable_testing()
add_test(NAME ChatProtocolTest COMMAND ChatProtocolTest)
