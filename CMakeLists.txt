cmake_minimum_required(VERSION 3.19)
project(vkpreempt
    LANGUAGES C CXX)

set(CMAKE_CXX_STANDARD 20)

include(CMakeDependentOption)
include(FetchContent)
include(cmake/compile-shaders.cmake)

option(VKPREEMPT_ENABLE_SURFACE "If enabled, the graphics sample presents to a surface." OFF)
cmake_dependent_option(VKPREEMPT_USE_NATIVE_WINDOW "If enabled, the graphics sample presents to a native window instead of running headless." OFF "VKPREEMPT_ENABLE_SURFACE" OFF)
option(VKPREEMPT_ENABLE_PERFETTO_TRACES "If enabled, command buffer submissions and execution times are emitted as Perfetto events." OFF)
cmake_dependent_option(VKPREEMPT_ENABLE_SHADER_CLOCK "If enabled, compute shader execution times are traced via shader clock timestamps in addition to timestamp queries." OFF "VKPREEMPT_ENABLE_PERFETTO_TRACES" OFF)

find_package(Threads REQUIRED)

find_package(Vulkan REQUIRED)

FetchContent_Declare(
    argparse
    GIT_REPOSITORY      https://github.com/p-ranav/argparse.git
    GIT_TAG             v3.2
)
FetchContent_MakeAvailable(argparse)

add_executable(${PROJECT_NAME}
    src/main.cpp
    src/run.cpp
    src/run.hpp
    src/vulkan-utils.cpp
    src/vulkan-utils.hpp)

target_link_libraries(${PROJECT_NAME} PUBLIC
    argparse::argparse
    Vulkan::Headers
    Vulkan::Vulkan
    Threads::Threads)

set(shader_compiler_macros)
if (VKPREEMPT_ENABLE_PERFETTO_TRACES)
    FetchContent_Declare(
        perfetto
        GIT_REPOSITORY      https://github.com/google/perfetto.git
        GIT_TAG             v51.2
    )
    FetchContent_MakeAvailable(perfetto)
    add_library(perfetto-lib OBJECT
        "${perfetto_SOURCE_DIR}/sdk/perfetto.cc")
    target_include_directories(perfetto-lib PUBLIC
        "${perfetto_SOURCE_DIR}/sdk")
    
    target_link_libraries(${PROJECT_NAME} PRIVATE perfetto-lib)
    target_compile_definitions(${PROJECT_NAME} PRIVATE VKPREEMPT_ENABLE_PERFETTO_TRACES)

    if (VKPREEMPT_ENABLE_SHADER_CLOCK)
        target_compile_definitions(${PROJECT_NAME} PRIVATE VKPREEMPT_ENABLE_SHADER_CLOCK)
        list(APPEND shader_compiler_macros "VKPREEMPT_ENABLE_SHADER_CLOCK")
    endif ()
endif ()

if (VKPREEMPT_ENABLE_SURFACE)
    target_compile_definitions(${PROJECT_NAME} PRIVATE VKPREEMPT_ENABLE_SURFACE)

    if (VKPREEMPT_USE_NATIVE_WINDOW)
        find_package(glfw3 QUIET)

        if (NOT glfw3_FOUND)
            message(STATUS "GLFW not found. Building from source.")

            set(GLFW_BUILD_EXAMPLES OFF)
            set(GLFW_BUILD_TESTS OFF)
            set(GLFW_BUILD_DOCS OFF)
            set(GLFW_INSTALL OFF)

            FetchContent_Declare(
                    glfw
                    GIT_REPOSITORY      https://github.com/glfw/glfw.git
                    GIT_TAG             3.4
            )
            FetchContent_MakeAvailable(glfw)
        endif ()

        target_link_libraries(${PROJECT_NAME} PRIVATE glfw)
        target_compile_definitions(${PROJECT_NAME} PRIVATE VKPREEMPT_USE_NATIVE_WINDOW)
    endif ()
endif()

set(shaders
    "${CMAKE_CURRENT_LIST_DIR}/src/shaders/workload.comp"
    "${CMAKE_CURRENT_LIST_DIR}/src/shaders/workload.frag"
    "${CMAKE_CURRENT_LIST_DIR}/src/shaders/workload.vert"
)
compile_shaders(${PROJECT_NAME} "${shaders}"
    SHADER_INCLUDE_DIRECTORIES ${CMAKE_CURRENT_LIST_DIR}/src/shaders/
    SHADER_COMPILER_MACROS ${shader_compiler_macros}
)
