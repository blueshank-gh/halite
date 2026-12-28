set(HALITE_TEST_LUA "" CACHE FILEPATH "Path to a Lua shared library used by the e2e tests")
set(HALITE_TEST_LUAU "" CACHE FILEPATH "Path to a Luau shared library used by Luau test targets")

if(WIN32)
    set(_halite_bundled_luajit "${PROJECT_SOURCE_DIR}/test-runtimes/luajit/lua51.dll")
    set(_halite_bundled_luau "${PROJECT_SOURCE_DIR}/test-runtimes/luau/Luau.dll")
    set(_halite_lua51_default "${PROJECT_SOURCE_DIR}/test-runtimes/lua-5.1.5/lua51.dll")
    set(_halite_lua52_default "${PROJECT_SOURCE_DIR}/test-runtimes/lua-5.2.4/lua52.dll")
    set(_halite_lua53_default "${PROJECT_SOURCE_DIR}/test-runtimes/lua-5.3.6/lua53.dll")
    set(_halite_lua54_default "${PROJECT_SOURCE_DIR}/test-runtimes/lua-5.4.7/lua54.dll")
    set(_halite_lua55_default "${PROJECT_SOURCE_DIR}/test-runtimes/lua-5.5.1/lua55.dll")
else()
    set(_halite_bundled_luajit "${PROJECT_SOURCE_DIR}/test-runtimes/luajit/libluajit.so")
    set(_halite_bundled_luau "${PROJECT_SOURCE_DIR}/test-runtimes/luau/libluau.so")
    set(_halite_lua51_default "${PROJECT_SOURCE_DIR}/test-runtimes/lua-5.1.5/liblua51.so")
    set(_halite_lua52_default "${PROJECT_SOURCE_DIR}/test-runtimes/lua-5.2.4/liblua52.so")
    set(_halite_lua53_default "${PROJECT_SOURCE_DIR}/test-runtimes/lua-5.3.6/liblua53.so")
    set(_halite_lua54_default "${PROJECT_SOURCE_DIR}/test-runtimes/lua-5.4.7/liblua54.so")
    set(_halite_lua55_default "${PROJECT_SOURCE_DIR}/test-runtimes/lua-5.5.1/liblua55.so")
endif()

set(HALITE_TEST_LUA51 "${_halite_lua51_default}" CACHE FILEPATH "Lua 5.1 runtime library for per-version e2e tests")
set(HALITE_TEST_LUA52 "${_halite_lua52_default}" CACHE FILEPATH "Lua 5.2 runtime library for per-version e2e tests")
set(HALITE_TEST_LUA53 "${_halite_lua53_default}" CACHE FILEPATH "Lua 5.3 runtime library for per-version e2e tests")
set(HALITE_TEST_LUA54 "${_halite_lua54_default}" CACHE FILEPATH "Lua 5.4 runtime library for per-version e2e tests")
set(HALITE_TEST_LUA55 "${_halite_lua55_default}" CACHE FILEPATH "Lua 5.5 runtime library for per-version e2e tests")

if(NOT HALITE_TEST_LUA AND EXISTS "${_halite_bundled_luajit}")
    set(HALITE_TEST_LUA "${_halite_bundled_luajit}")
    message(STATUS "using bundled LuaJIT runtime: ${HALITE_TEST_LUA}")
endif()
if(NOT HALITE_TEST_LUAU AND EXISTS "${_halite_bundled_luau}")
    set(HALITE_TEST_LUAU "${_halite_bundled_luau}")
    message(STATUS "using bundled Luau runtime: ${HALITE_TEST_LUAU}")
endif()

if(NOT HALITE_TEST_LUA)
    find_library(HALITE_TEST_LUA_DISCOVERED
        NAMES lua5.5 lua55 lua5.4 lua54 lua5.3 lua53 lua5.2 lua52 lua5.1 lua51 luajit-5.1 lua
    )
    if(HALITE_TEST_LUA_DISCOVERED)
        set(HALITE_TEST_LUA "${HALITE_TEST_LUA_DISCOVERED}")
    endif()
endif()

