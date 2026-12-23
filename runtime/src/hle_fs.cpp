// nn::fs on host files: "rom:" -> <data>/romfs, save mounts -> <data>/save. Positional Win32 reads (thread-safe).
// Mods (LayeredFS style): a file at <data>/mods/<name>/romfs/<path> replaces romfs/<path>. Every mod folder is on
// unless named in NX_MODS_DISABLED (ini mods_disabled, comma separated); earlier names (sorted) win.
// Loose-file mods (s125, user request: P5R-style modding): a file at <data>/mods/<name>/cpk/<pack>/<path> replaces the
// file <path> inside romfs/Pack/<pack>.cpk, so a mod holds only the files it changes (e.g. cpk/pack_030_etc/Skill/
// SkillData.dat) instead of a whole multi-GB CPK. The game opens a virtual CPK: the original bytes, with the TOC (and
// the header's ContentSize) served from a patched copy whose rows for the replaced files point past the original end,
// where the loose files are served from disk (stored uncompressed: FileSize = ExtractSize). The packs have no TOC / file
// CRCs (EnableTocCrc 0, EnableFileCrc 0, checked per pack: else the pack is left alone). A path the pack does not have
// adds a new file (#38: new scripts, movies, pictures, sounds): the TOC is written again with the new rows in CRI's order
// and served past the original end, and the group table (GTOC) gets the moved row numbers (add_files). The launcher's
// "Dump game files" writes <data>/dump/<pack>/<path> with the same paths.
#include <thread>
#include <chrono>
#include "plat.h"
#ifndef _WIN32
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

#include <algorithm>
#include <atomic>
#include <filesystem>
#include <fstream>
#include <map>
#include <memory>

#include "rt.h"

using namespace rt;
namespace fs = std::filesystem;

constexpr uint32_t RES_PATH_NOT_FOUND = 0x202, RES_PATH_EXISTS = 0x402, RES_FAIL = 0x2802;

static std::mutex g_fs_lock;
static std::unordered_map<std::string, std::vector<fs::path>> g_mounts;  // roots, first existing file wins
#ifdef _WIN32
using FileH = HANDLE;
static const FileH k_bad_file = INVALID_HANDLE_VALUE;
#else
// Linux: file descriptors, positional reads and writes (pread / pwrite: thread-safe like the OVERLAPPED reads)
using FileH = int;
static const FileH k_bad_file = -1;
using DWORD = uint32_t;
static constexpr DWORD GENERIC_READ = 1, GENERIC_WRITE = 2;
static FileH f_open(const fs::path& p, DWORD access) {
    return open(p.c_str(), (access & GENERIC_WRITE ? (access & GENERIC_READ ? O_RDWR : O_WRONLY) : O_RDONLY) | O_CLOEXEC);
}
// Windows paths ignore case, the game's own paths may not match the dumped names letter for letter: a component that
// does not exist is looked up case-insensitively in its folder (only on a miss, so normal opens cost nothing extra).
static fs::path ci_path(const fs::path& root, const fs::path& rel) {
    fs::path cur = root;
    std::error_code ec;
    for (auto it = rel.begin(); it != rel.end(); ++it) {
        fs::path next = cur / *it;
        if (!fs::exists(next, ec)) {
            const std::string want = it->string();
            for (auto& e : fs::directory_iterator(cur, ec))
                if (!strcasecmp(e.path().filename().c_str(), want.c_str())) { next = e.path(); break; }
        }
        cur = next;
    }
    return cur;
}
#endif
struct VCpk;  // below
struct FsFile { FileH h; std::shared_ptr<VCpk> v; };
static std::unordered_map<uint32_t, FsFile> g_files;
struct Dir { std::vector<fs::directory_entry> ents; size_t pos = 0; };
static std::unordered_map<uint32_t, Dir> g_dirs;
static uint32_t g_next = 1;

static bool english_only(const fs::path& message_cpk);  // below
static bool host_path(uint32_t gpath, fs::path& out) {
    std::string p = gstr(gpath);
    size_t colon = p.find(':');
    if (colon == std::string::npos) return false;
    std::lock_guard<std::mutex> l(g_fs_lock);
    auto it = g_mounts.find(p.substr(0, colon));
    if (it == g_mounts.end()) { log("fs: no mount for %s", p.c_str()); return false; }
    std::string rest = p.substr(colon + 1);
    while (!rest.empty() && rest[0] == '/') rest.erase(0, 1);
    fs::path rel = fs::u8path(rest);
    std::error_code ec;
    // Language option (s116): the Uncensored mod's pack_031_message.cpk holds its English text in all five language
    // folders (JP_Japanese, EUfr, CNzh, TWzh = USen copies), so with another language the next pack wins. A mod with
    // real text per language (TMS Encore Restoration, #35) keeps its pack.
    static const bool non_en = strcmp(rt::language(), "en-US") != 0;
    const bool text = non_en && rest == "Pack/pack_031_message.cpk";
    const size_t mods = it->second.size() - 1;
#ifdef _WIN32
    for (size_t i = 0; i < mods; i++)
        if (fs::path q = it->second[i] / rel; fs::is_regular_file(q, ec) && !(text && english_only(q))) { out = q; return true; }
    out = it->second.back() / rel;
#else
    for (size_t i = 0; i < mods; i++)
        if (fs::path q = ci_path(it->second[i], rel); fs::is_regular_file(q, ec) && !(text && english_only(q))) { out = q; return true; }
    out = ci_path(it->second.back(), rel);
#endif
    return true;
}

static std::vector<fs::path> rom_roots() {
    std::vector<fs::path> roots;
    std::string off = getenv("NX_MODS_DISABLED") ? std::string(",") + getenv("NX_MODS_DISABLED") + "," : ",";
    std::error_code ec;
    for (auto& e : fs::directory_iterator(fs::path(g_data_dir) / "mods", ec)) {
        auto u8 = e.path().filename().u8string();
        std::string name((const char*)u8.data(), u8.size());
        if (!fs::is_directory(e.path() / "romfs", ec)) continue;
        if (off.find("," + name + ",") != std::string::npos) { log("fs: mod %s off", name.c_str()); continue; }
        roots.push_back(e.path() / "romfs");
    }
    std::sort(roots.begin(), roots.end());
    for (auto& r : roots) log("fs: mod %s on", r.parent_path().filename().string().c_str());
    roots.push_back(fs::path(g_data_dir) / "romfs");
    return roots;
}

