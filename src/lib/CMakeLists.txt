# Copyright (c) 2025, 2026 acrion innovations GmbH
# Authors: Stefan Zipproth, s.zipproth@acrion.ch
#
# This file is part of zelph, see https://github.com/acrion/zelph and https://zelph.org
#
# zelph is offered under a commercial and under the AGPL license.
# For commercial licensing, contact us at https://acrion.ch/sales. For AGPL licensing, see below.
#
# AGPL licensing:
#
# zelph is free software: you can redistribute it and/or modify
# it under the terms of the GNU Affero General Public License as published by
# the Free Software Foundation, either version 3 of the License, or
# (at your option) any later version.
#
# zelph is distributed in the hope that it will be useful,
# but WITHOUT ANY WARRANTY; without even the implied warranty of
# MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE. See the
# GNU Affero General Public License for more details.
#
# You should have received a copy of the GNU Affero General Public License
# along with zelph. If not, see <https://www.gnu.org/licenses/>.

include(GenerateExportHeader)
include(CheckCXXCompilerFlag)
include(FetchContent)
include(CheckIPOSupported)

set(_ZELPH_USE_MIMALLOC_DEFAULT OFF)
if(CMAKE_SYSTEM_NAME STREQUAL "Linux" AND PROJECT_IS_TOP_LEVEL)
    set(_ZELPH_USE_MIMALLOC_DEFAULT ON)
endif()

option(ZELPH_USE_MIMALLOC
       "Enable mimalloc for standalone Linux builds of zelph"
       ${_ZELPH_USE_MIMALLOC_DEFAULT})

# mimalloc is a memory decision, not a speed one: it saves a great deal of RAM
# on the bulk workloads this engine exists for, and RAM is what binds there.
# ZELPH_USE_MIMALLOC=OFF is for isolating an allocator problem (and for ASAN,
# which an override renders silent) -- never for a build that loads a dump.
#
# --- Raising the pinned version -------------------------------------------
# The version is pinned rather than floating because a mismatch with the
# system libc is fatal and silent. v3.3.2 against glibc 2.44 segfaults BEFORE
# main, inside static initialization
# (std::ios_base_library_init -> std::locale -> newlocale -> free), on any
# input including none, with no output at all. Only the app is affected, since
# only the app links the override -- the test suite stays green throughout,
# so a green suite is no evidence that the binary runs.
#
# When raising it, in this order:
#   1. A build directory configured for the OLD version keeps stale rules.
#      Remove CMakeCache.txt and _deps/mimalloc-* and configure again, or the
#      same error survives every rebuild.
#   2. Build the DEFAULT target, not just zelph. Upstream ties its own
#      mimalloc-obj-target to mimalloc-static (which is why MI_BUILD_STATIC
#      stays ON below); a mismatch there fails "make all" while
#      "--target zelph" succeeds quietly.
#   3. Run the binary with empty input. An allocator that cannot initialize
#      dies before it can report anything, so exit code 139 is the whole
#      diagnosis.
#   4. Check the override actually took: `nm -D bin/zelph` must define free
#      and malloc, and `ldd bin/zelph` must NOT name libmimalloc -- the object
#      is linked in, the system package is not used and its version says
#      nothing about this one.
if(ZELPH_USE_MIMALLOC AND CMAKE_SYSTEM_NAME STREQUAL "Linux")
    set(MI_BUILD_SHARED OFF CACHE BOOL "" FORCE)
    # Upstream wires mimalloc-obj-target to mimalloc-static, so the OBJECT
    # build needs the static one to exist even though only the object is
    # linked. See point 2 above for how it fails when this is OFF.
    set(MI_BUILD_STATIC ON CACHE BOOL "" FORCE)
    set(MI_BUILD_OBJECT ON CACHE BOOL "" FORCE)
    set(MI_BUILD_TESTS OFF CACHE BOOL "" FORCE)
    set(MI_OVERRIDE ON CACHE BOOL "" FORCE)

    set(ZELPH_MIMALLOC_VERSION 3.4.5)
    FetchContent_Declare(
        mimalloc
        GIT_REPOSITORY https://github.com/microsoft/mimalloc.git
        GIT_TAG v${ZELPH_MIMALLOC_VERSION}
        SYSTEM
    )
    FetchContent_MakeAvailable(mimalloc)

    add_library(zelph_mimalloc_override INTERFACE)
    target_link_libraries(zelph_mimalloc_override INTERFACE
        mimalloc-obj
        "$<TARGET_OBJECTS:mimalloc-obj>"
    )
    # What the app is linked against, for the check that `zelph -v` confirms this
    # (tools/check_version_banner.py, registered in src/test).
    set_target_properties(zelph_mimalloc_override PROPERTIES
        ZELPH_MIMALLOC_VERSION ${ZELPH_MIMALLOC_VERSION})
