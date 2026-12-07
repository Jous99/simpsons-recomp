// rsx_shader_tool: decompiles RSX programs saved by `simpsons --rsx-survey <folder>` and compiles the GLSL to
// SPIR-V, to check the decompilers without running the game.
//
//   rsx_shader_tool [--print] vp_<hash>.bin fp_<hash>.bin ...
//
// Files named vp_* are vertex programs (4 host-order words per instruction), fp_* fragment programs (as stored
// in guest memory). Exit code 1 if any program fails to compile.
#include <shaderc/shaderc.h>

#include <cstdio>
#include <cstring>
#include <fstream>
#include <iterator>
#include <string>
#include <vector>

#include "rsx_shaders.h"

namespace {

bool compile(const std::string& glsl, bool vertex, const std::string& name) {
    shaderc_compiler_t compiler = shaderc_compiler_initialize();
    shaderc_compile_options_t options = shaderc_compile_options_initialize();
    shaderc_compile_options_set_target_env(options, shaderc_target_env_vulkan, shaderc_env_version_vulkan_1_1);
    shaderc_compilation_result_t result =
        shaderc_compile_into_spv(compiler, glsl.c_str(), glsl.size(),
                                 vertex ? shaderc_vertex_shader : shaderc_fragment_shader, name.c_str(), "main", options);
    bool ok = shaderc_result_get_compilation_status(result) == shaderc_compilation_status_success;
    if (!ok) std::printf("%s: compile failed:\n%s\n", name.c_str(), shaderc_result_get_error_message(result));
    else std::printf("%s: %zu bytes of SPIR-V\n", name.c_str(), shaderc_result_get_length(result));
    shaderc_result_release(result);
    shaderc_compile_options_release(options);
    shaderc_compiler_release(compiler);
    return ok;
}

}  // namespace

int main(int argc, char** argv) {
    bool print = false, all_ok = true;
    for (int i = 1; i < argc; i++) {
        std::string path = argv[i];
        if (path == "--print") { print = true; continue; }
        std::ifstream f(path, std::ios::binary);
        std::vector<uint8_t> data((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());
        if (data.empty()) { std::printf("%s: cannot read\n", path.c_str()); all_ok = false; continue; }
        std::string base = path.substr(path.find_last_of("/\\") + 1);
        std::string glsl;
        std::vector<std::string> problems;
        bool vertex = base.rfind("vp_", 0) == 0;
        if (vertex) {
            std::vector<uint32_t> vp(512 * 4);
            std::memcpy(vp.data(), data.data(), std::min(data.size(), vp.size() * 4));
            rsx::VertexShader s = rsx::decompile_vertex_program(vp.data(), 0);
            glsl = s.glsl;
            problems = s.problems;
            std::printf("%s: %u instructions, inputs 0x%x\n", base.c_str(), s.instructions, s.inputs);
        } else {
            data.resize(data.size() + 0x10000);  // room for the decoder to stop on its own
            rsx::FragmentShader s = rsx::decompile_fragment_program(data.data(), 0x40);
            glsl = s.glsl;
            problems = s.problems;
            std::printf("%s: %u bytes, textures 0x%x, %zu constants\n", base.c_str(), s.size, s.textures, s.constants.size());
        }
        for (const auto& p : problems) std::printf("  problem: %s\n", p.c_str());
        if (print) std::printf("%s\n", glsl.c_str());
        all_ok &= compile(glsl, vertex, base);
    }
    return all_ok ? 0 : 1;
}