// ------------------------------------------------------------------------------------------------ loose-file CPK mods
struct VCpk {
    uint64_t base_size = 0, size = 0;
    std::vector<std::pair<uint64_t, std::vector<uint8_t>>> patches;  // (offset, bytes) served instead of the original
    struct Extra {
        uint64_t off, size;
        FileH h;
        std::string name;  // new files only: the first read is logged (modders see whether the game asked for theirs)
        std::shared_ptr<std::atomic<bool>> seen;
    };
    std::vector<Extra> extras;  // loose files past base_size
};
static FileH open_ro(const fs::path& p) {
#ifdef _WIN32
    return CreateFileW(p.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING, 0, nullptr);
#else
    return f_open(p, GENERIC_READ);
#endif
}
static bool pread_all(FileH h, uint64_t off, void* dst, size_t n) {
#ifdef _WIN32
    OVERLAPPED o{};
    o.Offset = (DWORD)off;
    o.OffsetHigh = (DWORD)(off >> 32);
    DWORD got = 0;
    return ReadFile(h, dst, (DWORD)n, &got, &o) && got == n;
#else
    size_t got = 0;
    while (got < n) {
        ssize_t r = pread(h, (uint8_t*)dst + got, n - got, (off_t)(off + got));
        if (r < 0 && errno == EINTR) continue;
        if (r <= 0) return false;
        got += (size_t)r;
    }
    return true;
#endif
}
static uint64_t file_size_of(FileH h) {
#ifdef _WIN32
    LARGE_INTEGER sz{};
    GetFileSizeEx(h, &sz);
    return (uint64_t)sz.QuadPart;
#else
    struct stat st{};
    fstat(h, &st);
    return (uint64_t)st.st_size;
#endif
}
// @UTF table (big-endian): column name -> (storage, type, byte position in a row); rows / strings located
struct Utf {
    const uint8_t* b = nullptr;
    size_t n = 0;
    uint32_t rows_off = 0, str_off = 0, data_off = 0, row_len = 0, nrows = 0;
    struct Col { std::string name; int st, type, pos; };  // pos: in a row (0x50) or, for a constant (0x30), in the table
    std::vector<Col> cols;
    static uint32_t be32(const uint8_t* p) { return (uint32_t)p[0] << 24 | p[1] << 16 | p[2] << 8 | p[3]; }
    static int width(int t) { static const int w[12] = {1, 1, 2, 2, 4, 4, 8, 8, 4, 8, 4, 8}; return t < 12 ? w[t] : 0; }
    std::string str(uint32_t o) const {
        o += str_off;
        std::string r;
        while (o < n && b[o]) r += (char)b[o++];
        return r;
    }
    bool parse(const uint8_t* data, size_t len) {  // data = "@UTF"
        b = data, n = len;
        if (len < 32 || memcmp(b, "@UTF", 4)) return false;
        const uint8_t* h = b + 8;
        rows_off = (uint32_t)((h[2] << 8 | h[3]) + 8), str_off = be32(h + 4) + 8, data_off = be32(h + 8) + 8;
        const int ncols = h[16] << 8 | h[17];
        row_len = h[18] << 8 | h[19], nrows = be32(h + 20);
        size_t p = 8 + 0x18;
        int rp = 0;
        for (int i = 0; i < ncols; i++) {
            if (p + 5 > n) return false;
            const int fl = b[p], st = fl & 0xF0, t = fl & 0xF;
            Col c{str(be32(b + p + 1)), st, t, -1};
            p += 5;
            if (st == 0x30) c.pos = (int)p, p += width(t);
            if (st == 0x50) c.pos = rp, rp += width(t);
            cols.push_back(c);
        }
        return rows_off + (uint64_t)row_len * nrows <= n;
    }
    const Col* col(const char* name) const {
        for (auto& c : cols) if (c.name == name) return &c;
        return nullptr;
    }
    uint64_t get(uint32_t row, const Col* c) const {
        const uint8_t* p = b + rows_off + row * row_len + c->pos;
        uint64_t v = 0;
        for (int i = 0; i < width(c->type); i++) v = v << 8 | p[i];
        return v;
    }
    static void put(uint8_t* row_base, const Col* c, uint64_t v) {
        for (int i = width(c->type) - 1; i >= 0; i--) row_base[c->pos + i] = (uint8_t)v, v >>= 8;
    }
};
static std::string lower(std::string s) {
    for (char& ch : s) ch = (char)tolower((unsigned char)ch);
    return s;
}
static bool read_toc(FileH h, std::vector<uint8_t>& toc, Utf& tu) {  // tu points into toc
    std::vector<uint8_t> head(0x800);
    Utf hu;
    auto hc = [&](const char* n) -> uint64_t { const Utf::Col* c = hu.col(n); return c && c->st == 0x50 ? hu.get(0, c) : 0; };
    if (h == k_bad_file || !pread_all(h, 0, head.data(), head.size()) || memcmp(head.data(), "CPK ", 4) ||
        !hu.parse(head.data() + 0x10, head.size() - 0x10)) return false;
    toc.resize(hc("TocSize"));
    return hc("TocOffset") && toc.size() > 0x10 && pread_all(h, hc("TocOffset"), toc.data(), toc.size()) &&
           tu.parse(toc.data() + 0x10, toc.size() - 0x10);
}
// Does a mod's message pack hold the English text in the Japanese folder too (every file as large as its USen twin)?
// No Japanese folder or an unreadable pack counts as English only. Called under g_fs_lock.
static bool english_only(const fs::path& message_cpk) {
    static std::map<fs::path, bool> known;
    auto [it, fresh] = known.try_emplace(message_cpk, true);
    if (!fresh) return it->second;
    FileH h = open_ro(message_cpk);
    std::vector<uint8_t> toc;
    Utf tu;
    if (read_toc(h, toc, tu)) {
        const Utf::Col *cdir = tu.col("DirName"), *cname = tu.col("FileName"), *ces = tu.col("ExtractSize");
        std::map<std::string, uint64_t> us, jp;  // path without the language folder -> size
        if (cdir && cname && ces && cdir->st == 0x50 && cname->st == 0x50 && ces->st == 0x50)
            for (uint32_t r = 0; r < tu.nrows; r++) {
                std::string d = tu.str((uint32_t)tu.get(r, cdir)) + "/";
                const std::string name = tu.str((uint32_t)tu.get(r, cname));
                if (size_t k = d.find("/USen/"); k != std::string::npos) us[d.substr(k + 6) + name] = tu.get(r, ces);
                else if (k = d.find("/JP_Japanese/"); k != std::string::npos) jp[d.substr(k + 13) + name] = tu.get(r, ces);
            }
        it->second = jp.empty() || us == jp;  // empty: the Spanish mod ships only USen
    }
    if (h != k_bad_file)
#ifdef _WIN32
        CloseHandle(h);
#else
        close(h);
#endif
    log("fs: mod text %s: %s", message_cpk.parent_path().parent_path().parent_path().filename().string().c_str(),
        it->second ? "English only, not used in this language" : "has this language");
    return it->second;
}
// enabled mod folders with cpk/<pack> (sorted: earlier names win, as for romfs)
static std::vector<fs::path> loose_dirs(const std::string& pack) {
    std::vector<fs::path> v;
    const std::string off = getenv("NX_MODS_DISABLED") ? std::string(",") + getenv("NX_MODS_DISABLED") + "," : ",";
    std::error_code ec;
    for (auto& e : fs::directory_iterator(fs::path(g_data_dir) / "mods", ec)) {
        auto u8 = e.path().filename().u8string();
        if (off.find("," + std::string((const char*)u8.data(), u8.size()) + ",") != std::string::npos) continue;
        if (fs::is_directory(e.path() / "cpk" / pack, ec)) v.push_back(e.path() / "cpk" / pack);
    }
    std::sort(v.begin(), v.end());
    return v;
}
// New files (#38): `add` = path in the pack -> loose file already placed in the virtual CPK. Writes the TOC again (`toc`:
// the "TOC " chunk, rows already patched for replaced files) with a row per new file, in CRI's order (upper-case path,
// measured on every pack: the game searches it by halves), and renumbers the GTOC's links, which are TOC row numbers
// (measured: models load by group). A new file is in no group: found by its path only. Returns why not, or null.
struct NewFile { std::string path; uint64_t off, size; };
static const char* add_files(const std::vector<NewFile>& add, std::vector<uint8_t>& toc, const Utf& tu, const std::string& const_dir, std::vector<uint8_t>& gtoc) {
    const Utf::Col *cdir = tu.col("DirName"), *cname = tu.col("FileName"), *cfs = tu.col("FileSize"), *ces = tu.col("ExtractSize"),
                   *coff = tu.col("FileOffset"), *cid = tu.col("ID");
    if (!cid || cid->st != 0x50) return "no file IDs";
    struct Row { std::string key, dir, name; uint64_t fs, es, off, id; int64_t old; };
    auto upper = [](std::string s) { for (char& ch : s) ch = (char)toupper((unsigned char)ch); return s; };
    std::vector<Row> rows;
    uint64_t next_id = 0;
    for (uint32_t r = 0; r < tu.nrows; r++) {
        std::string dir = cdir && cdir->st == 0x50 ? tu.str((uint32_t)tu.get(r, cdir)) : const_dir, name = tu.str((uint32_t)tu.get(r, cname));
        const uint64_t id = tu.get(r, cid);
        next_id = std::max(next_id, id + 1);
        rows.push_back({upper(dir.empty() || dir == "<NULL>" ? name : dir + "/" + name), dir, name, tu.get(r, cfs), tu.get(r, ces), tu.get(r, coff), id, r});
    }
    for (auto& f : add) {
        const size_t k = f.path.rfind('/');
        rows.push_back({upper(f.path), k == std::string::npos ? "" : f.path.substr(0, k), f.path.substr(k + 1), f.size, f.size, f.off - 0x800, next_id++, -1});
    }
    std::stable_sort(rows.begin(), rows.end(), [](const Row& a, const Row& b) { return a.key < b.key; });
    if (!gtoc.empty()) {
        Utf gu, fu;
        if (gtoc.size() < 0x30 || !gu.parse(gtoc.data() + 0x10, gtoc.size() - 0x10) || !gu.nrows) return "group table unreadable";
        const Utf::Col* fd = gu.col("Fdata");
        const uint64_t at = fd && fd->st == 0x50 && fd->type == 0xB ? gu.get(0, fd) : 0, foff = gu.data_off + (at >> 32), flen = (uint32_t)at;
        if (!flen || foff + flen > gu.n || !fu.parse(gu.b + foff, (size_t)flen)) return "group table unreadable";
        const Utf::Col* ch = fu.col("Child");
        if (!ch || ch->st != 0x50 || Utf::width(ch->type) != 4) return "group table unreadable";
        std::vector<uint32_t> moved(tu.nrows);
        for (size_t i = 0; i < rows.size(); i++) if (rows[i].old >= 0) moved[(size_t)rows[i].old] = (uint32_t)i;
        for (uint32_t r = 0; r < fu.nrows; r++)  // below 0 = a sub-group
            if (const uint32_t v = (uint32_t)fu.get(r, ch); v < moved.size())
                Utf::put(gtoc.data() + 0x10 + foff + fu.rows_off + (size_t)r * fu.row_len, ch, moved[v]);
    }
    // @UTF: header, columns, rows, strings (each once), all big-endian
    std::string strs;
    std::map<std::string, uint32_t> pool;
    auto str = [&](const std::string& s) {
        auto [it, fresh] = pool.try_emplace(s, (uint32_t)strs.size());
        if (fresh) strs += s, strs += '\0';
        return it->second;
    };
    str("<NULL>");
    const uint32_t table = str("CpkTocInfo"), none = str("");
    std::vector<uint8_t> t, body;
    auto be = [](std::vector<uint8_t>& o, uint64_t v, int n) { while (n--) o.push_back((uint8_t)(v >> (8 * n))); };
    static const struct { const char* name; int flags; } cols[] = {{"DirName", 0x5A}, {"FileName", 0x5A}, {"FileSize", 0x54}, {"ExtractSize", 0x54},
                                                                 {"FileOffset", 0x56}, {"ID", 0x54}, {"UserString", 0x3A}};
    for (auto& c : cols) {
        be(body, c.flags, 1), be(body, str(c.name), 4);
        if (c.flags == 0x3A) be(body, none, 4);
    }
    const uint32_t rows_off = 0x18 + (uint32_t)body.size(), row_len = 28;  // offsets count from byte 8
    for (auto& r : rows) be(body, str(r.dir), 4), be(body, str(r.name), 4), be(body, r.fs, 4), be(body, r.es, 4), be(body, r.off, 8), be(body, r.id, 4);
    const uint32_t str_off = 0x18 + (uint32_t)body.size();
    while ((strs.size() + str_off) % 8) strs += '\0';
    const uint32_t len = str_off + (uint32_t)strs.size();
    for (char ch : {'@', 'U', 'T', 'F'}) t.push_back((uint8_t)ch);
    be(t, len, 4), be(t, 1, 2), be(t, rows_off, 2), be(t, str_off, 4), be(t, len, 4), be(t, table, 4), be(t, std::size(cols), 2), be(t, row_len, 2), be(t, rows.size(), 4);
    t.insert(t.end(), body.begin(), body.end());
    t.insert(t.end(), strs.begin(), strs.end());
    toc.resize(0x10);  // "TOC ", flags; then the table's size, little-endian
    for (int i = 0; i < 8; i++) toc[8 + i] = (uint8_t)((uint64_t)t.size() >> (8 * i));
    toc.insert(toc.end(), t.begin(), t.end());
    return nullptr;
}
static std::shared_ptr<VCpk> build_vcpk(const fs::path& cpk_path, FileH base) {
    const std::string pack = cpk_path.stem().string();
    auto dirs = loose_dirs(pack);
    if (dirs.empty()) return nullptr;
    struct Loose { fs::path first; std::string second, inner; };  // file, mod name, path in the pack as the mod spells it
    std::map<std::string, Loose> loose;  // by lower-case inner path
    std::error_code ec;
    for (auto& d : dirs)
        for (auto& f : fs::recursive_directory_iterator(d, ec)) {
            if (!f.is_regular_file(ec)) continue;
            auto u8 = fs::relative(f.path(), d, ec).generic_u8string();
            const std::string inner((const char*)u8.data(), u8.size());
            loose.emplace(lower(inner), Loose{f.path(), d.parent_path().parent_path().filename().string(), inner});
        }
    if (loose.empty()) return nullptr;
    auto fail = [&](const char* why) { log("fs: loose mods for %s.cpk not used: %s", pack.c_str(), why); return std::shared_ptr<VCpk>(); };
    std::vector<uint8_t> head(0x800);
    if (!pread_all(base, 0, head.data(), head.size()) || memcmp(head.data(), "CPK ", 4)) return fail("not a CPK");
    Utf hu;
    if (!hu.parse(head.data() + 0x10, head.size() - 0x10)) return fail("header unreadable");
    auto hc = [&](const char* n) -> uint64_t { const Utf::Col* c = hu.col(n); return c && c->st == 0x50 ? hu.get(0, c) : 0; };
    if (hc("EnableTocCrc") || hc("EnableFileCrc") || hc("TocCrc")) return fail("the pack checks CRCs");
    const uint64_t toc_off = hc("TocOffset"), toc_size = hc("TocSize"), align = std::max<uint64_t>(hc("Align"), 0x800);
    if (!toc_off || toc_size < 0x30 || toc_size > (64u << 20)) return fail("no TOC");
    std::vector<uint8_t> toc(toc_size);
    if (!pread_all(base, toc_off, toc.data(), toc.size())) return fail("TOC unreadable");
    Utf tu;
    if (!tu.parse(toc.data() + 0x10, toc.size() - 0x10)) return fail("TOC unreadable (encrypted?)");
    const Utf::Col *cdir = tu.col("DirName"), *cname = tu.col("FileName"), *cfs = tu.col("FileSize"), *ces = tu.col("ExtractSize"), *coff = tu.col("FileOffset");
    if (!cname || !cfs || !ces || !coff || cname->st != 0x50 || cfs->st != 0x50 || ces->st != 0x50 || coff->st != 0x50)
        return fail("TOC columns not per file");
    // a pack with one folder (Movie, Effect) names it once for all rows; mod paths may leave it out (the dump does)
    std::string const_dir = cdir && cdir->st == 0x30 ? tu.str((uint32_t)Utf::be32(tu.b + cdir->pos)) : std::string();
    if (const_dir == "<NULL>") const_dir.clear();
    if (!const_dir.empty()) {
        std::map<std::string, Loose> full;
        for (auto& [k, f] : loose) {
            const bool has = k.rfind(lower(const_dir) + "/", 0) == 0;
            if (!has) f.inner = const_dir + "/" + f.inner;
            full.emplace(lower(f.inner), f);
        }
        loose = std::move(full);
    }
    auto v = std::make_shared<VCpk>();
    v->base_size = file_size_of(base);
    uint64_t end = (v->base_size + align - 1) / align * align;
    uint8_t* rows = toc.data() + 0x10 + tu.rows_off;
    std::map<std::string, int> per_mod;
    for (uint32_t r = 0; r < tu.nrows; r++) {
        std::string dir = cdir && cdir->st == 0x50 ? tu.str((uint32_t)tu.get(r, cdir)) : const_dir;
        if (dir == "<NULL>") dir.clear();
        const std::string name = tu.str((uint32_t)tu.get(r, cname)), inner = lower(dir.empty() ? name : dir + "/" + name);
        auto it = loose.find(inner);
        if (it == loose.end()) continue;
        FileH h = open_ro(it->second.first);
        if (h == k_bad_file) { log("fs: loose mod file %s cannot be opened", it->second.first.string().c_str()); loose.erase(it); continue; }
        const uint64_t sz = file_size_of(h);
        if (sz >> 32) { log("fs: loose mod file %s over 4 GB: ignored", it->second.first.string().c_str()); loose.erase(it); continue; }
        // FileOffset counts from 0x800 here (tools/cpk.py, measured): the file goes to `end`
        uint8_t* row = rows + (size_t)r * tu.row_len;
        Utf::put(row, coff, end - 0x800), Utf::put(row, cfs, sz), Utf::put(row, ces, sz);
        v->extras.push_back({end, sz, h, {}, nullptr});
        per_mod[it->second.second]++;
        end = (end + sz + align - 1) / align * align;
        loose.erase(it);
    }
    // what is left is new to the pack
    std::vector<NewFile> add;
    std::vector<VCpk::Extra> add_extras;
    std::map<std::string, int> add_mod;
    std::vector<uint8_t> gtoc;
    uint64_t add_end = end;
    for (auto& [inner, f] : loose) {
        auto skip = [&](const char* why) { log("fs: mod %s: new file %s for %s.cpk ignored: %s", f.second.c_str(), f.inner.c_str(), pack.c_str(), why); };
        if (std::any_of(inner.begin(), inner.end(), [](char ch) { return (unsigned char)ch >= 0x80; })) { skip("letters outside A-Z in the name"); continue; }
        FileH h = open_ro(f.first);
        if (h == k_bad_file) { skip("cannot be opened"); continue; }
        const uint64_t sz = file_size_of(h);
        if (sz >> 32) { skip("over 4 GB"); continue; }
        add.push_back({f.inner, add_end, sz});
        add_extras.push_back({add_end, sz, h, pack + "/" + f.inner, std::make_shared<std::atomic<bool>>(false)});
        add_mod[f.second]++;
        add_end = (add_end + sz + align - 1) / align * align;
    }
    uint64_t new_toc = 0;  // where the longer TOC goes
    if (!add.empty()) {
        const uint64_t goff = hc("GtocOffset"), gsize = hc("GtocSize");
        const char* why = hc("GtocCrc") ? "the pack checks CRCs" : gsize > (64u << 20) ? "group table too big" : nullptr;
        for (const char* n : {"TocOffset", "TocSize", "ContentSize", "Files"})
            if (const Utf::Col* c = hu.col(n); !why && (!c || c->st != 0x50)) why = "header columns missing";
        if (!why && goff && gsize) {
            gtoc.resize((size_t)gsize);
            if (!pread_all(base, goff, gtoc.data(), gtoc.size())) why = "group table unreadable";
        }
        if (!why) why = add_files(add, toc, tu, const_dir, gtoc);
        if (why) log("fs: %zu new files for %s.cpk ignored: %s", add.size(), pack.c_str(), why);
        else {
            v->extras.insert(v->extras.end(), add_extras.begin(), add_extras.end());
            for (auto& [m, k] : add_mod) log("fs: mod %s: %d new file%s in %s.cpk", m.c_str(), k, k == 1 ? "" : "s", pack.c_str());
            uint8_t* row = head.data() + 0x10 + hu.rows_off;
            new_toc = add_end, end = (add_end + toc.size() + align - 1) / align * align;
            Utf::put(row, hu.col("Files"), hc("Files") + add.size());
            Utf::put(row, hu.col("TocOffset"), new_toc), Utf::put(row, hu.col("TocSize"), toc.size());
            if (!gtoc.empty()) v->patches.push_back({goff, std::move(gtoc)});
        }
    }
    if (v->extras.empty()) return nullptr;
    v->size = end;
    v->patches.push_back({new_toc ? new_toc : toc_off, std::move(toc)});
    if (const Utf::Col* cs = hu.col("ContentSize"); cs && cs->st == 0x50) {  // the content now reaches the new end
        const uint64_t content_off = hc("ContentOffset");
        Utf::put(head.data() + 0x10 + hu.rows_off, cs, end - content_off);
        v->patches.push_back({0, std::move(head)});
    }
    if (const char* d = getenv("NX_VCPK_OUT"))  // debug: the patched tables for tools/tests/cpk_add_check.py
        for (auto& [po, pb] : v->patches)
            std::ofstream(fs::path(d) / (pack + "." + std::to_string(po)), std::ios::binary).write((const char*)pb.data(), (std::streamsize)pb.size());
    for (auto& [m, k] : per_mod) log("fs: mod %s: %d loose file%s in %s.cpk", m.c_str(), k, k == 1 ? "" : "s", pack.c_str());
    return v;
}
static std::shared_ptr<VCpk> vcpk_for(const fs::path& p, FileH base) {
    static std::mutex m;
    static std::map<fs::path, std::shared_ptr<VCpk>> cache;  // mods do not change while the game runs
    std::lock_guard<std::mutex> l(m);
    auto it = cache.find(p);
    if (it != cache.end()) return it->second;
    return cache[p] = build_vcpk(p, base);
}
static uint32_t vread(const VCpk& v, FileH h, uint64_t off, uint32_t buf, uint32_t size, uint32_t* got) {
    if (off >= v.size) { *got = 0; return 0; }
    const uint32_t n = (uint32_t)std::min<uint64_t>(size, v.size - off);
    std::vector<uint8_t> tmp(n, 0);  // bounce buffer (also keeps Linux write-watched guest pages safe)
    if (off < v.base_size) {
        const size_t k = (size_t)std::min<uint64_t>(n, v.base_size - off);
        if (!pread_all(h, off, tmp.data(), k)) return RES_FAIL;
    }
    for (auto& [po, pb] : v.patches) {
        const uint64_t a = std::max(off, po), b = std::min(off + n, po + pb.size());
        if (a < b) memcpy(tmp.data() + (a - off), pb.data() + (a - po), (size_t)(b - a));
    }
    for (auto& e : v.extras) {
        const uint64_t a = std::max(off, e.off), b = std::min(off + n, e.off + e.size);
        if (a >= b) continue;
        if (!pread_all(e.h, a - e.off, tmp.data() + (a - off), (size_t)(b - a))) return RES_FAIL;
        if (e.seen && !e.seen->exchange(true)) log("fs: new file read: %s", e.name.c_str());
    }
    memcpy(GPTR(buf), tmp.data(), n);
    *got = n;
    return 0;
}

