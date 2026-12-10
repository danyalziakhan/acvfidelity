// Clarity (the Water haze setting), the Fresnel floor and the sky probe's ramp edit. Only the offline checks use the
// ramp edit.
// The water lighting shaders build the pixel as
//     body + F_env (reflection) + sun
// The body is the light from inside the water: in-scatter, crest light and the albedo term. The game adds it with
// no 1 - F. Here it is multiplied by 1 - S F_env per channel before the foam blend. Foam is not scaled.
//
// Sites, by pattern on the decoded code:
//   mad rA.x, rB.x, l(22.700001), l(1.000000)       the Fresnel's roughness term (the first one)
//   mad rF.xyz, rX.?, rF.xxxx, CB3[0][45].xyzx      F_env, within the next 3 instructions
//   mad rD.mmm, rB.ssss, rW.cccc, rC.?              body x (1 - foam) + foam: the first after F_env with
//   add rW.c, -rY.x, l(1.000000)                    the foam's complement within the 3 before it
// Edits, with a new temp rT:
//   after F_env:      mov rT.xyz, rF.xyzx
//   before the blend: mad rT.xyz, rT.xyzx, l(-S, -S, -S, 0), l(1, 1, 1, 0)
//                     mul rB.<body>, rB.<swizzle>, rT.<swizzle>
// The mul scales the body in its own register. So the blend must be its last use: each of those components is
// written again in straight code before any read. F_env and the blend must be in the same block.
//
// Every read is bounds checked. Anything unexpected leaves the code alone.

#include "water_clarity.h"
#include "shader_patch.h"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <initializer_list>
#include <string>

