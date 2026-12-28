cmake_minimum_required(VERSION 3.25)

project(halite VERSION 0.1.0 LANGUAGES C CXX)
set(HALITE_VERSION "0.1.0-pre")

option(HALITE_STATIC_STDLIB "Link the GNU C++ runtime and libgcc statically into the module." ON)
option(HALITE_MSVC_STATIC_RUNTIME "Link the MSVC C runtime statically (/MT). Keep this ON when the host process was built against the static CRT; mixing CRTs across the module boundary is unsafe." ON)
option(HALITE_ENABLE_SQLITE "Build the halite.sqlite module from the vendored SQLite amalgamation." ON)
option(HALITE_ENABLE_SODIUM "Enable halite.sodium backed by libsodium. When ON, libsodium is located and linked; when OFF, the module is absent. Default ON; disabled with a warning if libsodium is not found." ON)
option(HALITE_REQUIRE_SODIUM "Fail configuration when HALITE_ENABLE_SODIUM is ON and libsodium is not found." OFF)
option(HALITE_ENABLE_ZLIB "Enable zlib and gzip compression through halite.compression. Default ON; disabled with a warning when zlib is not found." ON)
option(HALITE_ENABLE_ZSTD "Enable Zstandard compression through halite.compression. Default ON; disabled with a warning when Zstandard is not found." ON)
option(HALITE_ENABLE_BROTLI "Enable Brotli compression through halite.compression. Default ON; disabled with a warning when Brotli is not found." ON)
option(HALITE_REQUIRE_ZLIB "Fail configuration when HALITE_ENABLE_ZLIB is ON and zlib is not found." OFF)
option(HALITE_REQUIRE_ZSTD "Fail configuration when HALITE_ENABLE_ZSTD is ON and Zstandard is not found." OFF)
option(HALITE_REQUIRE_BROTLI "Fail configuration when HALITE_ENABLE_BROTLI is ON and Brotli is not found." OFF)
option(HALITE_STATIC_DEPS "Prefer static native dependencies. Static archives must be position-independent when building a shared module." ON)
set(HALITE_SODIUM_ROOT "" CACHE PATH "Prefix of a libsodium installation, for example a vcpkg static triplet root such as .../vcpkg/installed/x64-windows-static")
set(HALITE_ZLIB_ROOT "" CACHE PATH "Prefix of a zlib installation, for example a vcpkg static triplet root")
set(HALITE_ZSTD_ROOT "" CACHE PATH "Prefix of a Zstandard installation, for example a vcpkg static triplet root")
set(HALITE_BROTLI_ROOT "" CACHE PATH "Prefix of a Brotli installation, for example a vcpkg static triplet root")

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

if(NOT CMAKE_BUILD_TYPE AND NOT CMAKE_CONFIGURATION_TYPES)
    set(CMAKE_BUILD_TYPE Release CACHE STRING "Build type" FORCE)
endif()

if(WIN32)
    if(CMAKE_SIZEOF_VOID_P EQUAL 8)
        set(HALITE_ARCH win64)
    else()
        set(HALITE_ARCH win86)
    endif()
elseif(APPLE)
    if(CMAKE_SIZEOF_VOID_P EQUAL 8)
        set(HALITE_ARCH mac64)
    else()
        set(HALITE_ARCH mac86)
    endif()
else()
    string(TOLOWER "${CMAKE_SYSTEM_PROCESSOR}" _halite_system_processor)
    if(_halite_system_processor MATCHES "^(aarch64|arm64)$")
        set(HALITE_ARCH linuxarm64)
    elseif(_halite_system_processor MATCHES "^arm")
        set(HALITE_ARCH linuxarm)
    elseif(CMAKE_SIZEOF_VOID_P EQUAL 8)
        set(HALITE_ARCH linux64)
    else()
        set(HALITE_ARCH linux86)
    endif()
endif()