// ------------------------------------------------------------------------------------------------ dump (tms.exe --dump)
// CRILAYLA (CRI's LZ, read backwards; the first 0x100 bytes stored raw at the end). Same as tools/cpk.py crilayla.
static bool crilayla(const std::vector<uint8_t>& src, std::vector<uint8_t>& out) {
    if (src.size() < 0x10 || memcmp(src.data(), "CRILAYLA", 8)) return false;
    auto le32 = [&](size_t o) { return (uint32_t)src[o] | src[o + 1] << 8 | src[o + 2] << 16 | (uint32_t)src[o + 3] << 24; };
    const uint32_t usize = le32(8), csize = le32(12);
    if ((uint64_t)0x10 + csize + 0x100 > src.size()) return false;
    out.assign((size_t)usize + 0x100, 0);
    memcpy(out.data(), src.data() + 0x10 + csize, 0x100);
    int64_t inp = 0x10 + (int64_t)csize - 1, o = (int64_t)out.size() - 1;
    uint32_t pool = 0;
    int left = 0;
    bool bad = false;
    auto bits = [&](int k) {
        uint32_t v = 0;
        while (k) {
            if (!left) {
                if (inp < 0x10) { bad = true; return 0u; }
                pool = src[(size_t)inp--], left = 8;
            }
            const int take = std::min(left, k);
            v = v << take | ((pool >> (left - take)) & ((1u << take) - 1));
            left -= take, k -= take;
        }
        return v;
    };
    while (o >= 0x100 && !bad) {
        if (bits(1)) {
            const int64_t off = bits(13) + 3;
            int64_t len = 3;
            static const int w[3] = {2, 3, 5};
            bool more = true;
            for (int i = 0; i < 3 && more; i++) {
                const uint32_t x = bits(w[i]);
                len += x;
                more = x == (1u << w[i]) - 1;
            }
            if (more)
                for (;;) { const uint32_t x = bits(8); len += x; if (x != 0xFF || bad) break; }
            for (; len > 0 && o >= 0; len--, o--) {
                if (o + off >= (int64_t)out.size()) return false;
                out[(size_t)o] = out[(size_t)(o + off)];
            }
        } else out[(size_t)o--] = (uint8_t)bits(8);
    }
    return !bad;
}

