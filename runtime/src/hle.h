// Registration of system library functions (HLE).
#pragma once

#include <cstring>

#include "runtime.h"

namespace rt {

using HleFunction = void (*)(ppu::Context&);

// Registers the implementation of a function by name (the name must be in tools/nid_names.txt).
void hle_register(const char* name, HleFunction fn);

// Gives a host function a guest code address (below the first page of the executable), so that the guest can
// call it through a function descriptor, e.g. a callback the system hands to the game.
uint32_t host_function(HleFunction fn);
// Writes a function descriptor {code, TOC} for a host function at `opd` and returns `opd`.
uint32_t host_function_descriptor(uint32_t opd, HleFunction fn);

void register_sys_prx_for_user();
void register_cell_fs();
void register_misc();
void register_cell_gcm();
void register_cell_audio();
void register_cell_pad();
void register_cell_game();
void register_cell_save_data();
void register_spu();

}  // namespace rt