endif()

FetchContent_Declare(
    janet
    GIT_REPOSITORY https://github.com/janet-lang/janet.git
    GIT_TAG v1.42.1
    SYSTEM
    SOURCE_SUBDIR ""
)

FetchContent_MakeAvailable(janet)

# Janet 1.42.1 frees the table of its top-level dynamic bindings during the
# first garbage collection cycle; the file patch_janet_gc.cmake explains the
# reason behind the crash in zelph and indicates when the patch is to be
# removed. The patch runs here, for every configuration, instead of being
# specified as the declaration's PATCH_COMMAND: FetchContent bypasses this
# phase when the source tree is provided via FETCHCONTENT_SOURCE_DIR_JANET,
# and also when the tree is populated before the patch's existence under
# FETCHCONTENT_FULLY_DISCONNECTED, while both builds below compile using this
# tree.
execute_process(
    COMMAND "${CMAKE_COMMAND}" "-DJANET_SOURCE_DIR=${janet_SOURCE_DIR}"
            -P "${CMAKE_CURRENT_SOURCE_DIR}/patch_janet_gc.cmake"
    RESULT_VARIABLE result
)
if(result)
    message(FATAL_ERROR "Patching Janet's gc.c failed: ${result}")
endif()

if(EMSCRIPTEN)
    # The Meson/ninja subprocess build cannot produce wasm objects. Instead,
    # generate Janet's amalgamated source with the HOST toolchain (the
    # bootstrap only emits a C file and must run on the build machine) and
    # compile that single file with emcc. This is the officially recommended
    # way to build Janet for Emscripten. CC=cc on the command line overrides
    # any CC set in the environment by the emsdk.
    #
    # make runs on every configuration and regenerates the amalgam solely when
    # a source file has been updated more recently than the existing amalgam,
    # such as `gc.c` once the patch mentioned above modifies a tree that
    # previously contained an amalgam.
    execute_process(
        COMMAND make CC=cc build/c/janet.c
        WORKING_DIRECTORY ${janet_SOURCE_DIR}
        RESULT_VARIABLE result
    )
    if(result)
        message(FATAL_ERROR "Janet amalgam generation failed: ${result}")
    endif()

    add_library(janet_lib STATIC ${janet_SOURCE_DIR}/build/c/janet.c)
    target_include_directories(janet_lib PUBLIC
        ${janet_SOURCE_DIR}/src/include
        ${janet_SOURCE_DIR}/src/conf
    )

    # setjmp/longjmp mode (used by the Janet VM) must match the C++ EH mode
    # of every other object in the final link.
    target_compile_options(janet_lib PRIVATE -fwasm-exceptions)
