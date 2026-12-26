cmake_minimum_required(VERSION 3.27)

add_executable(sanitizer_tests
    test_streaming_sanitizer.cpp
)

add_executable(route_tests
    test_routes.cpp
    test_gpu_backend.cpp
    test_model_store.cpp
    test_model_offload.cpp
    test_dashboard_config_routes.cpp
    test_config_repository.cpp
)

if(NOT WIN32)
    target_sources(route_tests PRIVATE test_model_store_transport.cpp)
endif()

add_executable(mesh_tests
    test_mesh.cpp
    test_mesh_choice.cpp
)

target_link_libraries(mesh_tests
    PRIVATE
        gateway
        Catch2::Catch2WithMain
)

set_target_properties(mesh_tests PROPERTIES
    CXX_STANDARD 23
    CXX_STANDARD_REQUIRED ON
    CXX_EXTENSIONS OFF
)

add_executable(auth_tests
    test_auth.cpp
    test_api_key_store.cpp
    test_background_lease.cpp
    test_shutdown_state.cpp
)

target_link_libraries(auth_tests
    PRIVATE
        gateway
        foundation
        Catch2::Catch2WithMain
)

target_link_libraries(sanitizer_tests
    PRIVATE
        gateway
        model
        foundation
        nlohmann_json::nlohmann_json
        Catch2::Catch2WithMain
)

target_link_libraries(route_tests
    PRIVATE
        gateway
        model
        foundation
        nlohmann_json::nlohmann_json
        httplib::httplib
        Catch2::Catch2WithMain
)

target_compile_definitions(route_tests PRIVATE
    INFERDECK_SOURCE_DIR="${CMAKE_SOURCE_DIR}"
)

set_target_properties(sanitizer_tests PROPERTIES
    CXX_STANDARD 23
    CXX_STANDARD_REQUIRED ON
    CXX_EXTENSIONS OFF
)

set_target_properties(route_tests PROPERTIES
    CXX_STANDARD 23
    CXX_STANDARD_REQUIRED ON
    CXX_EXTENSIONS OFF
)

if(MSVC)
    target_compile_options(sanitizer_tests PRIVATE /W4 /utf-8 /FS)
    target_compile_options(route_tests PRIVATE /W4 /utf-8 /FS)
    target_compile_options(auth_tests PRIVATE /W4 /utf-8 /FS)
    target_compile_options(mesh_tests PRIVATE /W4 /utf-8 /FS)
endif()

add_test(NAME sanitizer_tests COMMAND sanitizer_tests)
add_test(NAME route_tests COMMAND route_tests)
add_test(NAME auth_tests COMMAND auth_tests)
add_test(NAME mesh_tests COMMAND mesh_tests)
set_tests_properties(sanitizer_tests PROPERTIES LABELS "unit")
set_tests_properties(route_tests PROPERTIES LABELS "unit")
set_tests_properties(auth_tests PROPERTIES LABELS "unit")
set_tests_properties(mesh_tests PROPERTIES LABELS "unit")