if(DEFINED ENV{VCPKG_ROOT})
    set(_halite_vcpkg_triplet "")
    if(WIN32)
        if(CMAKE_SIZEOF_VOID_P EQUAL 8)
            set(_halite_vcpkg_triplet "x64-windows-static")
        else()
            set(_halite_vcpkg_triplet "x86-windows-static")
        endif()
    elseif(UNIX AND NOT APPLE)
        if(CMAKE_SIZEOF_VOID_P EQUAL 8)
            set(_halite_vcpkg_triplet "x64-linux")
        else()
            set(_halite_vcpkg_triplet "x86-linux")
        endif()
    endif()
    if(_halite_vcpkg_triplet)
        set(_halite_vcpkg_prefix "$ENV{VCPKG_ROOT}/installed/${_halite_vcpkg_triplet}")
        if(EXISTS "${_halite_vcpkg_prefix}/include")
            list(APPEND CMAKE_PREFIX_PATH "${_halite_vcpkg_prefix}")
            if(NOT HALITE_SODIUM_ROOT)
                set(HALITE_SODIUM_ROOT "${_halite_vcpkg_prefix}")
            endif()
            if(NOT HALITE_ZLIB_ROOT)
                set(HALITE_ZLIB_ROOT "${_halite_vcpkg_prefix}")
            endif()
            if(NOT HALITE_ZSTD_ROOT)
                set(HALITE_ZSTD_ROOT "${_halite_vcpkg_prefix}")
            endif()
            if(NOT HALITE_BROTLI_ROOT)
                set(HALITE_BROTLI_ROOT "${_halite_vcpkg_prefix}")
            endif()
        endif()
    endif()
endif()

if(HALITE_ENABLE_SODIUM)
    find_path(HALITE_SODIUM_INCLUDE_DIR
        NAMES sodium.h
        HINTS "${HALITE_SODIUM_ROOT}" "${HALITE_SODIUM_ROOT}/include"
    )
    if(HALITE_STATIC_DEPS AND HALITE_SODIUM_ROOT)
        set(_halite_saved_library_suffixes "${CMAKE_FIND_LIBRARY_SUFFIXES}")
        if(WIN32)
            set(CMAKE_FIND_LIBRARY_SUFFIXES ".lib")
        else()
            set(CMAKE_FIND_LIBRARY_SUFFIXES ".a")
        endif()
    endif()
    find_library(HALITE_SODIUM_LIBRARY
        NAMES sodium libsodium
        HINTS "${HALITE_SODIUM_ROOT}" "${HALITE_SODIUM_ROOT}/lib"
    )
    if(HALITE_STATIC_DEPS AND HALITE_SODIUM_ROOT)
        set(CMAKE_FIND_LIBRARY_SUFFIXES "${_halite_saved_library_suffixes}")
    endif()
    if(HALITE_SODIUM_ROOT AND EXISTS "${HALITE_SODIUM_ROOT}/debug/lib")
        find_library(HALITE_SODIUM_DEBUG_LIBRARY
            NAMES sodium libsodium
            HINTS "${HALITE_SODIUM_ROOT}/debug/lib"
            NO_DEFAULT_PATH
        )
    endif()
    if(NOT HALITE_SODIUM_INCLUDE_DIR OR NOT HALITE_SODIUM_LIBRARY)
        if(HALITE_REQUIRE_SODIUM)
            message(FATAL_ERROR "HALITE_ENABLE_SODIUM and HALITE_REQUIRE_SODIUM are ON, but libsodium was not found. Set HALITE_SODIUM_ROOT or install libsodium.")
        endif()
        message(WARNING "HALITE_ENABLE_SODIUM is ON but libsodium was not found. halite.sodium will be disabled. Set HALITE_SODIUM_ROOT or pass -DHALITE_ENABLE_SODIUM=OFF.")
        set(HALITE_ENABLE_SODIUM OFF)
    else()
        message(STATUS "libsodium include: ${HALITE_SODIUM_INCLUDE_DIR}")
        message(STATUS "libsodium library: ${HALITE_SODIUM_LIBRARY}")
    endif()
endif()

