// cellSaveData (in cellSysutil): save games.
//
// The game drives every operation through callbacks: a list or fixed callback picks the save folder, the stat
// callback sees the folder's description and files and sets the new description, and the file callback is
// called again and again to read, write or delete one file at a time. Saves live under
// data/dev_hdd0/home/00000001/savedata/<folder>/ with a PARAM.SFO in the PS3 format (the same layout as RPCS3).
//
// There is no user interface yet: where the PS3 shows a list, the focused save is chosen (or a new one when the
// game offers one), and confirmations are answered yes. Semantics follow RPCS3's cellSaveData.cpp.
#include <algorithm>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <map>
#include <mutex>
#include <vector>

#include "hle.h"
#include "psf.h"

namespace rt {

namespace {

namespace fs = std::filesystem;

constexpr uint32_t CELL_SAVEDATA_ERROR_CBRESULT = 0x8002B401;
constexpr uint32_t CELL_SAVEDATA_ERROR_ACCESS_ERROR = 0x8002B402;
constexpr uint32_t CELL_SAVEDATA_ERROR_PARAM = 0x8002B404;
constexpr uint32_t CELL_SAVEDATA_ERROR_FAILURE = 0x8002B407;
constexpr uint32_t CELL_SAVEDATA_ERROR_BUSY = 0x8002B408;
constexpr uint32_t CELL_CANCEL = 1;

constexpr int32_t kOkLastNoConfirm = 2, kOkLast = 1, kOkNext = 0;

constexpr uint32_t kDirNameSize = 32, kFileNameSize = 13;

enum class Op { ListSave, ListLoad, FixedSave, FixedLoad, AutoSave, AutoLoad };

bool is_save(Op op) { return op == Op::ListSave || op == Op::FixedSave || op == Op::AutoSave; }

// --- Guest structures (offsets) ------------------------------------------------------------------

// CellSaveDataSetList: u32 sortType, u32 sortOrder, char* dirNamePrefix.
// CellSaveDataSetBuf: u32 dirListMax, u32 fileListMax, u32 reserved[6], u32 bufSize, void* buf.
constexpr uint32_t kSetBufDirListMax = 0, kSetBufFileListMax = 4, kSetBufSize = 32, kSetBufBuf = 36;
// CellSaveDataCBResult: s32 result, u32 progressBarInc, s32 errNeedSizeKB, char* invalidMsg, void* userdata.
constexpr uint32_t kResultSize = 20, kResultUserdata = 16;
// CellSaveDataListGet: u32 dirNum, u32 dirListNum, CellSaveDataDirList* dirList, char reserved[64].
constexpr uint32_t kListGetSize = 76;
// CellSaveDataListSet: u32 focusPosition, char* focusDirName, u32 fixedListNum, CellSaveDataDirList* fixedList,
// CellSaveDataListNewData* newData {u32 iconPosition, char* dirName, icon*}.
constexpr uint32_t kListSetSize = 24;
// CellSaveDataDirList: char dirName[32], char listParam[8], char reserved[8].
constexpr uint32_t kDirListEntry = 48;
// CellSaveDataFixedSet: char* dirName, CellSaveDataNewDataIcon* newIcon, u32 option.
constexpr uint32_t kFixedSetSize = 12;
// CellSaveDataStatGet: s32 hddFreeSizeKB, u32 isNewData, CellSaveDataDirStat dir {s64 atime, mtime, ctime,
// char dirName[32]}, CellSaveDataSystemFileParam getParam, u32 bind, s32 sizeKB, s32 sysSizeKB, u32 fileNum,
// u32 fileListNum, CellSaveDataFileStat* fileList, char reserved[64].
constexpr uint32_t kStatGetDir = 8, kStatGetParam = 64, kStatGetBind = 1616, kStatGetSize = 1704;
// CellSaveDataSystemFileParam: char title[128], subTitle[128], detail[1024], u32 attribute, u32 parental_level,
// char listParam[8], char reserved[256].
constexpr uint32_t kParamTitle = 0, kParamSubTitle = 128, kParamDetail = 256, kParamAttribute = 1280,
                   kParamParental = 1284, kParamListParam = 1288, kParamReserved = 1296;
// CellSaveDataFileStat: u32 fileType, char reserved[4], u64 size, s64 atime, mtime, ctime, char fileName[13], ...
constexpr uint32_t kFileStatEntry = 56;
// CellSaveDataStatSet: CellSaveDataSystemFileParam* setParam, u32 reCreateMode, indicator*.
constexpr uint32_t kStatSetSize = 12;
// CellSaveDataFileGet: u32 excSize, char reserved[64].
constexpr uint32_t kFileGetSize = 68;
// CellSaveDataFileSet: u32 fileOperation, void* reserved, u32 fileType, u8 secureFileId[16], char* fileName,
// u32 fileOffset, u32 fileSize, u32 fileBufSize, void* fileBuf.
constexpr uint32_t kFileSetSize = 48;

constexpr uint32_t kFileTypeSecure = 0, kFileTypeNormal = 1, kFileTypeIcon0 = 2, kFileTypeIcon1 = 3,
                   kFileTypePic1 = 4, kFileTypeSnd0 = 5;
constexpr uint32_t kFileOpRead = 0, kFileOpWrite = 1, kFileOpDelete = 2, kFileOpWriteNoTrunc = 3;

struct Context {
    // Each structure gets a slot at least as large as the guest structure.
    uint32_t base = 0;
    uint32_t result() const { return base; }
    uint32_t list_get() const { return base + 0x20; }
    uint32_t list_set() const { return base + 0x80; }
    uint32_t fixed_set() const { return base + 0xA0; }
    uint32_t stat_get() const { return base + 0x100; }
    uint32_t stat_set() const { return base + 0x100 + kStatGetSize; }
    uint32_t file_get() const { return stat_set() + 0x10; }
    uint32_t file_set() const { return file_get() + 0x50; }
    uint32_t end() const { return file_set() + kFileSetSize; }
};
static_assert(kResultSize <= 0x20 && kListGetSize <= 0x60 && kListSetSize <= 0x20 && kFixedSetSize <= 0x60);
static_assert(kStatSetSize <= 0x10 && kFileGetSize <= 0x50);

std::mutex g_save_lock;
Context g_ctx;

fs::path base_dir() { return host_path("/dev_hdd0/home/00000001/savedata"); }

int64_t unix_time(fs::file_time_type t) {
    // shortcut: no clock_cast in Android's libc++; going through now() of both clocks is good to a few microseconds.
    auto sys = std::chrono::system_clock::now() + std::chrono::duration_cast<std::chrono::system_clock::duration>(
                                                       t - fs::file_time_type::clock::now());
    return std::chrono::duration_cast<std::chrono::seconds>(sys.time_since_epoch()).count();
}

void write_fixed_string(uint32_t addr, const std::string& s, uint32_t size) {
    std::memset(ppu::host(addr), 0, size);
    std::memcpy(ppu::host(addr), s.data(), std::min<size_t>(s.size(), size - 1));
}

std::string read_fixed_string(uint32_t addr, uint32_t size) {
    const char* p = reinterpret_cast<const char*>(ppu::host(addr));
    return std::string(p, strnlen(p, size));
}

// The system files of a save, which are not listed to the game.
bool system_file(const std::string& name) { return name == "PARAM.SFO" || name == "PARAM.PFD"; }

// A name of the form NAME.EXT with at most 8 + 3 characters, as the PS3 requires.
bool valid_file_name(const std::string& name) {
    if (name.empty() || name.size() >= kFileNameSize || name == "." || name == "..") return false;
    size_t dot = name.find_last_of('.');
    if (dot == std::string::npos) dot = name.size();
    return dot <= 8 && name.size() - dot <= 4;
}

struct Entry {
    std::string dir_name, list_param, subtitle;
    int64_t mtime = 0;
};

// The saves whose folder name starts with one of the "|"-separated prefixes.
std::vector<Entry> list_saves(const std::string& prefixes) {
    std::vector<std::string> list;
    for (size_t start = 0;;) {
        size_t bar = prefixes.find('|', start);
        list.push_back(prefixes.substr(start, bar - start));
        if (bar == std::string::npos) break;
        start = bar + 1;
    }
    std::vector<Entry> out;
    std::error_code ec;
    for (const auto& e : fs::directory_iterator(base_dir(), ec)) {
        if (!e.is_directory()) continue;
        std::string name = e.path().filename().string();
        if (name.size() >= kDirNameSize || name.starts_with(".")) continue;
        if (std::none_of(list.begin(), list.end(), [&](const std::string& p) { return name.starts_with(p); })) continue;
        psf::Registry sfo = psf::load(e.path() / "PARAM.SFO");
        if (sfo.empty()) continue;
        out.push_back({psf::get_string(sfo, "SAVEDATA_DIRECTORY"), psf::get_string(sfo, "SAVEDATA_LIST_PARAM"),
                       psf::get_string(sfo, "SUB_TITLE"), unix_time(e.last_write_time(ec))});
    }
    return out;
}

// Calls a callback with (result, get, set) after clearing the result (except its userdata field).
int32_t call(ppu::Context& ctx, uint32_t func, uint32_t get, uint32_t set) {
    std::memset(ppu::host(g_ctx.result()), 0, kResultUserdata);
    call_guest(ctx, func, {g_ctx.result(), get, set});
    return static_cast<int32_t>(ppu::read32(g_ctx.result()));
}

uint32_t callback_error(const char* stage, int32_t result) {
    log("cellSaveData: %s callback answered %d", stage, result);
    return CELL_SAVEDATA_ERROR_CBRESULT;
}

struct Request {
    Op op;
    std::string dir_name;  // auto save / load
    uint32_t set_list = 0, set_buf = 0, func_list = 0, func_fixed = 0, func_stat = 0, func_file = 0, userdata = 0;
};

uint32_t savedata_op(ppu::Context& ctx, const Request& rq) {
    log("cellSaveData: %s, folder '%s', setList 0x%x, setBuf 0x%x, callbacks list 0x%x fixed 0x%x stat 0x%x file 0x%x",
        is_save(rq.op) ? "save" : "load", rq.dir_name.c_str(), rq.set_list, rq.set_buf, rq.func_list, rq.func_fixed,
        rq.func_stat, rq.func_file);
    std::unique_lock lock(g_save_lock, std::try_to_lock);
    if (!lock) { log("cellSaveData: busy"); return CELL_SAVEDATA_ERROR_BUSY; }
    if (!rq.func_stat || !rq.set_buf) { log("cellSaveData: missing setBuf or stat callback"); return CELL_SAVEDATA_ERROR_PARAM; }
    if (!g_ctx.base) g_ctx.base = alloc_system(0x1000, 0x10);
    std::memset(ppu::host(g_ctx.base), 0, g_ctx.end() - g_ctx.base);
    ppu::write32(g_ctx.result() + kResultUserdata, rq.userdata);

    const uint32_t buf = ppu::read32(rq.set_buf + kSetBufBuf), buf_size = ppu::read32(rq.set_buf + kSetBufSize);
    const uint32_t dir_list_max = ppu::read32(rq.set_buf + kSetBufDirListMax);
    const uint32_t file_list_max = ppu::read32(rq.set_buf + kSetBufFileListMax);
    std::string dir_name = rq.dir_name;

    // --- Choosing the folder: list or fixed callback ---
    if (rq.set_list) {
        uint32_t sort_type = ppu::read32(rq.set_list), sort_order = ppu::read32(rq.set_list + 4);
        uint32_t prefix_addr = ppu::read32(rq.set_list + 8);
        std::string prefix = prefix_addr ? guest_string(prefix_addr, 256) : std::string();
        std::vector<Entry> saves = list_saves(prefix);
        std::sort(saves.begin(), saves.end(), [&](const Entry& a, const Entry& b) {
            bool by_time = sort_type == 0;
            bool less = by_time ? a.mtime < b.mtime : a.subtitle < b.subtitle;
            bool greater = by_time ? a.mtime > b.mtime : a.subtitle > b.subtitle;
            return sort_order == 0 ? greater : less;  // 0 = descending
        });

        uint32_t list_get = g_ctx.list_get();
        ppu::write32(list_get, static_cast<uint32_t>(saves.size()));
        uint32_t listed = std::min<uint32_t>(static_cast<uint32_t>(saves.size()), dir_list_max);
        ppu::write32(list_get + 4, listed);
        ppu::write32(list_get + 8, buf);
        if (!saves.empty() && buf) std::memset(ppu::host(buf), 0, buf_size);
        for (uint32_t i = 0; i < listed && (i + 1) * kDirListEntry <= buf_size; i++) {
            write_fixed_string(buf + i * kDirListEntry, saves[i].dir_name, kDirNameSize);
            write_fixed_string(buf + i * kDirListEntry + kDirNameSize, saves[i].list_param, 8);
        }

        if (rq.func_list) {
            uint32_t list_set = g_ctx.list_set();
            ppu::write32(list_set, 1);  // CELL_SAVEDATA_FOCUSPOS_LISTHEAD
            int32_t r = call(ctx, rq.func_list, list_get, list_set);
            if (r == kOkLast || r == kOkLastNoConfirm) return CELL_OK;
            if (r != kOkNext) return callback_error("list", r);

            // Keep only the saves the game lists, then pick the one the PS3 would have focused.
            uint32_t fixed_num = ppu::read32(list_set + 8), fixed = ppu::read32(list_set + 12);
            std::vector<std::string> shown;
            for (uint32_t i = 0; i < fixed_num && fixed; i++)
                shown.push_back(read_fixed_string(fixed + i * kDirListEntry, kDirNameSize));
            std::erase_if(saves, [&](const Entry& e) { return std::find(shown.begin(), shown.end(), e.dir_name) == shown.end(); });
            uint32_t new_data = ppu::read32(list_set + 16);
            std::string new_name = new_data && ppu::read32(new_data + 4) ? guest_string(ppu::read32(new_data + 4), kDirNameSize) : "";

            uint32_t focus = ppu::read32(list_set);
            int chosen = saves.empty() ? -1 : 0;
            if (focus == 0 && ppu::read32(list_set + 4)) {  // FOCUSPOS_DIRNAME
                std::string want = guest_string(ppu::read32(list_set + 4), kDirNameSize);
                for (size_t i = 0; i < saves.size(); i++)
                    if (saves[i].dir_name == want) chosen = static_cast<int>(i);
            } else if (focus == 2) {  // LISTTAIL
                chosen = static_cast<int>(saves.size()) - 1;
            } else if (focus == 3 || focus == 4) {  // LATEST, OLDEST
                for (size_t i = 0; i < saves.size(); i++) {
                    bool better = focus == 3 ? saves[i].mtime > saves[chosen].mtime : saves[i].mtime < saves[chosen].mtime;
                    if (better) chosen = static_cast<int>(i);
                }
            } else if (focus == 5) {  // NEWDATA
                chosen = -1;
            }
            // A save goes to new data when the game offers it and nothing is focused; a load needs a save.
            if (chosen >= 0) dir_name = saves[chosen].dir_name;
            else if (is_save(rq.op) && !new_name.empty()) dir_name = new_name;
            else { log("cellSaveData: nothing to choose in the list"); return CELL_CANCEL; }
        }

        if (rq.func_fixed) {
            uint32_t fixed_set = g_ctx.fixed_set();
            int32_t r = call(ctx, rq.func_fixed, list_get, fixed_set);
            if (r == kOkLast) return CELL_OK;
            if (r != kOkNext) return callback_error("fixed", r);
            uint32_t name = ppu::read32(fixed_set);
            if (!name) return CELL_SAVEDATA_ERROR_PARAM;
            dir_name = guest_string(name, kDirNameSize);
        }
        if (!saves.empty() && buf) std::memset(ppu::host(buf), 0, buf_size);
    }

    if (dir_name.empty() || dir_name.size() >= kDirNameSize) { log("cellSaveData: bad folder name '%s'", dir_name.c_str()); return CELL_SAVEDATA_ERROR_PARAM; }
    const fs::path dir = base_dir() / dir_name;
    psf::Registry sfo = psf::load(dir / "PARAM.SFO");
    const bool is_new = sfo.empty();
    std::error_code ec;

    // --- Stat callback ---
    uint32_t stat_get = g_ctx.stat_get(), stat_set = g_ctx.stat_set();
    ppu::write32(stat_get, 40 * 1024 * 1024 - 256);  // free space: 40 GB
    ppu::write32(stat_get + 4, is_new ? 1 : 0);
    int64_t dir_time = is_new ? 0 : unix_time(fs::last_write_time(dir, ec));
    for (uint32_t off : {0u, 8u, 16u}) ppu::write64(stat_get + kStatGetDir + off, static_cast<uint64_t>(dir_time));
    write_fixed_string(stat_get + kStatGetDir + 24, dir_name, kDirNameSize);
    uint32_t param = stat_get + kStatGetParam;
    if (!is_new) {
        write_fixed_string(param + kParamTitle, psf::get_string(sfo, "TITLE"), 128);
        write_fixed_string(param + kParamSubTitle, psf::get_string(sfo, "SUB_TITLE"), 128);
        write_fixed_string(param + kParamDetail, psf::get_string(sfo, "DETAIL"), 1024);
        ppu::write32(param + kParamAttribute, psf::get_integer(sfo, "ATTRIBUTE"));
        ppu::write32(param + kParamParental, psf::get_integer(sfo, "PARENTAL_LEVEL"));
        std::string lp = psf::get_string(sfo, "SAVEDATA_LIST_PARAM");
        std::memcpy(ppu::host(param + kParamListParam), lp.data(), std::min<size_t>(lp.size(), 8));
        if (buf) std::memset(ppu::host(buf), 0, buf_size);
    }
    ppu::write32(stat_get + kStatGetBind, 0);

    // The files, in name order; their contents are held in memory until the operation ends.
    std::map<std::string, std::vector<uint8_t>> files;
    uint32_t file_num = 0, file_list_num = 0;
    uint64_t size_bytes = 0;
    if (!is_new) {
        std::vector<fs::directory_entry> entries;
        for (const auto& e : fs::directory_iterator(dir, ec))
            if (e.is_regular_file()) entries.push_back(e);
        std::sort(entries.begin(), entries.end(), [](const auto& a, const auto& b) { return a.path().filename() < b.path().filename(); });
        for (const auto& e : entries) {
            std::string name = e.path().filename().string();
            if (system_file(name)) continue;
            std::ifstream in(e.path(), std::ios::binary);
            files[name].assign(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
            uint64_t size = files[name].size();
            file_num++;
            size_bytes += (size + 1023) & ~uint64_t{1023};
            if (file_list_num >= file_list_max || (file_list_num + 1) * kFileStatEntry > buf_size) continue;
            uint32_t fe = buf + file_list_num++ * kFileStatEntry;
            uint32_t type = name == "ICON0.PNG" ? kFileTypeIcon0 : name == "ICON1.PAM" ? kFileTypeIcon1
                          : name == "PIC1.PNG" ? kFileTypePic1 : name == "SND0.AT3" ? kFileTypeSnd0
                          : psf::get_integer(sfo, "*" + name) ? kFileTypeSecure : kFileTypeNormal;
            int64_t t = unix_time(e.last_write_time(ec));
            ppu::write32(fe, type);
            ppu::write64(fe + 8, size);
            for (uint32_t off : {16u, 24u, 32u}) ppu::write64(fe + off, static_cast<uint64_t>(t));
            write_fixed_string(fe + 40, name, kFileNameSize);
        }
    }
    ppu::write32(stat_get + kStatGetBind + 8, 35);  // sysSizeKB: always 35
    ppu::write32(stat_get + kStatGetBind + 4, is_new ? 0 : static_cast<uint32_t>(size_bytes / 1024 + 35));
    ppu::write32(stat_get + kStatGetBind + 12, file_num);
    ppu::write32(stat_get + kStatGetBind + 16, file_list_num);
    ppu::write32(stat_get + kStatGetBind + 20, buf);

    int32_t r = call(ctx, rq.func_stat, stat_get, stat_set);
    if (r == kOkLast) {
        log("cellSaveData: %s %s (%s): the game stopped after looking at it", is_save(rq.op) ? "save" : "load",
            dir_name.c_str(), is_new ? "new" : "existing");
        return CELL_OK;
    }
    if (r != kOkNext) return callback_error("stat", r);

    bool modified = false;
    if (uint32_t set_param = ppu::read32(stat_set)) {
        if (ppu::read32(set_param + kParamAttribute) > 1) return CELL_SAVEDATA_ERROR_PARAM;
        sfo["ACCOUNT_ID"] = psf::Value::array(16, "0000000000000000");
        sfo["ATTRIBUTE"] = psf::Value::number(ppu::read32(set_param + kParamAttribute));
        sfo["CATEGORY"] = psf::Value::string(4, "SD");
        sfo["PARAMS"] = psf::Value::string(1024, "");
        sfo["PARAMS2"] = psf::Value::string(12, "");
        sfo["PARENTAL_LEVEL"] = psf::Value::number(ppu::read32(set_param + kParamParental));
        sfo["DETAIL"] = psf::Value::string(1024, read_fixed_string(set_param + kParamDetail, 1024));
        sfo["SAVEDATA_DIRECTORY"] = psf::Value::string(64, dir_name);
        sfo["SAVEDATA_LIST_PARAM"] = psf::Value::string(8, read_fixed_string(set_param + kParamListParam, 8));
        sfo["SUB_TITLE"] = psf::Value::string(128, read_fixed_string(set_param + kParamSubTitle, 128));
        sfo["TITLE"] = psf::Value::string(128, read_fixed_string(set_param + kParamTitle, 128));
        (void)kParamReserved;
        modified = true;
    } else if (is_new) {
        return CELL_SAVEDATA_ERROR_PARAM;  // a new save needs a description
    }
    uint32_t recreate = ppu::read32(stat_set + 4) & 0xFFFEFFFF;
    if (recreate == 2 || recreate == 3) {  // CELL_SAVEDATA_RECREATE_YES: start from an empty folder
        files.clear();
        std::erase_if(sfo, [](const auto& kv) { return kv.first.starts_with("*"); });
        modified = true;
    } else if (recreate > 3) {
        return CELL_SAVEDATA_ERROR_PARAM;
    }

    // --- File callback, once per file operation ---
    uint32_t file_get = g_ctx.file_get(), file_set = g_ctx.file_set();
    ppu::write32(file_get, 0);
    uint32_t status = CELL_OK;
    while (rq.func_file) {
        std::memset(ppu::host(file_set), 0, kFileSetSize);
        std::memset(ppu::host(file_get + 4), 0, 64);
        r = call(ctx, rq.func_file, file_get, file_set);
        if (r == kOkLast || r == kOkLastNoConfirm) break;
        if (r != kOkNext) {
            status = r < -5 || r > kOkLastNoConfirm ? CELL_SAVEDATA_ERROR_PARAM : callback_error("file", r);
            break;
        }
        uint32_t op = ppu::read32(file_set), type = ppu::read32(file_set + 8);
        uint32_t offset = ppu::read32(file_set + 32), size = ppu::read32(file_set + 36);
        uint32_t buf_len = ppu::read32(file_set + 40), fbuf = ppu::read32(file_set + 44);
        std::string name;
        switch (type) {
        case kFileTypeSecure:
        case kFileTypeNormal:
            name = ppu::read32(file_set + 28) ? read_fixed_string(ppu::read32(file_set + 28), kFileNameSize) : "";
            if (!valid_file_name(name) || system_file(name)) status = CELL_SAVEDATA_ERROR_PARAM;
            break;
        case kFileTypeIcon0: name = "ICON0.PNG"; break;
        case kFileTypeIcon1: name = "ICON1.PAM"; break;
        case kFileTypePic1: name = "PIC1.PNG"; break;
        case kFileTypeSnd0: name = "SND0.AT3"; break;
        default: status = CELL_SAVEDATA_ERROR_PARAM; break;
        }
        if (status != CELL_OK) break;
        if (op != kFileOpDelete && (buf_len < size || (!fbuf && buf_len))) { status = CELL_SAVEDATA_ERROR_PARAM; break; }

        switch (op) {
        case kFileOpRead: {
            auto it = files.find(name);
            if (it == files.end() || it->second.size() <= offset) {
                log("cellSaveData: cannot read %s/%s at offset %u", dir_name.c_str(), name.c_str(), offset);
                status = CELL_SAVEDATA_ERROR_FAILURE;
                break;
            }
            uint32_t n = static_cast<uint32_t>(std::min<uint64_t>(size, it->second.size() - offset));
            if (n) std::memcpy(ppu::host(fbuf), it->second.data() + offset, n);
            ppu::write32(file_get, n);
            break;
        }
        case kFileOpWrite:
        case kFileOpWriteNoTrunc: {
            std::vector<uint8_t>& data = files[name];
            if (data.size() < offset + size) data.resize(offset + size);
            if (size) std::memcpy(data.data() + offset, ppu::host(fbuf), size);
            if (op == kFileOpWrite) data.resize(offset + size);
            ppu::write32(file_get, size);
            sfo["*" + name] = psf::Value::number(type == kFileTypeSecure ? 1 : 0);
            modified = true;
            break;
        }
        case kFileOpDelete:
            if (!files.erase(name)) { status = CELL_SAVEDATA_ERROR_FAILURE; break; }
            sfo.erase("*" + name);
            ppu::write32(file_get, 0);
            modified = true;
            break;
        default:
            status = CELL_SAVEDATA_ERROR_PARAM;
            break;
        }
        if (status != CELL_OK) break;
    }

    // --- Commit: write the whole folder next to the old one, then swap them ---
    if (modified && !sfo.empty()) {
        const fs::path working = base_dir() / (".working_" + dir_name), backup = base_dir() / (".backup_" + dir_name);
        fs::remove_all(working, ec);
        fs::create_directories(working, ec);
        bool ok = !ec;
        auto write = [&](const std::string& name, const std::vector<uint8_t>& data) {
            std::ofstream out(working / name, std::ios::binary | std::ios::trunc);
            out.write(reinterpret_cast<const char*>(data.data()), static_cast<std::streamsize>(data.size()));
            ok = ok && out.good();
        };
        for (const auto& [name, data] : files) write(name, data);
        write("PARAM.SFO", psf::save(sfo));
        if (!ok) { log("cellSaveData: cannot write %s", working.string().c_str()); return CELL_SAVEDATA_ERROR_ACCESS_ERROR; }
        fs::remove_all(backup, ec);
        if (fs::exists(dir, ec)) fs::rename(dir, backup, ec);
        fs::rename(working, dir, ec);
        if (ec) { log("cellSaveData: cannot commit %s: %s", dir.string().c_str(), ec.message().c_str()); return CELL_SAVEDATA_ERROR_ACCESS_ERROR; }
        fs::remove_all(backup, ec);
    }
    log("cellSaveData: %s %s (%s), %zu files -> 0x%08x", is_save(rq.op) ? "save" : "load", dir_name.c_str(),
        is_new ? "new" : "existing", files.size(), status);
    return status;
}

// (version, setList, setBuf, funcList, funcStat, funcFile, container, userdata)
void list_op(ppu::Context& ctx, Op op) {
    Request rq{op, {}};
    rq.set_list = arg32(ctx, 1);
    rq.set_buf = arg32(ctx, 2);
    rq.func_list = arg32(ctx, 3);
    rq.func_stat = arg32(ctx, 4);
    rq.func_file = arg32(ctx, 5);
    rq.userdata = arg32(ctx, 7);
    ctx.r[3] = rq.set_list && rq.func_list ? savedata_op(ctx, rq) : CELL_SAVEDATA_ERROR_PARAM;
}

// (version, setList, setBuf, funcFixed, funcStat, funcFile, container, userdata)
void fixed_op(ppu::Context& ctx, Op op) {
    Request rq{op, {}};
    rq.set_list = arg32(ctx, 1);
    rq.set_buf = arg32(ctx, 2);
    rq.func_fixed = arg32(ctx, 3);
    rq.func_stat = arg32(ctx, 4);
    rq.func_file = arg32(ctx, 5);
    rq.userdata = arg32(ctx, 7);
    ctx.r[3] = rq.set_list && rq.func_fixed ? savedata_op(ctx, rq) : CELL_SAVEDATA_ERROR_PARAM;
}

// (version, dirName, errDialog, setBuf, funcStat, funcFile, container, userdata)
void auto_op(ppu::Context& ctx, Op op) {
    Request rq{op, {}};
    rq.dir_name = arg32(ctx, 1) ? guest_string(arg32(ctx, 1), kDirNameSize) : "";
    rq.set_buf = arg32(ctx, 3);
    rq.func_stat = arg32(ctx, 4);
    rq.func_file = arg32(ctx, 5);
    rq.userdata = arg32(ctx, 7);
    ctx.r[3] = savedata_op(ctx, rq);
}

void cellSaveDataListSave2(ppu::Context& ctx) { list_op(ctx, Op::ListSave); }
void cellSaveDataListLoad2(ppu::Context& ctx) { list_op(ctx, Op::ListLoad); }
void cellSaveDataFixedSave2(ppu::Context& ctx) { fixed_op(ctx, Op::FixedSave); }
void cellSaveDataFixedLoad2(ppu::Context& ctx) { fixed_op(ctx, Op::FixedLoad); }
void cellSaveDataAutoSave2(ppu::Context& ctx) { auto_op(ctx, Op::AutoSave); }
void cellSaveDataAutoLoad2(ppu::Context& ctx) { auto_op(ctx, Op::AutoLoad); }

// The PS3 shows its own list of saves to delete; with no interface the user cancels it.
void cellSaveDataDelete2(ppu::Context& ctx) { ctx.r[3] = CELL_CANCEL; }

}  // namespace

void register_cell_save_data() {
    hle_register("cellSaveDataListSave2", cellSaveDataListSave2);
    hle_register("cellSaveDataListLoad2", cellSaveDataListLoad2);
    hle_register("cellSaveDataFixedSave2", cellSaveDataFixedSave2);
    hle_register("cellSaveDataFixedLoad2", cellSaveDataFixedLoad2);
    hle_register("cellSaveDataAutoSave2", cellSaveDataAutoSave2);
    hle_register("cellSaveDataAutoLoad2", cellSaveDataAutoLoad2);
    hle_register("cellSaveDataDelete2", cellSaveDataDelete2);
}

}  // namespace rt
