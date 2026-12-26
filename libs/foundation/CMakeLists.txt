cmake_minimum_required(VERSION 3.27)
project(foundation LANGUAGES CXX)

add_library(foundation STATIC
    src/logging.cpp
    src/json_utils.cpp
    src/sha256.cpp
    $<IF:$<BOOL:${WIN32}>,src/platform_windows.cpp,src/platform_posix.cpp>
)

target_include_directories(foundation PUBLIC
    include
)

target_link_libraries(foundation PUBLIC
    spdlog::spdlog
    nlohmann_json::nlohmann_json
    fmt::fmt
)

if(WIN32)
    target_link_libraries(foundation PRIVATE bcrypt mpr)
else()
    find_package(OpenSSL REQUIRED)
    target_link_libraries(foundation PRIVATE OpenSSL::Crypto)
endif()

set_target_properties(foundation PROPERTIES
    CXX_STANDARD 23
    CXX_STANDARD_REQUIRED ON
    CXX_EXTENSIONS OFF
)

if(MSVC)
    target_compile_options(foundation PRIVATE /W4 /utf-8 /permissive-)
else()
    target_compile_options(foundation PRIVATE -Wall -Wextra -Wpedantic)
endif()

if(INFERDECK_BUILD_TESTS)
    add_subdirectory(tests)
endif()
