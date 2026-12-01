cmake_minimum_required(VERSION 3.20)
project(secondscreen_sender VERSION 0.5.0 LANGUAGES CXX RC)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
# Static CRT: one exe, nothing for the user to install.
set(CMAKE_MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")

add_executable(secondscreen-sender
    src/main.cpp
    src/log.cpp
    src/capture.cpp
    src/cursor.cpp
    src/driver.cpp
    src/encoder.cpp
    src/injector.cpp
    src/netinfo.cpp
    src/server.cpp
    src/tray.cpp
    src/vdd.cpp
    res/app.rc
)

target_compile_definitions(secondscreen-sender PRIVATE
    UNICODE _UNICODE WIN32_LEAN_AND_MEAN NOMINMAX _WIN32_WINNT=0x0A00
    APP_VERSION="${PROJECT_VERSION}"
    VER_MAJOR=${PROJECT_VERSION_MAJOR} VER_MINOR=${PROJECT_VERSION_MINOR} VER_PATCH=${PROJECT_VERSION_PATCH})
target_compile_options(secondscreen-sender PRIVATE $<$<COMPILE_LANGUAGE:CXX>:/W4 /permissive- /utf-8 /EHsc>)
# A tray app: no console window from the Start menu or at login. wmain stays
# the entry point; main.cpp attaches to a parent terminal for CLI output.
target_link_options(secondscreen-sender PRIVATE /SUBSYSTEM:WINDOWS /ENTRY:wmainCRTStartup)
target_link_libraries(secondscreen-sender PRIVATE
    ws2_32 iphlpapi d3d11 dxgi windowscodecs ole32 powrprof winmm user32 gdi32 shell32 setupapi newdev)
