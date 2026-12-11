# 与 GateVarifyRpc 一样将 gRPC/BoringSSL 放进 DLL；主程序继续使用 MySQL/OpenSSL。
set(UUCHAT_GRPC_SOURCE_ROOT "" CACHE PATH "gRPC source tree")
set(UUCHAT_GRPC_BUILD_ROOT "" CACHE PATH "MSVC gRPC build tree")
set(UUCHAT_PROTOC "" CACHE FILEPATH "MSVC Protocol Buffers compiler")
set(UUCHAT_GRPC_CPP_PLUGIN "" CACHE FILEPATH "MSVC gRPC C++ code generation plugin")
if(NOT UUCHAT_PROTOC)
    set(UUCHAT_PROTOC "${UUCHAT_GRPC_BUILD_ROOT}/third_party/protobuf/Release/protoc.exe")
endif()
if(NOT UUCHAT_GRPC_CPP_PLUGIN)
    set(UUCHAT_GRPC_CPP_PLUGIN "${UUCHAT_GRPC_BUILD_ROOT}/Release/grpc_cpp_plugin.exe")
endif()
if(NOT UUCHAT_GRPC_SOURCE_ROOT OR NOT UUCHAT_GRPC_BUILD_ROOT)
    message(FATAL_ERROR "Set UUCHAT_GRPC_SOURCE_ROOT and UUCHAT_GRPC_BUILD_ROOT for this computer")
endif()
if(NOT EXISTS "${UUCHAT_PROTOC}" OR NOT EXISTS "${UUCHAT_GRPC_CPP_PLUGIN}")
    message(FATAL_ERROR "Check UUCHAT_GRPC_BUILD_ROOT, UUCHAT_PROTOC, and UUCHAT_GRPC_CPP_PLUGIN")
endif()
set(UUCHAT_STATUS_PROTO "${CMAKE_CURRENT_SOURCE_DIR}/../../proto/status.proto")
set(UUCHAT_STATUS_GENERATED "${CMAKE_CURRENT_SOURCE_DIR}/../../../.work/generated/UuchatStatusRpc")
set(UUCHAT_STATUS_SOURCES
    "${UUCHAT_STATUS_GENERATED}/status.pb.cc"
    "${UUCHAT_STATUS_GENERATED}/status.grpc.pb.cc")
set(UUCHAT_STATUS_HEADERS
    "${UUCHAT_STATUS_GENERATED}/status.pb.h"
    "${UUCHAT_STATUS_GENERATED}/status.grpc.pb.h")
add_custom_command(
    OUTPUT ${UUCHAT_STATUS_SOURCES} ${UUCHAT_STATUS_HEADERS}
    COMMAND ${CMAKE_COMMAND} -E make_directory "${UUCHAT_STATUS_GENERATED}"
    COMMAND "${UUCHAT_PROTOC}"
        --proto_path="${CMAKE_CURRENT_SOURCE_DIR}/../../proto"
        --cpp_out="${UUCHAT_STATUS_GENERATED}"
        --grpc_out="${UUCHAT_STATUS_GENERATED}"
        --plugin=protoc-gen-grpc="${UUCHAT_GRPC_CPP_PLUGIN}"
        "${UUCHAT_STATUS_PROTO}"
    DEPENDS "${UUCHAT_STATUS_PROTO}"
    COMMENT "Generating StatusServer RPC client sources"
)
add_library(UuchatStatusRpc SHARED
    StatusClient.h StatusClient.cpp
    SessionClient.h SessionClient.cpp
    ${UUCHAT_STATUS_SOURCES} ${UUCHAT_STATUS_HEADERS})
set_target_properties(UuchatStatusRpc PROPERTIES WINDOWS_EXPORT_ALL_SYMBOLS ON)
target_compile_definitions(UuchatStatusRpc PRIVATE NOMINMAX _WIN32_WINNT=0x0601)
target_include_directories(UuchatStatusRpc
    PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}"
    PRIVATE
        "${UUCHAT_STATUS_GENERATED}"
        "${UUCHAT_GRPC_SOURCE_ROOT}/include"
        "${UUCHAT_GRPC_SOURCE_ROOT}/third_party/protobuf/src"
        "${UUCHAT_GRPC_SOURCE_ROOT}/third_party/protobuf/third_party/utf8_range"
        "${UUCHAT_GRPC_SOURCE_ROOT}/third_party/abseil-cpp"
        "${UUCHAT_GRPC_SOURCE_ROOT}/third_party/re2"
        "${UUCHAT_GRPC_SOURCE_ROOT}/third_party/address_sorting/include"
        "${UUCHAT_GRPC_SOURCE_ROOT}/third_party/cares/cares/include"
        "${UUCHAT_GRPC_SOURCE_ROOT}/third_party/zlib"
        "${UUCHAT_GRPC_SOURCE_ROOT}/third_party/boringssl-with-bazel/src/include")
file(GLOB_RECURSE UUCHAT_GRPC_RELEASE_LIBS "${UUCHAT_GRPC_BUILD_ROOT}/*.lib")
list(FILTER UUCHAT_GRPC_RELEASE_LIBS INCLUDE REGEX "/Release/")
target_link_libraries(UuchatStatusRpc PRIVATE
    ${UUCHAT_GRPC_RELEASE_LIBS}
    ws2_32 crypt32 advapi32 iphlpapi user32 secur32 bcrypt rpcrt4)
# 公共 DLL 在独立子目录构建，复制到调用方可执行文件旁供 Windows 加载。
function(uuchat_link_status target)
    target_link_libraries(${target} PRIVATE UuchatStatusRpc)
    add_custom_command(TARGET ${target} POST_BUILD
        COMMAND ${CMAKE_COMMAND} -E copy_if_different
            "$<TARGET_FILE:UuchatStatusRpc>" "$<TARGET_FILE_DIR:${target}>")
endfunction()
