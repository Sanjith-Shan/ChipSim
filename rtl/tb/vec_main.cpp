// SPDX-License-Identifier: MIT
//
// chipsim_rtl_vec: run one compiled .vec file on the RTL and write JSON-lines results.
//
//   chipsim_rtl_vec --vec in.vec --out out.jsonl [--param lat_rd=N --param lat_wr=N]
//                   [--trace file.fst]
//
// Format and semantics: docs/CONTRACT.md "Vector format". Parameters: defaults, then the
// vector's `P` lines, then --param (the command line wins).
//
// Time: the vector owns time, but register access on the RTL is not zero-time (a write takes
// 1 cycle, a read 2). The runner keeps the vector clock Tv next to the simulation clock Ts
// (Ts >= Tv). Register and memory ops advance only Ts; ADV/WAIT then run the simulation only
// until the *vector* deadline, so the debt is paid back there. After a WAIT that sees an
// interrupt, Tv catches up with Ts. Every reported `t` is the true simulation time.
//
// Exit status: 0 = ran to END; 1 = runtime error (assertion, hang, bad memory op);
// 2 = bad command line or malformed vector.

#include <algorithm>
#include <chrono>
#include <cinttypes>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <map>
#include <sstream>
#include <stdexcept>
#include <string>
#include <vector>

#include "csdma_sim.h"

namespace {

struct UsageError : std::runtime_error {
  using std::runtime_error::runtime_error;
};

struct Op {
  std::string              name;
  std::vector<std::string> args;
  int                      line;
};

uint64_t parse_hex(const std::string& s, int line) {
  if (s.size() < 3 || s[0] != '0' || (s[1] != 'x' && s[1] != 'X'))
    throw UsageError("line " + std::to_string(line) + ": expected 0x-prefixed hex, got '" + s + "'");
  size_t   pos = 0;
  uint64_t v   = std::stoull(s.substr(2), &pos, 16);
  if (pos != s.size() - 2) throw UsageError("line " + std::to_string(line) + ": bad hex '" + s + "'");
  return v;
}

uint64_t parse_dec(const std::string& s, int line) {
  size_t   pos = 0;
  uint64_t v   = 0;
  try {
    v = std::stoull(s, &pos, 10);
  } catch (const std::exception&) {
    pos = 0;
  }
  if (s.empty() || pos != s.size())
    throw UsageError("line " + std::to_string(line) + ": bad decimal '" + s + "'");
  return v;
}

std::vector<Op> parse_vec(const std::string& path) {
  std::ifstream f(path);
  if (!f) throw UsageError("cannot open " + path);
  std::vector<Op> ops;
  std::string     text;
  int             line = 0;
  static const std::map<std::string, size_t> kArgs = {
      {"P", 2},  {"W", 2},   {"R", 1},    {"MW", 2}, {"MF", 3},
      {"MR", 2}, {"ADV", 1}, {"WAIT", 2}, {"END", 0}};
  while (std::getline(f, text)) {
    ++line;
    if (auto h = text.find('#'); h != std::string::npos) text.resize(h);
    std::istringstream ss(text);
    Op op;
    op.line = line;
    if (!(ss >> op.name)) continue;
    for (std::string a; ss >> a;) op.args.push_back(a);
    auto it = kArgs.find(op.name);
    if (it == kArgs.end()) throw UsageError("line " + std::to_string(line) + ": unknown op " + op.name);
    if (op.args.size() != it->second)
      throw UsageError("line " + std::to_string(line) + ": " + op.name + " takes " +
                       std::to_string(it->second) + " arguments");
    ops.push_back(op);
  }
  return ops;
}

uint64_t fnv1a64(const std::vector<uint8_t>& d) {
  uint64_t h = 0xcbf29ce484222325ull;
  for (uint8_t b : d) {
    h ^= b;
    h *= 0x100000001b3ull;
  }
  return h;
}

std::string hexbytes(const std::vector<uint8_t>& d) {
  static const char* k = "0123456789abcdef";
  std::string s;
  for (uint8_t b : d) {
    s += k[b >> 4];
    s += k[b & 15];
  }
  return s;
}

}  // namespace

