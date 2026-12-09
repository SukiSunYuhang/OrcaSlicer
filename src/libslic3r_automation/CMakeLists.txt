cmake_minimum_required(VERSION 3.13)
project(libslic3r_automation)

set(SLIC3R_AUTOMATION_SOURCES
    ActivityLog.cpp
    ActivityLog.hpp
    CommandCatalog.cpp
    CommandCatalog.hpp
    CommandTypes.hpp
    JobRegistry.cpp
    JobRegistry.hpp
    McpArguments.cpp
    McpArguments.hpp
    McpCore.cpp
    McpCore.hpp
    McpHttpServer.cpp
    McpHttpServer.hpp
    McpJournal.cpp
    McpJournal.hpp
    McpOptions.hpp
    McpPaths.cpp
    McpPaths.hpp
    McpProtocol.cpp
    McpProtocol.hpp
    McpReplay.cpp
    McpReplay.hpp
    McpSetup.cpp
    McpSetup.hpp
    McpStdioBridge.cpp
    McpStdioBridge.hpp
    McpToken.cpp
    McpToken.hpp
    UiInvoker.cpp
    UiInvoker.hpp
)

add_library(libslic3r_automation STATIC ${SLIC3R_AUTOMATION_SOURCES})
source_group(TREE ${CMAKE_CURRENT_SOURCE_DIR} FILES ${SLIC3R_AUTOMATION_SOURCES})

encoding_check(libslic3r_automation)

target_include_directories(libslic3r_automation PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/..)
target_link_libraries(libslic3r_automation PUBLIC libslic3r boost_headeronly nlohmann_json)

if (WIN32)
    target_compile_definitions(libslic3r_automation PRIVATE
        _WIN32_WINNT=0x0601
        WIN32_LEAN_AND_MEAN
        NOMINMAX
        BOOST_ALL_NO_LIB
    )
    target_link_libraries(libslic3r_automation PRIVATE ws2_32 bcrypt Advapi32)
elseif (UNIX)
    target_link_libraries(libslic3r_automation PRIVATE Threads::Threads)
    if (APPLE)
        find_library(CORE_FOUNDATION CoreFoundation REQUIRED)
        target_link_libraries(libslic3r_automation PRIVATE ${CORE_FOUNDATION})
    endif ()
endif ()