// One file from a game pack, e.g. ("pack_040_sound", "Sound/Voice/Jp/EVT_m1033_01_0001_pc1002.adx") for the backlog's
// voice replay. The pack's TOC is indexed once (lower-case inner path) and the pack stays open. Any thread.
// shortcut: base <data>/romfs only (romfs / loose-file mods of that pack are not looked at); a mod that swaps voice files
// would replay the original. Upgrade: resolve through rom_roots() + vcpk_for() like the game's own opens.
bool rt::pack_file(const std::string& pack, const std::string& inner, std::vector<uint8_t>& out) {
    struct Ent { uint64_t off, fsz, esz; };
    struct Pack { FileH h = k_bad_file; std::map<std::string, Ent> files; };
    static std::mutex lock;
    static std::map<std::string, Pack> packs;
    std::lock_guard<std::mutex> l(lock);
    auto [it, fresh] = packs.try_emplace(pack);
    Pack& p = it->second;
    if (fresh) {
        p.h = open_ro(fs::path(g_data_dir) / "romfs" / "Pack" / (pack + ".cpk"));
        std::vector<uint8_t> toc;
        Utf tu;
        const bool ok = read_toc(p.h, toc, tu);
        const Utf::Col *cdir = ok ? tu.col("DirName") : nullptr, *cname = ok ? tu.col("FileName") : nullptr, *cfs = ok ? tu.col("FileSize") : nullptr,
                       *ces = ok ? tu.col("ExtractSize") : nullptr, *coff = ok ? tu.col("FileOffset") : nullptr;
        if (!ok || !cname || !cfs || !ces || !coff) { log("fs: %s.cpk: no readable file table", pack.c_str()); return false; }
        for (uint32_t r = 0; r < tu.nrows; r++) {
            std::string dir = cdir && cdir->st == 0x50 ? tu.str((uint32_t)tu.get(r, cdir)) : std::string();
            if (dir == "<NULL>") dir.clear();
            const std::string name = tu.str((uint32_t)tu.get(r, cname));
            p.files[lower(dir.empty() ? name : dir + "/" + name)] = {tu.get(r, coff) + 0x800, tu.get(r, cfs), tu.get(r, ces)};
        }
    }
    auto f = p.files.find(lower(inner));
    if (f == p.files.end() || f->second.fsz > (64u << 20)) return false;
    std::vector<uint8_t> buf((size_t)f->second.fsz);
    if (!pread_all(p.h, f->second.off, buf.data(), buf.size())) return false;
    if (f->second.esz == f->second.fsz) { out.swap(buf); return true; }
    return crilayla(buf, out) && out.size() == f->second.esz;
}

