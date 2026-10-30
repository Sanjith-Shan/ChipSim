# ChipSim SystemC TLM-2.0 models (LT and AT), unit tests and vector runner.
# Built by scripts/build_systemc.sh; see systemc/README.md.
cmake_minimum_required(VERSION 3.16)
project(chipsim_systemc LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

find_package(SystemCLanguage CONFIG REQUIRED)
find_package(Python3 COMPONENTS Interpreter REQUIRED)

set(CHIPSIM_INCLUDE_DIR "${CMAKE_CURRENT_SOURCE_DIR}/../include"
    CACHE PATH "Directory holding the generated chipsim_dma_regs.h")

add_library(chipsim_sc STATIC
    src/bus.cpp
    src/dma_at.cpp
    src/dma_core.cpp
    src/dma_engine.cpp
    src/dma_lt.cpp
    src/memory.cpp
    src/platform.cpp
    src/vec.cpp)
target_include_directories(chipsim_sc PUBLIC src "${CHIPSIM_INCLUDE_DIR}")
target_compile_definitions(chipsim_sc PUBLIC SC_INCLUDE_DYNAMIC_PROCESSES)
target_compile_options(chipsim_sc PUBLIC -Wall -Wextra)
target_link_libraries(chipsim_sc PUBLIC SystemC::systemc)

add_executable(chipsim_sc_vec src/sc_vec_main.cpp)
target_link_libraries(chipsim_sc_vec PRIVATE chipsim_sc)

# ---------------------------------------------------------------- tests
enable_testing()

add_executable(chipsim_sc_tests tests/test_dma.cpp)
target_link_libraries(chipsim_sc_tests PRIVATE chipsim_sc)

# One CTest test per (case, style). A SystemC simulation cannot be elaborated twice in
# one process, so every case runs in its own process.
set(CASES_BOTH
    reset_values single_transfer chain_desc_irq
    err_desc_buserr err_src_buserr err_src_above_40_bits err_dst_buserr err_desc_align
    err_zero_len err_addr_align err_chain_len
    atomic_src_error abort_mid_read abort_mid_write abort_at_chunk_end abort_and_restart
    abort_leftover_burst abort_restart_at_chunk_boundary
    same_instant_start_competes
    soft_reset_mid_transfer w1c irq_mask ctrl_semantics chunking_4k burst_sizes
    perf_counters overlap_forward lat_params_and_dmi_invalidation)
set(CASES_LT lt_large_quantum lt_no_dmi)
set(CASES_AT at_contention_2 at_contention_4 at_bus_two_masters)
set(CASES_MIXED lt_equals_at_random)

foreach(case ${CASES_BOTH})
    foreach(style lt at)
        add_test(NAME ${case}.${style} COMMAND chipsim_sc_tests ${case} ${style})
    endforeach()
endforeach()
foreach(case ${CASES_LT})
    add_test(NAME ${case}.lt COMMAND chipsim_sc_tests ${case} lt)
endforeach()
foreach(case ${CASES_AT})
    add_test(NAME ${case}.at COMMAND chipsim_sc_tests ${case} at)
endforeach()
foreach(case ${CASES_MIXED})
    add_test(NAME ${case} COMMAND chipsim_sc_tests ${case} lt)
endforeach()

# Hand-written vectors: each runs in both styles and the two result files must match
# record for record (only the model name, options and wall_s may differ).
file(GLOB VEC_FILES CONFIGURE_DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/tests/vec/*.vec")
foreach(vec ${VEC_FILES})
    get_filename_component(vec_name ${vec} NAME_WE)
    add_test(NAME vec.${vec_name}
             COMMAND ${Python3_EXECUTABLE} -I ${CMAKE_CURRENT_SOURCE_DIR}/tests/vec_lt_vs_at.py
                     $<TARGET_FILE:chipsim_sc_vec> ${vec} ${CMAKE_CURRENT_BINARY_DIR}/vec-out)
endforeach()
add_test(NAME vec.bench_1ch
         COMMAND ${Python3_EXECUTABLE} -I ${CMAKE_CURRENT_SOURCE_DIR}/tests/vec_lt_vs_at.py
                 $<TARGET_FILE:chipsim_sc_vec> --bench channels=1,desc=8,len=1000,burst=3
                 ${CMAKE_CURRENT_BINARY_DIR}/vec-out)
# Contended vectors (AT only; LT has no contention by design): expected times by hand.
add_test(NAME vec_at.same_instant_start
         COMMAND ${Python3_EXECUTABLE} -I ${CMAKE_CURRENT_SOURCE_DIR}/tests/vec_expect.py
                 $<TARGET_FILE:chipsim_sc_vec> at
                 ${CMAKE_CURRENT_SOURCE_DIR}/tests/vec_at/same_instant_start.vec
                 ${CMAKE_CURRENT_BINARY_DIR}/vec-out 1:140 0:260 0x20=32)

# LAT_RD / LAT_WR must be >= 1 (REGISTERS.md 5): the runner refuses 0.
add_test(NAME vec.reject_lat0
         COMMAND chipsim_sc_vec --style lt --bench channels=1 --param lat_rd=0
                 --out ${CMAKE_CURRENT_BINARY_DIR}/vec-out/reject.jsonl)
set_tests_properties(vec.reject_lat0 PROPERTIES WILL_FAIL TRUE)
