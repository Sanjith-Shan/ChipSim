// SPDX-License-Identifier: MIT
#include "vec.h"

#include <cinttypes>
#include <cstdio>
#include <istream>
#include <ostream>
#include <sstream>
#include <stdexcept>

#include "chipsim_dma_regs.h"
#include "platform.h"

namespace chipsim {

namespace {

std::string hex(std::uint64_t v, int digits = 0) {
    char buf[32];
    std::snprintf(buf, sizeof buf, "0x%0*" PRIx64, digits, v);
    return buf;
}

std::string hex_bytes(const std::vector<unsigned char>& bytes) {
    static const char digits[] = "0123456789abcdef";
    std::string s;
    for (unsigned char b : bytes) {
        s += digits[b >> 4];
        s += digits[b & 15];
    }
    return s;
}

// "Numbers are hex with 0x prefix except ns values, which are decimal."
std::uint64_t number(const std::string& tok, bool decimal) {
    const bool is_hex = tok.size() > 2 && tok[0] == '0' && (tok[1] == 'x' || tok[1] == 'X');
    if (decimal == is_hex || tok.empty())
        throw std::runtime_error("bad number '" + tok + "'");
    std::size_t used = 0;
    const std::uint64_t v = std::stoull(tok, &used, is_hex ? 16 : 10);
    if (used != tok.size())
        throw std::runtime_error("bad number '" + tok + "'");
    return v;
}

std::vector<unsigned char> parse_hexbytes(const std::string& s) {
    if (s.size() % 2)
        throw std::runtime_error("odd number of hex digits");
    std::vector<unsigned char> bytes(s.size() / 2);
    for (std::size_t i = 0; i < bytes.size(); ++i)
        bytes[i] = static_cast<unsigned char>(number("0x" + s.substr(2 * i, 2), false));
    return bytes;
}

}  // namespace

// ---------------------------------------------------------------- parsing

VecProgram parse_vec(std::istream& in) {
    using Kind = VecOp::Kind;
    static const std::map<std::string, std::pair<Kind, unsigned>> kinds = {
        {"P", {Kind::P, 2}},     {"W", {Kind::W, 2}},       {"R", {Kind::R, 1}},
        {"MW", {Kind::MW, 2}},   {"MF", {Kind::MF, 3}},     {"MR", {Kind::MR, 2}},
        {"ADV", {Kind::ADV, 1}}, {"WAIT", {Kind::WAIT, 2}}, {"END", {Kind::END, 0}},
    };
    VecProgram prog;
    bool params_done = false;  // P is only allowed before the first other op
    std::string line;
    for (unsigned lineno = 1; std::getline(in, line); ++lineno) {
        try {
            line = line.substr(0, line.find('#'));
            std::istringstream ls(line);
            std::vector<std::string> tok;
            for (std::string t; ls >> t;)
                tok.push_back(t);
            if (tok.empty())
                continue;
            auto k = kinds.find(tok[0]);
            if (k == kinds.end() || tok.size() != k->second.second + 1)
                throw std::runtime_error("unknown op or wrong operand count");
            VecOp op{k->second.first, {}, 0, 0, 0, {}};
            switch (op.kind) {
            case Kind::P:
                if (params_done)
                    throw std::runtime_error("P after other ops");
                if (tok[1] != "lat_rd" && tok[1] != "lat_wr")
                    throw std::runtime_error("unknown parameter " + tok[1]);
                op.name = tok[1];
                op.a = number(tok[2], false);
                prog.params[op.name] = static_cast<unsigned>(op.a);
                break;
            case Kind::W:
                op.a = number(tok[1], false);
                op.b = number(tok[2], false);
                break;
            case Kind::R:
                op.a = number(tok[1], false);
                break;
            case Kind::MW:
                op.a = number(tok[1], false);
                op.bytes = parse_hexbytes(tok[2]);
                break;
            case Kind::MF:
                op.a = number(tok[1], false);
                op.b = number(tok[2], false);
                op.c = number(tok[3], false);
                break;
            case Kind::MR:
                op.a = number(tok[1], false);
                op.b = number(tok[2], false);
                break;
            case Kind::ADV:
                op.a = number(tok[1], true);
                break;
            case Kind::WAIT:
                op.a = number(tok[1], false);
                op.b = number(tok[2], true);
                break;
            case Kind::END:
                break;
            }
            params_done |= op.kind != Kind::P;
            prog.ops.push_back(std::move(op));
        } catch (const std::exception& e) {
            throw std::runtime_error("line " + std::to_string(lineno) + ": " + e.what());
        }
    }
    return prog;
}

void write_vec(std::ostream& out, const VecProgram& prog) {
    using Kind = VecOp::Kind;
    for (const VecOp& op : prog.ops) {
        switch (op.kind) {
        case Kind::P:    out << "P " << op.name << ' ' << hex(op.a); break;
        case Kind::W:    out << "W " << hex(op.a) << ' ' << hex(op.b); break;
        case Kind::R:    out << "R " << hex(op.a); break;
        case Kind::MW:   out << "MW " << hex(op.a) << ' ' << hex_bytes(op.bytes); break;
        case Kind::MF:   out << "MF " << hex(op.a) << ' ' << hex(op.b) << ' ' << hex(op.c); break;
        case Kind::MR:   out << "MR " << hex(op.a) << ' ' << hex(op.b); break;
        case Kind::ADV:  out << "ADV " << op.a; break;
        case Kind::WAIT: out << "WAIT " << hex(op.a) << ' ' << op.b; break;
        case Kind::END:  out << "END"; break;
        }
        out << '\n';
    }
}

// ---------------------------------------------------------------- contract helpers

std::vector<unsigned char> xorshift_fill(std::uint32_t seed, std::size_t len) {
    std::uint32_t state = seed ? seed : 1;
    std::vector<unsigned char> bytes(len);
    for (auto& b : bytes) {
        state ^= state << 13;
        state ^= state >> 17;
        state ^= state << 5;
        b = static_cast<unsigned char>(state & 0xFF);
    }
    return bytes;
}

std::uint64_t fnv1a64(const unsigned char* data, std::size_t len) {
    std::uint64_t h = 0xcbf29ce484222325ull;
    for (std::size_t i = 0; i < len; ++i) {
        h ^= data[i];
        h *= 0x100000001b3ull;
    }
    return h;
}

std::uint64_t sim_now_ns() {
    return static_cast<std::uint64_t>(sc_core::sc_time_stamp() / sc_core::sc_time(1, sc_core::SC_NS));
}

// ---------------------------------------------------------------- interpreter

std::uint64_t run_vec(const VecProgram& prog, Testbench& tb, std::ostream& out) {
    using Kind = VecOp::Kind;
    tb.on_irq_edge([&out](unsigned ch, bool level) {
        out << R"({"k":"irq","ch":)" << ch << R"(,"level":)" << level << R"(,"t":)"
            << sim_now_ns() << "}\n";
    });
    for (std::size_t i = 0; i < prog.ops.size(); ++i) {
        const VecOp& op = prog.ops[i];
        switch (op.kind) {
        case Kind::P:  // applied when the platform was built
            break;
        case Kind::W:
            tb.write(static_cast<std::uint32_t>(op.a), static_cast<std::uint32_t>(op.b));
            break;
        case Kind::R: {
            const std::uint32_t val = tb.read(static_cast<std::uint32_t>(op.a));
            out << R"({"k":"R","i":)" << i << R"(,"off":")" << hex(op.a) << R"(","val":")"
                << hex(val, 8) << R"(","t":)" << sim_now_ns() << "}\n";
            break;
        }
        case Kind::MW:
            tb.mem_write(op.a, op.bytes);
            break;
        case Kind::MF:
            tb.mem_write(op.a, xorshift_fill(static_cast<std::uint32_t>(op.c), op.b));
            break;
        case Kind::MR: {
            const auto bytes = tb.mem_read(op.a, static_cast<unsigned>(op.b));
            out << R"({"k":"MR","i":)" << i << R"(,"addr":")" << hex(op.a) << R"(","len":)"
                << op.b << R"(,"hash":")" << hex(fnv1a64(bytes.data(), bytes.size()), 16)
                << '"';
            if (op.b <= 64)
                out << R"(,"hex":")" << hex_bytes(bytes) << '"';
            out << "}\n";
            break;
        }
        case Kind::ADV:
            tb.advance(sc_core::sc_time(static_cast<double>(op.a), sc_core::SC_NS));
            break;
        case Kind::WAIT: {
            const bool high = tb.wait_irq(static_cast<unsigned>(op.a),
                                          sc_core::sc_time(static_cast<double>(op.b), sc_core::SC_NS));
            out << R"({"k":"WAIT","i":)" << i << R"(,"t":)" << sim_now_ns() << R"(,"lines":")"
                << hex(tb.irq_lines() & op.a) << R"(","timeout":)" << (high ? "false" : "true")
                << "}\n";
            break;
        }
        case Kind::END:
            tb.on_irq_edge(nullptr);
            return i + 1;
        }
    }
    throw std::runtime_error("vector has no END");
}