if(HALITE_ENABLE_ZLIB)
    if(HALITE_STATIC_DEPS AND HALITE_ZLIB_ROOT)
        set(_halite_saved_library_suffixes "${CMAKE_FIND_LIBRARY_SUFFIXES}")
        if(WIN32)
            set(CMAKE_FIND_LIBRARY_SUFFIXES ".lib")
        else()
            set(CMAKE_FIND_LIBRARY_SUFFIXES ".a")
        endif()
    endif()
    if(HALITE_ZLIB_ROOT)
        find_path(HALITE_ZLIB_INCLUDE_DIR
            NAMES zlib.h
            PATHS "${HALITE_ZLIB_ROOT}/include"
            NO_DEFAULT_PATH
        )
        find_library(HALITE_ZLIB_LIBRARY
            NAMES zlib z zlibstatic libz zs libzs
            PATHS "${HALITE_ZLIB_ROOT}/lib"
            NO_DEFAULT_PATH
        )
    else()
        find_path(HALITE_ZLIB_INCLUDE_DIR
            NAMES zlib.h
        )
        find_library(HALITE_ZLIB_LIBRARY
            NAMES zlib z zlibstatic libz zs libzs
        )
    endif()
    if(HALITE_STATIC_DEPS AND HALITE_ZLIB_ROOT)
        set(CMAKE_FIND_LIBRARY_SUFFIXES "${_halite_saved_library_suffixes}")
    endif()
    if(NOT HALITE_ZLIB_INCLUDE_DIR OR NOT HALITE_ZLIB_LIBRARY)
        if(HALITE_REQUIRE_ZLIB)
            message(FATAL_ERROR "HALITE_ENABLE_ZLIB and HALITE_REQUIRE_ZLIB are ON, but zlib was not found. Set HALITE_ZLIB_ROOT or install zlib.")
        endif()
        message(WARNING "HALITE_ENABLE_ZLIB is ON but zlib was not found. zlib and gzip compression will be disabled. Set HALITE_ZLIB_ROOT or pass -DHALITE_ENABLE_ZLIB=OFF.")
        set(HALITE_ENABLE_ZLIB OFF)
    else()
        message(STATUS "zlib include: ${HALITE_ZLIB_INCLUDE_DIR}")
        message(STATUS "zlib library: ${HALITE_ZLIB_LIBRARY}")
    endif()
endif()

if(HALITE_ENABLE_ZSTD)
    if(HALITE_STATIC_DEPS AND HALITE_ZSTD_ROOT)
        set(_halite_saved_library_suffixes "${CMAKE_FIND_LIBRARY_SUFFIXES}")
        if(WIN32)
            set(CMAKE_FIND_LIBRARY_SUFFIXES ".lib")
        else()
            set(CMAKE_FIND_LIBRARY_SUFFIXES ".a")
        endif()
    endif()
    if(HALITE_ZSTD_ROOT)
        find_path(HALITE_ZSTD_INCLUDE_DIR
            NAMES zstd.h
            PATHS "${HALITE_ZSTD_ROOT}/include"
            NO_DEFAULT_PATH
        )
        find_library(HALITE_ZSTD_LIBRARY
            NAMES zstd libzstd
            PATHS "${HALITE_ZSTD_ROOT}/lib"
            NO_DEFAULT_PATH
        )
    else()
        find_path(HALITE_ZSTD_INCLUDE_DIR
            NAMES zstd.h
        )
        find_library(HALITE_ZSTD_LIBRARY
            NAMES zstd libzstd
        )
    endif()
    if(HALITE_STATIC_DEPS AND HALITE_ZSTD_ROOT)
        set(CMAKE_FIND_LIBRARY_SUFFIXES "${_halite_saved_library_suffixes}")
    endif()
    if(NOT HALITE_ZSTD_INCLUDE_DIR OR NOT HALITE_ZSTD_LIBRARY)
        if(HALITE_REQUIRE_ZSTD)
            message(FATAL_ERROR "HALITE_ENABLE_ZSTD and HALITE_REQUIRE_ZSTD are ON, but Zstandard was not found. Set HALITE_ZSTD_ROOT or install Zstandard.")
        endif()
        message(WARNING "HALITE_ENABLE_ZSTD is ON but Zstandard was not found. zstd compression will be disabled. Set HALITE_ZSTD_ROOT or pass -DHALITE_ENABLE_ZSTD=OFF.")
        set(HALITE_ENABLE_ZSTD OFF)
    else()
        message(STATUS "zstd include: ${HALITE_ZSTD_INCLUDE_DIR}")
        message(STATUS "zstd library: ${HALITE_ZSTD_LIBRARY}")
    endif()
endif()

