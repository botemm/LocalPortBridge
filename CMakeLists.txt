cmake_minimum_required(VERSION 3.20)
project(LocalPortBridge VERSION 1.1.0 LANGUAGES CXX RC)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")

# Networking and rule logic, shared by the application and the tests.
add_library(bridge_core STATIC
    src/controller.cpp
    src/forwarder.cpp
    src/net_utils.cpp
    src/rules.cpp
)
target_include_directories(bridge_core PUBLIC src)
target_compile_definitions(bridge_core PUBLIC
    UNICODE
    _UNICODE
    NOMINMAX
    WIN32_LEAN_AND_MEAN
    FD_SETSIZE=4096
    _WIN32_WINNT=0x0A00
)
target_link_libraries(bridge_core PUBLIC ws2_32 iphlpapi)
if(MSVC)
    target_compile_options(bridge_core PUBLIC "$<$<COMPILE_LANGUAGE:CXX>:/utf-8>")
else()
    target_compile_options(bridge_core PUBLIC -Wall -Wextra)
endif()

# WebView2 SDK: -DWEBVIEW2_DIR=..., the NuGet cache, or downloaded into the build folder.
set(WEBVIEW2_VERSION "1.0.3967.48")
set(WEBVIEW2_DIR "" CACHE PATH "Unpacked Microsoft.Web.WebView2 NuGet package")
set(webview2 "${WEBVIEW2_DIR}")
if(NOT webview2)
    set(webview2 "$ENV{USERPROFILE}/.nuget/packages/microsoft.web.webview2/${WEBVIEW2_VERSION}")
endif()
if(NOT EXISTS "${webview2}/build/native/include/WebView2.h")
    set(webview2 "${CMAKE_BINARY_DIR}/webview2")
    if(NOT EXISTS "${webview2}/build/native/include/WebView2.h")
        message(STATUS "Downloading WebView2 SDK ${WEBVIEW2_VERSION}")
        set(package "${CMAKE_BINARY_DIR}/webview2.zip")
        file(DOWNLOAD "https://www.nuget.org/api/v2/package/Microsoft.Web.WebView2/${WEBVIEW2_VERSION}"
            "${package}" STATUS download TLS_VERIFY ON)
        list(GET download 0 download_code)
        if(NOT download_code EQUAL 0)
            file(REMOVE "${package}")
            message(FATAL_ERROR "WebView2 SDK download failed: ${download}. Set -DWEBVIEW2_DIR=<package folder>.")
        endif()
        file(ARCHIVE_EXTRACT INPUT "${package}" DESTINATION "${webview2}")
    endif()
endif()

if(CMAKE_SIZEOF_VOID_P EQUAL 8)
    set(webview2_arch x64)
else()
    set(webview2_arch x86)
endif()

add_executable(LocalPortBridge WIN32 src/main.cpp src/app.rc)
target_include_directories(LocalPortBridge PRIVATE "${webview2}/build/native/include")
target_link_libraries(LocalPortBridge PRIVATE bridge_core ole32)
set(webview2_lib "${webview2}/build/native/${webview2_arch}")
if(MSVC)
    # The static loader keeps the program a single .exe.
    target_link_libraries(LocalPortBridge PRIVATE "${webview2_lib}/WebView2LoaderStatic.lib" version shlwapi advapi32)
else()
    # MinGW cannot link the static loader, so WebView2Loader.dll ships next to the .exe.
    target_link_options(LocalPortBridge PRIVATE -municode)
    target_link_libraries(LocalPortBridge PRIVATE "${webview2_lib}/WebView2Loader.dll.lib")
    add_custom_command(TARGET LocalPortBridge POST_BUILD COMMAND ${CMAKE_COMMAND} -E copy_if_different
        "${webview2_lib}/WebView2Loader.dll" "$<TARGET_FILE_DIR:LocalPortBridge>")
endif()
# Rebuild the resources when the page or the icon changes.
set_source_files_properties(src/app.rc PROPERTIES OBJECT_DEPENDS
    "${CMAKE_SOURCE_DIR}/ui/index.html;${CMAKE_SOURCE_DIR}/assets/app.ico")

option(LPB_BUILD_TESTS "Build the tests" ON)
if(LPB_BUILD_TESTS)
    enable_testing()
    add_executable(bridge_tests tests/tests.cpp)
    target_link_libraries(bridge_tests PRIVATE bridge_core)
    add_test(NAME bridge_tests COMMAND bridge_tests)
endif()