int main(int argc, char** argv) {
  std::string vec_path, out_path, trace_path;
  std::map<std::string, unsigned> cli_params;
  try {
    for (int i = 1; i < argc; ++i) {
      std::string a = argv[i];
      auto need = [&](const char* what) -> std::string {
        if (i + 1 >= argc) throw UsageError(std::string("missing value for ") + what);
        return argv[++i];
      };
      if (a == "--vec") vec_path = need("--vec");
      else if (a == "--out") out_path = need("--out");
      else if (a == "--trace") trace_path = need("--trace");
      else if (a == "--param") {
        std::string kv = need("--param");
        auto eq = kv.find('=');
        if (eq == std::string::npos) throw UsageError("--param needs name=value");
        cli_params[kv.substr(0, eq)] = unsigned(parse_dec(kv.substr(eq + 1), 0));
      } else throw UsageError("unknown argument " + a);
    }
    if (vec_path.empty() || out_path.empty())
      throw UsageError("usage: chipsim_rtl_vec --vec in.vec --out out.jsonl "
                       "[--param name=value ...] [--trace file.fst]");
  } catch (const std::exception& e) {
    std::fprintf(stderr, "chipsim_rtl_vec: %s\n", e.what());
    return 2;
  }

  std::vector<Op> ops;
  std::map<std::string, unsigned> params = {{"lat_rd", 2}, {"lat_wr", 2}};
  try {
    ops = parse_vec(vec_path);
    bool seen_other = false;
    for (const Op& op : ops) {
      if (op.name != "P") {
        seen_other = true;
        continue;
      }
      if (seen_other) throw UsageError("line " + std::to_string(op.line) + ": P after other ops");
      if (!params.count(op.args[0]))
        throw UsageError("line " + std::to_string(op.line) + ": unknown parameter " + op.args[0]);
      params[op.args[0]] = unsigned(parse_dec(op.args[1], op.line));
    }
    for (auto& [k, v] : cli_params) {
      if (!params.count(k)) throw UsageError("unknown parameter " + k);
      params[k] = v;
    }
    if (params["lat_rd"] < 1 || params["lat_wr"] < 1)
      throw UsageError("lat_rd and lat_wr must be >= 1 on the RTL (AXI needs an edge between "
                       "an address and its response)");
    if (ops.empty() || ops.back().name != "END") throw UsageError("vector does not end with END");
  } catch (const std::exception& e) {
    std::fprintf(stderr, "chipsim_rtl_vec: %s\n", e.what());
    return 2;
  }

  FILE* out = std::fopen(out_path.c_str(), "w");
  if (!out) {
    std::fprintf(stderr, "chipsim_rtl_vec: cannot write %s\n", out_path.c_str());
    return 2;
  }

  const auto wall0 = std::chrono::steady_clock::now();
  int rc = 0;
  try {
    CsdmaSim::Config cfg;
    cfg.lat_rd     = params["lat_rd"];
    cfg.lat_wr     = params["lat_wr"];
    cfg.trace_path = trace_path;
    CsdmaSim sim(cfg);
    sim.on_irq = [&](int ch, int level, uint64_t cyc) {
      std::fprintf(out, "{\"k\":\"irq\",\"ch\":%d,\"level\":%d,\"t\":%" PRIu64 "}\n", ch, level,
                   cyc * 10);
    };
    std::fprintf(out,
                 "{\"k\":\"hdr\",\"model\":\"rtl\",\"spec\":\"1.0\",\"params\":"
                 "{\"lat_rd\":%u,\"lat_wr\":%u}}\n",
                 cfg.lat_rd, cfg.lat_wr);

    uint64_t tv = 0;   // vector time, ns
    uint64_t n_ops = 0;
    for (size_t i = 0; i < ops.size(); ++i) {
      const Op& op = ops[i];
      const int ln = op.line;
      ++n_ops;
      if (op.name == "P") {
        continue;
      } else if (op.name == "W") {
        sim.write(uint32_t(parse_hex(op.args[0], ln)), uint32_t(parse_hex(op.args[1], ln)));
      } else if (op.name == "R") {
        const uint32_t off = uint32_t(parse_hex(op.args[0], ln));
        uint64_t sampled = 0;
        const uint32_t v = sim.read(off, &sampled);
        std::fprintf(out, "{\"k\":\"R\",\"i\":%zu,\"off\":\"0x%x\",\"val\":\"0x%08x\",\"t\":%" PRIu64 "}\n",
                     i, off, v, sampled * 10);
      } else if (op.name == "MW") {
        const uint64_t addr = parse_hex(op.args[0], ln);
        const std::string& hx = op.args[1];
        if (hx.size() % 2) throw UsageError("line " + std::to_string(ln) + ": odd hexbytes");
        std::vector<uint8_t> d(hx.size() / 2);
        for (size_t k = 0; k < d.size(); ++k) d[k] = uint8_t(std::stoul(hx.substr(2 * k, 2), nullptr, 16));
        sim.mem().poke(addr, d.data(), d.size());
      } else if (op.name == "MF") {
        const uint64_t addr = parse_hex(op.args[0], ln);
        const uint64_t len  = parse_hex(op.args[1], ln);
        uint32_t st = uint32_t(parse_hex(op.args[2], ln));
        if (st == 0) st = 1;
        std::vector<uint8_t> d(len);
        for (auto& b : d) {
          st ^= st << 13;
          st ^= st >> 17;
          st ^= st << 5;
          b = uint8_t(st & 0xFF);
        }
        sim.mem().poke(addr, d.data(), d.size());
      } else if (op.name == "MR") {
        const uint64_t addr = parse_hex(op.args[0], ln);
        const uint64_t len  = parse_hex(op.args[1], ln);
        std::vector<uint8_t> d(len);
        sim.mem().peek(addr, d.data(), d.size());
        std::fprintf(out, "{\"k\":\"MR\",\"i\":%zu,\"addr\":\"0x%" PRIx64 "\",\"len\":%" PRIu64
                          ",\"hash\":\"0x%016" PRIx64 "\"",
                     i, addr, len, fnv1a64(d));
        if (len <= 64) std::fprintf(out, ",\"hex\":\"%s\"", hexbytes(d).c_str());
        std::fprintf(out, "}\n");
      } else if (op.name == "ADV") {
        tv += parse_dec(op.args[0], ln);
        while (sim.time_ns() < tv) sim.tick();
      } else if (op.name == "WAIT") {
        const unsigned mask     = unsigned(parse_hex(op.args[0], ln)) & 0xF;
        const uint64_t deadline = tv + parse_dec(op.args[1], ln);
        bool timeout = false;
        while (!(sim.irq() & mask)) {
          if (sim.time_ns() >= deadline) {
            timeout = true;
            break;
          }
          sim.tick();
        }
        tv = timeout ? deadline : std::max(tv, sim.time_ns());
        std::fprintf(out, "{\"k\":\"WAIT\",\"i\":%zu,\"t\":%" PRIu64 ",\"lines\":\"0x%x\",\"timeout\":%s}\n",
                     i, sim.time_ns(), unsigned(sim.irq() & mask), timeout ? "true" : "false");
      } else if (op.name == "END") {
        const double wall =
            std::chrono::duration<double>(std::chrono::steady_clock::now() - wall0).count();
        std::fprintf(out, "{\"k\":\"end\",\"t\":%" PRIu64 ",\"wall_s\":%.6f,\"ops\":%" PRIu64 "}\n",
                     sim.time_ns(), wall, n_ops);
        break;
      }
    }
  } catch (const UsageError& e) {
    std::fprintf(stderr, "chipsim_rtl_vec: %s\n", e.what());
    rc = 2;
  } catch (const std::exception& e) {
    std::fprintf(stderr, "chipsim_rtl_vec: %s\n", e.what());
    rc = 1;
  }
  std::fclose(out);
  return rc;
}
