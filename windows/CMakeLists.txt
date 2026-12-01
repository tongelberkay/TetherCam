cmake_minimum_required(VERSION 3.20)
project(AndroidWebcam CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")

add_compile_definitions(UNICODE _UNICODE _CRT_SECURE_NO_WARNINGS WIN32_LEAN_AND_MEAN NOMINMAX _WIN32_WINNT=0x0A00 NTDDI_VERSION=0x0A00000C)
add_compile_options(/W4 /permissive- /utf-8)

add_library(vcam SHARED vcam/dllmain.cpp vcam/source.cpp vcam/vcam.def)
target_link_libraries(vcam PRIVATE mfplat mfuuid mf strmiids advapi32 runtimeobject)
target_compile_options(vcam PRIVATE /wd4324)

add_executable(host WIN32 host/main.cpp host/decoder.cpp host/tray.cpp)
set_target_properties(host PROPERTIES OUTPUT_NAME tethercam)
# versionCode of the phone APK shipped next to tethercam.exe; 0 skips the "phone app is old" check.
set(PHONE_APP_VERSION 0 CACHE STRING "versionCode of the bundled phone APK")
target_compile_definitions(host PRIVATE PHONE_APP_VERSION=${PHONE_APP_VERSION})
target_link_libraries(host PRIVATE mfplat mfuuid mf mfsensorgroup wmcodecdspuuid ws2_32 ole32 shell32 strmiids user32 gdi32)