// every pack in <data>/romfs/Pack (movies only with all) -> <data>/dump/<pack>/<path>; files already there at the right
// size are skipped (a stopped dump continues). Progress on stdout. Returns the process exit code.
int rt::cpk_dump(const std::string& data, bool all, const std::string& only) {
    std::error_code ec;
    std::vector<fs::path> packs;
    for (auto& e : fs::directory_iterator(fs::path(data) / "romfs" / "Pack", ec))
        if (e.path().extension() == ".cpk" && (only.empty() ? all || e.path().stem().string().find("movie") == std::string::npos : e.path().stem().string() == only))
            packs.push_back(e.path());
    std::sort(packs.begin(), packs.end());
    if (packs.empty()) { printf("No game packs in %s\\romfs\\Pack: set up the game first.\n", data.c_str()); return 1; }
    const fs::path out_root = fs::path(data) / "dump";
    uint64_t total = 0, failed = 0;
    for (size_t i = 0; i < packs.size(); i++) {
        const std::string stem = packs[i].stem().string();
        FileH h = open_ro(packs[i]);
        if (h == k_bad_file) { printf("%s: cannot open\n", stem.c_str()); continue; }
        std::vector<uint8_t> head(0x800), toc;
        Utf hu, tu;
        auto hc = [&](const char* n) -> uint64_t { const Utf::Col* c = hu.col(n); return c && c->st == 0x50 ? hu.get(0, c) : 0; };
        bool ok = pread_all(h, 0, head.data(), head.size()) && !memcmp(head.data(), "CPK ", 4) && hu.parse(head.data() + 0x10, head.size() - 0x10);
        if (ok) toc.resize(hc("TocSize")), ok = hc("TocOffset") && toc.size() > 0x10 && pread_all(h, hc("TocOffset"), toc.data(), toc.size()) && tu.parse(toc.data() + 0x10, toc.size() - 0x10);
        const Utf::Col *cdir = ok ? tu.col("DirName") : nullptr, *cname = ok ? tu.col("FileName") : nullptr, *cfs = ok ? tu.col("FileSize") : nullptr,
                       *ces = ok ? tu.col("ExtractSize") : nullptr, *coff = ok ? tu.col("FileOffset") : nullptr;
        if (!ok || !cname || !cfs || !ces || !coff) { printf("%s: no readable file table: skipped\n", stem.c_str()); continue; }
        printf("[%zu/%zu] %s: %u files\n", i + 1, packs.size(), stem.c_str(), tu.nrows);
        fflush(stdout);
        std::vector<uint8_t> buf, dec;
        for (uint32_t r = 0; r < tu.nrows; r++) {
            std::string dir = cdir && cdir->st == 0x50 ? tu.str((uint32_t)tu.get(r, cdir)) : std::string();
            if (dir == "<NULL>") dir.clear();
            const std::string inner = dir.empty() ? tu.str((uint32_t)tu.get(r, cname)) : dir + "/" + tu.str((uint32_t)tu.get(r, cname));
            const uint64_t fsz = tu.get(r, cfs), esz = tu.get(r, ces), off = tu.get(r, coff) + 0x800;
            const fs::path dst = out_root / stem / fs::u8path(inner);
            if (fs::is_regular_file(dst, ec) && fs::file_size(dst, ec) == esz) continue;
            buf.resize((size_t)fsz);
            bool good = pread_all(h, off, buf.data(), buf.size());
            const std::vector<uint8_t>* w = &buf;
            if (good && esz != fsz) good = crilayla(buf, dec) && dec.size() == esz, w = &dec;
            if (!good) { failed++; printf("  %s: could not be read\n", inner.c_str()); continue; }
            fs::create_directories(dst.parent_path(), ec);
            fs::path part = dst;
            part += ".part";
            {
                std::ofstream f(part, std::ios::binary);
                good = f && f.write((const char*)w->data(), (std::streamsize)w->size()).good();
            }
            if (good) fs::rename(part, dst, ec);
            if (!good || ec) failed++, printf("  %s: could not be written\n", inner.c_str());
            if (++total % 1000 == 0) printf("  %llu files written\n", (unsigned long long)total), fflush(stdout);
        }
#ifdef _WIN32
        CloseHandle(h);
#else
        close(h);
#endif
    }
    printf("\nDone: %s (%llu files written now, %llu failed)\n", out_root.string().c_str(), (unsigned long long)total, (unsigned long long)failed);
    printf("To mod a file: copy it to mods\\<your mod name>\\cpk\\<pack>\\<same path> and edit the copy.\n");
    return failed ? 1 : 0;
}

