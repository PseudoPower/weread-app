cmake_minimum_required(VERSION 3.16)

# ---------------------------------------------------------------------------
# 1) ESP-IDF component mode (ESP32-S31 / ESP32-S3 firmware integration)
# ---------------------------------------------------------------------------
if(ESP_PLATFORM)
    idf_component_register(
        SRCS
            "src/weread_provider.c"
        INCLUDE_DIRS
            "include"
        REQUIRES
            libweread
            ibreader
            inkbook
    )
    set_property(TARGET ${COMPONENT_LIB} PROPERTY C_STANDARD 11)
    target_compile_options(${COMPONENT_LIB} PRIVATE -Wall -Wextra -Wshadow)
    return()
endif()

# ---------------------------------------------------------------------------
# 2) Desktop / Raspberry Pi / Linux CMake mode
#    Produces from a single `weread_provider` C11 core:
#      - `weread_provider` static library (`weread_app::provider`)
#      - `ibr_weread` loadable plugin (`libibr_weread.so` / `.dylib`)
#      - `weread-app` turnkey zero-config standalone executable
# ---------------------------------------------------------------------------
project(weread_app VERSION 0.1.0 LANGUAGES C)

set(CMAKE_C_STANDARD 11)
set(CMAKE_C_STANDARD_REQUIRED ON)
set(CMAKE_C_EXTENSIONS OFF)
set(CMAKE_POSITION_INDEPENDENT_CODE ON)

if(CMAKE_SOURCE_DIR STREQUAL CMAKE_CURRENT_SOURCE_DIR)
    set(WRA_IS_TOP_LEVEL ON)
else()
    set(WRA_IS_TOP_LEVEL OFF)
endif()

option(WRA_BUILD_STANDALONE "Build turnkey standalone weread-app binary" ${WRA_IS_TOP_LEVEL})
option(WRA_BUILD_PLUGIN     "Build loadable ibreader plugin module" ${WRA_IS_TOP_LEVEL})
option(WRA_BUILD_TESTS      "Build weread-app unit and plugin ABI tests" ${WRA_IS_TOP_LEVEL})
option(WRA_SANITIZE         "Enable AddressSanitizer and UndefinedBehaviorSanitizer" OFF)

set(WRA_STRICT_WARN_FLAGS
    -Wall
    -Wextra
    -Werror
    -Wpedantic
    -Wshadow
)

if(WRA_IS_TOP_LEVEL AND WRA_SANITIZE)
    set(IBR_SANITIZE ON CACHE BOOL "" FORCE)
    set(IKB_SANITIZE ON CACHE BOOL "" FORCE)
    add_compile_options(-fsanitize=address,undefined -fno-omit-frame-pointer -g)
    add_link_options(-fsanitize=address,undefined)
endif()

# Resolve ibreader (which brings inkbook::ikb + ibreader::sdk)
if(NOT TARGET ibreader::sdk)
    if(NOT DEFINED WEREAD_APP_IBREADER_DIR)
        if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/external/ibreader/CMakeLists.txt")
            set(WEREAD_APP_IBREADER_DIR "${CMAKE_CURRENT_SOURCE_DIR}/external/ibreader")
        elseif(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/../ibreader/CMakeLists.txt")
            set(WEREAD_APP_IBREADER_DIR "${CMAKE_CURRENT_SOURCE_DIR}/../ibreader")
        else()
            message(FATAL_ERROR "ibreader not found; initialize external/ibreader submodule or set WEREAD_APP_IBREADER_DIR")
        endif()
    endif()
    set(IBR_BUILD_APPS OFF CACHE BOOL "" FORCE)
    set(IBR_BUILD_TESTS OFF CACHE BOOL "" FORCE)
    add_subdirectory("${WEREAD_APP_IBREADER_DIR}" "${CMAKE_CURRENT_BINARY_DIR}/ibreader" EXCLUDE_FROM_ALL)
endif()

# Resolve libweread (protocol & v2 offline cache core)
if(NOT TARGET weread)
    if(NOT DEFINED WEREAD_APP_LIBWEREAD_DIR)
        if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/external/libweread/libweread/CMakeLists.txt")
            set(WEREAD_APP_LIBWEREAD_DIR "${CMAKE_CURRENT_SOURCE_DIR}/external/libweread/libweread")
        elseif(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/../weread/libweread/CMakeLists.txt")
            set(WEREAD_APP_LIBWEREAD_DIR "${CMAKE_CURRENT_SOURCE_DIR}/../weread/libweread")
        else()
            message(FATAL_ERROR "libweread not found; initialize external/libweread submodule or set WEREAD_APP_LIBWEREAD_DIR")
        endif()
    endif()
    set(WEREAD_BUILD_CLI OFF CACHE BOOL "" FORCE)
    set(WEREAD_BUILD_TESTS OFF CACHE BOOL "" FORCE)
    add_subdirectory("${WEREAD_APP_LIBWEREAD_DIR}" "${CMAKE_CURRENT_BINARY_DIR}/libweread" EXCLUDE_FROM_ALL)
endif()

# Core cross-platform WeRead provider state machine
add_library(weread_provider STATIC
    src/weread_provider.c
)
add_library(weread_app::provider ALIAS weread_provider)
target_include_directories(weread_provider
    PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}/include"
)
target_link_libraries(weread_provider
    PUBLIC ibreader::sdk weread
)
target_compile_options(weread_provider PRIVATE ${WRA_STRICT_WARN_FLAGS})

# Artifact 1: Dynamic plugin module for ibreader (`libibr_weread.so` on Linux/RPi)
if(WRA_BUILD_PLUGIN)
    add_library(ibr_weread MODULE
        src/plugin_entry.c
    )
    target_link_libraries(ibr_weread PRIVATE weread_provider weread_posix)
    target_compile_options(ibr_weread PRIVATE ${WRA_STRICT_WARN_FLAGS})
endif()

# Artifact 2: Turnkey zero-plugin-config standalone WeRead E-Ink application
if(WRA_BUILD_STANDALONE)
    add_executable(weread-app
        apps/standalone/main.c
    )
    target_link_libraries(weread-app PRIVATE weread_provider weread_posix)
    target_compile_definitions(weread-app PRIVATE _POSIX_C_SOURCE=200809L)
    target_compile_options(weread-app PRIVATE ${WRA_STRICT_WARN_FLAGS})
endif()

if(WRA_BUILD_TESTS)
    enable_testing()
    add_executable(test_weread_provider
        tests/test_weread_provider.c
    )
    target_link_libraries(test_weread_provider PRIVATE weread_provider ${CMAKE_DL_LIBS})
    target_compile_definitions(test_weread_provider PRIVATE _POSIX_C_SOURCE=200809L)
    if(WRA_BUILD_PLUGIN)
        target_compile_definitions(test_weread_provider PRIVATE
            WRA_PLUGIN_MODULE_PATH="$<TARGET_FILE:ibr_weread>"
        )
    endif()
    target_compile_options(test_weread_provider PRIVATE ${WRA_STRICT_WARN_FLAGS})
    add_test(NAME test_weread_provider COMMAND test_weread_provider)
endif()
