cmake_minimum_required(VERSION 3.18)
project(voicechanger LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

add_library(voicechanger SHARED voicechanger.cpp)
target_compile_options(voicechanger PRIVATE -O2 -fvisibility=hidden -fno-exceptions -fno-rtti -Wall -Wextra)
# 16 KB page-size compatibility (required on newer Android versions).
target_link_options(voicechanger PRIVATE -Wl,-z,max-page-size=16384)
target_link_libraries(voicechanger OpenSLES log)