HLE_FN(fs_QueryRomCache, "_ZN2nn2fs22QueryMountRomCacheSizeEPj") { st32(c->r[0], 0x1000); c->r[0] = 0; }
HLE_FN(fs_MountRom, "_ZN2nn2fs8MountRomEPKcPvj") {
    std::string name = gstr(c->r[0]);
    {
        std::lock_guard<std::mutex> l(g_fs_lock);
        g_mounts[name] = rom_roots();
    }
    log("fs: mount %s: -> romfs", name.c_str());
    c->r[0] = 0;
}
HLE_FN(fs_MountSave, "_ZN2nn2fs13MountSaveDataEPKcRKNS_7account3UidE") {
    std::string name = gstr(c->r[0]);
    // NX_SAVE_DIR: test runs use their own copy (replays pick the slot the cursor starts on: system.bin's last slot)
    fs::path p = getenv("NX_SAVE_DIR") ? fs::path(getenv("NX_SAVE_DIR")) : fs::path(g_data_dir) / "save";
    fs::create_directories(p);
    {
        std::lock_guard<std::mutex> l(g_fs_lock);
        g_mounts[name] = {p};
    }
    log("fs: mount %s: -> save", name.c_str());
    c->r[0] = 0;
}
HLE_FN(fs_EnsureSave, "_ZN2nn2fs14EnsureSaveDataERKNS_7account3UidE") { c->r[0] = 0; }
HLE_FN(fs_Commit, "_ZN2nn2fs6CommitEPKc") { c->r[0] = 0; }
HLE_FN(fs_Unmount, "_ZN2nn2fs7UnmountEPKc") {
    std::lock_guard<std::mutex> l(g_fs_lock);
    g_mounts.erase(gstr(c->r[0]));
}
HLE_FN(fs_EnableCache, "_ZN2nn2fs25EnableGlobalFileDataCacheEPvj") { c->r[0] = 0; }
HLE_FN(fs_DisableCache, "_ZN2nn2fs26DisableGlobalFileDataCacheEv") {}

