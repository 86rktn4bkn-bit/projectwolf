// Xenos shader microcode -> HLSL translator.
//
// Program layout: control flow instructions (48 bit, two per three dwords) followed by
// ALU and fetch instructions (96 bit each). Execution is modelled as a switch over the control
// flow instruction index inside a loop, which handles loops, calls and jumps uniformly.
#include "xenos_shader.h"

#include <cstdio>
#include <cstdarg>
#include <map>
#include <set>

namespace wolf::xenos
{
    namespace
    {
        uint32_t Bits(uint64_t v, int lo, int n) { return uint32_t((v >> lo) & ((1ull << n) - 1)); }

        std::string Fmt(const char* f, ...)
        {
            char buf[1024];
            va_list a;
            va_start(a, f);
            vsnprintf(buf, sizeof(buf), f, a);
            va_end(a);
            return buf;
        }

        enum CfOp
        {
            kNop = 0, kExec = 1, kExecEnd = 2, kCondExec = 3, kCondExecEnd = 4, kCondExecPred = 5,
            kCondExecPredEnd = 6, kLoopStart = 7, kLoopEnd = 8, kCondCall = 9, kReturn = 10,
            kCondJmp = 11, kAlloc = 12, kCondExecPredClean = 13, kCondExecPredCleanEnd = 14, kMarkVsFetchDone = 15,
        };

        bool IsExec(uint32_t op)
        {
            return op == kExec || op == kExecEnd || op == kCondExec || op == kCondExecEnd || op == kCondExecPred ||
                   op == kCondExecPredEnd || op == kCondExecPredClean || op == kCondExecPredCleanEnd;
        }

        bool IsEnd(uint32_t op)
        {
            return op == kExecEnd || op == kCondExecEnd || op == kCondExecPredEnd || op == kCondExecPredCleanEnd;
        }

        const char* kComp = "xyzw";

        struct Translator
        {
            ShaderStage stage;
            const uint32_t* w;
            uint32_t count;
            TranslatedShader out;
            std::string body;
            int indent = 2;
            std::set<uint32_t> tex2d, tex3d, texCube;

            // Temporaries become plain variables (r0, r1, ...) unless the shader addresses them
            // relatively; an indexable float4 r[64] is very slow to compile and to run.
            bool scalarRegs = false;
            bool relativeTemps = false;
            std::set<uint32_t> usedRegs;

            // last full vertex fetch (mini fetches reuse its address)
            bool haveFullFetch = false;
            uint32_t lastFetchSlot = 0, lastFetchStride = 0;

            void Line(const std::string& s)
            {
                body.append(indent * 2, ' ');
                body += s;
                body += '\n';
            }

            // ------------------------------------------------------------------ operands

            std::string TempIndex(uint32_t reg, bool relative)
            {
                if (relative)
                {
                    relativeTemps = true;
                    return Fmt("r[clamp(xe_aL + %u, 0, 63)]", reg & 0x3F);
                }
                usedRegs.insert(reg & 0x3F);
                return scalarRegs ? Fmt("r%u", reg & 0x3F) : Fmt("r[%u]", reg & 0x3F);
            }

            std::string ConstIndex(uint32_t reg, int addressing) // 0 static, 1 a0, 2 aL
            {
                if (addressing == 1) return Fmt("c[clamp(xe_a0 + %u, 0, 255)]", reg);
                if (addressing == 2) return Fmt("c[clamp(xe_aL + %u, 0, 255)]", reg);
                return Fmt("c[%u]", reg);
            }

            struct AluInst
            {
                uint32_t w0, w1, w2;
                uint32_t vectorDest() const { return Bits(w0, 0, 6); }
                bool vectorDestRel() const { return Bits(w0, 6, 1); }
                bool absConstants() const { return Bits(w0, 7, 1); }
                uint32_t scalarDest() const { return Bits(w0, 8, 6); }
                bool scalarDestRel() const { return Bits(w0, 14, 1); }
                bool exportData() const { return Bits(w0, 15, 1); }
                uint32_t vectorMask() const { return Bits(w0, 16, 4); }
                uint32_t scalarMask() const { return Bits(w0, 20, 4); }
                bool vectorClamp() const { return Bits(w0, 24, 1); }
                bool scalarClamp() const { return Bits(w0, 25, 1); }
                uint32_t scalarOp() const { return Bits(w0, 26, 6); }
                uint32_t swizzle(int i) const { return i == 1 ? Bits(w1, 16, 8) : i == 2 ? Bits(w1, 8, 8) : Bits(w1, 0, 8); }
                bool negate(int i) const { return i == 1 ? Bits(w1, 26, 1) : i == 2 ? Bits(w1, 25, 1) : Bits(w1, 24, 1); }
                bool predCondition() const { return Bits(w1, 27, 1); }
                bool predicated() const { return Bits(w1, 28, 1); }
                bool addressAbsolute() const { return Bits(w1, 29, 1); }
                bool const1RelAbs() const { return Bits(w1, 30, 1); }
                bool const0RelAbs() const { return Bits(w1, 31, 1); }
                uint32_t reg(int i) const { return i == 1 ? Bits(w2, 16, 8) : i == 2 ? Bits(w2, 8, 8) : Bits(w2, 0, 8); }
                uint32_t vectorOp() const { return Bits(w2, 24, 5); }
                bool isTemp(int i) const { return i == 1 ? Bits(w2, 31, 1) : i == 2 ? Bits(w2, 30, 1) : Bits(w2, 29, 1); }
            };

            // Raw (unswizzled) source register expression.
            std::string SourceBase(const AluInst& a, int i, int& constSlot)
            {
                uint32_t reg = a.reg(i);
                std::string base;
                bool abs = false;
                if (a.isTemp(i))
                {
                    base = TempIndex(reg, reg & 0x40);
                    abs = reg & 0x80;
                }
                else
                {
                    int addressing = 0;
                    if ((constSlot == 0 && a.const0RelAbs()) || (constSlot == 1 && a.const1RelAbs()))
                        addressing = a.addressAbsolute() ? 1 : 2;
                    base = ConstIndex(reg, addressing);
                    abs = a.absConstants();
                    constSlot++;
                }
                if (abs) base = "abs(" + base + ")";
                return base;
            }

            std::string Swizzle4(uint32_t swz)
            {
                std::string s = ".";
                for (int c = 0; c < 4; c++) s += kComp[((swz >> (2 * c)) + c) & 3];
                return s;
            }

            // ------------------------------------------------------------------ ALU