namespace
{
enum : uint32_t
{
    OP_ADD = 0,
    OP_IF = 31,
    OP_LOOP = 48,
    OP_MAD = 50,
    OP_CUSTOMDATA = 53,
    OP_MOV = 54,
    OP_MUL = 56,
    OP_SWITCH = 76,
    OP_DCL_TEMPS = 104,
    OP_ELSE = 18,
    OP_ENDIF = 21,
    OP_ENDLOOP = 22,
    OP_ENDSWITCH = 23,
    OP_CASE = 6,
    OP_DEFAULT = 10,
};
enum : uint32_t
{
    T_TEMP = 0,
    T_IMM32 = 4,
    T_IMM64 = 5,
    T_CB = 8,
};

struct operand
{
    uint32_t type = 0, ncomp = 0, mode = 0, sel = 0, modifier = 0, dims = 0;
    uint32_t index[3] = {};
    uint32_t imm[4] = {};
    bool simple = true;            // every index is an immediate
    std::vector<uint32_t> nested; // temps named inside relative indices
};

struct instr
{
    size_t at = 0, len = 0; // in the program's tokens
    uint32_t op = 0;
    bool plain = false; // no extended opcode tokens, no saturate, no other control bits
    bool sat = false;   // as plain but with saturate
    bool decl = false;
    std::vector<operand> ops;
};

struct program
{
    size_t stream = 0; // byte offset of the version token
    std::vector<uint32_t> tokens;
    std::vector<instr> ins;
    uint32_t temps = 0;
    bool has_temps = false;
};

uint32_t read32(const std::vector<uint8_t> &code, size_t at)
{
    uint32_t v = 0;
    if (at + 4 <= code.size())
        memcpy(&v, code.data() + at, 4);
    return v;
}

uint32_t bits(float f)
{
    uint32_t v;
    memcpy(&v, &f, 4);
    return v;
}

// The components as the disassembler prints them: a mask, four swizzle letters or one.
std::string comps(const operand &o)
{
    static const char XYZW[] = "xyzw";
    std::string s;
    if (o.ncomp != 4)
        return s;
    if (o.mode == 0)
    {
        for (int i = 0; i < 4; ++i)
            if (o.sel >> i & 1)
                s += XYZW[i];
    }
    else if (o.mode == 1)
    {
        for (int i = 0; i < 4; ++i)
            s += XYZW[o.sel >> (2 * i) & 3];
    }
    else
        s += XYZW[o.sel & 3];
    return s;
}

bool parse_operand(const uint32_t *t, size_t &p, size_t end, operand &o, int depth)
{
    if (p >= end || depth > 2)
        return false;
    const uint32_t tok = t[p++];
    const uint32_t n = tok & 3;
    if (n == 3)
        return false;
    o.ncomp = n == 2 ? 4 : n;
    if (o.ncomp == 4)
    {
        o.mode = tok >> 2 & 3;
        o.sel = tok >> 4 & 0xFF;
        if (o.mode == 3)
            return false;
    }
    o.type = tok >> 12 & 0xFF;
    o.dims = tok >> 20 & 3;
    for (bool more = (tok >> 31) != 0; more;)
    {
        if (p >= end)
            return false;
        const uint32_t e = t[p++];
        // Only a modifier: no min precision or non-uniform flags.
        if ((e & 0x3F) != 1 || (e & 0x7FFFC000) != 0)
            return false;
        o.modifier = e >> 6 & 0xFF;
        more = (e >> 31) != 0;
    }
    if (o.type == T_IMM32)
    {
        if ((o.ncomp != 1 && o.ncomp != 4) || o.dims != 0 || end - p < o.ncomp)
            return false;
        for (uint32_t i = 0; i < o.ncomp; ++i)
            o.imm[i] = t[p++];
        return true;
    }
    if (o.type == T_IMM64)
        return false;
    for (uint32_t i = 0; i < o.dims; ++i)
    {
        const uint32_t rep = tok >> (22 + 3 * i) & 7;
        if (rep > 4)
            return false;
        if (rep == 0 || rep == 3)
        {
            if (p >= end)
                return false;
            o.index[i] = t[p++];
        }
        else if (rep == 1 || rep == 4)
        {
            if (end - p < 2)
                return false;
            p += 2;
            o.simple = false;
        }
        if (rep >= 2)
        {
            operand r;
            if (!parse_operand(t, p, end, r, depth + 1))
                return false;
            o.simple = false;
            if (r.type == T_TEMP && r.dims == 1)
                o.nested.push_back(r.index[0]);
            o.nested.insert(o.nested.end(), r.nested.begin(), r.nested.end());
        }
    }
    return true;
}

const char *parse(const std::vector<uint8_t> &code, program &pr)
{
    const size_t size = code.size();
    if (size < 32 || size % 4 != 0 || size > (64u << 20) || memcmp(code.data(), "DXBC", 4) != 0)
        return "not a DXBC container";
    if (read32(code, 24) != size)
        return "container size wrong";
    uint32_t sum[4];
    dxbc_checksum(code.data(), size, sum);
    if (memcmp(code.data() + 4, sum, 16) != 0)
        return "checksum wrong";
    const uint32_t chunks = read32(code, 28);
    if (chunks == 0 || chunks > 64 || 32 + size_t(chunks) * 4 > size)
        return "chunk count wrong";
    size_t chunk = 0;
    int found = 0;
    for (uint32_t i = 0; i < chunks; ++i)
    {
        const size_t at = read32(code, 32 + size_t(i) * 4);
        if (at < 32 + size_t(chunks) * 4 || at % 4 != 0 || at + 8 > size || read32(code, at + 4) > size - at - 8)
            return "chunk outside the container";
        if (memcmp(code.data() + at, "SHEX", 4) == 0 || memcmp(code.data() + at, "SHDR", 4) == 0)
        {
            chunk = at;
            ++found;
        }
    }
    if (found != 1)
        return "no code chunk";
    pr.stream = chunk + 8;
    const uint32_t chunk_size = read32(code, chunk + 4);
    if (chunk_size < 8)
        return "code chunk too small";
    const uint32_t version = read32(code, pr.stream);
    if ((version >> 16) != 0 || (version >> 4 & 0xF) != 5)
        return "not a shader model 5 pixel shader";
    const uint32_t length = read32(code, pr.stream + 4);
    if (length < 2 || size_t(length) * 4 > chunk_size)
        return "code length wrong";
    pr.tokens.resize(length - 2);
    if (!pr.tokens.empty())
        memcpy(pr.tokens.data(), code.data() + pr.stream + 8, pr.tokens.size() * 4);

    const uint32_t *t = pr.tokens.data();
    const size_t n = pr.tokens.size();
    for (size_t p = 0; p < n;)
    {
        const uint32_t tok = t[p];
        const uint32_t op = tok & 0x7FF;
        const size_t len = op == OP_CUSTOMDATA ? (p + 1 < n ? t[p + 1] : 0) : tok >> 24 & 0x7F;
        if (len == 0 || len > n - p)
            return "malformed instruction length";
        instr in;
        in.at = p;
        in.len = len;
        in.op = op;
        in.decl = op == OP_CUSTOMDATA || (op >= 88 && op <= 106) || (op >= 143 && op <= 162);
        if (op == OP_DCL_TEMPS)
        {
            if (len != 2 || pr.has_temps)
                return "malformed dcl_temps";
            pr.has_temps = true;
            pr.temps = t[p + 1];
        }
        else if (!in.decl)
        {
            size_t q = p + 1;
            bool ext = (tok >> 31) != 0;
            in.plain = !ext && (tok & 0x00FFF800) == 0;
            in.sat = !ext && (tok & 0x00FFF800) == 0x2000;
            while (ext)
            {
                if (q >= p + len)
                    return "malformed extended opcode";
                const uint32_t e = t[q++];
                if ((e & 0x3F) < 1 || (e & 0x3F) > 3)
                    return "unknown extended opcode";
                ext = (e >> 31) != 0;
            }
            while (q < p + len)
            {
                operand o;
                if (!parse_operand(t, q, p + len, o, 0))
                    return "malformed operand";
                in.ops.push_back(std::move(o));
            }
        }
        pr.ins.push_back(std::move(in));
        p += len;
    }
    if (!pr.has_temps)
        return "no dcl_temps";
    if (pr.temps >= 4000)
        return "too many temps";
    return nullptr;
}

// ---------------------------------------------------------------- patterns

bool is_temp(const operand &o)
{
    return o.type == T_TEMP && o.dims == 1 && o.simple && o.ncomp == 4;
}

// A temp with no modifier, its components as printed.
bool temp_is(const operand &o, const std::string &c)
{
    return is_temp(o) && o.modifier == 0 && comps(o) == c;
}

bool scalar_is(const operand &o, float v)
{
    return o.type == T_IMM32 && o.ncomp == 1 && o.modifier == 0 && o.imm[0] == bits(v);
}

bool arith(const instr &in, uint32_t op, size_t operands)
{
    return !in.decl && in.op == op && in.plain && in.ops.size() == operands;
}

bool four_same(const std::string &s)
{
    return s.size() == 4 && s[1] == s[0] && s[2] == s[0] && s[3] == s[0];
}

// Control flow of any kind: the liveness scan stops there.
bool is_flow(uint32_t op)
{
    switch (op)
    {
    case 2: case 3: case 4: case 5: case 6: case 7: case 8: case 10: case 13: case 18: case 21: case 22: case 23:
    case 31: case 44: case 48: case 62: case 63: case 76:
        return true;
    default:
        return op >= 128 && op <= 142; // interface calls and other extensions: not known here
    }
}

// Instruction b runs whenever a ran in the same pass: no else, endif, endloop or case of a block enclosing a lies
// between them. Whole blocks between are fine.
bool same_block(const program &pr, size_t a, size_t b)
{
    if (a >= b)
        return false;
    int depth = 0;
    for (size_t i = a + 1; i < b; ++i)
    {
        const uint32_t op = pr.ins[i].op;
        if (op == OP_IF || op == OP_LOOP || op == OP_SWITCH)
            ++depth;
        else if (op == OP_ENDIF || op == OP_ENDLOOP || op == OP_ENDSWITCH)
        {
            if (--depth < 0)
                return false;
        }
        else if ((op == OP_ELSE || op == OP_CASE || op == OP_DEFAULT) && depth == 0)
            return false;
    }
    return depth == 0;
}

// The body components `body` of register reg are written again before any read, in straight code after
// instruction from. Reads count every letter a source names (more than the hardware reads: safe).
bool dead_after(const program &pr, size_t from, uint32_t reg, std::string body)
{
    for (size_t i = from + 1; i < pr.ins.size() && !body.empty(); ++i)
    {
        const instr &in = pr.ins[i];
        if (in.decl)
            continue;
        if (is_flow(in.op))
            return false;
        const bool has_dst = !in.ops.empty() && is_temp(in.ops[0]) && in.ops[0].mode == 0;
        for (size_t k = has_dst ? 1 : 0; k < in.ops.size(); ++k)
        {
            const operand &o = in.ops[k];
            for (uint32_t r : o.nested)
                if (r == reg)
                    return false;
            if (is_temp(o) && o.index[0] == reg)
                for (char c : comps(o))
                    if (body.find(c) != std::string::npos)
                        return false;
        }
        if (has_dst && in.ops[0].index[0] == reg)
            for (char c : comps(in.ops[0]))
                body.erase(std::remove(body.begin(), body.end(), c), body.end());
    }
    return body.empty();
}

// ---------------------------------------------------------------- encoding

using tokens = std::vector<uint32_t>;

int comp_index(char c)
{
    return c == 'x' ? 0 : c == 'y' ? 1 : c == 'z' ? 2 : 3;
}

tokens dst(uint32_t reg, const std::string &mask)
{
    uint32_t m = 0;
    for (char c : mask)
        m |= 1u << comp_index(c);
    return {0x00100002u | m << 4, reg};
}

tokens swz(uint32_t reg, const std::string &s)
{
    uint32_t v = 0;
    for (int i = 0; i < 4; ++i)
        v |= uint32_t(comp_index(s[std::min<size_t>(i, s.size() - 1)])) << (2 * i);
    return {0x00100006u | v << 4, reg};
}

// One component of a temp, as printed for a scalar source (r15.z).
tokens sel1(uint32_t reg, char c)
{
    return {0x0010000Au | uint32_t(comp_index(c)) << 4, reg};
}

tokens lit1(float a)
{
    return {0x4001, bits(a)};
}

tokens lit4(float a, float b, float c, float d)
{
    return {0x4002, bits(a), bits(b), bits(c), bits(d)};
}

tokens make(uint32_t op, std::initializer_list<tokens> ops)
{
    tokens t{0};
    for (const tokens &o : ops)
        t.insert(t.end(), o.begin(), o.end());
    t[0] = op | uint32_t(t.size()) << 24;
    return t;
}
} // namespace

