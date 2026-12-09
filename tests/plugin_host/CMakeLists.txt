set(HOST_SCRIPT_DIR "${CMAKE_CURRENT_SOURCE_DIR}" CACHE PATH "Directory of api_manifest.txt and scripts/")
file(TO_NATIVE_PATH "${HOST_SCRIPT_DIR}" HOST_SCRIPT_DIR_NATIVE)

function(add_plugin_test target catch_lib prefix)
    add_executable(${target} ${ARGN})
    target_link_libraries(${target} PRIVATE libslic3r_gui ${catch_lib})
    if(WIN32)
        target_link_libraries(${target} PRIVATE bcrypt)
    endif()
    target_compile_features(${target} PRIVATE cxx_std_17)
    if(MSVC)
        target_compile_options(${target} PRIVATE /utf-8)
    endif()
    set_target_properties(${target} PROPERTIES MACOSX_BUNDLE OFF)
    catch_discover_tests(${target} TEST_PREFIX "${prefix}")
endfunction()

add_plugin_test(plugin_host_tests Catch2::Catch2WithMain "plugin_host: "
    test_host_polygon_area.cpp
    test_host_bindings.cpp
    host_script_runner.cpp
    host_fixture.cpp
)
target_compile_definitions(plugin_host_tests PRIVATE HOST_SCRIPT_DIR=R"\(${HOST_SCRIPT_DIR_NATIVE}\)")

if (SLIC3R_WX_STABLE)
    find_package(wxWidgets 3.0 REQUIRED COMPONENTS base core adv html gl aui net media webview)
else ()
    find_package(wxWidgets 3.1 REQUIRED COMPONENTS base core adv html gl aui net media webview)
endif ()
include(${wxWidgets_USE_FILE})

add_plugin_test(slicing_pipeline_tests test_common "slicing_pipeline: "
    test_slicing_pipeline.cpp
    test_post_processor.cpp
    ../fff_print/test_data.cpp
)
target_compile_definitions(slicing_pipeline_tests PRIVATE
    HOST_SCRIPT_DIR=R"\(${HOST_SCRIPT_DIR_NATIVE}\)"
    SLICING_DEMO_ARTIFACT_DIR="${CMAKE_CURRENT_BINARY_DIR}/artifacts/$<CONFIG>"
)

add_plugin_test(plugin_audit_tests test_common "plugin_audit: "
    test_plugin_audit.cpp
)

add_plugin_test(plugin_mcp_tests Catch2::Catch2WithMain "plugin_mcp: "
    test_plugin_mcp_bridge.cpp
)
if (WIN32)
    target_link_libraries(plugin_mcp_tests PRIVATE Setupapi.lib)
endif ()