            void EmitAlu(const AluInst& a)
            {
                out.instructionCount++;
                uint32_t vop = a.vectorOp(), sop = a.scalarOp();

                // number of vector sources
                int vsrc;
                switch (vop)
                {
                case 8: case 9: case 10: case 19: vsrc = 1; break;      // frc trunc floor max4
                case 11: case 12: case 13: case 14: case 17: vsrc = 3; break; // mad cnd* dp2add
                default: vsrc = 2; break;
                }
                bool scalarConstOp = sop >= 42 && sop <= 47;
                bool scalarUsed = sop != 50 && sop != 33; // retain_prev, setp_clr read nothing

                int constSlot = 0;
                std::string vs[4];
                for (int i = 1; i <= vsrc; i++)
                {
                    std::string b = SourceBase(a, i, constSlot);
                    vs[i] = (a.negate(i) ? "-" : "") + b + Swizzle4(a.swizzle(i));
                }

                std::string sa, sb;
                if (scalarConstOp)
                {
                    // constant (src3 register) .a and temporary register .b
                    uint32_t swz = a.swizzle(3);
                    uint32_t ca = ((swz >> 6) + 3) & 3;
                    std::string c = ConstIndex(a.reg(3), 0);
                    if (a.absConstants()) c = "abs(" + c + ")";
                    uint32_t reg2 = (sop & 1) | (swz & 0x3C) | (uint32_t(a.isTemp(3)) << 1);
                    uint32_t cb = swz & 3;
                    std::string neg = a.negate(3) ? "-" : "";
                    sa = neg + c + "." + kComp[ca];
                    sb = neg + TempIndex(reg2 & 0x3F, false) + "." + kComp[cb];
                }
                else if (scalarUsed)
                {
                    int slot = constSlot;
                    std::string b = SourceBase(a, 3, slot);
                    uint32_t swz = a.swizzle(3);
                    uint32_t ca = ((swz >> 6) + 3) & 3;
                    uint32_t cb = swz & 3;
                    std::string neg = a.negate(3) ? "-" : "";
                    sa = neg + b + "." + kComp[ca];
                    sb = neg + b + "." + kComp[cb];
                }

                std::string pred;
                if (a.predicated())
                {
                    Line(Fmt("if (xe_p0 == %s) {", a.predCondition() ? "true" : "false"));
                    indent++;
                }

                Line("{");
                indent++;
                // ---- vector
                std::string v;
                bool vectorWrites = true;
                std::string A = vs[1], B = vs[2], C = vs[3];
                switch (vop)
                {
                case 0: v = A + " + " + B; break;
                case 1: v = A + " * " + B; break;
                case 2: v = "max(" + A + ", " + B + ")"; break;
                case 3: v = "min(" + A + ", " + B + ")"; break;
                case 4: v = "float4(" + A + " == " + B + ")"; break;
                case 5: v = "float4(" + A + " > " + B + ")"; break;
                case 6: v = "float4(" + A + " >= " + B + ")"; break;
                case 7: v = "float4(" + A + " != " + B + ")"; break;
                case 8: v = "frac(" + A + ")"; break;
                case 9: v = "trunc(" + A + ")"; break;
                case 10: v = "floor(" + A + ")"; break;
                case 11: v = A + " * " + B + " + " + C; break;
                case 12: v = "xe_select(" + A + " == 0.0, " + B + ", " + C + ")"; break;
                case 13: v = "xe_select(" + A + " >= 0.0, " + B + ", " + C + ")"; break;
                case 14: v = "xe_select(" + A + " > 0.0, " + B + ", " + C + ")"; break;
                case 15: v = "dot(" + A + ", " + B + ").xxxx"; break;
                case 16: v = "dot((" + A + ").xyz, (" + B + ").xyz).xxxx"; break;
                case 17: v = "((" + A + ").x * (" + B + ").x + (" + A + ").y * (" + B + ").y + (" + C + ").x).xxxx"; break;
                case 18: v = "xe_cube(" + A + ", " + B + ")"; break;
                case 19: v = "xe_max4(" + A + ").xxxx"; break;
                case 20: case 21: case 22: case 23:
                {
                    static const char* ops[] = { "==", "!=", ">", ">=" };
                    const char* o = ops[vop - 20];
                    Line(Fmt("float4 xe_sa = %s, xe_sb = %s;", A.c_str(), B.c_str()));
                    Line(Fmt("xe_p0_next = (xe_sa.w %s 0.0 && xe_sb.w %s 0.0);", o, o));
                    Line(Fmt("xe_pushed = true;"));
                    v = Fmt("((xe_sa.x %s 0.0 && xe_sb.x %s 0.0) ? 0.0 : xe_sa.x + 1.0).xxxx", o, o);
                    break;
                }
                case 24: case 25: case 26: case 27:
                {
                    static const char* ops[] = { "==", ">", ">=", "!=" };
                    out.usesKill = true;
                    Line(Fmt("bool xe_kill = any(%s %s %s);", A.c_str(), ops[vop - 24], B.c_str()));
                    if (stage == ShaderStage::Pixel) Line("if (xe_kill) discard;");
                    v = "float4(xe_kill, xe_kill, xe_kill, xe_kill)";
                    break;
                }
                case 28: v = "float4(1.0, (" + A + ").y * (" + B + ").y, (" + A + ").z, (" + B + ").w)"; break;
                case 29:
                    Line("xe_a0_next = int(clamp(floor((" + A + ").w + 0.5), -256.0, 255.0));");
                    Line("xe_a0_set = true;");
                    v = "max(" + A + ", " + B + ")";
                    break;
                default:
                    out.error += Fmt("vector op %u; ", vop);
                    v = "float4(0, 0, 0, 0)";
                    vectorWrites = false;
                    break;
                }
                Line("float4 xe_v = " + v + ";");
                if (a.vectorClamp()) Line("xe_v = saturate(xe_v);");

                // ---- scalar
                std::string s;
                bool scalarSetsP0 = false;
                switch (sop)
                {
                case 0: s = sa + " + " + sb; break;
                case 1: s = sa + " + xe_ps"; break;
                case 2: s = sa + " * " + sb; break;
                case 3: s = sa + " * xe_ps"; break;
                case 4: s = "((xe_ps == -3.402823466e+38 || !isfinite(xe_ps) || !isfinite(" + sb + ") || " + sb + " <= 0.0) ? -3.402823466e+38 : " + sa + " * xe_ps)"; break;
                case 5: s = "max(" + sa + ", " + sb + ")"; break;
                case 6: s = "min(" + sa + ", " + sb + ")"; break;
                case 7: s = "float(" + sa + " == 0.0)"; break;
                case 8: s = "float(" + sa + " > 0.0)"; break;
                case 9: s = "float(" + sa + " >= 0.0)"; break;
                case 10: s = "float(" + sa + " != 0.0)"; break;
                case 11: s = "frac(" + sa + ")"; break;
                case 12: s = "trunc(" + sa + ")"; break;
                case 13: s = "floor(" + sa + ")"; break;
                case 14: s = "exp2(" + sa + ")"; break;
                case 15: s = "xe_logc(" + sa + ")"; break;
                case 16: s = "log2(" + sa + ")"; break;
                case 17: s = "xe_rcpc(" + sa + ")"; break;
                case 18: s = "xe_rcpf(" + sa + ")"; break;
                case 19: s = "(1.0 / " + sa + ")"; break;
                case 20: s = "xe_rsqc(" + sa + ")"; break;
                case 21: s = "xe_rsqf(" + sa + ")"; break;
                case 22: s = "rsqrt(" + sa + ")"; break;
                case 23:
                    Line("xe_a0_next = int(clamp(floor(" + sa + " + 0.5), -256.0, 255.0)); xe_a0_set = true;");
                    s = "max(" + sa + ", " + sb + ")";
                    break;
                case 24:
                    Line("xe_a0_next = int(clamp(floor(" + sa + "), -256.0, 255.0)); xe_a0_set = true;");
                    s = "max(" + sa + ", " + sb + ")";
                    break;
                case 25: s = sa + " - " + sb; break;
                case 26: s = sa + " - xe_ps"; break;
                case 27: Line("xe_p0_next = (" + sa + " == 0.0);"); scalarSetsP0 = true; s = "(xe_p0_next ? 0.0 : 1.0)"; break;
                case 28: Line("xe_p0_next = (" + sa + " != 0.0);"); scalarSetsP0 = true; s = "(xe_p0_next ? 0.0 : 1.0)"; break;
                case 29: Line("xe_p0_next = (" + sa + " > 0.0);"); scalarSetsP0 = true; s = "(xe_p0_next ? 0.0 : 1.0)"; break;
                case 30: Line("xe_p0_next = (" + sa + " >= 0.0);"); scalarSetsP0 = true; s = "(xe_p0_next ? 0.0 : 1.0)"; break;
                case 31:
                    Line("xe_p0_next = (" + sa + " == 1.0);");
                    scalarSetsP0 = true;
                    s = "(xe_p0_next ? 0.0 : (" + sa + " == 0.0 ? 1.0 : " + sa + "))";
                    break;
                case 32:
                    Line("xe_p0_next = (" + sa + " - 1.0 <= 0.0);");
                    scalarSetsP0 = true;
                    s = "(xe_p0_next ? 0.0 : " + sa + " - 1.0)";
                    break;
                case 33: Line("xe_p0_next = false;"); scalarSetsP0 = true; s = "3.402823466e+38"; break;
                case 34: Line("xe_p0_next = (" + sa + " == 0.0);"); scalarSetsP0 = true; s = sa; break;
                case 35: case 36: case 37: case 38: case 39:
                {
                    static const char* ops[] = { "== 0.0", "> 0.0", ">= 0.0", "!= 0.0", "== 1.0" };
                    out.usesKill = true;
                    Line(Fmt("bool xe_skill = (%s %s);", sa.c_str(), ops[sop - 35]));
                    if (stage == ShaderStage::Pixel) Line("if (xe_skill) discard;");
                    s = "float(xe_skill)";
                    break;
                }
                case 40: s = "sqrt(" + sa + ")"; break;
                case 42: case 43: s = sa + " * " + sb; break;
                case 44: case 45: s = sa + " + " + sb; break;
                case 46: case 47: s = sa + " - " + sb; break;
                case 48: s = "sin(" + sa + ")"; break;
                case 49: s = "cos(" + sa + ")"; break;
                case 50: s = "xe_ps"; break;
                default:
                    out.error += Fmt("scalar op %u; ", sop);
                    s = "xe_ps";
                    break;
                }
                Line("float xe_s = " + s + ";");
                if (a.scalarClamp()) Line("xe_s = saturate(xe_s);");
                (void)scalarSetsP0;

                // ---- write results
                uint32_t vmask = a.vectorMask(), smask = a.scalarMask();
                if (a.exportData())
                {
                    std::string target = ExportTarget(a.vectorDest());
                    if (!target.empty())
                    {
                        for (int c = 0; c < 4; c++)
                        {
                            if (vmask & (1 << c)) Line(Fmt("%s.%c = xe_v.%c;", target.c_str(), kComp[c], kComp[c]));
                            else if (smask & (1 << c)) Line(Fmt("%s.%c = xe_s;", target.c_str(), kComp[c]));
                        }
                    }
                }
                else
                {
                    if (vmask && vectorWrites)
                    {
                        std::string dst = TempIndex(a.vectorDest(), a.vectorDestRel());
                        std::string m;
                        for (int c = 0; c < 4; c++) if (vmask & (1 << c)) m += kComp[c];
                        Line(Fmt("%s.%s = xe_v.%s;", dst.c_str(), m.c_str(), m.c_str()));
                    }
                    if (smask)
                    {
                        std::string dst = TempIndex(a.scalarDest(), a.scalarDestRel());
                        std::string m;
                        for (int c = 0; c < 4; c++) if (smask & (1 << c)) m += kComp[c];
                        Line(Fmt("%s.%s = xe_s.%s;", dst.c_str(), m.c_str(), std::string(m.size(), 'x').c_str()));
                    }
                }
                Line("xe_ps = xe_s;");
                if (vop >= 20 && vop <= 23) Line("xe_p0 = xe_p0_next;");
                if (scalarSetsP0) Line("xe_p0 = xe_p0_next;");
                if (vop == 29 || sop == 23 || sop == 24) Line("if (xe_a0_set) xe_a0 = xe_a0_next;");
                indent--;
                Line("}");
                if (a.predicated())
                {
                    indent--;
                    Line("}");
                }
            }

