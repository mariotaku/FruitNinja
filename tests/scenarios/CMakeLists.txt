# tests/scenarios/ -- deterministic gameplay scenario traces (behaviour goldens).
#
# test_scenario_trace drives a scripted scenario through real input and writes
# a game-level event trace (src/debug/Trace.h) to
# ${CMAKE_CURRENT_BINARY_DIR}/traces/<scenario>.trace, then compares it line by
# line with tests/golden/traces/<scenario>.trace. See
# tests/golden/traces/README.md for what is traced and how to update goldens.
#
# WHERE GOLDENS ARE COMPARED: Linux x86_64 only (FN_TRACE_GOLDEN). Traces
# carry %.3f floats from the physics/spawn maths; the last digit can differ
# across compilers, libm implementations and CPU architectures (x87 vs SSE,
# FMA contraction, ARM), so one committed golden can only match one platform.
# Linux x86_64 is what CI's build-test job (ubuntu-24.04, GCC) runs, so that is
# the reference. Everywhere else the same scenarios still run end to end
# through real input and the test only checks they complete.
#
# HOW TRACING IS ENABLED WITHOUT TOUCHING THE GAME: FN_TRACE() tap points
# compile to nothing unless FN_TRACE_ENABLED is defined. Defining it on
# fruit-ninja-game / mortar_engine would put it in the game executable, so on
# FN_TRACE_GOLDEN hosts this file builds CLONES of both libraries
# (fruit-ninja-game_trace / mortar_engine_trace: same sources, include dirs,
# definitions, options and links, plus FN_TRACE_ENABLED) and links only the
# scenario exe against them (fn_add_game_test ... TRACE_LIBS). The clone is
# made here, after every subdirectory has added its sources, so it sees the
# complete source lists; directory-level definitions are inherited from the
# root as for any target. FN_OGG_AUDIO builds are excluded because they set
# per-source properties (stb_vorbis defines, the generated loop table) in
# src/engine's directory scope, which a clone made here would not see.
#
# Regenerating goldens (Linux x86_64 build only):
#   cmake --build <build> --target update-traces
# or, for one scenario:
#   <build>/tests/test_scenario_trace classic --golden-dir=<src>/tests/golden/traces \
#       --out-dir=<build>/tests/scenarios/traces --update-golden

set(FN_TRACE_GOLDEN OFF)
if (CMAKE_SYSTEM_NAME STREQUAL "Linux"
        AND CMAKE_SYSTEM_PROCESSOR MATCHES "^(x86_64|AMD64|amd64)$"
        AND NOT FN_OGG_AUDIO)
    set(FN_TRACE_GOLDEN ON)
endif()
message(STATUS "Scenario trace golden comparison (FN_TRACE_GOLDEN) = ${FN_TRACE_GOLDEN}")

# fn_clone_lib_for_trace(<src> <dst>) -- STATIC copy of <src> with
# FN_TRACE_ENABLED defined; references to the other cloned lib are redirected.
function(fn_clone_lib_for_trace _src _dst)
    get_target_property(_srcs ${_src} SOURCES)
    get_target_property(_srcdir ${_src} SOURCE_DIR)
    set(_abs "")
    foreach(_s IN LISTS _srcs)
        if (_s MATCHES "^\\$<" OR IS_ABSOLUTE "${_s}")
            list(APPEND _abs "${_s}")
        else()
            list(APPEND _abs "${_srcdir}/${_s}")
        endif()
    endforeach()
    add_library(${_dst} STATIC ${_abs})

    foreach(_p INCLUDE_DIRECTORIES COMPILE_DEFINITIONS COMPILE_OPTIONS COMPILE_FEATURES
               INTERFACE_INCLUDE_DIRECTORIES INTERFACE_COMPILE_DEFINITIONS
               INTERFACE_COMPILE_OPTIONS INTERFACE_COMPILE_FEATURES
               LINK_LIBRARIES INTERFACE_LINK_LIBRARIES)
        get_target_property(_v ${_src} ${_p})
        if (NOT "${_v}" MATCHES "-NOTFOUND$" AND NOT "${_v}" STREQUAL "")
            if (_p MATCHES "LINK_LIBRARIES$")
                list(TRANSFORM _v REPLACE "^mortar_engine$" "mortar_engine_trace")
                list(TRANSFORM _v REPLACE "^fruit-ninja-game$" "fruit-ninja-game_trace")
            endif()
            set_property(TARGET ${_dst} PROPERTY ${_p} "${_v}")
        endif()
    endforeach()

    get_target_property(_deps ${_src} MANUALLY_ADDED_DEPENDENCIES)
    if (_deps)
        add_dependencies(${_dst} ${_deps})
    endif()

    target_compile_definitions(${_dst} PRIVATE FN_TRACE_ENABLED=1)
endfunction()

if (FN_TRACE_GOLDEN)
    fn_clone_lib_for_trace(mortar_engine mortar_engine_trace)
    fn_clone_lib_for_trace(fruit-ninja-game fruit-ninja-game_trace)
endif()

fn_add_game_test(test_scenario_trace test_scenario_trace.cpp TRACE_LIBS)
target_compile_definitions(test_scenario_trace PRIVATE
    FN_TEST
    FN_TRACE_COMPARE=$<BOOL:${FN_TRACE_GOLDEN}>)

set(FN_TRACE_GOLDEN_DIR "${CMAKE_SOURCE_DIR}/tests/golden/traces")
set(FN_TRACE_OUT_DIR "${CMAKE_CURRENT_BINARY_DIR}/traces")
set(FN_TRACE_SCENARIOS boot classic zen arcade dojo)

foreach(_scn IN LISTS FN_TRACE_SCENARIOS)
    add_test(NAME trace_${_scn}
             COMMAND test_scenario_trace ${_scn}
                     --golden-dir=${FN_TRACE_GOLDEN_DIR}
                     --out-dir=${FN_TRACE_OUT_DIR})
    # The add_test() override in tests/CMakeLists.txt appends "gl".
    set_property(TEST trace_${_scn} APPEND PROPERTY LABELS trace)
    set_tests_properties(trace_${_scn} PROPERTIES TIMEOUT 300)
endforeach()

# Rewrites every golden from a fresh run. Intentional changes only -- a changed
# golden in a PR needs binary evidence (tests/golden/traces/README.md).
if (FN_TRACE_GOLDEN)
    set(_fn_update_cmds "")
    foreach(_scn IN LISTS FN_TRACE_SCENARIOS)
        list(APPEND _fn_update_cmds
             COMMAND $<TARGET_FILE:test_scenario_trace> ${_scn}
                     --golden-dir=${FN_TRACE_GOLDEN_DIR}
                     --out-dir=${FN_TRACE_OUT_DIR}
                     --update-golden)
    endforeach()
    add_custom_target(update-traces
        ${_fn_update_cmds}
        COMMENT "Regenerating scenario trace goldens in ${FN_TRACE_GOLDEN_DIR}"
        VERBATIM)
    add_dependencies(update-traces test_scenario_trace)
endif()
