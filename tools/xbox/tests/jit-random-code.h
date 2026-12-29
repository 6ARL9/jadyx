// SPDX-FileCopyrightText: Copyright 2026 Jadyx Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

// Random A64 programs for tests that run the same one on differently configured JITs: loads and
// stores of every size and form around a few base registers, with integer, flag, scalar and vector
// arithmetic between them. Free of Dynarmic, so its encodings can be checked on their own.
//
// X20 to X23 are the bases, which only ever move by a little; X24 is a small index; X0 to X15 and
// V0 to V15 are the data. The caller ends the program; its branches, if asked for, only skip a few
// instructions ahead.

#include <cstdint>
#include <random>
#include <vector>

class RandomCode {
public:
    /// A base register moves by at most this much per instruction, and an access is at most
    /// REACH from it.
    static constexpr int STEP = 64;
    static constexpr int REACH = 1100;

    explicit RandomCode(std::uint64_t seed) : random{seed} {}

    std::uint32_t Pick(std::uint32_t count) {
        return static_cast<std::uint32_t>(random() % count);
    }

    std::vector<std::uint32_t> Program(std::size_t length, bool branches = false) {
        std::vector<std::uint32_t> code;
        // Close to each other from one base, as a compiler leaves the fields of an object.
        focus = Base();
        while (code.size() < length) {
            if (Pick(12) == 0) {
                focus = Base();
            }
            if (branches && Pick(7) == 0) {
                Decision(code);
                continue;
            }
            code.push_back(Any());
        }
        return code;
    }

private:
    using u32 = std::uint32_t;

    u32 Any() { return Pick(100) < 55 ? Memory() : Arithmetic(); }

    /// A comparison, perhaps values chosen by it or something else between, and a branch over the
    /// next few instructions.
    void Decision(std::vector<u32>& code) {
        const u32 sf = Pick(2) << 31;
        switch (Pick(5)) {
        case 0: // ADDS, SUBS, CMP immediate
            code.push_back(sf | Pick(2) << 30 | 0x31000000 | Pick(4096) << 10 | Data() << 5 | (Pick(2) ? 31u : Data()));
            break;
        case 1: // ADDS, SUBS, CMP register
            code.push_back(sf | Pick(2) << 30 | 0x2B000000 | Data() << 16 | Data() << 5 | (Pick(2) ? 31u : Data()));
            break;
        case 2: // ANDS, TST
            code.push_back(sf | 0x6A000000 | Data() << 16 | Data() << 5 | (Pick(2) ? 31u : Data()));
            break;
        case 3: // of a value with itself: equal
            code.push_back(sf | 0x6B00001F | Pick(2) * 0x00210000 | Pick(16) << 5);
            break;
        default: // whatever the flags are
            break;
        }
        for (u32 between = Pick(4); between > 1; --between) {
            const u32 cond = Pick(14) << 12;
            switch (Pick(4)) {
            case 0: // CSET, CSETM
                code.push_back(Pick(2) << 31 | (Pick(2) ? 0x1A9F07E0 : 0x5A9F03E0) | cond | Data());
                break;
            case 1: // CSEL, CSINC, CSINV, CSNEG, now and then of zero
                code.push_back(Pick(2) << 31 | Pick(2) << 30 | 0x1A800000 | (Pick(4) ? Data() : 31u) << 16 | cond | Pick(2) << 10 | (Pick(4) ? Data() : 31u) << 5 | Data());
                break;
            case 2: // CCMP, CCMN
                code.push_back(Pick(2) << 31 | Pick(2) << 30 | 0x3A400000 | Data() << 16 | cond | Pick(2) << 11 | Data() << 5 | Pick(16));
                break;
            default:
                code.push_back(Any());
                break;
            }
        }
        const u32 skipped = 1 + Pick(4);
        const u32 ahead = skipped + 1;
        switch (Pick(4)) {
        case 0:
        case 1: // B.cond
            code.push_back(0x54000000 | ahead << 5 | Pick(14));
            break;
        case 2: // CBZ, CBNZ
            code.push_back(Pick(2) << 31 | 0x34000000 | Pick(2) << 24 | ahead << 5 | Data());
            break;
        default: // TBZ, TBNZ
            code.push_back(Pick(2) << 31 | 0x36000000 | Pick(2) << 24 | Pick(32) << 19 | ahead << 5 | Data());
            break;
        }
        for (u32 i = 0; i < skipped; ++i) {
            code.push_back(Any());
        }
    }

