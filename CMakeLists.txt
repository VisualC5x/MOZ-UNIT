cmake_minimum_required(VERSION 3.21)
set(CMAKE_CXX_STANDARD 23)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_OSX_ARCHITECTURES "arm64;x86_64")
set(CMAKE_CXX_VISIBILITY_PRESET hidden)

project(MozUnit VERSION 1.5.0)

add_library(${PROJECT_NAME} SHARED src/main.cpp)

if (NOT DEFINED ENV{GEODE_SDK})
    message(FATAL_ERROR "GEODE_SDK is not set")
endif()
add_subdirectory($ENV{GEODE_SDK} ${CMAKE_CURRENT_BINARY_DIR}/geode)

# .gdr format library, headers only (its own CMake runs a test, so we skip it)
CPMAddPackage(
    NAME gdr
    GIT_REPOSITORY https://github.com/maxnut/GDReplayFormat.git
    GIT_TAG gdr1
    DOWNLOAD_ONLY YES
)
target_include_directories(${PROJECT_NAME} PRIVATE ${gdr_SOURCE_DIR}/include)

# lets the mod find its own GitHub releases
if (DEFINED ENV{GITHUB_REPOSITORY})
    target_compile_definitions(${PROJECT_NAME} PRIVATE MOZ_REPO="$ENV{GITHUB_REPOSITORY}")
endif()

setup_geode_mod(${PROJECT_NAME})