            std::string ExportTarget(uint32_t reg)
            {
                if (stage == ShaderStage::Vertex)
                {
                    if (reg < 16) { out.interpolatorMask |= 1u << reg; return Fmt("xe_o[%u]", reg); }
                    if (reg == 62) return "xe_opos";
                    if (reg == 63) { out.writesPointSize = true; return "xe_opts"; }
                    return {};
                }
                if (reg < 4) { out.colorTargetMask |= 1u << reg; return Fmt("xe_oc[%u]", reg); }
                if (reg == 61) { out.writesDepth = true; return "xe_odepth"; }
                return {};
            }

            // ------------------------------------------------------------------ fetches

            void EmitFetch(uint32_t w0, uint32_t w1, uint32_t w2)
            {
                out.instructionCount++;
                uint32_t op = Bits(w0, 0, 5);
                uint32_t src = Bits(w0, 5, 6);
                bool srcRel = Bits(w0, 11, 1);
                uint32_t dst = Bits(w0, 12, 6);
                bool dstRel = Bits(w0, 18, 1);
                uint32_t dstSwz = Bits(w1, 0, 12);
                bool predicated = Bits(w1, 31, 1);
                bool predCond = Bits(w2, 31, 1);

                if (predicated)
                {
                    Line(Fmt("if (xe_p0 == %s) {", predCond ? "true" : "false"));
                    indent++;
                }
                Line("{");
                indent++;
                std::string srcReg = TempIndex(src, srcRel);
                std::string dstReg = TempIndex(dst, dstRel);

                if (op == 0)
                {
                    // vertex fetch
                    uint32_t slot = Bits(w0, 20, 5) * 3 + Bits(w0, 25, 2);
                    uint32_t srcSwz = Bits(w0, 30, 2);
                    bool isSigned = Bits(w1, 12, 1);
                    bool isInt = Bits(w1, 13, 1);
                    bool rounded = Bits(w1, 15, 1);
                    uint32_t format = Bits(w1, 16, 6);
                    int32_t exp = int32_t(Bits(w1, 24, 6) << 26) >> 26;
                    bool mini = Bits(w1, 30, 1);
                    uint32_t stride = Bits(w2, 0, 8);
                    int32_t offset = int32_t(Bits(w2, 8, 23) << 9) >> 9;

                    if (mini && haveFullFetch)
                    {
                        slot = lastFetchSlot;
                        stride = lastFetchStride;
                        Line("uint xe_vi = xe_last_vindex;");
                    }
                    else
                    {
                        Line(Fmt("uint xe_vi = uint(%s(%s.%c));", rounded ? "round" : "floor", srcReg.c_str(), kComp[srcSwz]));
                        Line("xe_last_vindex = xe_vi;");
                        haveFullFetch = true;
                        lastFetchSlot = slot;
                        lastFetchStride = stride;
                    }
                    out.vertexFetches.push_back({ slot, format, stride, offset, isSigned, isInt, exp });
                    Line(Fmt("uint2 xe_vfc = xe_vfetch_const(%u);", slot));
                    Line(Fmt("uint xe_addr = (xe_vfc.x & 0xFFFFFFFCu) + (xe_vi * %uu + %d) * 4u;", stride, offset));
                    Line(Fmt("float4 xe_f = xe_vfetch(xe_addr, xe_vfc.y & 3u, %uu, %s, %s, %d);", format,
                             isSigned ? "true" : "false", isInt ? "false" : "true", exp));
                }
                else if (op == 1)
                {
                    uint32_t slot = Bits(w0, 20, 5);
                    bool denorm = Bits(w0, 25, 1);
                    uint32_t srcSwz = Bits(w0, 26, 6);
                    int32_t lodBias = int32_t(Bits(w2, 2, 7) << 25) >> 25;
                    uint32_t dim = Bits(w2, 14, 2);
                    float ox = float(int32_t(Bits(w2, 16, 5) << 27) >> 27) * 0.5f;
                    float oy = float(int32_t(Bits(w2, 21, 5) << 27) >> 27) * 0.5f;
                    out.usedTextureMask |= 1u << slot;
                    out.textures.push_back({ slot, dim });
                    std::string coord = srcReg + ".";
                    for (int c = 0; c < 3; c++) coord += kComp[(srcSwz >> (2 * c)) & 3];
                    Line("float3 xe_tc = " + coord + ";");
                    std::string lod = Fmt("(xe_lod + %.4f)", lodBias / 32.0f);
                    std::string sample;
                    std::string offs = (ox != 0 || oy != 0) ? Fmt(" + float2(%.4f, %.4f) * xe_tex_texel(%u)", ox, oy, slot) : "";
                    if (denorm) Line(Fmt("xe_tc.xy *= xe_tex_texel(%u);", slot));
                    if (dim == 3)
                    {
                        texCube.insert(slot);
                        Line("float3 xe_dir = xe_cube_dir(xe_tc);");
                        sample = Fmt("xe_texcube_%u.SampleLevel(xe_samp_%u, xe_dir, %s)", slot, slot, lod.c_str());
                        if (stage == ShaderStage::Pixel) sample = Fmt("xe_texcube_%u.SampleBias(xe_samp_%u, xe_dir, %s)", slot, slot, lod.c_str());
                    }
                    else if (dim == 2)
                    {
                        tex3d.insert(slot);
                        sample = Fmt("xe_tex3d_%u.SampleLevel(xe_samp_%u, xe_tc, %s)", slot, slot, lod.c_str());
                        if (stage == ShaderStage::Pixel) sample = Fmt("xe_tex3d_%u.SampleBias(xe_samp_%u, xe_tc, %s)", slot, slot, lod.c_str());
                    }
                    else
                    {
                        tex2d.insert(slot);
                        std::string uv = dim == 0 ? "float2(xe_tc.x, 0.5)" : "xe_tc.xy";
                        sample = Fmt("xe_tex2d_%u.SampleLevel(xe_samp_%u, %s%s, %s)", slot, slot, uv.c_str(), offs.c_str(), lod.c_str());
                        if (stage == ShaderStage::Pixel)
                            sample = Fmt("xe_tex2d_%u.SampleBias(xe_samp_%u, %s%s, %s)", slot, slot, uv.c_str(), offs.c_str(), lod.c_str());
                    }
                    Line("float4 xe_f = " + sample + ";");
                }
                else
                {
                    // texture state helper fetches
                    switch (op)
                    {
                    case 18: // getTextureGradients
                        if (stage == ShaderStage::Pixel)
                            Line(Fmt("float4 xe_f = float4(ddx(%s.x), ddy(%s.x), ddx(%s.y), ddy(%s.y));", srcReg.c_str(), srcReg.c_str(), srcReg.c_str(), srcReg.c_str()));
                        else
                            Line("float4 xe_f = float4(0, 0, 0, 0);");
                        break;
                    case 24: // setTextureLod
                        Line(Fmt("xe_lod = %s.x;", srcReg.c_str()));
                        Line("float4 xe_f = float4(0, 0, 0, 0);");
                        dstSwz = 0xFFF; // no write
                        break;
                    case 17: // getTextureComputedLod
                        Line("float4 xe_f = float4(0, 0, 0, 0);");
                        break;
                    case 19: // getTextureWeights
                        Line(Fmt("float4 xe_f = float4(frac(%s.xy - 0.5), 0, 0);", srcReg.c_str()));
                        break;
                    default: // border color fraction, gradients setters
                        Line("float4 xe_f = float4(0, 0, 0, 0);");
                        dstSwz = 0xFFF;
                        break;
                    }
                }

                // destination swizzle: 3 bits per component, 0-3 xyzw, 4 = 0, 5 = 1, 7 = keep
                for (int c = 0; c < 4; c++)
                {
                    uint32_t s = (dstSwz >> (3 * c)) & 7;
                    if (s == 7 || s == 6) continue;
                    if (s < 4) Line(Fmt("%s.%c = xe_f.%c;", dstReg.c_str(), kComp[c], kComp[s]));
                    else Line(Fmt("%s.%c = %s;", dstReg.c_str(), kComp[c], s == 4 ? "0.0" : "1.0"));
                }
                indent--;
                Line("}");
                if (predicated)
                {
                    indent--;
                    Line("}");
                }
            }

