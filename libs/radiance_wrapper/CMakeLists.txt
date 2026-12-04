add_library(radiance_wrapper STATIC src/radiance_request.cpp src/radiance_model.cpp)
target_include_directories(radiance_wrapper PUBLIC include PRIVATE vendor)
target_link_libraries(radiance_wrapper PUBLIC model foundation inference nlohmann_json::nlohmann_json)
target_compile_features(radiance_wrapper PUBLIC cxx_std_23)
set_target_properties(radiance_wrapper PROPERTIES POSITION_INDEPENDENT_CODE ON)
if(MSVC)
    target_compile_options(radiance_wrapper PRIVATE /W4 /utf-8 /FS)
endif()

if(INFERDECK_BUILD_TESTS)
    add_library(radiance_embed_stub SHARED tests/embed_stub.cpp)
    target_include_directories(radiance_embed_stub PRIVATE vendor)
    target_compile_definitions(radiance_embed_stub PRIVATE RADIANCE_EMBED_BUILD=1)
    target_link_libraries(radiance_embed_stub PRIVATE nlohmann_json::nlohmann_json)
    target_compile_features(radiance_embed_stub PRIVATE cxx_std_20)
    set_target_properties(radiance_embed_stub PROPERTIES
        OUTPUT_NAME radiance_embed
        RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/radiance-stub/bin/$<0:>"
        LIBRARY_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/radiance-stub/bin/$<0:>")
    add_executable(radiance_wrapper_tests tests/test_radiance_model.cpp)
    target_link_libraries(radiance_wrapper_tests PRIVATE radiance_wrapper Catch2::Catch2WithMain)
    target_compile_definitions(radiance_wrapper_tests PRIVATE
        RADIANCE_STUB_DIR="${CMAKE_BINARY_DIR}/radiance-stub")
    add_dependencies(radiance_wrapper_tests radiance_embed_stub)
    add_test(NAME radiance_wrapper_tests COMMAND radiance_wrapper_tests)
    set_tests_properties(radiance_wrapper_tests PROPERTIES LABELS "unit" TIMEOUT 60)
endif()
