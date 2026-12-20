cmake_minimum_required(VERSION 3.20)
project(ZeroIsland LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

if(NOT DEFINED WEBVIEW2_SDK_DIR)
    message(FATAL_ERROR "WEBVIEW2_SDK_DIR must point to the extracted Microsoft.Web.WebView2 NuGet package")
endif()

add_executable(ZeroIsland WIN32
    src/main.cpp
)

target_include_directories(ZeroIsland PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/src
    "${WEBVIEW2_SDK_DIR}/build/native/include"
)

target_compile_definitions(ZeroIsland PRIVATE
    UNICODE
    _UNICODE
    WIN32_LEAN_AND_MEAN
    NOMINMAX
)

if(MSVC)
    target_compile_options(ZeroIsland PRIVATE /O2 /W3 /permissive- /utf-8 /MT /EHsc /await:strict)
endif()

target_link_libraries(ZeroIsland PRIVATE
    "${WEBVIEW2_SDK_DIR}/build/native/x64/WebView2LoaderStatic.lib"
    windowsapp
    dwmapi
    winhttp
    ole32
    oleaut32
    shell32
    user32
    gdi32
    comdlg32
    advapi32
    shlwapi
    version
)

# Copy UI folder next to the compiled executable
add_custom_command(TARGET ZeroIsland POST_BUILD
    COMMAND ${CMAKE_COMMAND} -E copy_directory
        "${CMAKE_CURRENT_SOURCE_DIR}/ui"
        "$<TARGET_FILE_DIR:ZeroIsland>/ui"
)
