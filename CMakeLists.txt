cmake_minimum_required(VERSION 3.10)

project(v4l2_app LANGUAGES C)

set(CMAKE_C_STANDARD 11)
set(CMAKE_C_STANDARD_REQUIRED ON)

add_executable(uvc_to_jpg uvc_to_jpg.c)

target_compile_options(uvc_to_jpg PRIVATE -Wall -Wextra -O2)
