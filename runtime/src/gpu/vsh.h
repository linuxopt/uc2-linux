// NV2A vertex programs (transform programs) to GLSL.
//
// An instruction is 4 dwords; each pairs a vector (MAC) and a scalar (ILU)
// operation over three operands that read a temporary (r0-r11, r12 = oPos),
// an input (v0-v15) or a constant (c0-c191, optionally a0-relative).
//
// The generated vertex shader reads the 16 attributes at locations 0-15 as
// vec4, the 192 constants plus `surf` (surface width, height, z scale) from
// the uniform block at set 0 binding 0, and writes D0, D1, T0-T3 and fog at
// locations 0-6. Xbox Direct3D appends a screen-space transform to every
// program, so oPos arrives in pixels with z in depth-buffer units; the
// epilogue turns it back into clip space.
#pragma once
#include <cstdint>
#include <string>

namespace uc2rt::gpu::vsh {

// The program from slot `start` to its final instruction. `hash` identifies
// it (equal programs, equal hashes). Empty when the program runs off the end.
std::string to_glsl(const uint32_t *program, uint32_t start, uint64_t *hash);

// Disassembly for diagnostics.
std::string disassemble(const uint32_t *program, uint32_t start);

}  // namespace uc2rt::gpu::vsh
