cmake_minimum_required(VERSION 3.20)

project(UuchatMysql LANGUAGES CXX)

if(NOT MSVC)
    message(FATAL_ERROR "UUchat server code requires MSVC; select a Visual Studio generator")
endif()

find_package(Boost 1.91.0 EXACT CONFIG REQUIRED COMPONENTS mysql)

add_library(UuchatMysql STATIC MySqlConnection.h MySqlConnection.cpp)
target_compile_features(UuchatMysql PUBLIC cxx_std_20)
target_compile_options(UuchatMysql PUBLIC /utf-8)
target_compile_definitions(UuchatMysql PUBLIC NOMINMAX _WIN32_WINNT=0x0601)
target_include_directories(UuchatMysql PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}")
target_link_libraries(UuchatMysql PUBLIC Boost::mysql)

# 独立配置时保留存储基础验证入口；GateServer 作为子目录复用连接库。
if(CMAKE_SOURCE_DIR STREQUAL CMAKE_CURRENT_SOURCE_DIR)
    add_executable(MySqlConnectionTest tests/MySqlConnectionTest.cpp)
    target_link_libraries(MySqlConnectionTest PRIVATE UuchatMysql)
endif()