if(HALITE_ENABLE_BROTLI)
    if(HALITE_STATIC_DEPS AND HALITE_BROTLI_ROOT)
        set(_halite_saved_library_suffixes "${CMAKE_FIND_LIBRARY_SUFFIXES}")
        if(WIN32)
            set(CMAKE_FIND_LIBRARY_SUFFIXES ".lib")
        else()
            set(CMAKE_FIND_LIBRARY_SUFFIXES ".a")
        endif()
    endif()
    if(HALITE_BROTLI_ROOT)
        find_path(HALITE_BROTLI_INCLUDE_DIR
            NAMES brotli/encode.h
            PATHS "${HALITE_BROTLI_ROOT}/include"
            NO_DEFAULT_PATH
        )
        find_library(HALITE_BROTLI_ENCODER_LIBRARY
            NAMES brotlienc libbrotlienc
            PATHS "${HALITE_BROTLI_ROOT}/lib"
            NO_DEFAULT_PATH
        )
        find_library(HALITE_BROTLI_DECODER_LIBRARY
            NAMES brotlidec libbrotlidec
            PATHS "${HALITE_BROTLI_ROOT}/lib"
            NO_DEFAULT_PATH
        )
        find_library(HALITE_BROTLI_COMMON_LIBRARY
            NAMES brotlicommon libbrotlicommon
            PATHS "${HALITE_BROTLI_ROOT}/lib"
            NO_DEFAULT_PATH
        )
    else()
        find_path(HALITE_BROTLI_INCLUDE_DIR
            NAMES brotli/encode.h
        )
        find_library(HALITE_BROTLI_ENCODER_LIBRARY
            NAMES brotlienc libbrotlienc
        )
        find_library(HALITE_BROTLI_DECODER_LIBRARY
            NAMES brotlidec libbrotlidec
        )
        find_library(HALITE_BROTLI_COMMON_LIBRARY
            NAMES brotlicommon libbrotlicommon
        )
    endif()
    if(HALITE_STATIC_DEPS AND HALITE_BROTLI_ROOT)
        set(CMAKE_FIND_LIBRARY_SUFFIXES "${_halite_saved_library_suffixes}")
    endif()
    if(NOT HALITE_BROTLI_INCLUDE_DIR OR NOT HALITE_BROTLI_ENCODER_LIBRARY OR NOT HALITE_BROTLI_DECODER_LIBRARY
        OR NOT HALITE_BROTLI_COMMON_LIBRARY)
        if(HALITE_REQUIRE_BROTLI)
            message(FATAL_ERROR "HALITE_ENABLE_BROTLI and HALITE_REQUIRE_BROTLI are ON, but Brotli was not found. Set HALITE_BROTLI_ROOT or install Brotli.")
        endif()
        message(WARNING "HALITE_ENABLE_BROTLI is ON but Brotli was not found. Brotli compression will be disabled. Set HALITE_BROTLI_ROOT or pass -DHALITE_ENABLE_BROTLI=OFF.")
        set(HALITE_ENABLE_BROTLI OFF)
    else()
        message(STATUS "Brotli include: ${HALITE_BROTLI_INCLUDE_DIR}")
        message(STATUS "Brotli encoder: ${HALITE_BROTLI_ENCODER_LIBRARY}")
        message(STATUS "Brotli decoder: ${HALITE_BROTLI_DECODER_LIBRARY}")
        message(STATUS "Brotli common: ${HALITE_BROTLI_COMMON_LIBRARY}")
    endif()
endif()

find_package(Threads REQUIRED)

