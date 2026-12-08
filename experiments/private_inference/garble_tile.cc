// Generate a public transcript for the fixed projection/lookup benchmark.
// stdin: two private unsigned bytes (decimal); argv: public packet and
// private decoder output paths. Decode bit i by comparing the returned
// 16-byte label with entries 2*i and 2*i+1 in the private decoder.
#include "emp-tool/runtime/execution/half_gate.h"
#include "emp-tool/runtime/crypto/prg.h"

#include <array>
#include <cstdio>
#include <fstream>
#include <iostream>
#include <span>
#include <vector>
#include <sys/stat.h>

using emp::block;
using Bytes = std::vector<unsigned char>;

static void append(Bytes &out, block value) {
    auto p = reinterpret_cast<const unsigned char *>(&value);
    out.insert(out.end(), p, p + sizeof(value));
}

int main(int argc, char **argv) {
    unsigned x, y;
    if (argc != 3 || !(std::cin >> x >> y) || x > 255 || y > 255)
        return 2;
    umask(0077);
    emp::PRG rng;
    block delta, seed;
    rng.random_block(&delta, 1);
    delta |= emp::makeBlock(0, 1);
    rng.random_block(&seed, 1);
    emp::MITCCRH<1> hash;
    hash.setS(seed);
    hash.set_delta(delta);
    std::array<block, 64> zero{};
    rng.random_block(zero.data(), 17);
    Bytes public_packet, circuit, decoder;
    append(public_packet, seed);
    for (unsigned i = 0; i < 17; ++i) {
        const unsigned bit = i < 16 ? ((x | (y << 8)) >> i) & 1u : 0;
        append(public_packet, bit ? zero[i] ^ delta : zero[i]);
    }
    auto gate = [&](unsigned char op, unsigned char a, unsigned char b, unsigned char dst) {
        circuit.insert(circuit.end(), {op, a, b, dst});
        if (op == 0) {
            zero[dst] = zero[a] ^ zero[b];
        } else {
            block table[2];
            zero[dst] = emp::halfgates_garble(zero[a], zero[b], table, &hash);
            append(circuit, table[0]);
            append(circuit, table[1]);
        }
    };
    // 2*x+y (mod 256), then select between two public affine branches
    // by its high bit: return min(sum, 127). Selection never branches on
    // the private bit in the contract.
    for (unsigned char i = 0; i < 8; ++i) {
        const unsigned char a = i ? i - 1 : 16, b = 8 + i;
        const unsigned char carry = i ? 24 : 16;
        gate(0, a, b, 25);
        gate(0, 25, carry, 32 + i);
        if (i < 7) {
            gate(0, a, carry, 26);
            gate(1, 25, 26, 27);
            gate(0, a, 27, 24);
        }
    }
    for (unsigned char i = 0; i < 7; ++i) {
        // x OR selector = x XOR selector XOR (x AND selector).
        gate(1, 32+i, 39, 27);
        gate(0, 32+i, 39, 26);
        gate(0, 26, 27, 32+i);
    }
    gate(0, 16, 16, 39);  // public zero; no secret label is decoded here
    for (unsigned i = 32; i < 40; ++i) {
        append(decoder, zero[i]);
        append(decoder, zero[i] ^ delta);
    }
    public_packet.insert(public_packet.end(), circuit.begin(), circuit.end());
    auto write_new = [](const char *path, const Bytes &bytes) {
        auto *file = std::fopen(path, "wbx");
        if (!file) return false;
        const bool ok = std::fwrite(bytes.data(), 1, bytes.size(), file) == bytes.size();
        return std::fclose(file) == 0 && ok;
    };
    return write_new(argv[2], decoder) && write_new(argv[1], public_packet) ? 0 : 1;
}