foreach(target halite_v51 halite_v52 halite_v53 halite_v54 halite_v55 halite_vjit halite_vluau)
    add_test(NAME artifact_${target}
        COMMAND ${CMAKE_COMMAND}
            -DARTIFACT=$<TARGET_FILE:${target}>
            -P ${CMAKE_CURRENT_SOURCE_DIR}/check_artifact.cmake
    )
endforeach()

function(halite_add_e2e_host target lua_define lua_includedir host_version)
    add_executable(${target}
        e2e_host_test.cpp
        ${PROJECT_SOURCE_DIR}/third_party/dyn_sol/dyn_sol_core.cpp
    )
    target_compile_definitions(${target} PRIVATE
        DYN_SOL_ENABLE
        DYN_SOL_USE_HEADERS
        DYN_SOL_USE_DEFINES
        ${lua_define}
        HALITE_HOST_VERSION=${host_version}
    )
    if(WIN32)
        target_compile_definitions(${target} PRIVATE WIN32_LEAN_AND_MEAN)
    endif()
    target_include_directories(${target} PRIVATE
        ${PROJECT_SOURCE_DIR}/src
        ${PROJECT_SOURCE_DIR}/third_party
        ${PROJECT_SOURCE_DIR}/third_party/dyn_sol/lua/${lua_includedir}
    )
    target_compile_features(${target} PRIVATE cxx_std_20)
    set_target_properties(${target} PROPERTIES
        RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/bin/$<CONFIG>"
    )
    if(MSVC AND HALITE_MSVC_STATIC_RUNTIME)
        # DynSOL frees Luau compiler output with the host CRT, so debug host builds fail with /MTd.
        set_property(TARGET ${target} PROPERTY MSVC_RUNTIME_LIBRARY "MultiThreaded")
    endif()
    if(UNIX AND NOT APPLE)
        target_link_libraries(${target} PRIVATE ${CMAKE_DL_LIBS})
    endif()
endfunction()

halite_add_e2e_host(halite_e2e_host DYN_SOL_USE_LUAJIT jit 51)
halite_add_e2e_host(halite_e2e_host_luau DYN_SOL_USE_LUAU luau 750)
halite_add_e2e_host(halite_e2e_host_v51 DYN_SOL_USE_LUA51 5.1 51)
halite_add_e2e_host(halite_e2e_host_v52 DYN_SOL_USE_LUA52 5.2 52)
halite_add_e2e_host(halite_e2e_host_v53 DYN_SOL_USE_LUA53 5.3 53)
halite_add_e2e_host(halite_e2e_host_v54 DYN_SOL_USE_LUA54 5.4 54)
halite_add_e2e_host(halite_e2e_host_v55 DYN_SOL_USE_LUA55 5.5 55)

function(halite_add_e2e_test name host lua_path module_target script)
    if(lua_path AND EXISTS "${lua_path}" AND TARGET ${module_target})
        add_test(NAME ${name}
            COMMAND ${host}
                --lua "${lua_path}"
                --module $<TARGET_FILE:${module_target}>
                --script "${CMAKE_CURRENT_SOURCE_DIR}/${script}"
        )
        set_tests_properties(${name} PROPERTIES TIMEOUT 60)
    endif()
endfunction()

