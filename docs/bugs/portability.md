# Portability: bugs found building on macOS (Apple Silicon)

Real problems hit making `scripts/build_systemc.sh` and `scripts/build_rtl.sh` build and run
natively on macOS 26 / arm64 (Apple clang 17, Homebrew Verilator 5.054, cmake 4.3). Ubuntu
24.04 (g++, Verilator 5.020) behaviour is unchanged. Symptom, how it was caught, root cause, fix.

## P1. `sc_time(cyc(n), SC_NS)` is ambiguous on macOS

- **Symptom:** `systemc/tests/test_dma.cpp` failed to compile at lines 768, 784, 867, 877:
  `call to constructor of 'sc_time' is ambiguous` (candidates `sc_time(double, sc_time_unit)` and
  `sc_time(value_type, bool)`).
- **Caught by:** first `scripts/build_systemc.sh` on the Mac.
- **Root cause:** `cyc()` returns `std::uint64_t`. On Linux that is `unsigned long`, which is
  not `sc_time::value_type` (`unsigned long long`), so both overloads need a conversion and the
  `double, sc_time_unit` one wins on its exact second argument. On macOS `std::uint64_t` *is*
  `unsigned long long`: the first argument of `(value_type, bool)` matches exactly, `SC_NS`
  converts to `bool`, and neither overload is better. Code that compiles on one LP64 platform
  but not another because `uint64_t` is a different type.
- **Fix:** `sc_time(static_cast<double>(cyc(n)), SC_NS)` at the four sites, as the rest of the
  code already does (`vec.cpp`). Same overload Linux picked before, so no behaviour change.

## P2. Verilator 5.054's FST writer needs lz4, outside clang's default search path

- **Symptom:** `scripts/build_rtl.sh` failed compiling Verilator's own
  `verilated_fst_c.cpp`: `fstcpp/fstcpp_writer.cpp: 'lz4.h' file not found`.
- **Caught by:** first `scripts/build_rtl.sh` on the Mac.
- **Root cause:** newer Verilator's FST writer includes `<lz4.h>` and its CMake package links
  `-llz4 -lz` without adding any include or library directory. Homebrew installs lz4 (a
  Verilator dependency) under `/opt/homebrew`, which Apple clang does not search by default.
  Ubuntu's Verilator 5.020 does not use lz4, and `/usr/include` is searched anyway.
- **Fix:** `scripts/build_rtl.sh` passes `-I$(brew --prefix)/include` and `-L$(brew --prefix)/lib`
  at configure time, only when `uname -s` is `Darwin` and `brew` exists.

## Not bugs (recorded so nobody chases them)

- Verilator 5.054 `--lint-only -Wall --assert` on `rtl/src`: clean, no new warnings.
- clang warns (`-Wsign-compare`, `-Wunused-parameter`, `-Wparentheses-equality`) only in
  Verilator's runtime headers and generated code, none in `rtl/tb`. `ld` warns about duplicate
  `-llz4 -lpthread -lz` from Verilator's CMake package. Harmless.
- `rtl/tb/axi_mem.cpp` `mmap(MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE)` works on macOS as is.
- Outputs are byte-identical: all 29 directed vectors give the same records on sc-lt, sc-at and rtl
  as the Linux run (`results/crosscheck/v2`, except `s2_2_desc_ptr_while_busy`, which was edited
  after that run). Two random vectors (seed 7) also give the same RTL output from both hosts.
