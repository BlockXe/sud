cmake_minimum_required(VERSION 3.16)
project(sud LANGUAGES C)

if(NOT ANDROID)
    message(FATAL_ERROR "Use the Android NDK toolchain (CMAKE_TOOLCHAIN_FILE).")
endif()

option(SUD_STATIC "Build fully static executables (error logs use stderr)" OFF)

set(SUD_SOURCES src/daemon.c src/pts.c src/su.c)

function(add_su_target name compat)
    add_executable(${name} ${SUD_SOURCES})
    target_compile_features(${name} PRIVATE c_std_11)
    target_include_directories(${name} PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/include")
    target_compile_options(${name} PRIVATE -Wall -Wextra)
    target_compile_definitions(${name} PRIVATE SU_COMPAT_PTY=${compat})
    set_target_properties(${name} PROPERTIES
        RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/bin")
    if(SUD_STATIC)
        # The NDK has no public static liblog; use the header-only stderr logger.
        target_compile_definitions(${name} PRIVATE SU_STATIC_LINK=1)
        target_link_options(${name} PRIVATE -static -no-pie)
    else()
        target_link_libraries(${name} PRIVATE log)
    endif()
endfunction()

add_su_target(su 0)
add_su_target(su-compat 1)
