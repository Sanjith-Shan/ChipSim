# SPDX-License-Identifier: MIT
# ChipSim DMA RTL: Verilator model, vector runner and unit tests.
# Driven by scripts/build_rtl.sh; out-of-tree build only.
cmake_minimum_required(VERSION 3.16)
project(chipsim_rtl LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
if(NOT CMAKE_BUILD_TYPE)
  set(CMAKE_BUILD_TYPE Release)
endif()

# Extra Verilator flags (used by tests/mutants.sh: -Wno-fatal).
set(CSDMA_VERILATOR_EXTRA "" CACHE STRING "extra verilator arguments")

find_package(verilator 5.020 REQUIRED HINTS $ENV{VERILATOR_ROOT} /usr/share/verilator)

set(RTL_SOURCES
  ${CMAKE_CURRENT_SOURCE_DIR}/src/csdma_pkg.sv
  ${CMAKE_CURRENT_SOURCE_DIR}/src/csdma_arbiter.sv
  ${CMAKE_CURRENT_SOURCE_DIR}/src/csdma_axi_master.sv
  ${CMAKE_CURRENT_SOURCE_DIR}/src/csdma_channel.sv
  ${CMAKE_CURRENT_SOURCE_DIR}/src/csdma_regs.sv
  ${CMAKE_CURRENT_SOURCE_DIR}/src/csdma_top.sv)

# The model library: Verilated RTL + memory model + BFM/simulation wrapper.
add_library(csdma_model STATIC tb/axi_mem.cpp tb/csdma_sim.cpp)
target_include_directories(csdma_model PUBLIC
  ${CMAKE_CURRENT_SOURCE_DIR}/tb
  ${CMAKE_CURRENT_SOURCE_DIR}/../include)
# Warnings for our own sources only (the Verilator runtime sources are compiled into the
# same target and are not -Wextra clean).
set_source_files_properties(tb/axi_mem.cpp tb/csdma_sim.cpp PROPERTIES COMPILE_OPTIONS "-Wall;-Wextra")
verilate(csdma_model
  SOURCES ${RTL_SOURCES}
  TOP_MODULE csdma_top
  PREFIX Vcsdma_top
  TRACE_FST
  VERILATOR_ARGS -Wall --assert -O3 ${CSDMA_VERILATOR_EXTRA})

add_executable(chipsim_rtl_vec tb/vec_main.cpp)
target_link_libraries(chipsim_rtl_vec PRIVATE csdma_model)
target_compile_options(chipsim_rtl_vec PRIVATE -Wall -Wextra)

add_executable(chipsim_rtl_test tb/unit_tests.cpp)
target_link_libraries(chipsim_rtl_test PRIVATE csdma_model)
target_compile_options(chipsim_rtl_test PRIVATE -Wall -Wextra)