            // ------------------------------------------------------------------ control flow

            void EmitExecBody(uint32_t address, uint32_t cnt, uint32_t sequence)
            {
                for (uint32_t k = 0; k < cnt; k++)
                {
                    uint32_t idx = (address + k) * 3;
                    if (idx + 2 >= count)
                    {
                        out.error += "instruction outside shader; ";
                        return;
                    }
                    const uint32_t* iw = w + idx;
                    if ((sequence >> (2 * k)) & 1) EmitFetch(iw[0], iw[1], iw[2]);
                    else EmitAlu({ iw[0], iw[1], iw[2] });
                }
            }

            std::string BoolConst(uint32_t index)
            {
                return Fmt("((xe_bool[%u][%u] >> %uu) & 1u) != 0u", index / 128, (index / 32) % 4, index % 32);
            }

            bool Run()
            {
                // collect control flow instructions until the program ends (past an end only
                // while a forward jump still targets later instructions)
                std::vector<uint64_t> cf;
                uint32_t furthestTarget = 0;
                for (uint32_t i = 0; i + 2 < count; i += 3)
                {
                    uint64_t a = w[i] | (uint64_t(w[i + 1] & 0xFFFF) << 32);
                    uint64_t b = (w[i + 1] >> 16) | (uint64_t(w[i + 2]) << 16);
                    bool ended = false;
                    for (uint64_t c : { a, b })
                    {
                        cf.push_back(c);
                        uint32_t op = Bits(c, 44, 4);
                        if (op == kCondJmp || op == kCondCall) furthestTarget = std::max(furthestTarget, Bits(c, 0, 13));
                        if (IsEnd(op)) ended = true;
                    }
                    if (ended && furthestTarget < cf.size()) break;
                    if (cf.size() > 4096) break;
                }

                // Without loops and calls (only forward jumps) the program can be emitted as
                // straight-line code: each control flow instruction runs unless a taken jump
                // skips past it (xe_skip), instead of the pc switch inside a loop.
                out.structured = true;
                bool jumps = false;
                for (size_t n = 0; n < cf.size(); n++)
                {
                    uint32_t op = Bits(cf[n], 44, 4);
                    if (op == kLoopStart || op == kLoopEnd || op == kCondCall || op == kReturn) out.structured = false;
                    if (op == kCondJmp)
                    {
                        jumps = true;
                        if (Bits(cf[n], 0, 13) <= n) out.structured = false;
                    }
                }
                if (out.structured)
                {
                    if (jumps) Line("int xe_skip = 0;");
                    for (size_t n = 0; n < cf.size(); n++)
                    {
                        uint64_t c = cf[n];
                        uint32_t op = Bits(c, 44, 4);
                        bool cond = Bits(c, 42, 1);
                        if (op == kCondJmp)
                        {
                            uint32_t address = Bits(c, 0, 13);
                            bool uncond = Bits(c, 13, 1);
                            bool pred = Bits(c, 14, 1);
                            std::string test = uncond ? "true" : pred ? Fmt("xe_p0 == %s", cond ? "true" : "false")
                                                                      : Fmt("(%s) == %s", BoolConst(Bits(c, 34, 8)).c_str(), cond ? "true" : "false");
                            Line(Fmt("if (xe_skip <= %zu && (%s)) xe_skip = %u;", n, test.c_str(), address));
                            continue;
                        }
                        if (!IsExec(op)) continue;
                        uint32_t address = Bits(c, 0, 12), cnt = Bits(c, 12, 3), seq = Bits(c, 16, 12);
                        if (jumps)
                        {
                            Line(Fmt("if (xe_skip <= %zu) {", n));
                            indent++;
                        }
                        if (op == kCondExec || op == kCondExecEnd)
                            Line(Fmt("if ((%s) == %s) {", BoolConst(Bits(c, 34, 8)).c_str(), cond ? "true" : "false"));
                        else if (op == kCondExecPred || op == kCondExecPredEnd || op == kCondExecPredClean || op == kCondExecPredCleanEnd)
                            Line(Fmt("if (xe_p0 == %s) {", cond ? "true" : "false"));
                        else Line("{");
                        indent++;
                        EmitExecBody(address, cnt, seq);
                        indent--;
                        Line("}");
                        if (jumps)
                        {
                            if (IsEnd(op)) Line("xe_skip = 0x7FFFFFFF;");
                            indent--;
                            Line("}");
                        }
                        // later instructions only run when a jump skipped this end
                        if (IsEnd(op) && furthestTarget <= n) break;
                    }
                    return out.error.empty();
                }

                for (size_t n = 0; n < cf.size(); n++)
                {
                    uint64_t c = cf[n];
                    uint32_t op = Bits(c, 44, 4);
                    Line(Fmt("case %zu:", n));
                    Line("{");
                    indent++;
                    std::string next = Fmt("%zu", n + 1);
                    if (IsExec(op))
                    {
                        uint32_t address = Bits(c, 0, 12), cnt = Bits(c, 12, 3), seq = Bits(c, 16, 12);
                        bool cond = Bits(c, 42, 1);
                        bool closeBlock = false;
                        if (op == kCondExec || op == kCondExecEnd)
                        {
                            Line(Fmt("if ((%s) == %s) {", BoolConst(Bits(c, 34, 8)).c_str(), cond ? "true" : "false"));
                            indent++;
                            closeBlock = true;
                        }
                        else if (op == kCondExecPred || op == kCondExecPredEnd || op == kCondExecPredClean || op == kCondExecPredCleanEnd)
                        {
                            Line(Fmt("if (xe_p0 == %s) {", cond ? "true" : "false"));
                            indent++;
                            closeBlock = true;
                        }
                        EmitExecBody(address, cnt, seq);
                        if (closeBlock)
                        {
                            indent--;
                            Line("}");
                        }
                        if (IsEnd(op)) Line("xe_pc = -1; break;");
                        else Line("xe_pc = " + next + "; break;");
                    }
                    else if (op == kLoopStart)
                    {
                        uint32_t address = Bits(c, 0, 13), loopId = Bits(c, 16, 5);
                        bool repeat = Bits(c, 13, 1);
                        Line(Fmt("uint xe_lc = xe_loop_const(%u);", loopId));
                        Line("xe_ld = min(xe_ld + 1, 3);");
                        Line("xe_lcount[xe_ld] = int(xe_lc & 0xFFu);");
                        Line("xe_lsave[xe_ld] = xe_aL;");
                        if (!repeat) Line("xe_aL = int((xe_lc >> 8) & 0xFFu);");
                        Line(Fmt("if (xe_lcount[xe_ld] <= 0) { xe_aL = xe_lsave[xe_ld]; xe_ld = max(xe_ld - 1, -1); xe_pc = %u; break; }", address));
                        Line("xe_pc = " + next + "; break;");
                    }
                    else if (op == kLoopEnd)
                    {
                        uint32_t address = Bits(c, 0, 13), loopId = Bits(c, 16, 5);
                        bool predBreak = Bits(c, 21, 1);
                        bool cond = Bits(c, 42, 1);
                        Line(Fmt("uint xe_lc = xe_loop_const(%u);", loopId));
                        Line("xe_lcount[xe_ld] -= 1;");
                        Line("xe_aL += int((xe_lc << 8) & 0xFF000000u) >> 24;");
                        std::string brk = predBreak ? Fmt(" && !(xe_p0 == %s)", cond ? "true" : "false") : "";
                        Line(Fmt("if (xe_lcount[xe_ld] > 0%s) { xe_pc = %u; break; }", brk.c_str(), address));
                        Line("xe_aL = xe_lsave[xe_ld]; xe_ld = max(xe_ld - 1, -1);");
                        Line("xe_pc = " + next + "; break;");
                    }
                    else if (op == kCondCall || op == kCondJmp)
                    {
                        uint32_t address = Bits(c, 0, 13);
                        bool uncond = Bits(c, 13, 1);
                        bool pred = Bits(c, 14, 1);
                        bool cond = Bits(c, 42, 1);
                        std::string test = uncond ? "true" : pred ? Fmt("xe_p0 == %s", cond ? "true" : "false")
                                                                  : Fmt("(%s) == %s", BoolConst(Bits(c, 34, 8)).c_str(), cond ? "true" : "false");
                        if (op == kCondCall)
                            Line(Fmt("if (%s) { xe_cd = min(xe_cd + 1, 3); xe_cstack[xe_cd] = %zu; xe_pc = %u; break; }", test.c_str(), n + 1, address));
                        else
                            Line(Fmt("if (%s) { xe_pc = %u; break; }", test.c_str(), address));
                        Line("xe_pc = " + next + "; break;");
                    }
                    else if (op == kReturn)
                    {
                        Line("if (xe_cd >= 0) { xe_pc = xe_cstack[xe_cd]; xe_cd -= 1; } else { xe_pc = -1; } break;");
                    }
                    else
                    {
                        // nop, alloc, vs fetch done
                        Line("xe_pc = " + next + "; break;");
                    }
                    indent--;
                    Line("}");
                }
                Line("default: xe_pc = -1; break;");
                return out.error.empty();
            }
        };