    u32 Base() { return 20 + Pick(4); }
    u32 AnyBase() { return Pick(4) != 0 ? focus : Base(); }
    u32 Data() { return Pick(16); }
    u32 Imm9(int most) { return static_cast<u32>(static_cast<int>(Pick(2 * most + 1)) - most) & 0x1FF; }

    /// size, V and opc of a single register load or store, and log2 of its bytes.
    struct Form {
        u32 size, vector, opc, log2;
    };
    Form AnyForm() {
        const u32 store = Pick(3) == 0 ? 1u : 0u;
        if (Pick(3) == 0) {
            const u32 log2 = Pick(5);
            if (log2 == 4) {
                return {0, 1, store ? 2u : 3u, 4};
            }
            return {log2, 1, store ? 0u : 1u, log2};
        }
        const u32 log2 = Pick(5) < 3 ? 2 + Pick(2) : Pick(2);
        if (store) {
            return {log2, 0, 0, log2};
        }
        if (log2 < 3 && Pick(4) == 0) {
            return {log2, 0, log2 < 2 && Pick(2) ? 3u : 2u, log2}; // sign extended to W or X
        }
        return {log2, 0, 1, log2};
    }

    u32 Memory() {
        const u32 kind = Pick(10);
        if (kind < 3) {
            return Pick(6) == 0 ? Ordered() : Pair();
        }
        const Form form = AnyForm();
        const u32 head = form.size << 30 | 0x7u << 27 | form.vector << 26 | form.opc << 22;
        const u32 tail = AnyBase() << 5 | Data();
        if (kind < 7) { // unsigned scaled offset
            const u32 most = (Pick(3) == 0 ? 1024u : 160u) >> form.log2;
            return head | 1u << 24 | Pick(most) << 10 | tail;
        }
        if (kind == 7) { // unscaled offset
            return head | Imm9(255) << 12 | tail;
        }
        if (kind == 8) { // before or after moving the base
            return head | Imm9(STEP) << 12 | (Pick(2) ? 1u : 3u) << 10 | tail;
        }
        constexpr u32 options[]{2, 3, 6}; // UXTW, LSL, SXTW
        return head | 1u << 21 | 24u << 16 | options[Pick(3)] << 13 | Pick(2) << 12 | 2u << 10 | tail;
    }

    /// LDAR, STLR of a byte to a double word, at the base itself.
    u32 Ordered() {
        const u32 load = Pick(3) != 0 ? 1u : 0u;
        return Pick(4) << 30 | 0x089FFC00 | load << 22 | AnyBase() << 5 | Data();
    }

    u32 Pair() {
        const u32 load = Pick(3) != 0 ? 1u : 0u;
        const u32 vector = Pick(3) == 0 ? 1u : 0u;
        u32 opc = vector ? Pick(3) : Pick(3) == 0 ? 0u : 2u;
        u32 log2 = vector ? 2 + opc : opc == 0 ? 2u : 3u;
        if (!vector && load && Pick(6) == 0) {
            opc = 1; // LDPSW
            log2 = 2;
        }
        const u32 type = Pick(4) == 0 ? (Pick(2) ? 1u : 3u) : 2u;
        const int most = type == 2 ? 63 : STEP >> log2;
        const u32 imm7 = static_cast<u32>(static_cast<int>(Pick(2 * most + 1)) - most) & 0x7F;
        const u32 first = Data();
        const u32 second = (first + 1 + Pick(15)) % 16;
        return opc << 30 | 5u << 27 | vector << 26 | type << 23 | load << 22 | imm7 << 15 |
               second << 10 | AnyBase() << 5 | first;
    }

