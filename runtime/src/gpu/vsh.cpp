#include "gpu/vsh.h"

#include <cstdio>
#include <cstdlib>

#include "gpu/kelvin.h"

namespace uc2rt::gpu::vsh {
namespace {

// Instruction fields: (dword, first bit, width).
struct Field {
  uint8_t dword, bit, width;
};
constexpr Field ILU{1, 25, 3}, MAC{1, 21, 4}, CONST{1, 13, 8}, V{1, 9, 4};
constexpr Field A_NEG{1, 8, 1}, A_SWZ{1, 0, 8}, A_R{2, 28, 4}, A_MUX{2, 26, 2};
constexpr Field B_NEG{2, 25, 1}, B_SWZ{2, 17, 8}, B_R{2, 13, 4}, B_MUX{2, 11, 2};
constexpr Field C_NEG{2, 10, 1}, C_SWZ{2, 2, 8}, C_R_HIGH{2, 0, 2}, C_R_LOW{3, 30, 2}, C_MUX{3, 28, 2};
constexpr Field OUT_MAC_MASK{3, 24, 4}, OUT_R{3, 20, 4}, OUT_ILU_MASK{3, 16, 4}, OUT_O_MASK{3, 12, 4},
    OUT_ORB{3, 11, 1}, OUT_ADDRESS{3, 3, 8}, OUT_MUX{3, 2, 1}, A0X{3, 1, 1}, FINAL{3, 0, 1};

uint32_t get(const uint32_t *in, Field f) { return (in[f.dword] >> f.bit) & ((1u << f.width) - 1); }

enum Mux { MUX_R = 1, MUX_V = 2, MUX_C = 3 };
enum MacOp { M_NOP, M_MOV, M_MUL, M_ADD, M_MAD, M_DP3, M_DPH, M_DP4, M_DST, M_MIN, M_MAX, M_SLT, M_SGE, M_ARL };
enum IluOp { I_NOP, I_MOV, I_RCP, I_RCC, I_RSQ, I_EXP, I_LOG, I_LIT };
constexpr const char *MAC_NAME[] = {"nop", "mov", "mul", "add", "mad", "dp3", "dph", "dp4",
                                    "dst", "min", "max", "slt", "sge", "arl", "?",   "?"};
constexpr const char *ILU_NAME[] = {"nop", "mov", "rcp", "rcc", "rsq", "exp", "log", "lit"};

// An operand: the swizzle field holds x in bits 6-7 ... w in bits 0-1.
std::string operand(const uint32_t *in, Field neg, Field swz, Field reg, Field mux, bool c_operand) {
  const uint32_t r = c_operand ? (get(in, C_R_HIGH) << 2) | get(in, C_R_LOW) : get(in, reg);
  std::string base;
  switch (get(in, mux)) {
    case MUX_R:
      base = "R[" + std::to_string(r) + "]";
      break;
    case MUX_V:
      base = "v[" + std::to_string(get(in, V)) + "]";
      break;
    case MUX_C:
      base = get(in, A0X) ? "c[clamp(a0 + " + std::to_string(get(in, CONST)) + ", 0, 191)]"
                          : "c[" + std::to_string(std::min<uint32_t>(get(in, CONST), 191)) + "]";
      break;
    default:
      base = "vec4(0.0)";
      break;
  }
  const uint32_t s = get(in, swz);
  std::string sw = ".";
  for (int k = 3; k >= 0; k--) sw += "xyzw"[(s >> (2 * k)) & 3];
  return std::string(get(in, neg) ? "-" : "") + base + sw;
}

std::string mask(uint32_t m) {
  std::string s;
  if (m & 8) s += 'x';
  if (m & 4) s += 'y';
  if (m & 2) s += 'z';
  if (m & 1) s += 'w';
  return s;
}

uint64_t fnv(uint64_t h, uint32_t v) {
  for (int i = 0; i < 4; i++) {
    h ^= (v >> (8 * i)) & 0xFF;
    h *= 0x100000001B3ull;
  }
  return h;
}

}  // namespace

std::string to_glsl(const uint32_t *program, uint32_t start, uint64_t *hash) {
  std::string body;
  uint64_t h = 0xCBF29CE484222325ull;
  bool final = false;
  for (uint32_t slot = start; slot < VSH_SLOTS && !final; slot++) {
    const uint32_t *in = program + slot * 4;
    for (int k = 0; k < 4; k++) h = fnv(h, in[k]);
    final = get(in, FINAL);
    const uint32_t mac = get(in, MAC), ilu = get(in, ILU);
    if (mac == M_NOP && ilu == I_NOP) continue;
    const std::string a = operand(in, A_NEG, A_SWZ, A_R, A_MUX, false);
    const std::string b = operand(in, B_NEG, B_SWZ, B_R, B_MUX, false);
    const std::string c = operand(in, C_NEG, C_SWZ, C_R_HIGH, C_MUX, true);
    body += "  {\n";
    // Both units read their operands before either writes.
    std::string mac_expr;
    switch (mac) {
      case M_MOV: mac_expr = a; break;
      case M_MUL: mac_expr = a + " * " + b; break;
      case M_ADD: mac_expr = a + " + " + c; break;
      case M_MAD: mac_expr = a + " * " + b + " + " + c; break;
      case M_DP3: mac_expr = "vec4(dot((" + a + ").xyz, (" + b + ").xyz))"; break;
      case M_DPH: mac_expr = "vec4(dot((" + a + ").xyz, (" + b + ").xyz) + (" + b + ").w)"; break;
      case M_DP4: mac_expr = "vec4(dot(" + a + ", " + b + "))"; break;
      case M_DST: mac_expr = "vec4(1.0, (" + a + ").y * (" + b + ").y, (" + a + ").z, (" + b + ").w)"; break;
      case M_MIN: mac_expr = "min(" + a + ", " + b + ")"; break;
      case M_MAX: mac_expr = "max(" + a + ", " + b + ")"; break;
      case M_SLT: mac_expr = "vec4(lessThan(" + a + ", " + b + "))"; break;
      case M_SGE: mac_expr = "vec4(greaterThanEqual(" + a + ", " + b + "))"; break;
      case M_ARL: mac_expr = a; break;
      default: break;
    }
    if (!mac_expr.empty()) body += "    vec4 mac = " + mac_expr + ";\n";
    if (ilu != I_NOP) {
      const std::string x = "(" + c + ").x";
      std::string e;
      switch (ilu) {
        case I_MOV: e = c; break;
        case I_RCP: e = "vec4(1.0 / " + x + ")"; break;
        case I_RCC: e = "vec4(rcc(" + x + "))"; break;
        case I_RSQ: e = "vec4(inversesqrt(abs(" + x + ")))"; break;
        case I_EXP: e = "vexp(" + x + ")"; break;
        case I_LOG: e = "vlog(" + x + ")"; break;
        case I_LIT: e = "vlit(" + c + ")"; break;
        default: e = "vec4(0.0)"; break;
      }
      body += "    vec4 ilu = " + e + ";\n";
    }
    if (mac == M_ARL) {
      body += "    a0 = int(floor(mac.x + 0.0001));\n";
    } else {
      // Temporaries: the MAC writes R[OUT_R]; the ILU writes it too, unless
      // the MAC is also active, in which case the ILU's result goes to R1.
      const uint32_t r = get(in, OUT_R);
      const uint32_t mm = get(in, OUT_MAC_MASK), im = get(in, OUT_ILU_MASK);
      if (!mac_expr.empty() && mm) {
        const std::string m = mask(mm);
        body += "    R[" + std::to_string(r) + "]." + m + " = mac." + m + ";\n";
      }
      if (ilu != I_NOP && im) {
        const std::string m = mask(im);
        const uint32_t ir = mac_expr.empty() ? r : 1;
        body += "    R[" + std::to_string(ir) + "]." + m + " = ilu." + m + ";\n";
      }
    }
    // The output register (or, ORB = 0, a constant: not supported).
    const uint32_t om = get(in, OUT_O_MASK);
    if (om && get(in, OUT_ORB)) {
      const bool from_ilu = get(in, OUT_MUX) == 1;
      if ((from_ilu && ilu != I_NOP) || (!from_ilu && !mac_expr.empty() && mac != M_ARL)) {
        const uint32_t o = get(in, OUT_ADDRESS) & 0xF;
        const std::string m = mask(om);
        const std::string dst = o == 0 ? "R[12]" : "O[" + std::to_string(o) + "]";
        body += "    " + dst + "." + m + " = " + (from_ilu ? "ilu." : "mac.") + m + ";\n";
      }
    }
    body += "  }\n";
  }
  if (!final) return {};
  *hash = h;
  std::string s =
      "#version 450\n"
      "layout(location = 0) in vec4 v0;\nlayout(location = 1) in vec4 v1;\nlayout(location = 2) in vec4 v2;\n"
      "layout(location = 3) in vec4 v3;\nlayout(location = 4) in vec4 v4;\nlayout(location = 5) in vec4 v5;\n"
      "layout(location = 6) in vec4 v6;\nlayout(location = 7) in vec4 v7;\nlayout(location = 8) in vec4 v8;\n"
      "layout(location = 9) in vec4 v9;\nlayout(location = 10) in vec4 v10;\nlayout(location = 11) in vec4 v11;\n"
      "layout(location = 12) in vec4 v12;\nlayout(location = 13) in vec4 v13;\nlayout(location = 14) in vec4 v14;\n"
      "layout(location = 15) in vec4 v15;\n"
      "layout(set = 0, binding = 0, std140) uniform VS { vec4 c[192]; vec4 surf; };\n"
      "layout(location = 0) out vec4 oD0;\nlayout(location = 1) out vec4 oD1;\n"
      "layout(location = 2) out vec4 oT0;\nlayout(location = 3) out vec4 oT1;\n"
      "layout(location = 4) out vec4 oT2;\nlayout(location = 5) out vec4 oT3;\n"
      "layout(location = 6) out vec4 oFog;\n"
      // The game draws a surface in several passes (base, lightmap, detail)
      // with an equal-or-less depth test; positions must come out the same
      // bit for bit from every program, or later passes flicker in and out.
      "invariant gl_Position;\n"
      "float rcc(float x) {\n"
      "  float r = 1.0 / x;\n"
      "  return r > 0.0 ? clamp(r, 5.42101e-20, 1.84467e19) : clamp(r, -1.84467e19, -5.42101e-20);\n"
      "}\n"
      "vec4 vexp(float x) { float f = floor(x); return vec4(exp2(f), x - f, exp2(x), 1.0); }\n"
      "vec4 vlog(float x) {\n"
      "  float a = abs(x);\n"
      "  if (a == 0.0) return vec4(-1.0e30, 1.0, -1.0e30, 1.0);\n"
      "  float e = floor(log2(a));\n"
      "  return vec4(e, a / exp2(e), log2(a), 1.0);\n"
      "}\n"
      "vec4 vlit(vec4 s) {\n"
      "  float d = max(s.x, 0.0), sp = max(s.y, 0.0), p = clamp(s.w, -127.9961, 127.9961);\n"
      "  return vec4(1.0, d, s.x > 0.0 ? pow(sp, p) : 0.0, 1.0);\n"
      "}\n"
      "void main() {\n"
      "  vec4 v[16] = vec4[16](v0, v1, v2, v3, v4, v5, v6, v7, v8, v9, v10, v11, v12, v13, v14, v15);\n"
      "  precise vec4 R[16];\n"
      "  for (int i = 0; i < 16; i++) R[i] = vec4(0.0);\n"
      "  vec4 O[16];\n"
      "  for (int i = 0; i < 16; i++) O[i] = vec4(0.0, 0.0, 0.0, 1.0);\n"
      "  int a0 = 0;\n";
  s += body;
  s +=
      // Screen space (pixels, depth-buffer z, with w) back to clip space.
      "  vec4 p = R[12];\n"
      "  float w = p.w;\n"
      "  if (w == 0.0 || isinf(w) || isnan(w)) w = 1.0;\n"
      "  vec3 ndc = vec3(p.x / surf.x * 2.0 - 1.0, p.y / surf.y * 2.0 - 1.0, p.z / surf.z);\n"
      "  gl_Position = vec4(ndc * w, w);\n"
      + std::string(std::getenv("UC2_GPU_FULLSCREEN") ? "  gl_Position = vec4(vec2((gl_VertexIndex % 3) == 1 ? 3.0 : -1.0, (gl_VertexIndex % 3) == 2 ? 3.0 : -1.0), 0.5, 1.0);\n" : "") +
      "  gl_PointSize = 1.0;\n"
      "  oD0 = clamp(O[3], 0.0, 1.0);\n"
      "  oD1 = clamp(O[4], 0.0, 1.0);\n"
      "  oFog = O[5];\n"
      "  oT0 = O[9];\n  oT1 = O[10];\n  oT2 = O[11];\n  oT3 = O[12];\n"
      "}\n";
  return s;
}

std::string disassemble(const uint32_t *program, uint32_t start) {
  std::string out;
  char buf[160];
  for (uint32_t slot = start; slot < VSH_SLOTS; slot++) {
    const uint32_t *in = program + slot * 4;
    const uint32_t mac = get(in, MAC), ilu = get(in, ILU);
    std::snprintf(buf, sizeof buf, "%3u: %08x %08x %08x %08x  %s/%s r%u mac.%s ilu.%s o%s[%u].%s%s\n", slot, in[0],
                  in[1], in[2], in[3], MAC_NAME[mac], ILU_NAME[ilu], get(in, OUT_R),
                  mask(get(in, OUT_MAC_MASK)).c_str(), mask(get(in, OUT_ILU_MASK)).c_str(),
                  get(in, OUT_ORB) ? "" : "c", get(in, OUT_ADDRESS), mask(get(in, OUT_O_MASK)).c_str(),
                  get(in, OUT_MUX) ? " (ilu)" : "");
    out += buf;
    out += "      a=" + operand(in, A_NEG, A_SWZ, A_R, A_MUX, false) +
           " b=" + operand(in, B_NEG, B_SWZ, B_R, B_MUX, false) +
           " c=" + operand(in, C_NEG, C_SWZ, C_R_HIGH, C_MUX, true) + "\n";
    if (get(in, FINAL)) break;
  }
  return out;
}

}  // namespace uc2rt::gpu::vsh