        const char* kCommon = R"HLSL(
cbuffer XeFloatConsts : register(b0) { float4 c[256]; };
cbuffer XeBoolLoopConsts : register(b1) { uint4 xe_bool[2]; uint4 xe_loop[8]; };
cbuffer XeFetchConsts : register(b2) { uint4 xe_fetch[48]; };
cbuffer XeSystemConsts : register(b3)
{
    float4 xe_ndc_scale;      // viewport transform applied to the exported position
    float4 xe_ndc_offset;
    uint4 xe_flags;           // x: vertex index offset, y: param gen register (ps), z: flags, w: unused
    float4 xe_tex_size[32];   // xy: 1/size (normalized), zw: size
};

uint xe_loop_const(uint i) { return xe_loop[i >> 2][i & 3]; }
uint2 xe_vfetch_const(uint slot) { uint4 v = xe_fetch[slot >> 1]; return (slot & 1) ? v.zw : v.xy; }
float2 xe_tex_texel(uint slot) { return xe_tex_size[slot].xy; }

float4 xe_select(bool4 c, float4 a, float4 b) { return float4(c.x ? a.x : b.x, c.y ? a.y : b.y, c.z ? a.z : b.z, c.w ? a.w : b.w); }
float xe_max4(float4 v) { return max(max(v.x, v.y), max(v.z, v.w)); }
float xe_logc(float v) { float r = log2(v); return isinf(r) && r < 0.0 ? -3.402823466e+38 : r; }
float xe_rcpc(float v) { float r = 1.0 / v; return isinf(r) ? (r < 0.0 ? -3.402823466e+38 : 3.402823466e+38) : r; }
float xe_rcpf(float v) { float r = 1.0 / v; return isinf(r) ? 0.0 : r; }
float xe_rsqc(float v) { float r = rsqrt(v); return isinf(r) ? 3.402823466e+38 : r; }
float xe_rsqf(float v) { float r = rsqrt(v); return isinf(r) ? 0.0 : r; }

// Xenos cube instruction: (t, s, 2 * major axis, face)
float4 xe_cube(float4 a, float4 b)
{
    float3 v = float3(b.x, b.y, a.z);
    float3 av = abs(v);
    float ma, sc, tc, face;
    if (av.z >= av.x && av.z >= av.y) { ma = v.z; face = v.z < 0.0 ? 5.0 : 4.0; sc = v.z < 0.0 ? -v.x : v.x; tc = -v.y; }
    else if (av.y >= av.x) { ma = v.y; face = v.y < 0.0 ? 3.0 : 2.0; sc = v.x; tc = v.y < 0.0 ? -v.z : v.z; }
    else { ma = v.x; face = v.x < 0.0 ? 1.0 : 0.0; sc = v.x < 0.0 ? v.z : -v.z; tc = -v.y; }
    return float4(tc, sc, 2.0 * abs(ma), face);
}

float3 xe_cube_dir(float3 tc)
{
    float s = (tc.x - 1.5) * 2.0, t = (tc.y - 1.5) * 2.0;
    int face = int(tc.z + 0.5);
    if (face == 0) return float3(1.0, -t, -s);
    if (face == 1) return float3(-1.0, -t, s);
    if (face == 2) return float3(s, 1.0, t);
    if (face == 3) return float3(s, -1.0, -t);
    if (face == 4) return float3(s, -t, 1.0);
    return float3(-s, -t, -1.0);
}
)HLSL";

