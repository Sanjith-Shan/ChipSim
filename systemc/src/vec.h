// SPDX-License-Identifier: MIT
// Compiled test vectors (.vec, docs/CONTRACT.md "Vector format") and their interpreter.
#pragma once

#include <cstdint>
#include <iosfwd>
#include <map>
#include <string>
#include <vector>

namespace chipsim {

class Testbench;

struct VecOp {
    enum class Kind { P, W, R, MW, MF, MR, ADV, WAIT, END };
    Kind kind;
    std::string name;            // P: parameter name
    std::uint64_t a = 0, b = 0, c = 0;
    std::vector<unsigned char> bytes;  // MW
};

struct VecProgram {
    std::vector<VecOp> ops;
    std::map<std::string, unsigned> params;  // from P lines
};

// Parses a .vec file. Throws std::runtime_error ("line N: ...") on malformed input.
VecProgram parse_vec(std::istream& in);
// Writes a program back as a .vec file.
void write_vec(std::ostream& out, const VecProgram& prog);

// Synthetic workload for benchmarks: `channels` channels (1..4) each walk a chain of
// `desc` descriptors of `len` bytes with CH_CTRL.BURST = `burst`, all started at t = 0.
// The program waits for every channel, then reads status, perf counters and the
// destination hashes. It is an ordinary vector, so every model can run it.
struct BenchSpec {
    unsigned channels = 1, desc = 16, len = 4096, burst = 4;
};
BenchSpec parse_bench_spec(const std::string& spec);  // "channels=4,desc=64,len=256,burst=2"
VecProgram make_bench(const BenchSpec& spec);

// Contract helpers (CONTRACT.md "PRNG for MF", "Hash for MR").
std::vector<unsigned char> xorshift_fill(std::uint32_t seed, std::size_t len);
std::uint64_t fnv1a64(const unsigned char* data, std::size_t len);

// Runs every op on `tb` and writes the op and irq records as JSON lines to `out` (the
// header and end records are the caller's). Throws std::runtime_error if the program
// has no END. Returns the number of ops run.
std::uint64_t run_vec(const VecProgram& prog, Testbench& tb, std::ostream& out);

// Current simulated time in whole nanoseconds.
std::uint64_t sim_now_ns();

}  // namespace chipsim
