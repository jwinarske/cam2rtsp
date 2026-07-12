cmake_minimum_required(VERSION 3.25)
project(cam2rtsp CXX)

set(CMAKE_CXX_STANDARD 23)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

# Emit compile_commands.json for clangd / editor tooling.
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)

find_package(PkgConfig REQUIRED)
pkg_check_modules(GSTRTSP REQUIRED IMPORTED_TARGET
  gstreamer-1.0>=1.18
  gstreamer-rtsp-server-1.0>=1.18
)

add_executable(cam2rtsp main.cpp)
target_link_libraries(cam2rtsp PRIVATE PkgConfig::GSTRTSP)
target_compile_options(cam2rtsp PRIVATE -Wall -Wextra)