function(halite_add_version_tests tag host lua_path module_target)
    halite_add_e2e_test("e2e_${tag}_runtime" ${host} "${lua_path}" ${module_target} e2e_runtime.lua)
    halite_add_e2e_test("e2e_${tag}_buffer" ${host} "${lua_path}" ${module_target} e2e_buffer.lua)
    halite_add_e2e_test("e2e_${tag}_hash" ${host} "${lua_path}" ${module_target} e2e_hash.lua)
    halite_add_e2e_test("e2e_${tag}_compression" ${host} "${lua_path}" ${module_target} e2e_compression.lua)
    halite_add_e2e_test("e2e_${tag}_archive" ${host} "${lua_path}" ${module_target} e2e_archive.lua)
    halite_add_e2e_test("e2e_${tag}_codecs" ${host} "${lua_path}" ${module_target} e2e_codecs.lua)
    halite_add_e2e_test("e2e_${tag}_toml_yaml" ${host} "${lua_path}" ${module_target} e2e_toml_yaml.lua)
    halite_add_e2e_test("e2e_${tag}_fs" ${host} "${lua_path}" ${module_target} e2e_fs.lua)
    halite_add_e2e_test("e2e_${tag}_fs_metadata" ${host} "${lua_path}" ${module_target} e2e_fs_metadata.lua)
    halite_add_e2e_test("e2e_${tag}_fs_stream" ${host} "${lua_path}" ${module_target} e2e_fs_stream.lua)
    halite_add_e2e_test("e2e_${tag}_pipe" ${host} "${lua_path}" ${module_target} e2e_pipe.lua)
    halite_add_e2e_test("e2e_${tag}_kv" ${host} "${lua_path}" ${module_target} e2e_kv.lua)
    if(HALITE_ENABLE_SQLITE)
        halite_add_e2e_test("e2e_${tag}_sqlite" ${host} "${lua_path}" ${module_target} e2e_sqlite.lua)
    endif()
    if(HALITE_ENABLE_SODIUM)
        halite_add_e2e_test("e2e_${tag}_sodium" ${host} "${lua_path}" ${module_target} e2e_sodium.lua)
    endif()
    halite_add_e2e_test("e2e_${tag}_shutdown" ${host} "${lua_path}" ${module_target} e2e_shutdown.lua)
endfunction()

halite_add_version_tests(vjit halite_e2e_host "${HALITE_TEST_LUA}" halite_vjit)
halite_add_version_tests(v51 halite_e2e_host_v51 "${HALITE_TEST_LUA51}" halite_v51)
halite_add_version_tests(v52 halite_e2e_host_v52 "${HALITE_TEST_LUA52}" halite_v52)
halite_add_version_tests(v53 halite_e2e_host_v53 "${HALITE_TEST_LUA53}" halite_v53)
halite_add_version_tests(v54 halite_e2e_host_v54 "${HALITE_TEST_LUA54}" halite_v54)
halite_add_version_tests(v55 halite_e2e_host_v55 "${HALITE_TEST_LUA55}" halite_v55)
halite_add_version_tests(vluau halite_e2e_host_luau "${HALITE_TEST_LUAU}" halite_vluau)

if(HALITE_TEST_LUA AND EXISTS "${HALITE_TEST_LUA}" AND TARGET halite_vjit)
    add_test(NAME e2e_vjit_shutdown_gmod
        COMMAND halite_e2e_host
            --lua "${HALITE_TEST_LUA}"
            --module $<TARGET_FILE:halite_vjit>
            --gmod-close
            --script "${CMAKE_CURRENT_SOURCE_DIR}/e2e_shutdown.lua"
    )
    add_test(NAME e2e_vjit_gmod_cycles
        COMMAND halite_e2e_host
            --lua "${HALITE_TEST_LUA}"
            --module $<TARGET_FILE:halite_vjit>
            --gmod-close
            --cycles 2
            --script "${CMAKE_CURRENT_SOURCE_DIR}/e2e_runtime.lua"
    )
    set_tests_properties(e2e_vjit_shutdown_gmod e2e_vjit_gmod_cycles PROPERTIES TIMEOUT 60)
endif()

function(halite_add_build_group group)
    add_custom_target(halite_group_${group})
    foreach(target IN LISTS ARGN)
        if(TARGET ${target})
            add_dependencies(halite_group_${group} ${target})
        endif()
    endforeach()
endfunction()

halite_add_build_group(v51 halite_v51 halite_e2e_host_v51)
halite_add_build_group(v52 halite_v52 halite_e2e_host_v52)
halite_add_build_group(v53 halite_v53 halite_e2e_host_v53)
halite_add_build_group(v54 halite_v54 halite_e2e_host_v54)
halite_add_build_group(v55 halite_v55 halite_e2e_host_v55)
halite_add_build_group(vjit halite_vjit halite_e2e_host)
halite_add_build_group(vluau halite_vluau halite_e2e_host_luau)
halite_add_build_group(common
    halite_e2e_host
    halite_e2e_host_luau
    halite_e2e_host_v51
    halite_e2e_host_v52
    halite_e2e_host_v53
    halite_e2e_host_v54
    halite_e2e_host_v55
)
