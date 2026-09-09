cmake_minimum_required(VERSION 3.20)
project(Router LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")

add_executable(Router WIN32
    src/main.cpp
    src/Router.rc
)

target_compile_definitions(Router PRIVATE
    UNICODE
    _UNICODE
    NOMINMAX
    WIN32_LEAN_AND_MEAN
)

if(MSVC)
    target_compile_options(Router PRIVATE /utf-8)
endif()

target_link_libraries(Router PRIVATE
    ws2_32
    iphlpapi
    ole32
    shell32
    version
)

set(WEBVIEW2_NUGET "$ENV{USERPROFILE}/.nuget/packages/microsoft.web.webview2/1.0.3967.48")
if(EXISTS "${WEBVIEW2_NUGET}/build/native/include/WebView2.h")
    target_include_directories(Router PRIVATE "${WEBVIEW2_NUGET}/build/native/include")
    if(CMAKE_SIZEOF_VOID_P EQUAL 8)
        target_link_libraries(Router PRIVATE "${WEBVIEW2_NUGET}/build/native/x64/WebView2LoaderStatic.lib")
    else()
        target_link_libraries(Router PRIVATE "${WEBVIEW2_NUGET}/build/native/x86/WebView2LoaderStatic.lib")
    endif()
else()
    message(FATAL_ERROR "WebView2 SDK not found. Install NuGet package Microsoft.Web.WebView2 or edit WEBVIEW2_NUGET in CMakeLists.txt.")
endif()