if(HALITE_ENABLE_SQLITE)
    add_library(halite_sqlite3 OBJECT third_party/sqlite3/sqlite3.c)
    set_target_properties(halite_sqlite3 PROPERTIES
        C_VISIBILITY_PRESET hidden
        POSITION_INDEPENDENT_CODE ON
    )
    target_include_directories(halite_sqlite3 PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/third_party/sqlite3)
    target_compile_definitions(halite_sqlite3 PRIVATE
        SQLITE_THREADSAFE=1
        SQLITE_OMIT_LOAD_EXTENSION=1
        SQLITE_DQS=0
        SQLITE_ENABLE_FTS5=1
        SQLITE_ENABLE_MATH_FUNCTIONS=1
    )
    if(MSVC AND HALITE_MSVC_STATIC_RUNTIME)
        set_property(TARGET halite_sqlite3 PROPERTY MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")
    endif()
endif()

set(HALITE_OUTPUT_DIR "${CMAKE_BINARY_DIR}/bin/$<CONFIG>")

function(halite_add_target target lua_define lua_includedir)
    if(LUNAPACK_BUNDLED)
        set(_halite_target_type OBJECT)
    else()
        set(_halite_target_type SHARED)
    endif()
    set(_halite_sources
        src/entry_point.cpp
        src/halite_binding.cpp
        src/halite_buffer.cpp
        src/halite_codecs.cpp
        src/halite_codecs_toml.cpp
        src/halite_codecs_yaml.cpp
        src/halite_compression.cpp
        src/halite_archive.cpp
        src/halite_file.cpp
        src/halite_runtime.cpp
        src/halite_fs.cpp
        src/halite_fs_metadata.cpp
        src/halite_fs_stream.cpp
        src/halite_hash.cpp
        src/halite_kv.cpp
        src/halite_pipe.cpp
        third_party/dyn_sol/dyn_sol_core.cpp
    )
    if(HALITE_ENABLE_SQLITE)
        if(LUNAPACK_BUNDLED)
            list(APPEND _halite_sources src/halite_sqlite.cpp third_party/sqlite3/sqlite3.c)
        else()
            list(APPEND _halite_sources src/halite_sqlite.cpp $<TARGET_OBJECTS:halite_sqlite3>)
        endif()
    endif()
    if(HALITE_ENABLE_SODIUM)
        list(APPEND _halite_sources src/halite_sodium.cpp)
    endif()
    add_library(${target} ${_halite_target_type} ${_halite_sources})

    target_compile_definitions(${target} PRIVATE
        DYN_SOL_ENABLE
        DYN_SOL_USE_HEADERS
        DYN_SOL_USE_DEFINES
        ${lua_define}
        HALITE_VERSION="${HALITE_VERSION}"
    )

    if(HALITE_ENABLE_SQLITE)
        target_compile_definitions(${target} PRIVATE HALITE_ENABLE_SQLITE)
        if(LUNAPACK_BUNDLED)
            target_compile_definitions(${target} PRIVATE
                SQLITE_THREADSAFE=1
                SQLITE_OMIT_LOAD_EXTENSION=1
                SQLITE_DQS=0
                SQLITE_ENABLE_FTS5=1
                SQLITE_ENABLE_MATH_FUNCTIONS=1
            )
        endif()
    endif()
    if(HALITE_ENABLE_SODIUM)
        target_compile_definitions(${target} PRIVATE HALITE_ENABLE_SODIUM)
    endif()
    if(HALITE_ENABLE_ZLIB)
        target_compile_definitions(${target} PRIVATE HALITE_ENABLE_ZLIB)
    endif()
    if(HALITE_ENABLE_ZSTD)
        target_compile_definitions(${target} PRIVATE HALITE_ENABLE_ZSTD)
    endif()
    if(HALITE_ENABLE_BROTLI)
        target_compile_definitions(${target} PRIVATE HALITE_ENABLE_BROTLI)
    endif()

    if(WIN32)
        target_compile_definitions(${target} PRIVATE NOMINMAX WIN32_LEAN_AND_MEAN _WIN32_WINNT=0x0A00)
    endif()

    target_include_directories(${target} PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR}/src
        ${CMAKE_CURRENT_SOURCE_DIR}/third_party
        ${CMAKE_CURRENT_SOURCE_DIR}/third_party/nlohmann_json/include
        ${CMAKE_CURRENT_SOURCE_DIR}/third_party/tomlplusplus
        ${CMAKE_CURRENT_SOURCE_DIR}/third_party/fkyaml/single_include
        ${CMAKE_CURRENT_SOURCE_DIR}/third_party/dyn_sol/${lua_includedir}
    )
    if(HALITE_ENABLE_SQLITE)
        target_include_directories(${target} PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/third_party/sqlite3)
    endif()
    if(HALITE_ENABLE_SODIUM)
        target_include_directories(${target} PRIVATE ${HALITE_SODIUM_INCLUDE_DIR})
        if(HALITE_SODIUM_DEBUG_LIBRARY)
            target_link_libraries(${target} PRIVATE
                "$<$<CONFIG:Debug>:${HALITE_SODIUM_DEBUG_LIBRARY}>"
                "$<$<NOT:$<CONFIG:Debug>>:${HALITE_SODIUM_LIBRARY}>"
            )
        else()
            target_link_libraries(${target} PRIVATE ${HALITE_SODIUM_LIBRARY})
        endif()
    endif()
    if(HALITE_ENABLE_ZLIB)
        target_include_directories(${target} PRIVATE ${HALITE_ZLIB_INCLUDE_DIR})
        target_link_libraries(${target} PRIVATE ${HALITE_ZLIB_LIBRARY})
    endif()
    if(HALITE_ENABLE_ZSTD)
        target_include_directories(${target} PRIVATE ${HALITE_ZSTD_INCLUDE_DIR})
        target_link_libraries(${target} PRIVATE ${HALITE_ZSTD_LIBRARY})
    endif()
    if(HALITE_ENABLE_BROTLI)
        target_include_directories(${target} PRIVATE ${HALITE_BROTLI_INCLUDE_DIR})
        target_link_libraries(${target} PRIVATE
            ${HALITE_BROTLI_ENCODER_LIBRARY}
            ${HALITE_BROTLI_DECODER_LIBRARY}
            ${HALITE_BROTLI_COMMON_LIBRARY}
        )
    endif()

    target_compile_features(${target} PRIVATE cxx_std_20)
    target_link_libraries(${target} PRIVATE Threads::Threads)
    if(WIN32)
        target_link_libraries(${target} PRIVATE bcrypt)
    endif()

    set_target_properties(${target} PROPERTIES
        CXX_VISIBILITY_PRESET hidden
        C_VISIBILITY_PRESET hidden
        VISIBILITY_INLINES_HIDDEN YES
        POSITION_INDEPENDENT_CODE ON
    )
    if(NOT _halite_target_type STREQUAL "OBJECT")
        set_target_properties(${target} PROPERTIES
            OUTPUT_NAME "${target}_${HALITE_ARCH}"
            PREFIX ""
            RUNTIME_OUTPUT_DIRECTORY "${HALITE_OUTPUT_DIR}"
            LIBRARY_OUTPUT_DIRECTORY "${HALITE_OUTPUT_DIR}"
            ARCHIVE_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/lib/$<CONFIG>"
            PDB_OUTPUT_DIRECTORY "${HALITE_OUTPUT_DIR}"
        )
    endif()

    if(MSVC AND HALITE_MSVC_STATIC_RUNTIME)
        set_property(TARGET ${target} PROPERTY MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")
    endif()

    if(MSVC AND NOT _halite_target_type STREQUAL "OBJECT")
        set_property(TARGET ${target} PROPERTY INTERPROCEDURAL_OPTIMIZATION_RELEASE TRUE)
        target_compile_options(${target} PRIVATE "$<$<CONFIG:Release>:/Gw>")
        target_compile_options(${target} PRIVATE "$<$<AND:$<CONFIG:Release>,$<COMPILE_LANGUAGE:CXX>>:/Zc:inline>")
    endif()

    if(UNIX AND NOT APPLE)
        if(CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
            target_compile_options(${target} PRIVATE "$<$<CONFIG:Release>:-g0>")
            target_compile_options(${target} PRIVATE "$<$<CONFIG:Release>:-ffunction-sections>" "$<$<CONFIG:Release>:-fdata-sections>")
            target_link_options(${target} PRIVATE "$<$<CONFIG:Release>:-Wl,--gc-sections>")
        endif()
        target_link_libraries(${target} PRIVATE ${CMAKE_DL_LIBS})
        target_link_options(${target} PRIVATE "-Wl,--exclude-libs,ALL")
        target_link_options(${target} PRIVATE "$<$<CONFIG:Release>:-Wl,-s>")
        if(HALITE_ARCH STREQUAL "linuxarm")
            find_library(HALITE_ATOMIC_LIBRARY NAMES atomic)
            if(HALITE_ATOMIC_LIBRARY)
                target_link_libraries(${target} PRIVATE ${HALITE_ATOMIC_LIBRARY})
            endif()
        endif()
        if(HALITE_STATIC_STDLIB AND CMAKE_CXX_COMPILER_ID STREQUAL "GNU")
            target_link_options(${target} PRIVATE "-static-libstdc++" "-static-libgcc")
        endif()
    endif()
endfunction()

halite_add_target(halite_v51 DYN_SOL_USE_LUA51 lua/5.1)
halite_add_target(halite_v52 DYN_SOL_USE_LUA52 lua/5.2)
halite_add_target(halite_v53 DYN_SOL_USE_LUA53 lua/5.3)
halite_add_target(halite_v54 DYN_SOL_USE_LUA54 lua/5.4)
halite_add_target(halite_v55 DYN_SOL_USE_LUA55 lua/5.5)
halite_add_target(halite_vjit DYN_SOL_USE_LUAJIT lua/jit)
halite_add_target(halite_vluau DYN_SOL_USE_LUAU lua/luau)

include(CTest)
if(BUILD_TESTING AND NOT LUNAPACK_BUNDLED)
    add_subdirectory(tests)
endif()
