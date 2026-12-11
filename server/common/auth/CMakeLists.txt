set(UUCHAT_VCPKG_ROOT "" CACHE PATH
    "vcpkg root containing the existing x64-windows Redis packages")
if(NOT UUCHAT_VCPKG_ROOT)
    message(FATAL_ERROR "Set -DUUCHAT_VCPKG_ROOT=... to the vcpkg root on this computer")
endif()
list(PREPEND CMAKE_PREFIX_PATH "${UUCHAT_VCPKG_ROOT}/installed/x64-windows")
find_package(redis++ CONFIG REQUIRED)

add_library(UuchatAuth STATIC TokenStore.h TokenStore.cpp)
target_include_directories(UuchatAuth PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}")
target_compile_definitions(UuchatAuth PRIVATE NOMINMAX _WIN32_WINNT=0x0601)
target_link_libraries(UuchatAuth PUBLIC redis++::redis++ PRIVATE bcrypt)

# 两个服务沿用同一份 MSVC Redis 依赖；仅复制运行时所需 DLL。
function(uuchat_link_auth target)
    target_link_libraries(${target} PRIVATE UuchatAuth)
    add_custom_command(TARGET ${target} POST_BUILD
        COMMAND ${CMAKE_COMMAND} -E copy_if_different
            "${UUCHAT_VCPKG_ROOT}/installed/x64-windows/bin/redis++.dll"
            "$<TARGET_FILE_DIR:${target}>/redis++.dll"
        COMMAND ${CMAKE_COMMAND} -E copy_if_different
            "${UUCHAT_VCPKG_ROOT}/installed/x64-windows/bin/hiredis.dll"
            "$<TARGET_FILE_DIR:${target}>/hiredis.dll")
endfunction()