    u32 Arithmetic() {
        const u32 d = Data();
        const u32 n = Data();
        const u32 m = Data();
        const u32 sf = Pick(2) << 31;
        const u32 cond = Pick(14) << 12;
        const u32 type = Pick(2) << 22; // S or D
        switch (Pick(44)) {
        case 0: // ADD, SUB immediate
            return sf | Pick(2) << 30 | 0x11000000 | Pick(4096) << 10 | n << 5 | d;
        case 1: // the base moves
            return 1u << 31 | Pick(2) << 30 | 0x11000000 | Pick(STEP + 1) << 10 | focus << 5 | focus;
        case 2: // ADDS, SUBS, CMP immediate
            return sf | Pick(2) << 30 | 0x31000000 | Pick(4096) << 10 | n << 5 | (Pick(2) ? 31u : d);
        case 3: // ADD, SUB shifted register
            return sf | Pick(2) << 30 | 0x0B000000 | Pick(3) << 22 | m << 16 | Pick(32) << 10 | n << 5 | d;
        case 4: // ADDS, SUBS, CMP register
            return sf | Pick(2) << 30 | 0x2B000000 | m << 16 | n << 5 | (Pick(2) ? 31u : d);
        case 5: // ADD, SUB extended register
            return 1u << 31 | Pick(2) << 30 | 0x0B200000 | m << 16 | Pick(8) << 13 | Pick(5) << 10 | n << 5 | d;
        case 6: // AND, ORR, EOR, ANDS
            return sf | Pick(4) << 29 | 0x0A000000 | Pick(3) << 22 | m << 16 | Pick(32) << 10 | n << 5 | d;
        case 7: // MOVZ, MOVN
            return sf | Pick(2) << 30 | 0x12800000 | Pick(2) << 21 | Pick(65536) << 5 | d;
        case 8: // CSEL, CSINC, CSINV, CSNEG
            return sf | Pick(2) << 30 | 0x1A800000 | m << 16 | cond | Pick(2) << 10 | n << 5 | d;
        case 9: // UBFM, SBFM of 32 bits
            return Pick(2) << 30 | 0x13000000 | Pick(32) << 16 | Pick(32) << 10 | n << 5 | d;
        case 10: // UBFM, SBFM of 64 bits
            return 1u << 31 | Pick(2) << 30 | 0x13400000 | Pick(64) << 16 | Pick(64) << 10 | n << 5 | d;
        case 11: // MADD
            return sf | 0x1B000000 | m << 16 | Data() << 10 | n << 5 | d;
        case 12: // ORR with the zero register: MOV
            return sf | 0x2A0003E0 | m << 16 | d;
        case 13: { // FMUL, FADD, FSUB, FMAX scalar
            constexpr u32 ops[]{0x1E200800, 0x1E202800, 0x1E203800, 0x1E204800};
            return ops[Pick(4)] | Pick(2) << 22 | m << 16 | n << 5 | d;
        }
        case 14: // FCMP
            return 0x1E202000 | Pick(2) << 22 | m << 16 | n << 5;
        case 15: // FCSEL
            return 0x1E200C00 | Pick(2) << 22 | m << 16 | cond | n << 5 | d;
        case 16: { // FADD, FMUL of four
            constexpr u32 ops[]{0x4E20D400, 0x6E20DC00};
            return ops[Pick(2)] | m << 16 | n << 5 | d;
        }
        case 17: // DUP of an element to a scalar: MOV Sd, Vn.S[i]
            return 0x5E040400 | Pick(4) << 19 | n << 5 | d;
        case 18: // INS of an element: MOV Vd.S[i], Vn.S[j]
            return 0x6E040400 | Pick(4) << 19 | Pick(4) << 13 | n << 5 | d;
        case 19: // EXT
            return 0x6E000000 | m << 16 | Pick(16) << 11 | n << 5 | d;
        case 20: // UMOV Wd, Vn.S[i]
            return 0x0E043C00 | Pick(4) << 19 | n << 5 | d;
        case 21: // FMOV between Sd and Wn, Dd and Xn
            return Pick(2) ? 0x1E270000 | n << 5 | d : 0x9E670000 | n << 5 | d;
        case 22: // FMOV between Wd and Sn, Xd and Dn
            return Pick(2) ? 0x1E260000 | n << 5 | d : 0x9E660000 | n << 5 | d;
        case 23: // ORR of vectors: MOV Vd, Vn
            return 0x4EA01C00 | n << 16 | n << 5 | d;
        case 24: // ADD of vectors
            return 0x4E208400 | Pick(4) << 22 | m << 16 | n << 5 | d;
        case 25: // FADDP scalar, ZIP1
            return Pick(2) ? 0x7E30D800 | n << 5 | d : 0x4E803800 | m << 16 | n << 5 | d;
        case 26: // FMUL, FDIV, FADD, FSUB, FMAX, FMIN, FMAXNM, FMINNM, FNMUL
        case 27:
        case 28:
        case 29:
            return 0x1E200800 | type | Pick(9) << 12 | m << 16 | n << 5 | d;
        case 30: // FMOV, FABS, FNEG, FSQRT
        case 31:
            return 0x1E204000 | type | Pick(4) << 15 | n << 5 | d;
        case 32: // FMADD, FMSUB, FNMADD, FNMSUB
            return 0x1F000000 | type | Pick(2) << 21 | m << 16 | Pick(2) << 15 | Data() << 10 | n << 5 | d;
        case 33: // FCVT between S and D
            return (Pick(2) ? 0x1E22C000 : 0x1E624000) | n << 5 | d;
        case 34: { // FRINTN, P, M, Z, A, X, I
            constexpr u32 modes[]{0, 1, 2, 3, 4, 6, 7};
            return 0x1E244000 | type | modes[Pick(7)] << 15 | n << 5 | d;
        }
        case 35: // SCVTF, UCVTF from a general register
            return sf | 0x1E220000 | type | Pick(2) << 16 | n << 5 | d;
        case 36: { // FCVTZS, FCVTZU, FCVTMS, FCVTAS to a general register
            constexpr u32 ops[]{0x1E380000, 0x1E390000, 0x1E300000, 0x1E240000};
            return sf | ops[Pick(4)] | type | n << 5 | d;
        }
        case 37: // FCCMP
            return 0x1E200400 | type | m << 16 | cond | n << 5 | Pick(16);
        case 38: { // FMULX, FRECPS, FRSQRTS, FCMEQ, FABD scalar
            constexpr u32 ops[]{0x5E20DC00, 0x5E20FC00, 0x5EA0FC00, 0x5E20E400, 0x7EA0D400};
            return ops[Pick(5)] | type | m << 16 | n << 5 | d;
        }
        case 39: { // SCVTF, UCVTF, FCVTZS, FRECPE, FRSQRTE scalar
            constexpr u32 ops[]{0x5E21D800, 0x7E21D800, 0x5EA1B800, 0x5EA1D800, 0x7EA1D800};
            return ops[Pick(5)] | type | n << 5 | d;
        }
        case 41: // INS of an element from a general register, of a double word from another vector
            return Pick(2) ? 0x4E041C00 | Pick(4) << 19 | n << 5 | d
                           : 0x6E080400 | Pick(2) << 20 | Pick(2) << 14 | n << 5 | d;
        case 42: // DUP of an element, to a scalar double word and to all
            return Pick(2) ? 0x5E080400 | Pick(2) << 20 | n << 5 | d : 0x4E040400 | Pick(4) << 19 | n << 5 | d;
        case 40: // FMUL, FMLA by an element
            return (Pick(2) ? 0x5F809000 : 0x5F801000) | Pick(2) << 21 | m << 16 | Pick(2) << 11 | n << 5 | d;
        default: // FMOV Dd, Dn and Sd, Sn
            return 0x1E204000 | Pick(2) << 22 | n << 5 | d;
        }
    }

    std::mt19937_64 random;
    u32 focus{20};
};