bool clarity_patch(std::vector<uint8_t> &code, float strength, const char **why)
{
    auto fail = [&](const char *reason) {
        if (why != nullptr)
            *why = reason;
        return false;
    };
    if (!(strength > 0.0f) || !std::isfinite(strength))
        return fail("strength out of range");
    program pr;
    if (const char *problem = parse(code, pr))
        return fail(problem);
    const std::vector<instr> &ins = pr.ins;
    const size_t n = ins.size();

    // The Fresnel's roughness term, then F_env.
    size_t f22 = n;
    for (size_t i = 0; i < n && f22 == n; ++i)
    {
        const instr &in = ins[i];
        if (arith(in, OP_MAD, 4) && temp_is(in.ops[0], "x") && temp_is(in.ops[1], "x") &&
            scalar_is(in.ops[2], 22.7f) && scalar_is(in.ops[3], 1.0f))
            f22 = i;
    }
    if (f22 == n)
        return fail("no Fresnel term (mad x, x, 22.7, 1)");
    size_t fenv = n;
    for (size_t i = f22; i < std::min(f22 + 4, n) && fenv == n; ++i)
    {
        const instr &in = ins[i];
        if (!arith(in, OP_MAD, 4) || !temp_is(in.ops[0], "xyz") || !is_temp(in.ops[1]) || in.ops[1].modifier != 0 ||
            !temp_is(in.ops[2], "xxxx") || in.ops[2].index[0] != in.ops[0].index[0])
            continue;
        const operand &cb = in.ops[3];
        if (cb.type == T_CB && cb.dims == 3 && cb.simple && cb.modifier == 0 && cb.index[0] == 3 && cb.index[1] == 0 &&
            cb.index[2] == 45 && comps(cb) == "xyzx")
            fenv = i;
    }
    if (fenv == n)
        return fail("no F_env (mad xyz, ?, xxxx, CB3[0][45])");
    const uint32_t reg_f = ins[fenv].ops[0].index[0];

    // The foam blend: body x (1 - foam) + foam color.
    size_t foam = n;
    for (size_t j = fenv + 1; j < n && foam == n; ++j)
    {
        const instr &in = ins[j];
        if (!arith(in, OP_MAD, 4) || !is_temp(in.ops[0]) || in.ops[0].mode != 0 || comps(in.ops[0]).size() != 3 ||
            in.ops[0].modifier != 0 || !is_temp(in.ops[1]) || in.ops[1].modifier != 0 || in.ops[1].mode != 1 ||
            !is_temp(in.ops[2]) || in.ops[2].modifier != 0 || !four_same(comps(in.ops[2])) || !is_temp(in.ops[3]) ||
            in.ops[3].modifier != 0)
            continue;
        const uint32_t w = in.ops[2].index[0];
        const std::string wc = comps(in.ops[2]).substr(0, 1);
        for (size_t k = j >= 3 ? j - 3 : 0; k < j; ++k)
        {
            const instr &a = ins[k];
            if (arith(a, OP_ADD, 3) && temp_is(a.ops[0], wc) && a.ops[0].index[0] == w && is_temp(a.ops[1]) &&
                a.ops[1].modifier == 1 && comps(a.ops[1]) == "x" && scalar_is(a.ops[2], 1.0f))
                foam = j;
        }
    }
    if (foam == n)
        return fail("no foam blend after F_env");
    const instr &blend = ins[foam];
    const std::string mask = comps(blend.ops[0]), swizzle = comps(blend.ops[1]);
    const uint32_t body = blend.ops[1].index[0];
    std::string bc; // the body's components in the order the mask reads them
    for (char c : mask)
        bc += swizzle[comp_index(c)];
    if (bc[0] == bc[1] || bc[0] == bc[2] || bc[1] == bc[2])
        return fail("the body repeats a component");
    if (!same_block(pr, fenv, foam))
        return fail("F_env and the foam blend are in different blocks");
    std::string killed;
    if (blend.ops[0].index[0] == body)
        killed = mask;
    std::string rest;
    for (char c : bc)
        if (killed.find(c) == std::string::npos)
            rest += c;
    if (!dead_after(pr, foam, body, rest))
        return fail("the body is read after the foam blend");

    // The edits.
    const uint32_t t = pr.temps;
    std::string dmask = bc, src, fsw;
    std::sort(dmask.begin(), dmask.end());
    for (char c : std::string("xyzw"))
    {
        const size_t k = bc.find(c);
        src += k != std::string::npos ? c : bc[0];
        fsw += k != std::string::npos ? "xyz"[k] : 'x';
    }
    const float s = -strength;
    tokens before = make(OP_MAD, {dst(t, "xyz"), swz(t, "xyzx"), lit4(s, s, s, 0.0f), lit4(1.0f, 1.0f, 1.0f, 0.0f)});
    const tokens mul = make(OP_MUL, {dst(body, dmask), swz(body, src), swz(t, fsw)});
    before.insert(before.end(), mul.begin(), mul.end());
    const tokens save = make(OP_MOV, {dst(t, "xyz"), swz(reg_f, "xyzx")});

    std::vector<uint8_t> out = code;
    const size_t at_foam = pr.stream + 8 + ins[foam].at * 4;
    const size_t at_save = pr.stream + 8 + (ins[fenv].at + ins[fenv].len) * 4;
    // Back to front: the second insert moves the first.
    if (!dxbc_insert(out, at_foam, before.data(), before.size()) ||
        !dxbc_insert(out, at_save, save.data(), save.size()) || !dxbc_set_temps(out, t + 1))
        return fail("insert failed");
    uint32_t sum[4];
    dxbc_checksum(out.data(), out.size(), sum);
    memcpy(out.data() + 4, sum, 16);
    code.swap(out);
    return true;
}