// ---------------------------------------------------------------- benchmark workload

BenchSpec parse_bench_spec(const std::string& spec) {
    BenchSpec b;
    std::istringstream ss(spec);
    for (std::string item; std::getline(ss, item, ',');) {
        const auto eq = item.find('=');
        const std::string key = item.substr(0, eq);
        const unsigned val = eq == std::string::npos ? 0 : std::stoul(item.substr(eq + 1), nullptr, 0);
        if (key == "channels") b.channels = val;
        else if (key == "desc") b.desc = val;
        else if (key == "len") b.len = val;
        else if (key == "burst") b.burst = val;
        else throw std::runtime_error("unknown bench key '" + key + "'");
    }
    if (b.channels < 1 || b.channels > CSDMA_NUM_CH || b.desc < 1 || b.len < 1 || b.burst > 7)
        throw std::runtime_error("bench spec out of range");
    return b;
}

VecProgram make_bench(const BenchSpec& b) {
    using Kind = VecOp::Kind;
    constexpr std::uint64_t kRegion = CSDMA_VEC_RAM_SIZE / CSDMA_NUM_CH;  // per channel
    const auto page_up = [](std::uint64_t v) { return (v + CSDMA_PAGE_SIZE - 1) & ~std::uint64_t(CSDMA_PAGE_SIZE - 1); };
    const std::uint64_t table = page_up(std::uint64_t(b.desc) * CSDMA_DESC_SIZE);
    const std::uint64_t data = page_up(std::uint64_t(b.desc) * b.len);
    if (table + 2 * data > kRegion)
        throw std::runtime_error("bench workload does not fit in RAM");

    VecProgram prog;
    auto op = [&prog](Kind k, std::uint64_t a = 0, std::uint64_t bb = 0, std::uint64_t c = 0) {
        prog.ops.push_back(VecOp{k, {}, a, bb, c, {}});
    };
    unsigned done_mask = 0;
    for (unsigned ch = 0; ch < b.channels; ++ch) {
        const std::uint64_t base = CSDMA_VEC_RAM_BASE + ch * kRegion;
        const std::uint64_t src = base + table, dst = src + data;
        op(Kind::MF, src, std::uint64_t(b.desc) * b.len, ch + 1);
        for (unsigned k = 0; k < b.desc; ++k) {
            const bool last = k + 1 == b.desc;
            const std::uint64_t fields[4] = {src + std::uint64_t(k) * b.len, dst + std::uint64_t(k) * b.len,
                                             b.len | (std::uint64_t(last ? CSDMA_DESC_F_LAST : 0) << 32),
                                             last ? 0 : base + (k + 1) * CSDMA_DESC_SIZE};
            VecOp mw{Kind::MW, {}, base + k * CSDMA_DESC_SIZE, 0, 0, {}};
            for (std::uint64_t f : fields)
                for (unsigned byte = 0; byte < 8; ++byte)
                    mw.bytes.push_back(static_cast<unsigned char>(f >> (8 * byte)));
            prog.ops.push_back(std::move(mw));
        }
        op(Kind::W, CSDMA_CH_REG(ch, CSDMA_CH_DESC_LO), base & 0xFFFFFFFF);
        op(Kind::W, CSDMA_CH_REG(ch, CSDMA_CH_DESC_HI), base >> 32);
        done_mask |= CSDMA_IRQ_DONE(ch);
    }
    op(Kind::W, CSDMA_IRQ_MASK, done_mask);
    for (unsigned ch = 0; ch < b.channels; ++ch)
        op(Kind::W, CSDMA_CH_REG(ch, CSDMA_CH_CTRL),
           CSDMA_CH_CTRL_ENABLE | CSDMA_CH_CTRL_START | (b.burst << CSDMA_CH_CTRL_BURST_SHIFT));
    for (unsigned ch = 0; ch < b.channels; ++ch)
        op(Kind::WAIT, 1u << ch, 1000000000000ull);  // 1000 s: never the limit in practice
    for (unsigned ch = 0; ch < b.channels; ++ch) {
        op(Kind::R, CSDMA_CH_REG(ch, CSDMA_CH_STATUS));
        op(Kind::R, CSDMA_CH_REG(ch, CSDMA_CH_BYTES_DONE));
    }
    for (std::uint32_t reg : {CSDMA_PERF_CYCLES_LO, CSDMA_PERF_CYCLES_HI, CSDMA_PERF_BYTES_LO,
                              CSDMA_PERF_BYTES_HI})
        op(Kind::R, reg);
    for (unsigned ch = 0; ch < b.channels; ++ch) {
        const std::uint64_t base = CSDMA_VEC_RAM_BASE + ch * kRegion;
        op(Kind::MR, base + table + data, std::uint64_t(b.desc) * b.len);
    }
    op(Kind::ADV, CSDMA_CLK_PERIOD_NS);  // a W1C at the instant a bit is set loses (4.4)
    op(Kind::W, CSDMA_IRQ_STATUS, CSDMA_IRQ_VALID_MASK);  // end with all lines low
    op(Kind::END);
    return prog;
}

}  // namespace chipsim
