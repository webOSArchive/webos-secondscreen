cmake_minimum_required(VERSION 3.20)
project(secondscreen_sender VERSION 0.5.0 LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
# Static CRT: one exe, nothing for the user to install.
set(CMAKE_MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")

add_executable(secondscreen-sender
    src/main.cpp
    src/log.cpp
    src/capture.cpp
    src/cursor.cpp
    src/encoder.cpp
    src/injector.cpp
    src/netinfo.cpp
    src/server.cpp
    src/vdd.cpp
)

target_compile_definitions(secondscreen-sender PRIVATE
    UNICODE _UNICODE WIN32_LEAN_AND_MEAN NOMINMAX _WIN32_WINNT=0x0A00
    APP_VERSION="${PROJECT_VERSION}")
target_compile_options(secondscreen-sender PRIVATE /W4 /permissive- /utf-8 /EHsc)
target_link_libraries(secondscreen-sender PRIVATE
    ws2_32 iphlpapi d3d11 dxgi windowscodecs ole32 powrprof winmm user32 gdi32)