else()
    set(OLD_ENV_CC $ENV{CC})
    set(OLD_ENV_CXX $ENV{CXX})
    set(OLD_ENV_PATH $ENV{PATH})

    if (MSVC)
        set(MESON_OPTIONS "--vsenv")

        set(CLEAN_PATH_LIST "")
        file(TO_CMAKE_PATH "$ENV{PATH}" PATH_LIST)
        foreach (P IN LISTS PATH_LIST)
            if (NOT "${P}" MATCHES "Strawberry")
                list(APPEND CLEAN_PATH_LIST "${P}")
            endif ()
        endforeach ()
        list(JOIN CLEAN_PATH_LIST ";" NEW_PATH_STR)
        file(TO_NATIVE_PATH "${NEW_PATH_STR}" NEW_NATIVE_PATH)
        set(ENV{PATH} "${NEW_NATIVE_PATH}")

        set(BUILD_COMMAND meson compile -C build --verbose)
    else ()
        set(JANET_LIB_NAME "libjanet.a")
        set(MESON_OPTIONS "")

        set(ENV{CC} "${CMAKE_C_COMPILER}")
        set(ENV{CXX} "${CMAKE_CXX_COMPILER}")

        set(BUILD_COMMAND ninja -C build)
    endif ()

    if(CMAKE_C_COMPILER_TARGET)
        # Generate a Meson cross file for cross-compilation
        set(MESON_CROSS_FILE "${janet_SOURCE_DIR}/cross_file.ini")
        file(WRITE ${MESON_CROSS_FILE}
"[binaries]\n\
c = ['${CMAKE_C_COMPILER}', '--target=${CMAKE_C_COMPILER_TARGET}']\n\
cpp = ['${CMAKE_CXX_COMPILER}', '--target=${CMAKE_CXX_COMPILER_TARGET}']\n\
ar = 'aarch64-linux-gnu-ar'\n\
strip = 'aarch64-linux-gnu-strip'\n\
\n\
[host_machine]\n\
system = 'linux'\n\
cpu_family = 'aarch64'\n\
cpu = 'aarch64'\n\
endian = 'little'\n"
    )
        set(MESON_CROSS_ARGS "--cross-file" "${MESON_CROSS_FILE}")
    else()
        set(MESON_CROSS_ARGS "")
    endif()

    execute_process(
    COMMAND meson setup build --buildtype=release ${MESON_OPTIONS} ${MESON_CROSS_ARGS}
    WORKING_DIRECTORY ${janet_SOURCE_DIR}
    RESULT_VARIABLE result
)
    if (result)
        message(FATAL_ERROR "Janet Meson setup failed: ${result}")
    endif ()

    execute_process(
    COMMAND ${BUILD_COMMAND}
    WORKING_DIRECTORY ${janet_SOURCE_DIR}
    RESULT_VARIABLE result
)
    if (result)
        message(FATAL_ERROR "Janet build failed: ${result}")
    endif ()

    set(ENV{CC} "${OLD_ENV_CC}")
    set(ENV{CXX} "${OLD_ENV_CXX}")
    set(ENV{PATH} "${OLD_ENV_PATH}")

    if (MSVC)
        file(GLOB JANET_RUNTIME_DLLS "${janet_SOURCE_DIR}/build/janet-*.dll")
        list(LENGTH JANET_RUNTIME_DLLS JANET_RUNTIME_DLL_COUNT)
        if (JANET_RUNTIME_DLL_COUNT EQUAL 0)
            message(FATAL_ERROR "Janet runtime DLL not found in ${janet_SOURCE_DIR}/build")
        endif ()
        list(GET JANET_RUNTIME_DLLS 0 JANET_RUNTIME_DLL)

        add_library(janet_lib SHARED IMPORTED)

        set_target_properties(janet_lib PROPERTIES
        IMPORTED_IMPLIB "${janet_SOURCE_DIR}/build/janet.lib"
        IMPORTED_LOCATION "${JANET_RUNTIME_DLL}"
        INTERFACE_INCLUDE_DIRECTORIES "${janet_SOURCE_DIR}/src/include;${janet_SOURCE_DIR}/build"
    )

        # The import library resolves a Janet function to its unadorned name via a
        # thunk, yet a variable is exported by the DLL only under the form
        # __imp_<name>, like janet_parser_type, the reader of a %( line. Declaring
        # the import makes the compiler reference that name; Janet's own build
        # compiles the client it links to the DLL in the same fashion.
        target_compile_definitions(janet_lib INTERFACE JANET_DLL_IMPORT)
    else ()
        add_library(janet_lib STATIC IMPORTED)

        set_target_properties(janet_lib PROPERTIES
        IMPORTED_LOCATION ${janet_SOURCE_DIR}/build/${JANET_LIB_NAME}
        INTERFACE_INCLUDE_DIRECTORIES "${janet_SOURCE_DIR}/src/include;${janet_SOURCE_DIR}/build"
    )
    endif ()

    target_compile_definitions(janet_lib INTERFACE JANET_BUILD="amalgam")

    if (NOT WIN32)
        target_compile_options(janet_lib INTERFACE -pthread)
    endif ()
endif ()

FetchContent_Declare(
    unordered_dense
    GIT_REPOSITORY https://github.com/martinus/unordered_dense.git
    GIT_TAG v4.8.1
    SYSTEM
)

FetchContent_MakeAvailable(unordered_dense)

# BLAKE2b gives a blank node its identifier (Zelph::blank_id), so every build
# carries it, including the WebAssembly one. The reference implementation
# does not number versions, and the two tags in its repository predate its
# most recent fixes, so the pin is a commit, which versions.cpp prints as
# well.
set(ZELPH_BLAKE2_COMMIT ed1974ea83433eba7b2d95c5dcd9ac33cb847913)
FetchContent_Declare(
    blake2
    GIT_REPOSITORY https://github.com/BLAKE2/BLAKE2.git
    GIT_TAG ${ZELPH_BLAKE2_COMMIT}
    SYSTEM
)