        const char* kVertexHelpers = R"HLSL(
ByteAddressBuffer xe_shared : register(t0);

uint xe_swap(uint v, uint endian)
{
    if (endian == 1u) return ((v & 0x00FF00FFu) << 8) | ((v >> 8) & 0x00FF00FFu);
    if (endian == 2u) return (v << 24) | ((v << 8) & 0x00FF0000u) | ((v >> 8) & 0x0000FF00u) | (v >> 24);
    if (endian == 3u) return (v << 16) | (v >> 16);
    return v;
}

uint xe_load(uint addr, uint endian) { return xe_swap(xe_shared.Load(addr & 0x1FFFFFFCu), endian); }

float xe_unorm(uint v, uint bits) { return float(v) / float((1u << bits) - 1u); }
float xe_snorm(uint v, uint bits) { int s = int(v << (32u - bits)) >> (32u - bits); return max(float(s) / float((1u << (bits - 1u)) - 1u), -1.0); }
float xe_sint(uint v, uint bits) { return float(int(v << (32u - bits)) >> (32u - bits)); }
float xe_comp(uint v, uint bits, bool isSigned, bool normalized)
{
    if (normalized) return isSigned ? xe_snorm(v, bits) : xe_unorm(v, bits);
    return isSigned ? xe_sint(v, bits) : float(v);
}

float4 xe_vfetch(uint addr, uint endian, uint format, bool isSigned, bool normalized, int expAdjust)
{
    float4 r = float4(0.0, 0.0, 0.0, 1.0);
    uint d0 = xe_load(addr, endian);
    switch (format)
    {
    case 6: // 8_8_8_8
        r = float4(xe_comp(d0 & 0xFFu, 8u, isSigned, normalized), xe_comp((d0 >> 8) & 0xFFu, 8u, isSigned, normalized),
                   xe_comp((d0 >> 16) & 0xFFu, 8u, isSigned, normalized), xe_comp(d0 >> 24, 8u, isSigned, normalized));
        break;
    case 7: // 2_10_10_10
        r = float4(xe_comp(d0 & 0x3FFu, 10u, isSigned, normalized), xe_comp((d0 >> 10) & 0x3FFu, 10u, isSigned, normalized),
                   xe_comp((d0 >> 20) & 0x3FFu, 10u, isSigned, normalized), xe_comp(d0 >> 30, 2u, isSigned, normalized));
        break;
    case 16: // 10_11_11
        r = float4(xe_comp(d0 & 0x7FFu, 11u, isSigned, normalized), xe_comp((d0 >> 11) & 0x7FFu, 11u, isSigned, normalized),
                   xe_comp(d0 >> 22, 10u, isSigned, normalized), 1.0);
        break;
    case 17: // 11_11_10
        r = float4(xe_comp(d0 & 0x3FFu, 10u, isSigned, normalized), xe_comp((d0 >> 10) & 0x7FFu, 11u, isSigned, normalized),
                   xe_comp(d0 >> 21, 11u, isSigned, normalized), 1.0);
        break;
    case 25: // 16_16
        r = float4(xe_comp(d0 & 0xFFFFu, 16u, isSigned, normalized), xe_comp(d0 >> 16, 16u, isSigned, normalized), 0.0, 1.0);
        break;
    case 26: // 16_16_16_16
    {
        uint d1 = xe_load(addr + 4u, endian);
        r = float4(xe_comp(d0 & 0xFFFFu, 16u, isSigned, normalized), xe_comp(d0 >> 16, 16u, isSigned, normalized),
                   xe_comp(d1 & 0xFFFFu, 16u, isSigned, normalized), xe_comp(d1 >> 16, 16u, isSigned, normalized));
        break;
    }
    case 31: // 16_16_FLOAT
        r = float4(f16tof32(d0 & 0xFFFFu), f16tof32(d0 >> 16), 0.0, 1.0);
        break;
    case 32: // 16_16_16_16_FLOAT
    {
        uint d1 = xe_load(addr + 4u, endian);
        r = float4(f16tof32(d0 & 0xFFFFu), f16tof32(d0 >> 16), f16tof32(d1 & 0xFFFFu), f16tof32(d1 >> 16));
        break;
    }
    case 33: // 32
        r = float4(isSigned ? float(int(d0)) : float(d0), 0.0, 0.0, 1.0);
        break;
    case 34: // 32_32
        r = float4(isSigned ? float(int(d0)) : float(d0), isSigned ? float(int(xe_load(addr + 4u, endian))) : float(xe_load(addr + 4u, endian)), 0.0, 1.0);
        break;
    case 35: // 32_32_32_32
        r = float4(float(int(d0)), float(int(xe_load(addr + 4u, endian))), float(int(xe_load(addr + 8u, endian))), float(int(xe_load(addr + 12u, endian))));
        break;
    case 36: // 32_FLOAT
        r = float4(asfloat(d0), 0.0, 0.0, 1.0);
        break;
    case 37: // 32_32_FLOAT
        r = float4(asfloat(d0), asfloat(xe_load(addr + 4u, endian)), 0.0, 1.0);
        break;
    case 38: // 32_32_32_32_FLOAT
        r = float4(asfloat(d0), asfloat(xe_load(addr + 4u, endian)), asfloat(xe_load(addr + 8u, endian)), asfloat(xe_load(addr + 12u, endian)));
        break;
    case 57: // 32_32_32_FLOAT
        r = float4(asfloat(d0), asfloat(xe_load(addr + 4u, endian)), asfloat(xe_load(addr + 8u, endian)), 1.0);
        break;
    default:
        break;
    }
    if (expAdjust != 0) r *= exp2(float(expAdjust));
    return r;
}
)HLSL";
    }

    TranslatedShader Translate(ShaderStage stage, const uint32_t* words, uint32_t wordCount)
    {
        Translator t;
        t.stage = stage;
        t.w = words;
        t.count = wordCount;
        t.out.stage = stage;
        t.scalarRegs = true;
        bool ok = t.Run();
        if (t.relativeTemps)
        {
            // relative temp addressing needs the indexable array
            t = Translator{};
            t.stage = stage;
            t.w = words;
            t.count = wordCount;
            t.out.stage = stage;
            t.scalarRegs = false;
            ok = t.Run();
        }
        const bool scalar = t.scalarRegs;

        std::string h = "// generated by projectwolf from Xenos microcode\n";
        h += kCommon;
        if (stage == ShaderStage::Vertex) h += kVertexHelpers;
        for (uint32_t s : t.tex2d) h += Fmt("Texture2D<float4> xe_tex2d_%u : register(t%u);\n", s, 1 + s);
        for (uint32_t s : t.tex3d) h += Fmt("Texture3D<float4> xe_tex3d_%u : register(t%u);\n", s, 33 + s);
        for (uint32_t s : t.texCube) h += Fmt("TextureCube<float4> xe_texcube_%u : register(t%u);\n", s, 65 + s);
        std::set<uint32_t> samplers(t.tex2d);
        samplers.insert(t.tex3d.begin(), t.tex3d.end());
        samplers.insert(t.texCube.begin(), t.texCube.end());
        for (uint32_t s : samplers) h += Fmt("SamplerState xe_samp_%u : register(s%u);\n", s, s);

        std::string state;
        if (scalar)
        {
            for (uint32_t r : t.usedRegs) state += Fmt("    float4 r%u = float4(0.0, 0.0, 0.0, 0.0);\n", r);
        }
        else
        {
            state += "    float4 r[64];\n"
                     "    [unroll] for (int xe_i = 0; xe_i < 64; xe_i++) r[xe_i] = float4(0.0, 0.0, 0.0, 0.0);\n";
        }
        state +=
            "    bool xe_p0 = false, xe_p0_next = false, xe_pushed = false;\n"
            "    float xe_ps = 0.0, xe_lod = 0.0;\n"
            "    int xe_a0 = 0, xe_a0_next = 0, xe_aL = 0;\n"
            "    bool xe_a0_set = false;\n"
            "    int xe_ld = -1, xe_cd = -1;\n"
            "    int xe_lcount[4] = { 0, 0, 0, 0 };\n"
            "    int xe_lsave[4] = { 0, 0, 0, 0 };\n"
            "    int xe_cstack[4] = { 0, 0, 0, 0 };\n"
            "    uint xe_last_vindex = 0;\n";

        const char* loopHead = t.out.structured ? "    {\n" :
            "    int xe_pc = 0;\n"
            "    [loop] for (int xe_guard = 0; xe_guard < 65536 && xe_pc >= 0; xe_guard++)\n"
            "    {\n"
            "    [forcecase] switch (xe_pc)\n"
            "    {\n";
        const char* loopTail = t.out.structured ? "    }\n" : "    }\n    }\n";

        if (stage == ShaderStage::Vertex)
        {
            h += "\nstruct XeVSOut\n{\n    float4 o[16] : TEXCOORD0;\n    float4 pts : TEXCOORD16;\n    float4 pos : SV_Position;\n};\n\n";
            h += "XeVSOut main(uint xe_vid : SV_VertexID)\n{\n";
            h += state;
            h += "    float4 xe_o[16];\n    [unroll] for (int xe_j = 0; xe_j < 16; xe_j++) xe_o[xe_j] = float4(0.0, 0.0, 0.0, 0.0);\n";
            h += "    float4 xe_opos = float4(0.0, 0.0, 0.0, 1.0), xe_opts = float4(0.0, 0.0, 0.0, 0.0);\n";
            if (!scalar) h += "    r[0].x = float(xe_vid + xe_flags.x);\n";
            else if (t.usedRegs.count(0)) h += "    r0.x = float(xe_vid + xe_flags.x);\n";
            h += loopHead;
            h += t.body;
            h += loopTail;
            h += "    XeVSOut xe_out;\n";
            h += "    [unroll] for (int xe_k = 0; xe_k < 16; xe_k++) xe_out.o[xe_k] = xe_o[xe_k];\n";
            h += "    xe_out.pts = xe_opts;\n";
            h += "    xe_out.pos = float4(xe_opos.xyz * xe_ndc_scale.xyz + xe_ndc_offset.xyz * xe_opos.w, xe_opos.w);\n";
            h += "    return xe_out;\n}\n";
        }
        else
        {
            h += "\nstruct XePSIn\n{\n    float4 o[16] : TEXCOORD0;\n    float4 pts : TEXCOORD16;\n    float4 pos : SV_Position;\n    bool front : SV_IsFrontFace;\n};\n\n";
            h += "struct XePSOut\n{\n";
            for (int i = 0; i < 4; i++) h += Fmt("    float4 c%d : SV_Target%d;\n", i, i);
            if (t.out.writesDepth) h += "    float depth : SV_Depth;\n";
            h += "};\n\n";
            h += "XePSOut main(XePSIn xin)\n{\n";
            h += state;
            // ps_param_gen: D3D9-style pixel position (centre at .0); the sign of X tells
            // back-facing primitives
            const char* paramGen = "float4((xin.front ? 1.0 : -1.0) * (xin.pos.x - 0.5), xin.pos.y - 0.5, 0.0, 0.0)";
            if (!scalar)
            {
                h += "    [unroll] for (int xe_j = 0; xe_j < 16; xe_j++) r[xe_j] = xin.o[xe_j];\n";
                h += Fmt("    if (xe_flags.y < 64u) r[xe_flags.y] = %s;\n", paramGen);
            }
            else
            {
                for (uint32_t r : t.usedRegs)
                    if (r < 16) h += Fmt("    r%u = xin.o[%u];\n", r, r);
                for (uint32_t r : t.usedRegs)
                    h += Fmt("    if (xe_flags.y == %uu) r%u = %s;\n", r, r, paramGen);
            }
            h += "    float4 xe_oc[4];\n    [unroll] for (int xe_k = 0; xe_k < 4; xe_k++) xe_oc[xe_k] = float4(0.0, 0.0, 0.0, 0.0);\n";
            h += "    float xe_odepth = xin.pos.z;\n";
            h += loopHead;
            h += t.body;
            h += loopTail;
            h += "    XePSOut xe_out;\n";
            for (int i = 0; i < 4; i++) h += Fmt("    xe_out.c%d = xe_oc[%d];\n", i, i);
            if (t.out.writesDepth) h += "    xe_out.depth = xe_odepth;\n";
            h += "    return xe_out;\n}\n";
        }

        t.out.hlsl = std::move(h);
        t.out.ok = ok;
        return t.out;
    }

    std::string Disassemble(ShaderStage stage, const uint32_t* words, uint32_t wordCount)
    {
        // The translator output doubles as a readable listing.
        return Translate(stage, words, wordCount).hlsl;
    }
}
