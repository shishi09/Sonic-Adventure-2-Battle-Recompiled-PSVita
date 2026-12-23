# The PS Vita installer's window (src/installer) for Windows, macOS and Linux. Its own small project:
# nothing of the PC game is built.
#   cmake -G Ninja -S tools/installer -B build/installer-<system> -DSDL3_SOURCE=<SDL3 sources> [-DCMAKE_TOOLCHAIN_FILE=...]
cmake_minimum_required(VERSION 3.20)
if (APPLE)
    set(CMAKE_OSX_DEPLOYMENT_TARGET 15.0 CACHE STRING "")
endif ()
project(sa2b_vita_installer VERSION 1.0.1 LANGUAGES C CXX)
get_filename_component(ROOT "${CMAKE_CURRENT_SOURCE_DIR}/../.." ABSOLUTE)
if (NOT CMAKE_BUILD_TYPE)
    set(CMAKE_BUILD_TYPE Release)
endif ()
set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
# no path of the build computer in what is published
add_compile_options("-ffile-prefix-map=${ROOT}=." "-ffile-prefix-map=${CMAKE_BINARY_DIR}=build")

set(SDL_SHARED OFF CACHE BOOL "" FORCE)
set(SDL_STATIC ON CACHE BOOL "" FORCE)
set(SDL_TEST_LIBRARY OFF CACHE BOOL "" FORCE)
set(SDL_CAMERA OFF CACHE BOOL "" FORCE)
set(SDL_AUDIO OFF CACHE BOOL "" FORCE)
set(SDL_GPU OFF CACHE BOOL "" FORCE)
set(SDL_HAPTIC OFF CACHE BOOL "" FORCE)
add_subdirectory("${SDL3_SOURCE}" sdl EXCLUDE_FROM_ALL)

file(MAKE_DIRECTORY "${CMAKE_BINARY_DIR}/gen/installer")
add_custom_command(OUTPUT "${CMAKE_BINARY_DIR}/gen/installer/fonts.inc"
    COMMAND ${CMAKE_COMMAND} "-DOUT=${CMAKE_BINARY_DIR}/gen/installer/fonts.inc" "-DROOT=${ROOT}" -P "${CMAKE_CURRENT_SOURCE_DIR}/embed_fonts.cmake"
    DEPENDS embed_fonts.cmake "${ROOT}/res/installer/RussoOne-Regular.ttf" "${ROOT}/res/installer/ComicNeue-Bold.ttf")

find_package(Threads REQUIRED)
add_library(installer_core STATIC
    ${ROOT}/src/installer/engine.cpp ${ROOT}/src/installer/process.cpp ${ROOT}/src/installer/art.cpp ${ROOT}/src/installer/card.cpp
    ${ROOT}/src/launcher/disc.cpp
    ${ROOT}/src/recompiler/image.cpp ${ROOT}/src/recompiler/analyze.cpp ${ROOT}/src/recompiler/emit.cpp ${ROOT}/src/recompiler/build.cpp)
target_include_directories(installer_core PUBLIC ${ROOT}/src)
target_link_libraries(installer_core PUBLIC Threads::Threads)
target_compile_options(installer_core PRIVATE -Wall -Wextra)

add_executable(installer ${ROOT}/src/installer/main.cpp ${ROOT}/src/installer/ui.cpp "${CMAKE_BINARY_DIR}/gen/installer/fonts.inc")
target_include_directories(installer PRIVATE "${CMAKE_BINARY_DIR}/gen")
target_link_libraries(installer PRIVATE installer_core SDL3::SDL3-static)
target_compile_options(installer PRIVATE -Wall -Wextra)
add_executable(installer_cli ${ROOT}/src/installer/cli.cpp)
target_link_libraries(installer_cli PRIVATE installer_core)

if (WIN32)
    enable_language(RC)
    target_sources(installer PRIVATE windows/installer.rc)
    set_target_properties(installer PROPERTIES WIN32_EXECUTABLE ON)
    foreach (t installer installer_cli)
        target_compile_definitions(installer_core PUBLIC _WIN32_WINNT=0x0A00)
        target_link_options(${t} PRIVATE -static)
    endforeach ()
elseif (NOT APPLE)
    target_link_options(installer PRIVATE -static-libstdc++ -static-libgcc)
    target_link_options(installer_cli PRIVATE -static-libstdc++ -static-libgcc)
endif ()
if (CMAKE_BUILD_TYPE STREQUAL Release)
    add_custom_command(TARGET installer POST_BUILD COMMAND ${CMAKE_STRIP} "$<TARGET_FILE:installer>")
endif ()