FetchContent_GetProperties(blake2)
if (NOT blake2_POPULATED)
    FetchContent_Populate(blake2)
    add_library(blake2b STATIC
        ${blake2_SOURCE_DIR}/ref/blake2b-ref.c
    )
    target_include_directories(blake2b PUBLIC ${blake2_SOURCE_DIR}/ref)
    # The reference implementation assigns function names without a prefix
    # (blake2b, blake2b_init). Hidden, they remain excluded from the
    # shared library's exports, where a host program linking its own
    # BLAKE2 would otherwise encounter them.
    set_target_properties(blake2b PROPERTIES
        POSITION_INDEPENDENT_CODE ON
        C_VISIBILITY_PRESET hidden
    )
endif ()

if(NOT ZELPH_WASM)
    FetchContent_Declare(
    bzip2
    GIT_REPOSITORY https://gitlab.com/bzip2/bzip2.git
    GIT_TAG bzip2-1.0.8
    SYSTEM
)

    FetchContent_GetProperties(bzip2)
    if (NOT bzip2_POPULATED)
        FetchContent_Populate(bzip2)
        add_library(bz2 STATIC
        ${bzip2_SOURCE_DIR}/blocksort.c
        ${bzip2_SOURCE_DIR}/bzlib.c
        ${bzip2_SOURCE_DIR}/compress.c
        ${bzip2_SOURCE_DIR}/crctable.c
        ${bzip2_SOURCE_DIR}/decompress.c
        ${bzip2_SOURCE_DIR}/huffman.c
        ${bzip2_SOURCE_DIR}/randtable.c
    )
        target_include_directories(bz2 PUBLIC ${bzip2_SOURCE_DIR})
        if (MSVC)
            target_compile_definitions(bz2 PRIVATE _CRT_SECURE_NO_WARNINGS)
        endif ()
        set_target_properties(bz2 PROPERTIES POSITION_INDEPENDENT_CODE ON)
    endif ()

    FetchContent_Declare(
        CapnProto
        GIT_REPOSITORY https://github.com/capnproto/capnproto.git
        GIT_TAG v1.4.0
        SYSTEM
    )

    set(WITH_OPENSSL OFF CACHE BOOL "" FORCE)
    set(BUILD_TESTING OFF CACHE BOOL "" FORCE)

    FetchContent_MakeAvailable(CapnProto)

    # Suppress all warnings from Cap'n Proto targets (third-party), including LTO
    set(CAPNP_TARGETS
        kj
        kj-async
        kj-http
        kj-gzip
        kj-test
        capnp
        capnp-json
        capnp-rpc
        capnpc
        capnp_tool
        capnpc_cpp
        capnpc_capnp)

    foreach (target IN LISTS CAPNP_TARGETS)
        if (TARGET ${target})
            set_target_properties(${target} PROPERTIES POSITION_INDEPENDENT_CODE ON)
            if (CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
                target_compile_options(${target} PRIVATE -w)
                target_link_options(${target} PRIVATE -w)
            elseif (CMAKE_CXX_COMPILER_ID STREQUAL "MSVC")
                target_compile_options(${target} PRIVATE /w)
            endif ()
        endif ()
    endforeach ()

    capnp_generate_cpp(CAPNP_SRCS CAPNP_HDRS io/zelph.capnp)
endif()

if(ZELPH_WASM)
    # The playground links everything statically into one wasm module.
    set(ZELPH_LIB_TYPE STATIC)
    # Cap'n Proto based persistence (.bin load/save) and the Wikidata
    # importer are not part of the wasm build.
    set(ZELPH_PERSISTENCE_SOURCES "")
else()
    set(ZELPH_LIB_TYPE SHARED)
    set(ZELPH_PERSISTENCE_SOURCES
        io/bin_inspect.cpp
        io/bin_inspect.hpp
        io/chunk_directory.cpp
        io/chunk_directory.hpp
        io/data_manager.cpp
        io/read_async.cpp
        wikidata/wikidata.cpp
        ${CAPNP_SRCS}
    )
endif()

add_library(zelph_lib ${ZELPH_LIB_TYPE}
    capi/zelph_c.cpp
    capi/zelph_c.h

    interactive.cpp
    interactive.hpp
    repl_state.hpp

    script/command_executor.cpp
    script/command_executor.hpp
    script/command_executor_impl.hpp
    script/command_patterns.cpp
    script/commands_cluster.cpp
    script/commands_edit.cpp
    script/commands_engine.cpp
    script/commands_explain.cpp
    script/commands_explore.cpp
    script/commands_help.cpp
    script/commands_inference.cpp
    script/commands_names.cpp
    script/commands_session.cpp
    script/commands_wikidata.cpp
    script/janet_api_commands.cpp
    script/janet_api_display.cpp
    script/janet_api_facts.cpp
    script/janet_api_graph.cpp
    script/janet_api_neural.cpp
    script/janet_values.cpp
    script/script_engine.cpp
    script/script_engine.hpp
    script/script_engine_impl.hpp
    script/script_engine_setup.cpp
    script/script_keywords.cpp
    script/syntax_errors.cpp
    script/syntax_errors.hpp
    script/zelph_to_janet.cpp
    versions.cpp
    versions.hpp

    chrono/stopwatch.cpp
    chrono/stopwatch.hpp

    concurrency/thread_count.cpp
    concurrency/thread_count.hpp
    concurrency/thread_pool.hpp

    io/data_manager.hpp
    io/derivation_export.cpp
    io/derivation_export.hpp
    io/mermaid.cpp
    io/mermaid.hpp
    io/output.cpp
    io/output.hpp
    io/read_async.hpp

    network/adjacency_set.hpp
    network/answer.cpp
    network/answer.hpp
    network/container_reading.cpp
    network/container_reading.hpp
    network/contradiction_error.hpp
    network/fact_structure.hpp
    network/fact_structure_types.hpp
    network/manifest_loader.hpp
    network/namespace_table.cpp
    network/namespace_table.hpp
    network/network.hpp
    network/value_store.hpp
    network/neural.cpp
    network/neural.hpp
    network/numeric_order.cpp
    network/numeric_order.hpp
    network/reasoning.cpp
    network/reasoning_deduce.cpp
    network/reasoning_closure.cpp
    network/reasoning_compare.cpp
    network/reasoning_evaluate.cpp
    network/reasoning_explain.cpp
    network/reasoning_neural.cpp
    network/reasoning_pruning.cpp
    network/reasoning_seminaive.cpp
    network/reasoning_strata.cpp
    network/reasoning.hpp
    network/reasoning_profiler.hpp
    network/rule_identity.cpp
    network/rule_identity.hpp
    network/unification.cpp
    network/unification.hpp
    network/zelph.cpp
    network/zelph_caches.cpp
    network/zelph_display.cpp
    network/zelph_names.cpp
    network/zelph_maintenance.cpp
    network/zelph.hpp
    network/zelph_impl.hpp
    network/zelph_index.cpp
    network/zelph_iri.cpp
    network/zelph_literal.cpp
    network/zelph_persistence.cpp

    platform/platform_utils.cpp
    platform/platform_utils.hpp

    string/iri.cpp
    string/iri.hpp
    string/node_to_string.cpp
    string/node_to_string.hpp
    string/string_utils.cpp
    string/string_utils.hpp
    string/turtle_chars.hpp

    wikidata/import_diagnostics.hpp
    wikidata/wikidata_token_encoder.hpp
    wikidata/wikidata.hpp

    ${ZELPH_PERSISTENCE_SOURCES}
)

target_link_libraries(zelph_lib PUBLIC project_options)

if(ZELPH_WASM)
    # zelph_export.h (GenerateExportHeader) must resolve ZELPH_EXPORT to
    # nothing for a static library.
    target_compile_definitions(zelph_lib PUBLIC ZELPH_STATIC_DEFINE)
endif()

set(ZELPH_OPT_FLAGS "")

if (EMSCRIPTEN)
    # Keep the first wasm build simple and debuggable; LTO and unrolling are
    # (re)evaluated against real timings in M5. An instruction set floor is
    # meaningless for wasm32.
    list(APPEND ZELPH_OPT_FLAGS "-O3")
elseif (CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
    list(APPEND ZELPH_OPT_FLAGS "-O3")

    if (ZELPH_TARGET_IS_X86_64)
        if (ZELPH_NATIVE_ARCH)
            check_cxx_compiler_flag("-march=native" ZELPH_SUPPORTS_MARCH_NATIVE)
            if (ZELPH_SUPPORTS_MARCH_NATIVE)
                list(APPEND ZELPH_OPT_FLAGS "-march=native")
            else ()
                message(WARNING "ZELPH_NATIVE_ARCH is on, but the compiler rejects -march=native")
            endif ()
        else ()
            string(MAKE_C_IDENTIFIER "ZELPH_SUPPORTS_MARCH_${ZELPH_X86_BASELINE}" ZELPH_BASELINE_CACHE_VAR)
            check_cxx_compiler_flag("-march=${ZELPH_X86_BASELINE}" ${ZELPH_BASELINE_CACHE_VAR})
            if (${ZELPH_BASELINE_CACHE_VAR})
                list(APPEND ZELPH_OPT_FLAGS "-march=${ZELPH_X86_BASELINE}")
            else ()
                # Falling back to a lower floor by hand would ship a different
                # instruction set than the one the build declares, and the check
                # on the artefact would then measure against the wrong number.
                message(WARNING
                        "The compiler rejects -march=${ZELPH_X86_BASELINE}; building for its own "
                        "default instruction set instead. The result runs anywhere the compiler "
                        "targets by default, and is slower than a released build.")
            endif ()
        endif ()
    endif ()

    # CRITICAL: Do NOT use -ffast-math!
    # Janet uses NaN-boxing on 64-bit systems to pack type information and pointers into double-precision floats.
    # -ffast-math enables -ffinite-math-only, which assumes NaNs do not exist. This causes the compiler to
    # optimize away the bitwise checks Janet uses to distinguish objects (NaNs) from numbers, breaking
    # the type system completely and leading to undefined behavior (e.g. strings treated as 0.0).
    list(APPEND ZELPH_OPT_FLAGS "-flto=auto" "-funroll-loops")

    if (CMAKE_CXX_COMPILER_ID STREQUAL "GNU")
        list(APPEND ZELPH_OPT_FLAGS "-fomit-frame-pointer")
        if (CMAKE_CXX_COMPILER_VERSION VERSION_GREATER_EQUAL 9.0)
            list(APPEND ZELPH_OPT_FLAGS "-fno-semantic-interposition")
        endif ()
    elseif (CMAKE_CXX_COMPILER_ID STREQUAL "Clang")
        list(APPEND ZELPH_OPT_FLAGS "-fomit-frame-pointer")
    endif ()

elseif (MSVC)
    # /Gw lets the linker discard data that no one reads, /Ob3 raises the
    # inlining budget beyond what /O2 sets. Both leave the program's meaning
    # unchanged. Two things are intentionally omitted. /fp:fast matches the
    # trap described above with -ffast-math and would break Janet's NaN
    # boxing in exactly the same way. And no /arch: at all: it would raise
    # what the artefact demands of a processor, which is the property
    # safeguarded by the check beside the tests.
    list(APPEND ZELPH_OPT_FLAGS "/O2" "/Oi" "/Ot" "/GL" "/Gw")
    if (MSVC_VERSION GREATER_EQUAL 1927)
        list(APPEND ZELPH_OPT_FLAGS "/Ob3")
    endif ()
    set(CMAKE_EXE_LINKER_FLAGS_RELEASE "${CMAKE_EXE_LINKER_FLAGS_RELEASE} /LTCG")
    set(CMAKE_SHARED_LINKER_FLAGS_RELEASE "${CMAKE_SHARED_LINKER_FLAGS_RELEASE} /LTCG")
endif ()

target_compile_options(zelph_lib PRIVATE $<$<CONFIG:Release>:${ZELPH_OPT_FLAGS}>)

target_link_libraries(zelph_lib PRIVATE unordered_dense::unordered_dense janet_lib blake2b)
target_compile_definitions(zelph_lib PRIVATE ZELPH_BLAKE2_COMMIT="${ZELPH_BLAKE2_COMMIT}")
if(NOT ZELPH_WASM)
    target_link_libraries(zelph_lib PRIVATE CapnProto::capnp bz2)
endif()

if (WIN32)
    # ws2_32 and Mswsock are required by Janet
    target_link_libraries(zelph_lib PRIVATE ws2_32 Mswsock)
elseif(NOT APPLE)
    # dl is required by Janet for loading native modules via dlopen
    target_link_libraries(zelph_lib PRIVATE dl)
endif()

if(NOT ZELPH_WASM)
    # Promote Cap'n Proto includes to SYSTEM to suppress their warnings
    get_target_property(_capnp_includes CapnProto::capnp INTERFACE_INCLUDE_DIRECTORIES)
    if(_capnp_includes)
        target_include_directories(zelph_lib SYSTEM PRIVATE ${_capnp_includes})
    endif()
endif()

set_source_files_properties(${CAPNP_SRCS} PROPERTIES COMPILE_OPTIONS "-w")

if(NOT EMSCRIPTEN)
    # Enable IPO/LTO if available
    check_ipo_supported(RESULT IPO_SUPPORTED OUTPUT IPO_OUTPUT)
    if (IPO_SUPPORTED)
        message(STATUS "IPO/LTO enabled")
        set_property(TARGET zelph_lib PROPERTY INTERPROCEDURAL_OPTIMIZATION TRUE)
    else ()
        message(STATUS "IPO/LTO not supported: ${IPO_OUTPUT}")
    endif()
endif()

generate_export_header(zelph_lib
    BASE_NAME ZELPH
    EXPORT_FILE_NAME ${CMAKE_CURRENT_BINARY_DIR}/zelph_export.h
)

configure_file(
    network/zelph_version.hpp.in
    ${CMAKE_CURRENT_BINARY_DIR}/zelph_version.hpp
    @ONLY
)

target_include_directories(zelph_lib PUBLIC
    $<BUILD_INTERFACE:${CMAKE_CURRENT_BINARY_DIR}>
    $<BUILD_INTERFACE:${CMAKE_CURRENT_BINARY_DIR}/io>
    $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}>
    $<INSTALL_INTERFACE:${CMAKE_INSTALL_INCLUDEDIR}/zelph>
)

if (${CMAKE_SYSTEM_NAME} MATCHES "Darwin")
    set_target_properties(zelph_lib PROPERTIES MACOSX_RPATH ON)
endif ()

set_target_properties(zelph_lib PROPERTIES OUTPUT_NAME zelph)

# A Windows DLL offers only what carries __declspec(dllexport), while an ELF
# shared object offers everything by default -- so a missing ZELPH_EXPORT is
# invisible here and a linker error there. generate_export_header maps the
# macro to visibility("default") on GCC and Clang, so hiding the rest makes
# this library offer exactly what the DLL offers, and the mistake surfaces on
# the machine it was made on.
#
# This narrows what the shipped library exports. The C ABI (zelph_c.h), which
# the Rust layer and any other FFI consumer binds to, is marked in full and is
# unaffected; the Rust test suite is run against this setting.
set_target_properties(zelph_lib PROPERTIES
    CXX_VISIBILITY_PRESET     hidden
    VISIBILITY_INLINES_HIDDEN ON
)

install(TARGETS zelph_lib
    EXPORT zelph_libTargets
    LIBRARY DESTINATION ${CMAKE_INSTALL_LIBDIR}
    ARCHIVE DESTINATION ${CMAKE_INSTALL_LIBDIR}
    RUNTIME DESTINATION ${CMAKE_INSTALL_BINDIR}
)

install(DIRECTORY ${CMAKE_CURRENT_SOURCE_DIR}/ DESTINATION ${CMAKE_INSTALL_INCLUDEDIR}/zelph
    FILES_MATCHING PATTERN "*.hpp" PATTERN "*.h"
    PATTERN "CMakeLists.txt" EXCLUDE
)

install(FILES ${CAPNP_HDRS} DESTINATION ${CMAKE_INSTALL_INCLUDEDIR}/zelph)

# Generated next to the objects, so the directory install above does not see
# it - although every public header includes it, the C ABI header included.
install(FILES ${CMAKE_CURRENT_BINARY_DIR}/zelph_export.h DESTINATION ${CMAKE_INSTALL_INCLUDEDIR}/zelph)

option(ENABLE_PGO "Enable Profile Guided Optimization" OFF)
if (ENABLE_PGO)
    if (CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
        # Instrumentation for PGO
        if (NOT PGO_GENERATE)
            # Normal build with PGO data
            set(CMAKE_CXX_FLAGS "${CMAKE_CXX_FLAGS} -fprofile-use")
            message(STATUS "Using PGO data for optimization")
        else ()
            # Build for generating PGO data
            set(CMAKE_CXX_FLAGS "${CMAKE_CXX_FLAGS} -fprofile-generate")
            message(STATUS "Building with instrumentation for PGO data generation")
        endif ()
    endif ()
endif ()
