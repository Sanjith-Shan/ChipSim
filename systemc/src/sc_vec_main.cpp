// SPDX-License-Identifier: MIT
// chipsim_sc_vec: runs one test vector on the SystemC LT or AT platform
// (docs/CONTRACT.md "Runner command line").
//
//   chipsim_sc_vec --style lt|at (--vec in.vec | --bench SPEC) --out out.jsonl
//                  [--param lat_rd=N] [--param lat_wr=N] [--quantum-ns N] [--no-dmi]
//                  [--emit-vec file.vec]
//
//   --quantum-ns N  LT global quantum (default 10 = one bus clock: exact timing).
//   --no-dmi        LT: every burst through b_transport (for measuring what DMI buys).
//   --bench SPEC    instead of --vec: synthetic workload, e.g.
//                   "channels=4,desc=64,len=4096,burst=4" (see vec.h, make_bench).
//   --emit-vec F    also write the program that was run as a .vec file, so a --bench
//                   workload can be replayed on the other models.
//   --param         overrides a P line of the vector.
//
// Exit status: 0 if the vector ran to END, 1 on a run-time error, 2 on bad usage or input.
#include <chrono>
#include <cstdio>
#include <fstream>
#include <iostream>
#include <string>

#include "platform.h"
#include "vec.h"

using namespace chipsim;

namespace {

int usage(const std::string& why) {
    std::cerr << "chipsim_sc_vec: " << why << "\n"
              << "usage: chipsim_sc_vec --style lt|at (--vec in.vec | --bench SPEC) --out out.jsonl\n"
              << "       [--param lat_rd=N] [--param lat_wr=N] [--quantum-ns N] [--no-dmi]\n"
              << "       [--emit-vec file.vec]\n";
    return 2;
}

}  // namespace

int sc_main(int argc, char* argv[]) {
    PlatformConfig cfg;
    std::string style, vec_path, bench, out_path, emit_path;
    std::map<std::string, unsigned> cli_params;
    try {
        for (int i = 1; i < argc; ++i) {
            const std::string arg = argv[i];
            auto value = [&]() -> std::string {
                if (i + 1 >= argc)
                    throw std::runtime_error(arg + " needs a value");
                return argv[++i];
            };
            if (arg == "--style") style = value();
            else if (arg == "--vec") vec_path = value();
            else if (arg == "--bench") bench = value();
            else if (arg == "--out") out_path = value();
            else if (arg == "--emit-vec") emit_path = value();
            else if (arg == "--no-dmi") cfg.dmi = false;
            else if (arg == "--quantum-ns")
                cfg.quantum = sc_core::sc_time(std::stod(value()), sc_core::SC_NS);
            else if (arg == "--param") {
                const std::string p = value();
                const auto eq = p.find('=');
                const std::string name = p.substr(0, eq);
                if (eq == std::string::npos || (name != "lat_rd" && name != "lat_wr"))
                    throw std::runtime_error("bad --param " + p);
                cli_params[name] = static_cast<unsigned>(std::stoul(p.substr(eq + 1), nullptr, 0));
            } else
                throw std::runtime_error("unknown option " + arg);
        }
    } catch (const std::exception& e) {
        return usage(e.what());
    }
    if (style != "lt" && style != "at")
        return usage("--style must be lt or at");
    if (vec_path.empty() == bench.empty())
        return usage("give exactly one of --vec and --bench");
    if (out_path.empty())
        return usage("--out is required");
    cfg.style = style == "lt" ? Style::lt : Style::at;

    VecProgram prog;
    try {
        if (!bench.empty()) {
            prog = make_bench(parse_bench_spec(bench));
        } else {
            std::ifstream in(vec_path);
            if (!in)
                throw std::runtime_error("cannot open " + vec_path);
            prog = parse_vec(in);
        }
    } catch (const std::exception& e) {
        std::cerr << "chipsim_sc_vec: " << e.what() << "\n";
        return 2;
    }
    if (!emit_path.empty()) {
        std::ofstream emit(emit_path);
        write_vec(emit, prog);
    }

    std::map<std::string, unsigned> params = {{"lat_rd", cfg.lat_rd}, {"lat_wr", cfg.lat_wr}};
    for (const auto& kv : prog.params)
        params[kv.first] = kv.second;
    for (const auto& kv : cli_params)
        params[kv.first] = kv.second;
    cfg.lat_rd = params["lat_rd"];
    cfg.lat_wr = params["lat_wr"];
    if (cfg.lat_rd < 1 || cfg.lat_wr < 1) {
        std::cerr << "chipsim_sc_vec: lat_rd and lat_wr must be >= 1 (REGISTERS.md 5)\n";
        return 2;
    }

    std::ofstream out(out_path);
    if (!out) {
        std::cerr << "chipsim_sc_vec: cannot write " << out_path << "\n";
        return 2;
    }

    try {
        VecPlatform platform("platform", cfg);
        Testbench tb(platform);
        out << R"({"k":"hdr","model":"sc-)" << style << R"(","spec":"1.0","params":{"lat_rd":)"
            << cfg.lat_rd << R"(,"lat_wr":)" << cfg.lat_wr << R"(},"opts":{)";
        if (cfg.style == Style::lt)
            out << R"("quantum_ns":)" << cfg.quantum / sc_core::sc_time(1, sc_core::SC_NS)
                << R"(,"dmi":)" << (cfg.dmi ? "true" : "false");
        out << "}}\n";

        // wall_s covers the simulation only: elaboration and parsing are done by now.
        const auto t0 = std::chrono::steady_clock::now();
        Testbench::settle();
        const std::uint64_t ops = run_vec(prog, tb, out);
        const std::chrono::duration<double> wall = std::chrono::steady_clock::now() - t0;

        char wall_s[32];
        std::snprintf(wall_s, sizeof wall_s, "%.6f", wall.count());
        out << R"({"k":"end","t":)" << sim_now_ns() << R"(,"wall_s":)" << wall_s
            << R"(,"ops":)" << ops << "}\n";
    } catch (const std::exception& e) {
        out.flush();
        std::cerr << "chipsim_sc_vec: " << e.what() << "\n";
        return 1;
    }
    return 0;
}