// The sky probe's distance ramp. The add-on does not apply this edit. The offline checks use it. The probe's
// intensity runs from the near value p to CB3[37].z with distance:
//   add rR.z, rD.?, -CB3[0][38].x
//   mul_sat rR.z, rR.z, CB3[0][38].y
//   mul rR.z, rR.z, rR.z                        the ramp weight
//   add rE.?, -rP.?, CB3[0][37].z
//   mad rP.?, rR.z, rE.?, rP.?                  the lerp, the weight's only read
// Edit: mul rR.z, rR.z, l(q) after the square. The site must be the only one. rR.z must be written again in
// straight code before any read after the lerp.
bool skyhaze_patch(std::vector<uint8_t> &code, float weight, const char **why)
{
    auto fail = [&](const char *reason) {
        if (why != nullptr)
            *why = reason;
        return false;
    };
    if (!(weight >= 0.0f && weight < 1.0f))
        return fail("weight out of range");
    program pr;
    if (const char *problem = parse(code, pr))
        return fail(problem);
    const std::vector<instr> &ins = pr.ins;
    const size_t n = ins.size();
    auto cb_is = [](const operand &o, uint32_t row, const char *c, uint32_t modifier) {
        return o.type == T_CB && o.dims == 3 && o.simple && o.modifier == modifier && o.index[0] == 3 &&
               o.index[1] == 0 && o.index[2] == row && comps(o) == c;
    };

    size_t site = n;
    int found = 0;
    for (size_t i = 0; i < n; ++i)
    {
        const instr &in = ins[i];
        if (!in.decl && in.op == OP_MUL && in.sat && in.ops.size() == 3 && temp_is(in.ops[0], "z") &&
            temp_is(in.ops[1], "z") && in.ops[1].index[0] == in.ops[0].index[0] && cb_is(in.ops[2], 38, "y", 0))
        {
            site = i;
            ++found;
        }
    }
    if (found == 0)
        return fail("no probe ramp (mul_sat z, z, CB3[0][38].y)");
    if (found > 1)
        return fail("more than one probe ramp");
    if (site == 0 || site + 3 >= n)
        return fail("probe ramp at the code's edge");
    const uint32_t r = ins[site].ops[0].index[0];
    const instr &start = ins[site - 1], &square = ins[site + 1], &far = ins[site + 2], &lerp = ins[site + 3];
    if (!arith(start, OP_ADD, 3) || !temp_is(start.ops[0], "z") || start.ops[0].index[0] != r ||
        !cb_is(start.ops[2], 38, "x", 1))
        return fail("no ramp start (add z, ?, -CB3[0][38].x) before the ramp");
    if (!arith(square, OP_MUL, 3) || !temp_is(square.ops[0], "z") || square.ops[0].index[0] != r ||
        !temp_is(square.ops[1], "z") || square.ops[1].index[0] != r || !temp_is(square.ops[2], "z") ||
        square.ops[2].index[0] != r)
        return fail("no square (mul z, z, z) after the ramp");
    if (!arith(far, OP_ADD, 3) || !is_temp(far.ops[0]) || !cb_is(far.ops[2], 37, "z", 0))
        return fail("no far intensity (add ?, ?, CB3[0][37].z) after the square");
    if (!arith(lerp, OP_MAD, 4) || !temp_is(lerp.ops[1], "z") || lerp.ops[1].index[0] != r)
        return fail("no lerp (mad ?, z, ?, ?) by the ramp");
    for (size_t k = 2; k < 4; ++k)
        if (is_temp(lerp.ops[k]) && lerp.ops[k].index[0] == r && comps(lerp.ops[k]).find('z') != std::string::npos)
            return fail("the lerp reads the ramp twice");
    if (is_temp(far.ops[0]) && far.ops[0].index[0] == r && comps(far.ops[0]).find('z') != std::string::npos)
        return fail("the ramp is overwritten before the lerp");
    if (is_temp(far.ops[1]) && far.ops[1].index[0] == r && comps(far.ops[1]).find('z') != std::string::npos)
        return fail("the ramp is read before the lerp");
    std::string rest = "z";
    if (is_temp(lerp.ops[0]) && lerp.ops[0].index[0] == r && comps(lerp.ops[0]).find('z') != std::string::npos)
        rest.clear();
    if (!rest.empty() && !dead_after(pr, site + 3, r, rest))
        return fail("the ramp is read after the lerp");

    const tokens scale = make(OP_MUL, {dst(r, "z"), sel1(r, 'z'), lit1(weight)});
    std::vector<uint8_t> out = code;
    const size_t at = pr.stream + 8 + (square.at + square.len) * 4;
    if (!dxbc_insert(out, at, scale.data(), scale.size()))
        return fail("insert failed");
    uint32_t sum[4];
    dxbc_checksum(out.data(), out.size(), sum);
    memcpy(out.data() + 4, sum, 16);
    code.swap(out);
    return true;
}

