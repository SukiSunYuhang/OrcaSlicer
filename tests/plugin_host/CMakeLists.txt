set(HOST_SCRIPT_DIR "${CMAKE_CURRENT_SOURCE_DIR}" CACHE PATH "Directory of api_manifest.txt and scripts/")

add_executable(plugin_host_tests
    test_host_polygon_area.cpp
    test_host_bindings.cpp
    host_script_runner.cpp
    host_fixture.cpp
)
target_link_libraries(plugin_host_tests PRIVATE libslic3r_gui Catch2::Catch2WithMain)
if(WIN32)
    target_link_libraries(plugin_host_tests PRIVATE bcrypt)
endif()
file(TO_NATIVE_PATH "${HOST_SCRIPT_DIR}" HOST_SCRIPT_DIR_NATIVE)
target_compile_definitions(plugin_host_tests PRIVATE HOST_SCRIPT_DIR=R"\(${HOST_SCRIPT_DIR_NATIVE}\)")
target_compile_features(plugin_host_tests PRIVATE cxx_std_17)
if(MSVC)
    target_compile_options(plugin_host_tests PRIVATE /utf-8)
endif()
catch_discover_tests(plugin_host_tests TEST_PREFIX "plugin_host: ")
