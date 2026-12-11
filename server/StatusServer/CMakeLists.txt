cmake_minimum_required(VERSION 3.20)

project(StatusServer LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

if(NOT MSVC)
    message(FATAL_ERROR "UUchat server code requires MSVC; select a Visual Studio generator")
endif()

add_compile_options(/utf-8)

set(UUCHAT_GRPC_SOURCE_ROOT "" CACHE PATH
    "gRPC source tree containing headers")
set(UUCHAT_GRPC_BUILD_ROOT "" CACHE PATH
    "MSVC gRPC build tree containing Release libraries")
set(UUCHAT_VCPKG_ROOT "" CACHE PATH
    "vcpkg root containing the x64-windows packages")
set(UUCHAT_PROTOC "" CACHE FILEPATH "Protocol Buffers compiler")
set(UUCHAT_GRPC_CPP_PLUGIN "" CACHE FILEPATH "gRPC C++ code generation plugin")
if(NOT UUCHAT_PROTOC)
    set(UUCHAT_PROTOC "${UUCHAT_GRPC_BUILD_ROOT}/third_party/protobuf/Release/protoc.exe")
endif()
if(NOT UUCHAT_GRPC_CPP_PLUGIN)
    set(UUCHAT_GRPC_CPP_PLUGIN "${UUCHAT_GRPC_BUILD_ROOT}/Release/grpc_cpp_plugin.exe")
endif()
foreach(required_path IN ITEMS UUCHAT_GRPC_SOURCE_ROOT UUCHAT_GRPC_BUILD_ROOT UUCHAT_VCPKG_ROOT)
    if("${${required_path}}" STREQUAL "")
        message(FATAL_ERROR "Set -D${required_path}=... to the dependency location on this computer")
    endif()
endforeach()
if(NOT EXISTS "${UUCHAT_PROTOC}" OR NOT EXISTS "${UUCHAT_GRPC_CPP_PLUGIN}")
    message(FATAL_ERROR "Check UUCHAT_GRPC_BUILD_ROOT, UUCHAT_PROTOC, and UUCHAT_GRPC_CPP_PLUGIN")
endif()

list(PREPEND CMAKE_PREFIX_PATH "${UUCHAT_VCPKG_ROOT}/installed/x64-windows")
find_package(redis++ CONFIG REQUIRED)
find_package(spdlog CONFIG REQUIRED)
set(UUCHAT_BOOST_ROOT "" CACHE PATH
    "Boost 1.91.0 source root")
if(NOT UUCHAT_BOOST_ROOT)
    message(FATAL_ERROR "Set -DUUCHAT_BOOST_ROOT=... to the Boost include directory")
endif()

set(UUCHAT_PROTO_DIR "${CMAKE_CURRENT_SOURCE_DIR}/../proto")
set(UUCHAT_PROTO_FILE "${UUCHAT_PROTO_DIR}/status.proto")
set(UUCHAT_GENERATED_DIR "${CMAKE_CURRENT_SOURCE_DIR}/../../.work/generated/StatusServer")
set(UUCHAT_GENERATED_PROTO_CC "${UUCHAT_GENERATED_DIR}/status.pb.cc")
set(UUCHAT_GENERATED_PROTO_H "${UUCHAT_GENERATED_DIR}/status.pb.h")
set(UUCHAT_GENERATED_GRPC_CC "${UUCHAT_GENERATED_DIR}/status.grpc.pb.cc")
set(UUCHAT_GENERATED_GRPC_H "${UUCHAT_GENERATED_DIR}/status.grpc.pb.h")

add_custom_command(
    OUTPUT
        "${UUCHAT_GENERATED_PROTO_CC}"
        "${UUCHAT_GENERATED_PROTO_H}"
        "${UUCHAT_GENERATED_GRPC_CC}"
        "${UUCHAT_GENERATED_GRPC_H}"
    COMMAND ${CMAKE_COMMAND} -E make_directory "${UUCHAT_GENERATED_DIR}"
    COMMAND "${UUCHAT_PROTOC}"
        --proto_path="${UUCHAT_PROTO_DIR}"
        --cpp_out="${UUCHAT_GENERATED_DIR}"
        --grpc_out="${UUCHAT_GENERATED_DIR}"
        --plugin=protoc-gen-grpc="${UUCHAT_GRPC_CPP_PLUGIN}"
        "${UUCHAT_PROTO_FILE}"
    DEPENDS "${UUCHAT_PROTO_FILE}"
    COMMENT "Generating Protocol Buffers and gRPC C++ sources for StatusServer"
)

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

add_executable(StatusServer
    src/NodeDirectory.cpp
    src/SessionDirectory.cpp
    src/StatusService.cpp
    src/main.cpp
    "${UUCHAT_GENERATED_PROTO_CC}"
    "${UUCHAT_GENERATED_GRPC_CC}"
)

target_include_directories(StatusServer PRIVATE
    "${UUCHAT_BOOST_ROOT}"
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
    "${UUCHAT_VCPKG_ROOT}/installed/x64-windows/include"
)

target_compile_definitions(StatusServer PRIVATE NOMINMAX _WIN32_WINNT=0x0601
    BOOST_ERROR_CODE_HEADER_ONLY BOOST_SYSTEM_NO_DEPRECATED)
target_link_libraries(StatusServer PRIVATE
    spdlog::spdlog_header_only
    redis++::redis++
    ${UUCHAT_GRPC_RELEASE_LIBS}
    ${UUCHAT_GRPC_SYSTEM_LIBS}
)

add_custom_command(TARGET StatusServer POST_BUILD
    COMMAND ${CMAKE_COMMAND} -E copy_if_different
        "${UUCHAT_VCPKG_ROOT}/installed/x64-windows/bin/redis++.dll"
        "$<TARGET_FILE_DIR:StatusServer>/redis++.dll"
    COMMAND ${CMAKE_COMMAND} -E copy_if_different
        "${UUCHAT_VCPKG_ROOT}/installed/x64-windows/bin/hiredis.dll"
        "$<TARGET_FILE_DIR:StatusServer>/hiredis.dll"
)