HLE_FN(fs_OpenFile, "_ZN2nn2fs8OpenFileEPNS0_10FileHandleEPKci") {
    fs::path p;
    if (!host_path(c->r[1], p)) { c->r[0] = RES_PATH_NOT_FOUND; return; }
    uint32_t mode = c->r[2];
    DWORD access = (mode & 1 ? GENERIC_READ : 0) | (mode & 6 ? GENERIC_WRITE : 0);
#ifdef _WIN32
    HANDLE h = CreateFileW(p.c_str(), access, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING, 0, nullptr);
#else
    FileH h = f_open(p, access);
#endif
    if (h == k_bad_file) {
        LOGV("fs: open %s: not found", p.string().c_str());
        c->r[0] = RES_PATH_NOT_FOUND;
        return;
    }
    // loose-file mods: a read-only CPK from the rom mount may be served as a virtual CPK
    std::shared_ptr<VCpk> v;
    if (mode == 1 && p.extension() == ".cpk") v = vcpk_for(p, h);
    std::lock_guard<std::mutex> l(g_fs_lock);
    uint32_t id = g_next++;
    g_files[id] = {h, v};
    st32(c->r[0], id);
    LOGV("fs: open %s -> %u", p.string().c_str(), id);
    c->r[0] = 0;
}
static FileH file(uint32_t id, std::shared_ptr<VCpk>* v = nullptr) {
    std::lock_guard<std::mutex> l(g_fs_lock);
    auto it = g_files.find(id);
    if (it == g_files.end()) return k_bad_file;
    if (v) *v = it->second.v;
    return it->second.h;
}
struct ReadTimer {  // file read counters of the slow load report (kernel.cpp)
    const std::chrono::steady_clock::time_point t0 = std::chrono::steady_clock::now();
    const uint32_t size;
    explicit ReadTimer(uint32_t n) : size(n) { g_rd_busy++; }
    ~ReadTimer() {
        const uint64_t us = (uint64_t)std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now() - t0).count();
        g_rd_busy--, g_rd_n++, g_rd_bytes += size, g_rd_us += us;
        uint64_t m = g_rd_max_us;
        while (us > m && !g_rd_max_us.compare_exchange_weak(m, us)) {}
    }
};
static uint32_t do_read(uint32_t id, uint64_t off, uint32_t buf, uint32_t size, uint32_t* got) {
    ReadTimer rt_(size);
    // debug NX_FS_DELAY_MS=n: each read waits n ms (slow storage: map loads take seconds, #32 swap-during-load race)
    static const int delay = getenv("NX_FS_DELAY_MS") ? atoi(getenv("NX_FS_DELAY_MS")) : 0;
    static const int after = getenv("NX_FS_DELAY_AFTER") ? atoi(getenv("NX_FS_DELAY_AFTER")) : 0;  // seconds from the first read
    static const auto t0 = std::chrono::steady_clock::now();
    if (delay > 0 && std::chrono::steady_clock::now() - t0 >= std::chrono::seconds(after))
        std::this_thread::sleep_for(std::chrono::milliseconds(delay));
    std::shared_ptr<VCpk> v;
    FileH h = file(id, &v);
    if (h == k_bad_file) return RES_FAIL;
    if (v) return vread(*v, h, off, buf, size, got);
#ifndef _WIN32
    // straight into guest memory; a write-watched page (memory.cpp) makes the kernel return EFAULT instead of
    // faulting, so the rest then goes through a bounce buffer (written by the CPU: the watch sees it)
    uint32_t n = 0;
    while (n < size) {
        ssize_t r = pread(h, GPTR(buf + n), size - n, (off_t)(off + n));
        if (r > 0) { n += (uint32_t)r; continue; }
        if (r == 0) break;
        if (errno == EINTR) continue;
        if (errno != EFAULT) return RES_FAIL;
        std::vector<uint8_t> tmp(std::min<uint32_t>(size - n, 4u << 20));
        r = pread(h, tmp.data(), tmp.size(), (off_t)(off + n));
        if (r < 0) return RES_FAIL;
        if (r == 0) break;
        memcpy(GPTR(buf + n), tmp.data(), (size_t)r);
        n += (uint32_t)r;
    }
    *got = n;
    LOGV("fs: read %u off %llx size %x -> %x", id, (unsigned long long)off, size, n);
    return 0;
#else
    OVERLAPPED o{};
    o.Offset = (DWORD)off;
    o.OffsetHigh = (DWORD)(off >> 32);
    DWORD n = 0;
    if (!ReadFile(h, GPTR(buf), size, &n, &o) && GetLastError() != ERROR_HANDLE_EOF) return RES_FAIL;
    *got = n;
    LOGV("fs: read %u off %llx size %x -> %lx", id, (unsigned long long)off, size, n);
    return 0;
#endif
}
HLE_FN(fs_ReadFile, "_ZN2nn2fs8ReadFileENS0_10FileHandleExPvj") {  // (h r0, off r2:r3, buf [sp], size [sp+4])
    uint32_t got;
    c->r[0] = do_read(c->r[0], (uint64_t)c->r[3] << 32 | c->r[2], arg(c, 4), arg(c, 5), &got);
}
HLE_FN(fs_ReadFile2, "_ZN2nn2fs8ReadFileEPjNS0_10FileHandleExPvj") {  // (out r0, h r1, off r2:r3, buf, size)
    uint32_t got = 0, out = c->r[0];
    c->r[0] = do_read(c->r[1], (uint64_t)c->r[3] << 32 | c->r[2], arg(c, 4), arg(c, 5), &got);
    if (out) st32(out, got);
}
HLE_FN(fs_WriteFile, "_ZN2nn2fs9WriteFileENS0_10FileHandleExPKvjRKNS0_11WriteOptionE") {
    FileH h = file(c->r[0]);
    uint64_t off = (uint64_t)c->r[3] << 32 | c->r[2];
#ifdef _WIN32
    OVERLAPPED o{};
    o.Offset = (DWORD)off;
    o.OffsetHigh = (DWORD)(off >> 32);
    DWORD n;
    c->r[0] = WriteFile(h, GPTR(arg(c, 4)), arg(c, 5), &n, &o) ? 0 : RES_FAIL;
#else
    const uint32_t buf = arg(c, 4), size = arg(c, 5);
    uint32_t n = 0;
    while (n < size) {
        ssize_t r = pwrite(h, GPTR(buf + n), size - n, (off_t)(off + n));
        if (r < 0 && errno == EINTR) continue;
        if (r <= 0) break;
        n += (uint32_t)r;
    }
    c->r[0] = n == size ? 0 : RES_FAIL;
#endif
}
#ifdef _WIN32
HLE_FN(fs_FlushFile, "_ZN2nn2fs9FlushFileENS0_10FileHandleE") { FlushFileBuffers(file(c->r[0])); c->r[0] = 0; }
HLE_FN(fs_GetSize, "_ZN2nn2fs11GetFileSizeEPxNS0_10FileHandleE") {
    LARGE_INTEGER sz{};
    std::shared_ptr<VCpk> v;
    GetFileSizeEx(file(c->r[1], &v), &sz);
    st64(c->r[0], v ? v->size : (uint64_t)sz.QuadPart);
    c->r[0] = 0;
}
HLE_FN(fs_SetSize, "_ZN2nn2fs11SetFileSizeENS0_10FileHandleEx") {
    HANDLE h = file(c->r[0]);
    FILE_END_OF_FILE_INFO e;
    e.EndOfFile.QuadPart = (LONGLONG)((uint64_t)c->r[3] << 32 | c->r[2]);
    c->r[0] = SetFileInformationByHandle(h, FileEndOfFileInfo, &e, sizeof e) ? 0 : RES_FAIL;
}
#else
HLE_FN(fs_FlushFile, "_ZN2nn2fs9FlushFileENS0_10FileHandleE") { fsync(file(c->r[0])); c->r[0] = 0; }
HLE_FN(fs_GetSize, "_ZN2nn2fs11GetFileSizeEPxNS0_10FileHandleE") {
    struct stat st{};
    std::shared_ptr<VCpk> v;
    fstat(file(c->r[1], &v), &st);
    st64(c->r[0], v ? v->size : (uint64_t)st.st_size);
    c->r[0] = 0;
}
HLE_FN(fs_SetSize, "_ZN2nn2fs11SetFileSizeENS0_10FileHandleEx") {
    c->r[0] = ftruncate(file(c->r[0]), (off_t)((uint64_t)c->r[3] << 32 | c->r[2])) == 0 ? 0 : RES_FAIL;
}
#endif
HLE_FN(fs_CloseFile, "_ZN2nn2fs9CloseFileENS0_10FileHandleE") {
    std::lock_guard<std::mutex> l(g_fs_lock);
    auto it = g_files.find(c->r[0]);
#ifdef _WIN32
    if (it != g_files.end()) { CloseHandle(it->second.h); g_files.erase(it); }
#else
    if (it != g_files.end()) { close(it->second.h); g_files.erase(it); }
#endif
}
HLE_FN(fs_CreateFile, "_ZN2nn2fs10CreateFileEPKcx") {  // (path r0, size r2:r3)
    LOGV("fs: create %s size %x", gstr(c->r[0]).c_str(), c->r[2]);
    fs::path p;
    if (!host_path(c->r[0], p)) { c->r[0] = RES_PATH_NOT_FOUND; return; }
    if (fs::exists(p)) { c->r[0] = RES_PATH_EXISTS; return; }
#ifdef _WIN32
    HANDLE h = CreateFileW(p.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_NEW, 0, nullptr);
    if (h == INVALID_HANDLE_VALUE) { c->r[0] = RES_PATH_NOT_FOUND; return; }
    FILE_END_OF_FILE_INFO e;
    e.EndOfFile.QuadPart = (LONGLONG)((uint64_t)c->r[3] << 32 | c->r[2]);
    SetFileInformationByHandle(h, FileEndOfFileInfo, &e, sizeof e);
    CloseHandle(h);
#else
    int h = open(p.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0666);
    if (h < 0) { c->r[0] = RES_PATH_NOT_FOUND; return; }
    if (ftruncate(h, (off_t)((uint64_t)c->r[3] << 32 | c->r[2]))) log("fs: create %s: cannot set the size", p.string().c_str());
    close(h);
#endif
    c->r[0] = 0;
}
HLE_FN(fs_DeleteFile, "_ZN2nn2fs10DeleteFileEPKc") {
    LOGV("fs: delete %s", gstr(c->r[0]).c_str());
    fs::path p;
    std::error_code ec;
    c->r[0] = host_path(c->r[0], p) && fs::remove(p, ec) ? 0 : RES_PATH_NOT_FOUND;
}
HLE_FN(fs_RenameFile, "_ZN2nn2fs10RenameFileEPKcS2_") {
    fs::path a, b;
    std::error_code ec;
    if (!host_path(c->r[0], a) || !host_path(c->r[1], b)) { c->r[0] = RES_PATH_NOT_FOUND; return; }
    fs::rename(a, b, ec);
    c->r[0] = ec ? RES_PATH_NOT_FOUND : 0;
}
HLE_FN(fs_EntryType, "_ZN2nn2fs12GetEntryTypeEPNS0_18DirectoryEntryTypeEPKc") {
    LOGV("fs: entry type %s", gstr(c->r[1]).c_str());
    fs::path p;
    std::error_code ec;
    if (!host_path(c->r[1], p) || !fs::exists(p, ec)) { c->r[0] = RES_PATH_NOT_FOUND; return; }
    st32(c->r[0], fs::is_directory(p) ? 0 : 1);
    c->r[0] = 0;
}
HLE_FN(fs_OpenDir, "_ZN2nn2fs13OpenDirectoryEPNS0_15DirectoryHandleEPKci") {
    LOGV("fs: open dir %s mode %u", gstr(c->r[1]).c_str(), c->r[2]);
    fs::path p;
    std::error_code ec;
    if (!host_path(c->r[1], p) || !fs::is_directory(p, ec)) { c->r[0] = RES_PATH_NOT_FOUND; return; }
    Dir d;
    uint32_t mode = c->r[2];
    for (auto& e : fs::directory_iterator(p))
        if ((e.is_directory() && (mode & 1)) || (!e.is_directory() && (mode & 2))) d.ents.push_back(e);
    std::lock_guard<std::mutex> l(g_fs_lock);
    uint32_t id = g_next++;
    g_dirs[id] = std::move(d);
    st32(c->r[0], id);
    c->r[0] = 0;
}
HLE_FN(fs_ReadDir, "_ZN2nn2fs13ReadDirectoryEPxPNS0_14DirectoryEntryENS0_15DirectoryHandleEx") {
    // (out count r0, entries r1, handle r2, max count [sp] as int64)
    uint32_t out = c->r[0], ents = c->r[1];
    int64_t max = (int64_t)ld64(c->r[13]);
    std::lock_guard<std::mutex> l(g_fs_lock);
    Dir& d = g_dirs[c->r[2]];
    int64_t n = 0;
    for (; n < max && d.pos < d.ents.size(); n++, d.pos++) {
        uint32_t e = ents + (uint32_t)n * 0x310;  // DirectoryEntry: name[769], type @0x304, size @0x308
        memset(GPTR(e), 0, 0x310);
        auto u8 = d.ents[d.pos].path().filename().u8string();
        std::string name((const char*)u8.data(), u8.size());
        memcpy(GPTR(e), name.data(), std::min<size_t>(name.size(), 768));
        bool dir = d.ents[d.pos].is_directory();
        st8(e + 0x304, dir ? 0 : 1);
        st64(e + 0x308, dir ? 0 : (uint64_t)d.ents[d.pos].file_size());
    }
    st64(out, (uint64_t)n);
    c->r[0] = 0;
}
HLE_FN(fs_DirCount, "_ZN2nn2fs22GetDirectoryEntryCountEPxNS0_15DirectoryHandleE") {
    std::lock_guard<std::mutex> l(g_fs_lock);
    st64(c->r[0], g_dirs[c->r[1]].ents.size());
    c->r[0] = 0;
}
HLE_FN(fs_CloseDir, "_ZN2nn2fs14CloseDirectoryENS0_15DirectoryHandleE") {
    std::lock_guard<std::mutex> l(g_fs_lock);
    g_dirs.erase(c->r[0]);
}