// Fresnel floor. The game's F_env uses the per-pixel wave normal and a roughness term. At far grazing angles it falls
// far below the water's own Schlick value. So the far reflection fades and the body and foam make a flat veil. The
// edit goes right after F_env and before Clarity's save of it. So the body's 1 - F uses the result. Two temps rT, rU:
//   ripples: the game's own 1 - n.V (n the wave normal) from the add right before F_env's power:
//     add rT.w, -rN.?, 1
//   flat: up . V from the pixel's world position and the camera:
//     add rT.xyz, -rP.xyzx, CB2[0][2].xyzx          camera - P (CB2[0][2] the camera)
//     dp3 rT.w, rT.xyzx, rT.xyzx / rsq rT.w, rT.w / mul_sat rT.w, rT.z, rT.w        up . V
//     add rT.w, -rT.w, 1
//   then: mul rT.x, rT.w, rT.w / mul rT.x, rT.x, rT.x / mul rT.w, rT.x, rT.w        (1 - c)^5
//   add rT.x, -rT.w, 1 / mad rU.xyz, CB3[0][45].xyzx, rT.xxxx, rT.wwww             Schlick with the game's F0
//   max rF.xyz, rF.xyzx, rU.xyzx
// The flat one gives every pixel the flat water's value where it is higher. So ripples lose their own contrast.
// The ripple one keeps each ripple's n.V and drops only the roughness falloff.
// ripples site: add rA.c, -rN.d, l(1) then log rA.c, rA.c within the 12 instructions before the 22.7 term, rN.d not
// written again before F_env. flat P site: add rP.xyz, r?, CB2[0][2].xyzx in straight code before any flow, rP.xyz
// not written again before F_env.
bool fresnel_floor_patch(std::vector<uint8_t> &code, bool ripples, const char **why)
{
    auto fail = [&](const char *reason) {
        if (why != nullptr)
            *why = reason;
        return false;
    };
    program pr;
    if (const char *problem = parse(code, pr))
        return fail(problem);
    const std::vector<instr> &ins = pr.ins;
    const size_t n = ins.size();

    size_t f22 = n;
    for (size_t i = 0; i < n && f22 == n; ++i)
        if (arith(ins[i], OP_MAD, 4) && temp_is(ins[i].ops[0], "x") && temp_is(ins[i].ops[1], "x") &&
            scalar_is(ins[i].ops[2], 22.7f) && scalar_is(ins[i].ops[3], 1.0f))
            f22 = i;
    if (f22 == n)
        return fail("no Fresnel term (mad x, x, 22.7, 1)");
    size_t fenv = n;
    for (size_t i = f22; i < std::min(f22 + 4, n) && fenv == n; ++i)
    {
        const instr &in = ins[i];
        if (!arith(in, OP_MAD, 4) || !temp_is(in.ops[0], "xyz") || !is_temp(in.ops[1]) || in.ops[1].modifier != 0 ||
            !temp_is(in.ops[2], "xxxx") || in.ops[2].index[0] != in.ops[0].index[0])
            continue;
        const operand &cb = in.ops[3];
        if (cb.type == T_CB && cb.dims == 3 && cb.simple && cb.modifier == 0 && cb.index[0] == 3 && cb.index[1] == 0 &&
            cb.index[2] == 45 && comps(cb) == "xyzx")
            fenv = i;
    }
    if (fenv == n)
        return fail("no F_env (mad xyz, ?, xxxx, CB3[0][45])");
    const uint32_t reg_f = ins[fenv].ops[0].index[0];
    const instr &fin = ins[fenv];
    const uint32_t t = pr.temps, u = pr.temps + 1;
    auto neg = [](tokens o) {
        o[0] |= 0x80000000u;
        o.insert(o.begin() + 1, 0x41u);
        return o;
    };
    auto sat = [](tokens i) {
        i[0] |= 0x2000u;
        return i;
    };
    enum : uint32_t { OP_DP3 = 16, OP_LOG = 47, OP_MAX = 52, OP_RSQ = 68 };
    std::vector<tokens> seq;
    tokens f0;
    if (ripples)
    {
        // The game's 1 - n.V: add rA.c, -rN.d, l(1) whose result the next instruction takes the log of.
        size_t site = n;
        for (size_t i = f22 > 12 ? f22 - 12 : 0; i + 1 < f22; ++i)
        {
            const instr &a = ins[i], &l = ins[i + 1];
            if (arith(a, OP_ADD, 3) && is_temp(a.ops[0]) && comps(a.ops[0]).size() == 1 && is_temp(a.ops[1]) &&
                a.ops[1].modifier == 1 && comps(a.ops[1]).size() == 1 && scalar_is(a.ops[2], 1.0f) && !l.decl &&
                l.op == OP_LOG && l.ops.size() == 2 && is_temp(l.ops[1]) && l.ops[1].index[0] == a.ops[0].index[0] &&
                comps(l.ops[1]).substr(0, 1) == comps(a.ops[0]))
                site = i;
        }
        if (site == n)
            return fail("no 1 - n.V (add ?, -?, 1 then log) before the Fresnel term");
        const uint32_t reg_n = ins[site].ops[1].index[0];
        const char cn = comps(ins[site].ops[1])[0];
        for (size_t i = site + 1; i <= fenv; ++i)
        {
            const instr &in = ins[i];
            if (in.decl || is_flow(in.op))
                return fail("flow between n.V and F_env");
            if (!in.ops.empty() && is_temp(in.ops[0]) && in.ops[0].index[0] == reg_n &&
                comps(in.ops[0]).find(cn) != std::string::npos)
                return fail("n.V is written again before F_env");
        }
        // F0: F_env's own last operand (CB3[0][45].xyzx, checked above).
        f0.assign(pr.tokens.begin() + fin.at + fin.len - 4, pr.tokens.begin() + fin.at + fin.len);
        if ((f0[0] >> 12 & 0xff) != T_CB || (f0[0] & 0x80000000u))
            return fail("F0 operand not as expected");
        seq.push_back(make(OP_ADD, {dst(t, "w"), neg(sel1(reg_n, cn)), lit1(1.0f)}));
    }
    else
    {
        // P: the world position, camera-relative position + CB2[0][2] (the camera).
        size_t ps = n;
        for (size_t i = 0; i < fenv && ps == n; ++i)
        {
            const instr &in = ins[i];
            if (!in.decl && is_flow(in.op))
                break;
            if (!arith(in, OP_ADD, 3) || !temp_is(in.ops[0], "xyz") || !is_temp(in.ops[1]) || in.ops[1].modifier != 0)
                continue;
            const operand &cb = in.ops[2];
            if (cb.type == T_CB && cb.dims == 3 && cb.simple && cb.modifier == 0 && cb.index[0] == 2 && cb.index[1] == 0 &&
                cb.index[2] == 2 && comps(cb) == "xyzx")
                ps = i;
        }
        if (ps == n)
            return fail("no world position (add xyz, ?, CB2[0][2].xyzx) in straight code before F_env");
        const uint32_t reg_p = ins[ps].ops[0].index[0];
        for (size_t i = ps + 1; i <= fenv; ++i)
        {
            const instr &in = ins[i];
            if (in.decl || in.ops.empty() || !is_temp(in.ops[0]) || in.ops[0].index[0] != reg_p || in.ops[0].mode != 0)
                continue;
            const std::string m = comps(in.ops[0]);
            if (m.find_first_of("xyz") != std::string::npos && !is_flow(in.op))
                return fail("the world position is written again before F_env");
        }
        // The camera operand's own tokens (the last four of the P instruction: a 3D immediate-indexed CB, no modifier).
        const instr &pin = ins[ps];
        if (pin.len < 4 || pin.at + pin.len > pr.tokens.size())
            return fail("world position instruction too short");
        const tokens cam(pr.tokens.begin() + pin.at + pin.len - 4, pr.tokens.begin() + pin.at + pin.len);
        if ((cam[0] >> 12 & 0xff) != T_CB || cam[1] != 2 || cam[2] != 0 || cam[3] != 2 || (cam[0] & 0x80000000u))
            return fail("camera operand not as expected");
        f0 = cam;
        f0[1] = 3;
        f0[3] = 45; // CB3[0][45].xyzx: same form, other range and row
        // The F0 operand must be the one F_env reads: compare with F_env's last four tokens.
        if (!std::equal(f0.begin(), f0.end(), pr.tokens.begin() + fin.at + fin.len - 4))
            return fail("F0 operand differs from the expected form");
        seq.push_back(make(OP_ADD, {dst(t, "xyz"), neg(swz(reg_p, "xyzx")), cam}));
        seq.push_back(make(OP_DP3, {dst(t, "w"), swz(t, "xyzx"), swz(t, "xyzx")}));
        seq.push_back(make(OP_RSQ, {dst(t, "w"), sel1(t, 'w')}));
        seq.push_back(sat(make(OP_MUL, {dst(t, "w"), sel1(t, 'z'), sel1(t, 'w')})));
        seq.push_back(make(OP_ADD, {dst(t, "w"), neg(sel1(t, 'w')), lit1(1.0f)}));
    }
    for (const tokens &x : {make(OP_MUL, {dst(t, "x"), sel1(t, 'w'), sel1(t, 'w')}),
                            make(OP_MUL, {dst(t, "x"), sel1(t, 'x'), sel1(t, 'x')}),
                            make(OP_MUL, {dst(t, "w"), sel1(t, 'x'), sel1(t, 'w')}),
                            make(OP_ADD, {dst(t, "x"), neg(sel1(t, 'w')), lit1(1.0f)}),
                            make(OP_MAD, {dst(u, "xyz"), f0, swz(t, "xxxx"), swz(t, "wwww")}),
                            make(OP_MAX, {dst(reg_f, "xyz"), swz(reg_f, "xyzx"), swz(u, "xyzx")})})
        seq.push_back(x);
    tokens all;
    for (const tokens &x : seq)
        all.insert(all.end(), x.begin(), x.end());

    std::vector<uint8_t> out = code;
    const size_t at = pr.stream + 8 + (fin.at + fin.len) * 4;
    if (!dxbc_insert(out, at, all.data(), all.size()) || !dxbc_set_temps(out, t + 2))
        return fail("insert failed");
    uint32_t sum[4];
    dxbc_checksum(out.data(), out.size(), sum);
    memcpy(out.data() + 4, sum, 16);
    code.swap(out);
    return true;
}
