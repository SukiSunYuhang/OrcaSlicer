find_package(JPEG REQUIRED)
find_package(PNG REQUIRED)
find_package(ZLIB REQUIRED)
find_package(libnoise REQUIRED)
find_package(Qhull 7.2 QUIET)

add_executable(automation_tests
    test_mcp_protocol.cpp
)

target_link_libraries(automation_tests PRIVATE
    libslic3r_automation
    ${TEST_LINK_LIBS}
)

if (MSVC)
    target_compile_definitions(automation_tests PRIVATE _WIN32_WINNT=0x0601 NOMINMAX BOOST_ALL_NO_LIB)
    target_link_libraries(automation_tests PRIVATE ws2_32 bcrypt Advapi32)
endif ()

set_property(TARGET automation_tests PROPERTY FOLDER "tests")

catch_discover_tests(automation_tests TEST_PREFIX "automation: " EXTRA_ARGS ${CATCH_EXTRA_ARGS})

if (SLIC3R_GUI AND TARGET libslic3r_gui)
    if (SLIC3R_WX_STABLE)
        find_package(wxWidgets 3.0 REQUIRED COMPONENTS base core adv html gl aui net media webview)
    else ()
        find_package(wxWidgets 3.1 REQUIRED COMPONENTS base core adv html gl aui net media webview)
    endif ()
    include(${wxWidgets_USE_FILE})

    add_executable(mcp_catalog_tests
        test_mcp_catalog.cpp
        test_operations.cpp
    )
    target_link_libraries(mcp_catalog_tests PRIVATE
        libslic3r_gui
        Catch2::Catch2WithMain
    )
    if (WIN32)
        target_link_libraries(mcp_catalog_tests PRIVATE bcrypt Setupapi.lib)
    endif ()
    target_compile_features(mcp_catalog_tests PRIVATE cxx_std_17)
    if (MSVC)
        target_compile_options(mcp_catalog_tests PRIVATE /utf-8)
    endif ()
    set_property(TARGET mcp_catalog_tests PROPERTY FOLDER "tests")
    catch_discover_tests(mcp_catalog_tests TEST_PREFIX "automation_gui: " EXTRA_ARGS ${CATCH_EXTRA_ARGS})
endif ()
