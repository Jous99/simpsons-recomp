// cellFs (sys_fs): files of the game disc and the writable hard disk, mapped to host folders.
#include <cstdio>
#include <cstring>
#include <map>
#include <memory>
#include <mutex>
#include <system_error>
#include <vector>

#include "hle.h"

namespace fs = std::filesystem;

#ifdef _WIN32
#define fseeko _fseeki64
#define ftello _ftelli64
#endif

namespace rt {

std::filesystem::path g_game_dir;
std::filesystem::path g_data_dir;

// /dev_bdvd/... -> the game folder, /app_home/... -> its USRDIR, /dev_hdd0/... and others -> the data folder.
std::filesystem::path host_path(const std::string& guest) {
    auto under = [&](const char* prefix) { return guest.rfind(prefix, 0) == 0; };
    auto rest = [&](size_t n) { return fs::path(guest.substr(std::min(n, guest.size()))).relative_path(); };
    if (under("/dev_bdvd")) return g_game_dir / rest(9);
    if (under("/app_home")) return g_game_dir / "PS3_GAME" / "USRDIR" / rest(9);
    if (under("/dev_hdd0")) return g_data_dir / "dev_hdd0" / rest(9);
    if (under("/dev_hdd1")) return g_data_dir / "dev_hdd1" / rest(9);
    return g_data_dir / "other" / fs::path(guest).relative_path();
}

namespace {

struct File {
    std::FILE* file = nullptr;
    bool directory = false;
    std::vector<fs::directory_entry> entries;
    size_t next = 0;
    ~File() { if (file) std::fclose(file); }
};

std::mutex g_fs_lock;
std::map<int32_t, std::unique_ptr<File>> g_files;
int32_t g_next_fd = 3;

constexpr uint32_t O_ACCMODE = 3, O_CREAT = 0x40, O_EXCL = 0x80, O_TRUNC = 0x200,
                   O_APPEND = 0x400;
constexpr uint32_t kModeDir = 0040000, kModeFile = 0100000;

File* get(int32_t fd) {
    auto it = g_files.find(fd);
    return it == g_files.end() ? nullptr : it->second.get();
}

// CellFsStat: s32 mode, s32 uid, s32 gid, s64 atime, s64 mtime, s64 ctime, u64 size, u64 blksize (4-byte packed).
void write_stat(uint32_t addr, bool dir, uint64_t size) {
    ppu::write32(addr, (dir ? kModeDir : kModeFile) | 0777);
    ppu::write32(addr + 4, 0);
    ppu::write32(addr + 8, 0);
    for (uint32_t off : {12u, 20u, 28u}) ppu::write64(addr + off, 0);
    ppu::write64(addr + 36, dir ? 0 : size);
    ppu::write64(addr + 44, 0x1000);
}

void cellFsOpen(ppu::Context& ctx) {  // (path, flags, s32* fd, arg, size)
    std::string guest = guest_string(arg32(ctx, 0));
    uint32_t flags = arg32(ctx, 1);
    fs::path path = host_path(guest);
    std::error_code ec;
    bool exists = fs::exists(path, ec);
    uint32_t access = flags & O_ACCMODE;
    const char* mode = "rb";
    if (access != 0 || (flags & (O_CREAT | O_TRUNC | O_APPEND))) {
        if ((flags & O_EXCL) && (flags & O_CREAT) && exists) { ctx.r[3] = CELL_EEXIST; return; }
        if (!exists && !(flags & O_CREAT)) { ctx.r[3] = CELL_ENOENT; log("cellFsOpen(%s): not found", guest.c_str()); return; }
        if (flags & O_APPEND) mode = "ab+";
        else if ((flags & O_TRUNC) || !exists) mode = "wb+";
        else mode = "rb+";
        fs::create_directories(path.parent_path(), ec);
    } else if (!exists) {
        log("cellFsOpen(%s): not found", guest.c_str());
        ctx.r[3] = CELL_ENOENT;
        return;
    }
    if (fs::is_directory(path, ec)) { ctx.r[3] = 0x80010012; return; }  // CELL_EISDIR
#ifdef _WIN32
    std::FILE* f = _wfopen(path.c_str(), std::wstring(mode, mode + std::strlen(mode)).c_str());
#else
    std::FILE* f = std::fopen(path.c_str(), mode);
#endif
    if (!f) { log("cellFsOpen(%s): cannot open %s", guest.c_str(), path.string().c_str()); ctx.r[3] = CELL_EIO; return; }
    auto file = std::make_unique<File>();
    file->file = f;
    std::lock_guard lock(g_fs_lock);
    int32_t fd = g_next_fd++;
    g_files[fd] = std::move(file);
    ppu::write32(arg32(ctx, 2), static_cast<uint32_t>(fd));
    log("cellFsOpen(%s, 0x%x) -> fd %d", guest.c_str(), flags, fd);
    ctx.r[3] = CELL_OK;
}

void cellFsClose(ppu::Context& ctx) {
    std::lock_guard lock(g_fs_lock);
    ctx.r[3] = g_files.erase(static_cast<int32_t>(ctx.r[3])) ? CELL_OK : CELL_EBADF;
}

void cellFsRead(ppu::Context& ctx) {  // (fd, buf, u64 size, u64* read)
    std::lock_guard lock(g_fs_lock);
    File* f = get(static_cast<int32_t>(ctx.r[3]));
    if (!f || !f->file) { ctx.r[3] = CELL_EBADF; return; }
    uint64_t size = ctx.r[5];
    if (size) commit(arg32(ctx, 1), static_cast<uint32_t>(size));
    size_t n = size ? std::fread(ppu::host(arg32(ctx, 1)), 1, size, f->file) : 0;
    if (arg32(ctx, 3)) ppu::write64(arg32(ctx, 3), n);
    ctx.r[3] = CELL_OK;
}

void cellFsWrite(ppu::Context& ctx) {  // (fd, buf, u64 size, u64* written)
    std::lock_guard lock(g_fs_lock);
    File* f = get(static_cast<int32_t>(ctx.r[3]));
    if (!f || !f->file) { ctx.r[3] = CELL_EBADF; return; }
    size_t n = std::fwrite(ppu::host(arg32(ctx, 1)), 1, ctx.r[5], f->file);
    if (arg32(ctx, 3)) ppu::write64(arg32(ctx, 3), n);
    ctx.r[3] = CELL_OK;
}

void cellFsLseek(ppu::Context& ctx) {  // (fd, s64 offset, s32 whence, u64* position)
    std::lock_guard lock(g_fs_lock);
    File* f = get(static_cast<int32_t>(ctx.r[3]));
    if (!f || !f->file) { ctx.r[3] = CELL_EBADF; return; }
    int whence = static_cast<int32_t>(ctx.r[5]) == 1 ? SEEK_CUR : static_cast<int32_t>(ctx.r[5]) == 2 ? SEEK_END : SEEK_SET;
    if (fseeko(f->file, static_cast<int64_t>(ctx.r[4]), whence) != 0) { ctx.r[3] = CELL_EINVAL; return; }
    if (arg32(ctx, 3)) ppu::write64(arg32(ctx, 3), static_cast<uint64_t>(ftello(f->file)));
    ctx.r[3] = CELL_OK;
}

void cellFsFstat(ppu::Context& ctx) {  // (fd, stat*)
    std::lock_guard lock(g_fs_lock);
    File* f = get(static_cast<int32_t>(ctx.r[3]));
    if (!f) { ctx.r[3] = CELL_EBADF; return; }
    uint64_t size = 0;
    if (f->file) {
        int64_t pos = ftello(f->file);
        fseeko(f->file, 0, SEEK_END);
        size = static_cast<uint64_t>(ftello(f->file));
        fseeko(f->file, pos, SEEK_SET);
    }
    write_stat(arg32(ctx, 1), f->directory, size);
    ctx.r[3] = CELL_OK;
}

void cellFsStat(ppu::Context& ctx) {  // (path, stat*)
    std::string guest = guest_string(arg32(ctx, 0));
    fs::path path = host_path(guest);
    std::error_code ec;
    if (!fs::exists(path, ec)) { log("cellFsStat(%s): not found", guest.c_str()); ctx.r[3] = CELL_ENOENT; return; }
    bool dir = fs::is_directory(path, ec);
    write_stat(arg32(ctx, 1), dir, dir ? 0 : fs::file_size(path, ec));
    ctx.r[3] = CELL_OK;
}

void cellFsOpendir(ppu::Context& ctx) {  // (path, s32* fd)
    std::string guest = guest_string(arg32(ctx, 0));
    fs::path path = host_path(guest);
    std::error_code ec;
    if (!fs::is_directory(path, ec)) { log("cellFsOpendir(%s): not found", guest.c_str()); ctx.r[3] = CELL_ENOENT; return; }
    auto dir = std::make_unique<File>();
    dir->directory = true;
    for (const auto& e : fs::directory_iterator(path, ec)) dir->entries.push_back(e);
    std::lock_guard lock(g_fs_lock);
    int32_t fd = g_next_fd++;
    g_files[fd] = std::move(dir);
    ppu::write32(arg32(ctx, 1), static_cast<uint32_t>(fd));
    ctx.r[3] = CELL_OK;
}

void cellFsReaddir(ppu::Context& ctx) {  // (fd, CellFsDirent* {u8 type, u8 namlen, char name[256]}, u64* nread)
    std::lock_guard lock(g_fs_lock);
    File* d = get(static_cast<int32_t>(ctx.r[3]));
    if (!d || !d->directory) { ctx.r[3] = CELL_EBADF; return; }
    uint32_t out = arg32(ctx, 1);
    if (d->next >= d->entries.size()) {
        ppu::write64(arg32(ctx, 2), 0);
        ctx.r[3] = CELL_OK;
        return;
    }
    const auto& e = d->entries[d->next++];
    std::string name = e.path().filename().string().substr(0, 255);
    std::error_code ec;
    ppu::write8(out, e.is_directory(ec) ? 1 : 2);
    ppu::write8(out + 1, static_cast<uint8_t>(name.size()));
    std::memset(ppu::host(out + 2), 0, 256);
    std::memcpy(ppu::host(out + 2), name.data(), name.size());
    ppu::write64(arg32(ctx, 2), 258);
    ctx.r[3] = CELL_OK;
}

void path_op(ppu::Context& ctx, const char* what, bool ok) {
    if (!ok) log("%s(%s) failed", what, guest_string(arg32(ctx, 0)).c_str());
    ctx.r[3] = ok ? CELL_OK : CELL_ENOENT;
}

void cellFsMkdir(ppu::Context& ctx) {
    std::error_code ec;
    fs::create_directories(host_path(guest_string(arg32(ctx, 0))), ec);
    ctx.r[3] = ec ? CELL_EIO : CELL_OK;
}

void cellFsRmdir(ppu::Context& ctx) {
    std::error_code ec;
    path_op(ctx, "cellFsRmdir", fs::remove(host_path(guest_string(arg32(ctx, 0))), ec));
}

void cellFsUnlink(ppu::Context& ctx) {
    std::error_code ec;
    path_op(ctx, "cellFsUnlink", fs::remove(host_path(guest_string(arg32(ctx, 0))), ec));
}

void cellFsRename(ppu::Context& ctx) {
    std::error_code ec;
    fs::rename(host_path(guest_string(arg32(ctx, 0))), host_path(guest_string(arg32(ctx, 1))), ec);
    path_op(ctx, "cellFsRename", !ec);
}

}  // namespace

void register_cell_fs() {
    hle_register("cellFsOpen", cellFsOpen);
    hle_register("cellFsClose", cellFsClose);
    hle_register("cellFsClosedir", cellFsClose);
    hle_register("cellFsRead", cellFsRead);
    hle_register("cellFsWrite", cellFsWrite);
    hle_register("cellFsLseek", cellFsLseek);
    hle_register("cellFsFstat", cellFsFstat);
    hle_register("cellFsStat", cellFsStat);
    hle_register("cellFsOpendir", cellFsOpendir);
    hle_register("cellFsReaddir", cellFsReaddir);
    hle_register("cellFsMkdir", cellFsMkdir);
    hle_register("cellFsRmdir", cellFsRmdir);
    hle_register("cellFsUnlink", cellFsUnlink);
    hle_register("cellFsRename", cellFsRename);
}

}  // namespace rt
