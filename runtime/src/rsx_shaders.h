// RSX vertex and fragment programs -> GLSL 4.50 for Vulkan (compiled to SPIR-V by vk_renderer.cpp).
//
// The decoding follows RPCS3's decompilers (rpcs3/Emu/RSX/Program, GPL-2.0), which document the microcode
// formats. The interface between the generated shaders and the renderer:
//
//   vertex inputs      location i = attribute register i (in_pos, in_weight, in_normal, ..., in_tc7)
//   varyings           0 diff_color, 1 spec_color, 2 fog_c, 3..12 tc0..tc9
//   set 0 binding 0    uniform VertexConstants { vec4 vc[468]; }
//   set 0 binding 1    uniform DrawState (see kDrawStateGlsl)
//   set 0 binding 2    uniform FragmentConstants { vec4 fc[...]; }: the constants embedded in the fragment
//                      program, in program order; the renderer copies them from guest memory at each draw
//                      because games patch them in place
//   set 0 binding 3+i  sampler for texture unit i
//   fragment outputs   location 0..3 = colour targets A..D
#pragma once

#include <cstdint>
#include <string>
#include <vector>

namespace rsx {

// The draw state block as the shaders see it (std140): keep in step with DrawStateBlock in vk_renderer.cpp.
extern const char* const kDrawStateGlsl;

struct VertexShader {
    std::string glsl;
    uint32_t inputs = 0;        // attribute registers read
    uint32_t instructions = 0;  // instructions decoded
    std::vector<std::string> problems;
};

// `vp` is the transform program memory (512 instructions of 4 words); the program starts at instruction `start`.
VertexShader decompile_vertex_program(const uint32_t* vp, uint32_t start);

struct FragmentShader {
    std::string glsl;
    uint32_t textures = 0;   // texture units sampled
    uint32_t size = 0;       // bytes of microcode, embedded constants included
    std::vector<uint32_t> constants;  // byte offsets of the embedded constants, in fc[] order
    std::vector<std::string> problems;
};

// `ucode` is the program as stored in memory (big-endian words with their halves swapped). `control` is
// SET_SHADER_CONTROL; `texture_dims` gives 2 bits per texture unit (0 = 2D, 1 = cube, 2 = 3D, 3 = 1D). Units in
// `shadow` sample a depth buffer with a depth compare (sampler2DShadow); units in `depth_rgba` read a D24S8 depth
// buffer as 8-bit RGBA (the depth bytes).
FragmentShader decompile_fragment_program(const uint8_t* ucode, uint32_t control, uint32_t texture_dims = 0,
                                          uint32_t shadow = 0, uint32_t depth_rgba = 0);

// Size in bytes of a fragment program (embedded constants included), and a hash of its instructions that leaves
// the constants out, so that patching a constant keeps the same shader.
uint32_t fragment_program_size(const uint8_t* ucode);
uint64_t fragment_program_hash(const uint8_t* ucode);

}  // namespace rsx
