cmake_minimum_required(VERSION 3.20)

project(GateServer LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

if(NOT MSVC)
    message(FATAL_ERROR "UUchat server code requires MSVC; select a Visual Studio generator")
endif()

if(MSVC)
    # 源码含中文注释，MSVC 默认按系统代码页解析会导致语法错误。
    add_compile_options(/utf-8)
endif()

set(UUCHAT_BOOST_ROOT "" CACHE PATH
    "Boost 1.91.0 source root")
set(UUCHAT_JSON_INCLUDE_DIR "" CACHE PATH
    "Directory containing nlohmann/json.hpp")
set(UUCHAT_VCPKG_ROOT "" CACHE PATH
    "vcpkg root containing the x64-windows packages")
set(UUCHAT_GRPC_SOURCE_ROOT "" CACHE PATH
    "gRPC source tree containing headers")
set(UUCHAT_GRPC_BUILD_ROOT "" CACHE PATH
    "MSVC gRPC build tree containing Release libraries")
set(UUCHAT_PROTOC "" CACHE FILEPATH "Protocol Buffers compiler")
set(UUCHAT_GRPC_CPP_PLUGIN "" CACHE FILEPATH "gRPC C++ code generation plugin")

if(NOT UUCHAT_PROTOC)
    set(UUCHAT_PROTOC "${UUCHAT_GRPC_BUILD_ROOT}/third_party/protobuf/Release/protoc.exe")
endif()
if(NOT UUCHAT_GRPC_CPP_PLUGIN)
    set(UUCHAT_GRPC_CPP_PLUGIN "${UUCHAT_GRPC_BUILD_ROOT}/Release/grpc_cpp_plugin.exe")
endif()
foreach(required_path IN ITEMS UUCHAT_BOOST_ROOT UUCHAT_JSON_INCLUDE_DIR UUCHAT_VCPKG_ROOT
        UUCHAT_GRPC_SOURCE_ROOT UUCHAT_GRPC_BUILD_ROOT)
    if("${${required_path}}" STREQUAL "")
        message(FATAL_ERROR "Set -D${required_path}=... to the dependency location on this computer")
    endif()
endforeach()
if(NOT EXISTS "${UUCHAT_PROTOC}" OR NOT EXISTS "${UUCHAT_GRPC_CPP_PLUGIN}")
    message(FATAL_ERROR "Check UUCHAT_GRPC_BUILD_ROOT, UUCHAT_PROTOC, and UUCHAT_GRPC_CPP_PLUGIN")
endif()
list(PREPEND CMAKE_PREFIX_PATH "${UUCHAT_VCPKG_ROOT}/installed/x64-windows")

set(UUCHAT_PROTO_DIR "${CMAKE_CURRENT_SOURCE_DIR}/../proto")
set(UUCHAT_PROTO_FILE "${UUCHAT_PROTO_DIR}/varify.proto")
set(UUCHAT_USER_PROTO_FILE "${UUCHAT_PROTO_DIR}/user.proto")
set(UUCHAT_GENERATED_DIR "${CMAKE_CURRENT_SOURCE_DIR}/../../.work/generated/GateServer")
set(UUCHAT_GENERATED_PROTO_CC "${UUCHAT_GENERATED_DIR}/varify.pb.cc")
set(UUCHAT_GENERATED_PROTO_H "${UUCHAT_GENERATED_DIR}/varify.pb.h")
set(UUCHAT_GENERATED_GRPC_CC "${UUCHAT_GENERATED_DIR}/varify.grpc.pb.cc")
set(UUCHAT_GENERATED_GRPC_H "${UUCHAT_GENERATED_DIR}/varify.grpc.pb.h")
set(UUCHAT_GENERATED_USER_PROTO_CC "${UUCHAT_GENERATED_DIR}/user.pb.cc")
set(UUCHAT_GENERATED_USER_PROTO_H "${UUCHAT_GENERATED_DIR}/user.pb.h")
set(UUCHAT_GENERATED_USER_GRPC_CC "${UUCHAT_GENERATED_DIR}/user.grpc.pb.cc")
set(UUCHAT_GENERATED_USER_GRPC_H "${UUCHAT_GENERATED_DIR}/user.grpc.pb.h")

add_custom_command(
    OUTPUT
        "${UUCHAT_GENERATED_PROTO_CC}"
        "${UUCHAT_GENERATED_PROTO_H}"
        "${UUCHAT_GENERATED_GRPC_CC}"
        "${UUCHAT_GENERATED_GRPC_H}"
        "${UUCHAT_GENERATED_USER_PROTO_CC}"
        "${UUCHAT_GENERATED_USER_PROTO_H}"
        "${UUCHAT_GENERATED_USER_GRPC_CC}"
        "${UUCHAT_GENERATED_USER_GRPC_H}"
    COMMAND ${CMAKE_COMMAND} -E make_directory "${UUCHAT_GENERATED_DIR}"
    COMMAND "${UUCHAT_PROTOC}"
        --proto_path="${UUCHAT_PROTO_DIR}"
        --cpp_out="${UUCHAT_GENERATED_DIR}"
        --grpc_out="${UUCHAT_GENERATED_DIR}"
        --plugin=protoc-gen-grpc="${UUCHAT_GRPC_CPP_PLUGIN}"
        "${UUCHAT_PROTO_FILE}"
        "${UUCHAT_USER_PROTO_FILE}"
    DEPENDS "${UUCHAT_PROTO_FILE}" "${UUCHAT_USER_PROTO_FILE}"
    COMMENT "Generating Protocol Buffers and gRPC C++ sources for GateServer"
)

if(NOT EXISTS "${UUCHAT_BOOST_ROOT}/boost/asio.hpp")
    message(FATAL_ERROR "Boost headers not found: ${UUCHAT_BOOST_ROOT}")
endif()

if(NOT EXISTS "${UUCHAT_JSON_INCLUDE_DIR}/nlohmann/json.hpp")
    message(FATAL_ERROR "nlohmann/json.hpp not found: ${UUCHAT_JSON_INCLUDE_DIR}")
endif()

add_subdirectory(../common/auth auth)
add_subdirectory(../common/mysql mysql)
add_subdirectory(../common/status status)

# gRPC 的静态库携带 BoringSSL；隔离在 DLL 中，避免与主程序的 OpenSSL 混用符号。
# VarifyClient 已用 Pimpl 隐藏 gRPC 类型，对外接口不携带 SSL 或生成的协议类型。
add_library(GateVarifyRpc SHARED
    include/VarifyClient.h
    src/VarifyClient.cpp
    ${UUCHAT_GENERATED_PROTO_CC}
    ${UUCHAT_GENERATED_GRPC_CC}
    ${UUCHAT_GENERATED_USER_PROTO_CC}
    ${UUCHAT_GENERATED_USER_GRPC_CC}
)
set_target_properties(GateVarifyRpc PROPERTIES WINDOWS_EXPORT_ALL_SYMBOLS ON)
target_compile_definitions(GateVarifyRpc PRIVATE NOMINMAX _WIN32_WINNT=0x0601)

target_include_directories(GateVarifyRpc
    PRIVATE
        "${CMAKE_CURRENT_SOURCE_DIR}/include"
        "${UUCHAT_GENERATED_DIR}"
        "${UUCHAT_GRPC_SOURCE_ROOT}/include"
        "${UUCHAT_GRPC_SOURCE_ROOT}/third_party/protobuf/src"
        "${UUCHAT_GRPC_SOURCE_ROOT}/third_party/protobuf/third_party/utf8_range"
        "${UUCHAT_GRPC_SOURCE_ROOT}/third_party/abseil-cpp"
        "${UUCHAT_GRPC_SOURCE_ROOT}/third_party/re2"
        "${UUCHAT_GRPC_SOURCE_ROOT}/third_party/address_sorting/include"
        "${UUCHAT_GRPC_SOURCE_ROOT}/third_party/cares/cares/include"
        "${UUCHAT_GRPC_SOURCE_ROOT}/third_party/zlib"
        "${UUCHAT_GRPC_SOURCE_ROOT}/third_party/boringssl-with-bazel/src/include"
)

add_executable(GateServer
    include/const.h
    include/HttpConnection.h
    include/LogicSystem.h
    include/UserStore.h
    include/Server.h
    src/HttpConnection.cpp
    src/LogicSystem.cpp
    src/UserStore.cpp
    src/Server.cpp
    src/main.cpp
)

target_include_directories(GateServer PRIVATE
    "${UUCHAT_BOOST_ROOT}"
    "${CMAKE_CURRENT_SOURCE_DIR}/include"
    "${UUCHAT_JSON_INCLUDE_DIR}"
)

# Boost.System 在当前 Boost 版本中可按头文件方式使用，避免强绑定某个编译器生成的库文件。
target_compile_definitions(GateServer
    PRIVATE
        BOOST_ERROR_CODE_HEADER_ONLY
        BOOST_SYSTEM_NO_DEPRECATED
        _WIN32_WINNT=0x0601
        NOMINMAX
)

if(WIN32)
    target_link_libraries(GateServer PRIVATE ws2_32 mswsock)
endif()

file(GLOB_RECURSE UUCHAT_GRPC_RELEASE_LIBS
    "${UUCHAT_GRPC_BUILD_ROOT}/*.lib")
list(FILTER UUCHAT_GRPC_RELEASE_LIBS INCLUDE REGEX "/Release/")

set(UUCHAT_GRPC_SYSTEM_LIBS
    ws2_32
    crypt32
    advapi32
    iphlpapi
    user32
    secur32
    bcrypt
    rpcrt4
)

target_link_libraries(GateVarifyRpc PRIVATE
    ${UUCHAT_GRPC_RELEASE_LIBS}
    ${UUCHAT_GRPC_SYSTEM_LIBS}
)
target_link_libraries(GateServer PRIVATE GateVarifyRpc UuchatMysql)
uuchat_link_auth(GateServer)
uuchat_link_status(GateServer)

add_custom_command(TARGET GateServer POST_BUILD
    COMMAND ${CMAKE_COMMAND} -E copy_if_different
        "${CMAKE_CURRENT_SOURCE_DIR}/config.ini"
        "$<TARGET_FILE_DIR:GateServer>/config.ini"
)

