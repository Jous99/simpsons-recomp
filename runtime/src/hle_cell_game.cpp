// cellGame (in cellSysutil): the game data check. The system describes the game's data folder on the hard disk
// (/dev_hdd0/game/<dir>) to a callback of the game, which answers whether to create it.
#include <filesystem>
#include <mutex>

#include "hle.h"

namespace rt {

namespace {

constexpr uint32_t CELL_GAMEDATA_ERROR_CBRESULT = 0x8002B601;
constexpr uint32_t CELL_GAMEDATA_ERROR_PARAM = 0x8002B604;
constexpr uint32_t CELL_GAMEDATA_ERROR_FAILURE = 0x8002B607;
constexpr int32_t CELL_GAMEDATA_CBRESULT_OK_CANCEL = 1, CELL_GAMEDATA_CBRESULT_OK = 0;

// CellGameDataStatGet: s32 hddFreeSizeKB, u32 isNewData, char contentInfoPath[1055], char gameDataPath[1055],
// char reserved0[2], s64 st_atime, st_mtime, st_ctime, CellGameDataSystemFileParam getParam (2972 bytes),
// s32 sizeKB, s32 sysSizeKB, char reserved1[68].
constexpr uint32_t kPathMax = 1055;
constexpr uint32_t kGetContentInfoPath = 8, kGetGameDataPath = 8 + kPathMax, kGetParam = 2144;
constexpr uint32_t kGetSizeKB = kGetParam + 2972, kGetSize = kGetSizeKB + 8 + 68;
// CellGameDataSystemFileParam: title[128], titleLang[20][128], titleId[10], ..., parentalLevel at 2708,
// attribute at 2712.
constexpr uint32_t kParamTitleId = 128 + 20 * 128, kParamAttribute = 2712;

std::mutex g_game_lock;
uint32_t g_buffers = 0;  // CellGameDataCBResult (16 bytes), CellGameDataStatSet (8), CellGameDataStatGet

void write_string(uint32_t addr, const std::string& s, uint32_t max) {
    std::memset(ppu::host(addr), 0, max);
    std::memcpy(ppu::host(addr), s.data(), std::min<size_t>(s.size(), max - 1));
}

// (u32 version, const char* dirName, u32 errDialog, callback funcStat(result*, get*, set*), u32 container)
void cellGameDataCheckCreate2(ppu::Context& ctx) {
    uint32_t version = arg32(ctx, 0), func = arg32(ctx, 3);
    std::string dir_name = guest_string(arg32(ctx, 1), 31);
    if (version != 0 || !func || dir_name.empty()) { ctx.r[3] = CELL_GAMEDATA_ERROR_PARAM; return; }

    std::lock_guard lock(g_game_lock);
    if (!g_buffers) g_buffers = alloc_system(32 + kGetSize, 0x10);
    uint32_t result = g_buffers, set = g_buffers + 16, get = g_buffers + 32;
    std::memset(ppu::host(g_buffers), 0, 32 + kGetSize);

    const std::string dir = "/dev_hdd0/game/" + dir_name;
    std::error_code ec;
    bool new_data = !std::filesystem::is_directory(host_path(dir + "/USRDIR"), ec);
    ppu::write32(get, 40 * 1024 * 1024 - 256);  // free space: 40 GB
    ppu::write32(get + 4, new_data ? 1 : 0);
    write_string(get + kGetContentInfoPath, dir, kPathMax);
    write_string(get + kGetGameDataPath, dir + "/USRDIR", kPathMax);
    ppu::write32(get + kGetParam + kParamAttribute, 0);  // CELL_GAMEDATA_ATTR_NORMAL
    ppu::write32(get + kGetSizeKB, static_cast<uint32_t>(-1));  // CELL_GAMEDATA_SIZEKB_NOTCALC

    call_guest(ctx, func, {result, get, set});

    int32_t answer = static_cast<int32_t>(ppu::read32(result));
    log("cellGameDataCheckCreate2(%s): %s data, the game answered %d", dir_name.c_str(), new_data ? "new" : "existing",
        answer);
    if (answer == CELL_GAMEDATA_CBRESULT_OK_CANCEL) { ctx.r[3] = CELL_OK; return; }
    if (answer != CELL_GAMEDATA_CBRESULT_OK) { ctx.r[3] = CELL_GAMEDATA_ERROR_CBRESULT; return; }
    uint32_t set_param = ppu::read32(set);
    if (new_data) {
        if (!set_param) { ctx.r[3] = CELL_GAMEDATA_ERROR_PARAM; return; }
        std::filesystem::create_directories(host_path(dir + "/USRDIR"), ec);
        if (ec) { ctx.r[3] = CELL_GAMEDATA_ERROR_FAILURE; return; }
        log("  created %s (title id %s)", dir.c_str(), guest_string(set_param + kParamTitleId, 9).c_str());
    }
    ctx.r[3] = CELL_OK;
}

}  // namespace

void register_cell_game() {
    hle_register("cellGameDataCheckCreate2", cellGameDataCheckCreate2);
}

}  // namespace rt
