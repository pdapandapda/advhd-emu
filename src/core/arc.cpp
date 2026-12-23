#include "arc.h"
#include "util.h"
#include "ws2.h"

#include <algorithm>
#include <cstdlib>
#include <limits.h>

#include <cstring>
#include <dirent.h>
#include <fcntl.h>
#ifndef __SWITCH__
#include <sys/mman.h>
#else
#ifndef MAP_FAILED
#define MAP_FAILED ((void *) -1)
#endif
#endif
#include <sys/stat.h>
#include <unistd.h>

// ---------------------------------------------------------------------------
// ArcArchive
// ---------------------------------------------------------------------------
ArcArchive::~ArcArchive()
{
#ifdef __SWITCH__
    if (fp_) std::fclose(fp_);
    fp_ = nullptr;
#else
    if (data_ && data_ != MAP_FAILED) munmap(data_, size_);
#endif
}

bool ArcArchive::open(const std::string &path)
{
    path_ = path;
    size_t slash = path.find_last_of('/');
    baseName_ = lowerAscii(slash == std::string::npos ? path : path.substr(slash + 1));

    uint32_t count = 0;
    uint32_t indexSize = 0;
    uint64_t dataStart = 0;
    std::vector<uint8_t> indexBytes;
    const uint8_t *idx = nullptr;

#ifdef __SWITCH__
    // newlib has no mmap(): read only header + index and keep the file open so
    // multi-hundred-MB voice/bgm archives are not loaded into RAM up front.
    FILE *fp = std::fopen(path.c_str(), "rb");
    if (!fp) return false;
    std::setvbuf(fp, nullptr, _IOFBF, 64 * 1024);
    if (std::fseek(fp, 0, SEEK_END) != 0) { std::fclose(fp); return false; }
    long fsz = std::ftell(fp);
    if (fsz < 8 || std::fseek(fp, 0, SEEK_SET) != 0) { std::fclose(fp); return false; }
    size_ = (size_t)fsz;
    uint8_t hdr[8] = {};
    if (std::fread(hdr, 1, sizeof(hdr), fp) != sizeof(hdr)) { std::fclose(fp); return false; }
    memcpy(&count, hdr, 4);
    memcpy(&indexSize, hdr + 4, 4);
    dataStart = 8ull + indexSize;
    if (dataStart > size_ || count > 1000000) {
        logf("arc", "%s: not an AdvHD ARC (count=%u index=%u)", path.c_str(), count, indexSize);
        std::fclose(fp);
        return false;
    }
    indexBytes.resize(indexSize);
    if (indexSize && std::fread(indexBytes.data(), 1, indexSize, fp) != indexSize) {
        logf("arc", "%s: failed to read index", path.c_str());
        std::fclose(fp);
        return false;
    }
    fp_ = fp;
    idx = indexBytes.data();
#else
    int fd = ::open(path.c_str(), O_RDONLY);
    if (fd < 0) return false;
    struct stat st;
    if (fstat(fd, &st) != 0 || st.st_size < 8) {
        ::close(fd);
        return false;
    }
    size_ = (size_t)st.st_size;
    void *p = mmap(nullptr, size_, PROT_READ, MAP_PRIVATE, fd, 0);
    ::close(fd);
    if (p == MAP_FAILED) {
        size_ = 0;
        return false;
    }
    data_ = (uint8_t *)p;
    auto rd32Header = [&](size_t off) -> uint32_t {
        uint32_t v;
        memcpy(&v, data_ + off, 4);
        return v;
    };
    count = rd32Header(0);
    indexSize = rd32Header(4);
    dataStart = 8ull + indexSize;
    if (dataStart > size_ || count > 1000000) {
        logf("arc", "%s: not an AdvHD ARC (count=%u index=%u)", path.c_str(), count, indexSize);
        return false;
    }
    idx = data_ + 8;
#endif

    auto rd32 = [&](size_t off) -> uint32_t {
        uint32_t v;
        memcpy(&v, idx + off, 4);
        return v;
    };

    entries_.reserve(count);
    size_t off = 0;
    bool ok = true;
    for (uint32_t i = 0; i < count; ++i) {
        if (off + 8 > indexSize) { ok = false; break; }
        uint32_t size = rd32(off);
        uint32_t rel = rd32(off + 4);
        off += 8;
        // UTF-16LE name terminated by 00 00
        size_t s = off;
        while (off + 2 <= indexSize && !(idx[off] == 0 && idx[off + 1] == 0)) off += 2;
        if (off + 2 > indexSize) { ok = false; break; }
        std::string name = lowerAscii(utf16leToUtf8(idx + s, off - s));
        off += 2;

        ArcEntry e;
        e.name = name;
        e.offset = dataStart + rel;
        e.size = size;
        if (e.offset + e.size > size_) {
            // tolerate truncated tail entry but do not index it
            e.size = 0;
        }
        entries_.push_back(std::move(e));
    }
    if (!ok) {
        logf("arc", "%s: index table truncated (%u entries parsed)", path.c_str(), (unsigned)entries_.size());
    }
    index_.reserve(entries_.size() * 2);
    for (size_t i = 0; i < entries_.size(); ++i) {
        if (entries_[i].size > 0 || true) index_.emplace(entries_[i].name, i);
    }
    return true;
}

bool ArcArchive::readEntry(const ArcEntry &e, std::vector<uint8_t> &out) const
{
    if (e.size == 0) { out.clear(); return true; }
#ifdef __SWITCH__
    if (!fp_) { out.clear(); return false; }
    if (std::fseek(fp_, (long)e.offset, SEEK_SET) != 0) { out.clear(); return false; }
    out.resize(e.size);
    if (std::fread(out.data(), 1, out.size(), fp_) != out.size()) { out.clear(); return false; }
    return true;
#else
    if (!data_ || e.offset + e.size > size_) { out.clear(); return false; }
    const uint8_t *p = data_ + e.offset;
    out.assign(p, p + e.size);
    return true;
#endif
}

const ArcEntry *ArcArchive::find(const std::string &lowerName) const
{
    auto it = index_.find(lowerName);
    if (it == index_.end()) return nullptr;
    return &entries_[it->second];
}

// ---------------------------------------------------------------------------
// ResourceManager
// ---------------------------------------------------------------------------
bool ResourceManager::init(const std::string &gameDir)
{
    gameDir_ = gameDir;
    if (!gameDir_.empty() && gameDir_.back() == '/') gameDir_.pop_back();

    DIR *d = opendir(gameDir_.c_str());
    if (!d) {
        logf("arc", "cannot open game directory: %s", gameDir_.c_str());
        return false;
    }
    std::vector<std::string> files;
    while (struct dirent *de = readdir(d)) {
        std::string n = de->d_name;
        if (endsWithCI(n, ".arc")) files.push_back(n);
    }
    closedir(d);
    std::sort(files.begin(), files.end());

    for (auto &f : files) {
        auto a = std::make_unique<ArcArchive>();
        std::string full = gameDir_ + "/" + f;
        if (!a->open(full)) continue;
        const ArcArchive *ptr = a.get();
        byName_[a->baseName()] = ptr;
        archiveNames_.push_back(a->baseName());
        archives_.push_back(std::move(a));
    }
    if (archives_.empty()) {
        logf("arc", "no usable .arc archives in %s", gameDir_.c_str());
        return false;
    }
    logf("arc", "loaded %zu archives from %s", archives_.size(), gameDir_.c_str());
    // Optional loose-file overlay next to the game: every file under
    // <gameDir>/patch/ overrides the archive member with the same name.
    addPatchDir(gameDir_ + "/patch");
    return true;
}

static bool patchDirExists(const std::string &dir)
{
    struct stat st;
    return stat(dir.c_str(), &st) == 0 && S_ISDIR(st.st_mode);
}

static void scanPatchDir(const std::string &root, const std::string &rel,
                         std::vector<std::pair<std::string, std::string>> &files, int depth)
{
    if (depth > 8) return;
    std::string dir = rel.empty() ? root : root + "/" + rel;
    DIR *d = opendir(dir.c_str());
    if (!d) return;
    std::vector<std::string> names;
    while (struct dirent *de = readdir(d)) {
        std::string n = de->d_name;
        if (n == "." || n == "..") continue;
        names.push_back(n);
    }
    closedir(d);
    std::sort(names.begin(), names.end());
    for (auto &n : names) {
        std::string childRel = rel.empty() ? n : rel + "/" + n;
        std::string full = dir + "/" + n;
        struct stat st;
        if (stat(full.c_str(), &st) != 0) continue;
        if (S_ISDIR(st.st_mode)) scanPatchDir(root, childRel, files, depth + 1);
        else if (S_ISREG(st.st_mode)) files.push_back({childRel, full});
    }
}

void ResourceManager::addPatchDir(const std::string &dir)
{
    if (dir.empty() || !patchDirExists(dir)) return;
    char resolved[PATH_MAX];
    std::string canon = realpath(dir.c_str(), resolved) ? std::string(resolved) : dir;
    while (canon.size() > 1 && canon.back() == '/') canon.pop_back();
    if (std::find(patchDirs_.begin(), patchDirs_.end(), canon) != patchDirs_.end()) return;
    patchDirs_.push_back(canon);

    std::vector<std::pair<std::string, std::string>> files;
    scanPatchDir(canon, std::string(), files, 0);
    size_t added = 0;
    for (auto &f : files) {
        // Normalize backslashes and lowercase, like archive member names.
        std::string rel = f.first;
        for (auto &c : rel) { if (c == '\\') c = '/'; c = (char)tolower((unsigned char)c); }
        while (!rel.empty() && rel[0] == '/') rel.erase(rel.begin());
        patchFiles_[rel] = f.second;
        size_t slash = rel.find_last_of('/');
        std::string base = slash == std::string::npos ? rel : rel.substr(slash + 1);
        if (!base.empty()) patchFiles_[base] = f.second; // allow flat names / nested folders
        ++added;
    }
    logf("arc", "patch dir %s: %zu files%s", canon.c_str(), added,
         patchDirs_.size() > 1 ? " (highest priority)" : "");

    // Optional character substitution map shipped with the patch.
    std::vector<uint8_t> raw;
    if (readPatchFile("charsub.txt", raw) && !raw.empty()) {
        std::string txt((const char *)raw.data(), raw.size());
        std::vector<std::string> lines;
        size_t pos = 0;
        while (pos <= txt.size()) {
            size_t nl = txt.find('\n', pos);
            std::string line = txt.substr(pos, nl == std::string::npos ? std::string::npos : nl - pos);
            if (!line.empty() && line.back() == '\r') line.pop_back();
            if (!line.empty() && line[0] != '#') lines.push_back(line);
            if (nl == std::string::npos) break;
            pos = nl + 1;
        }
        if (lines.size() >= 2) {
            auto toCps = [](const std::string &u) {
                std::vector<uint32_t> v;
                for (size_t i = 0; i < u.size();) v.push_back(nextUtf8(u, i));
                return v;
            };
            auto src = toCps(lines[0]), dst = toCps(lines[1]);
            if (src.size() == dst.size()) {
                size_t n = 0;
                for (size_t i = 0; i < src.size(); ++i) {
                    if (src[i] != dst[i]) { charSub_[src[i]] = dst[i]; ++n; }
                }
                logf("arc", "char substitution: %zu mappings from %s/charsub.txt", n, canon.c_str());
            } else {
                logf("arc", "charsub.txt in %s ignored: %zu source chars vs %zu target chars",
                     canon.c_str(), src.size(), dst.size());
            }
        }
    }

    // Optional NameTable.txt (localized display names).
    std::vector<uint8_t> ntRaw;
    if (readPatchFile("nametable.txt", ntRaw) && !ntRaw.empty()) {
        std::string txt;
        size_t zeros = 0;
        for (uint8_t b : ntRaw) if (b == 0) ++zeros;
        if (zeros * 4 >= ntRaw.size()) txt = utf16leToUtf8(ntRaw.data(), ntRaw.size());
        else txt.assign((const char *)ntRaw.data(), ntRaw.size());
        if (txt.size() >= 3 && (uint8_t)txt[0] == 0xEF && (uint8_t)txt[1] == 0xBB && (uint8_t)txt[2] == 0xBF)
            txt.erase(0, 3);
        std::vector<std::pair<std::string, std::string>> entries;
        size_t pos = 0;
        while (pos <= txt.size()) {
            size_t nl = txt.find('\n', pos);
            std::string line = txt.substr(pos, nl == std::string::npos ? std::string::npos : nl - pos);
            if (!line.empty() && line.back() == '\r') line.pop_back();
            if (!line.empty() && line[0] != '#') {
                size_t tab = line.find('\t');
                if (tab != std::string::npos) {
                    auto trim = [](std::string x) {
                        size_t a = 0, b = x.size();
                        while (a < b && (x[a] == ' ' || x[a] == '\t')) ++a;
                        while (b > a && (x[b - 1] == ' ' || x[b - 1] == '\t')) --b;
                        return x.substr(a, b - a);
                    };
                    std::string lhs = trim(line.substr(0, tab)), rhs = trim(line.substr(tab + 1));
                    if (!lhs.empty() && !rhs.empty()) entries.push_back({lhs, rhs});
                }
            }
            if (nl == std::string::npos) break;
            pos = nl + 1;
        }
        std::sort(entries.begin(), entries.end(),
                  [](const auto &a, const auto &b) { return a.first.size() > b.first.size(); });
        if (!entries.empty()) {
            nameTable_ = std::move(entries);
            logf("arc", "name table: %zu entries from %s/NameTable.txt", nameTable_.size(), canon.c_str());
        }
    }
}

std::string ResourceManager::applyNameTable(const std::string &utf8) const
{
    if (nameTable_.empty() || utf8.empty()) return utf8;
    std::string out = utf8;
    for (auto &kv : nameTable_) {
        if (kv.first.empty()) continue;
        size_t pos = 0;
        while ((pos = out.find(kv.first, pos)) != std::string::npos) {
            out.replace(pos, kv.first.size(), kv.second);
            pos += kv.second.size();
        }
    }
    return out;
}

std::string ResourceManager::applyCharSub(const std::string &utf8) const
{
    if (charSub_.empty() || utf8.empty()) return utf8;
    std::string out;
    out.reserve(utf8.size());
    for (size_t i = 0; i < utf8.size();) {
        size_t start = i;
        uint32_t cp = nextUtf8(utf8, i);
        auto it = charSub_.find(cp);
        if (it != charSub_.end()) appendUtf8(out, it->second);
        else out.append(utf8, start, i - start);
    }
    return out;
}

bool ResourceManager::readPatchFile(const std::string &name, std::vector<uint8_t> &out) const
{
    if (patchFiles_.empty() || name.empty()) return false;
    std::string key = name;
    for (auto &c : key) { if (c == '\\') c = '/'; c = (char)tolower((unsigned char)c); }
    while (!key.empty() && key[0] == '/') key.erase(key.begin());
    auto it = patchFiles_.find(key);
    if (it == patchFiles_.end()) {
        size_t slash = key.find_last_of('/');
        if (slash != std::string::npos) {
            it = patchFiles_.find(key.substr(slash + 1));
            if (it == patchFiles_.end()) return false;
        } else return false;
    }
    logf("arc", "patch: %s -> %s", key.c_str(), it->second.c_str());
    FILE *f = fopen(it->second.c_str(), "rb");
    if (!f) return false;
    fseek(f, 0, SEEK_END);
    long sz = ftell(f);
    fseek(f, 0, SEEK_SET);
    if (sz < 0) { fclose(f); return false; }
    out.resize((size_t)sz);
    if (sz > 0 && fread(out.data(), 1, (size_t)sz, f) != (size_t)sz) out.clear();
    fclose(f);
    if (out.empty() && sz > 0) return false;
    return true;
}

const ArcArchive *ResourceManager::archive(const std::string &baseLower) const
{
    auto it = byName_.find(baseLower);
    return it == byName_.end() ? nullptr : it->second;
}

void ResourceManager::buildOrder(const std::string &lname, ResKind kind, std::vector<const ArcArchive *> &out) const
{
    out.clear();
    auto add = [&](const char *base) {
        const ArcArchive *a = archive(base);
        if (a && std::find(out.begin(), out.end(), a) == out.end()) out.push_back(a);
    };

    std::vector<std::string> prefs;
    if (kind == ResKind::Script) {
        prefs = {"advhd2.arc", "advhd.arc", "rio.arc", "rio1.arc", "script2.arc", "script.arc"};
    } else if (kind == ResKind::Graphic) {
        if (startsWith(lname, "sys_")) prefs = {"advhd.arc"};
        else if (startsWith(lname, "efmsk_") || startsWith(lname, "layer")) prefs = {"chip1.arc"};
        else if (startsWith(lname, "bg")) prefs = {"chip3.arc"};
        else if (startsWith(lname, "tg")) prefs = {"chip4.arc"};
        else if (startsWith(lname, "fc") || startsWith(lname, "ee0") || startsWith(lname, "ee1") || startsWith(lname, "ev_")) prefs = {"chip5.arc"};
        else if (startsWith(lname, "ee2") || startsWith(lname, "ee3") || startsWith(lname, "ee4")) prefs = {"chip6.arc"};
        else if (startsWith(lname, "day") || startsWith(lname, "ef") || startsWith(lname, "est") ||
                 startsWith(lname, "im") || startsWith(lname, "manpu")) prefs = {"advhd.arc", "chip2.arc"};
        else if (startsWith(lname, "taiken")) prefs = {"graphic.arc"};
        else prefs = {"chip2.arc", "chip3.arc", "chip4.arc", "chip5.arc", "chip6.arc",
                      "graphic.arc", "sysgraphic.arc", "advhd.arc", "chip1.arc"};
    } else if (kind == ResKind::Sound) {
        if (startsWith(lname, "bgm")) prefs = {"bgm.arc"};
        else if (startsWith(lname, "bgv")) prefs = {"se.arc"};
        else if (startsWith(lname, "systemvoice") || startsWith(lname, "configvoice")) prefs = {"sysvoice.arc"};
        else if (startsWith(lname, "se")) prefs = {"se.arc", "se1.arc"};
        else prefs = {"voice.arc", "voice1.arc", "se.arc", "sysvoice.arc", "bgm.arc"};
    }
    // DLC archives (e.g. Script2_DLC1.arc / Rio_DLC2.arc) override their base
    // archive.  Add them before the base in descending DLC number order so the
    // newest DLC wins regardless of alphabetical archive ordering.
    auto addWithDlc = [&](const std::string &base) {
        size_t dot = base.rfind('.');
        std::string stem = dot == std::string::npos ? base : base.substr(0, dot);
        std::vector<std::pair<int, std::string>> dlcs;
        for (auto &up : archives_) {
            const std::string &n = up->baseName();
            if (n.size() <= stem.size() || n.compare(0, stem.size(), stem) != 0) continue;
            if (n.compare(stem.size(), 4, "_dlc") != 0) continue;
            int idx = atoi(n.c_str() + stem.size() + 4);
            dlcs.push_back({idx, n});
        }
        std::sort(dlcs.begin(), dlcs.end(), [](const auto &a, const auto &b) {
            if (a.first != b.first) return a.first > b.first;
            return a.second > b.second;
        });
        for (auto &d : dlcs) add(d.second.c_str());
        add(base.c_str());
    };
    for (auto &p : prefs) addWithDlc(p);
    // fallback: everything else, original arc name order first (advhd, rio, rio1 ...)
    for (auto &up : archives_) {
        const ArcArchive *a = up.get();
        if (std::find(out.begin(), out.end(), a) == out.end()) out.push_back(a);
    }
}

bool ResourceManager::locate(const std::string &name, ResKind kind,
                             const ArcArchive *&arcOut, const ArcEntry *&entOut) const
{
    std::string lname = lowerAscii(name);
    std::vector<const ArcArchive *> order;
    buildOrder(lname, kind, order);
    for (auto *a : order) {
        const ArcEntry *e = a->find(lname);
        if (e) {
            arcOut = a;
            entOut = e;
            return true;
        }
    }
    return false;
}

bool ResourceManager::read(const std::string &name, ResKind kind, std::vector<uint8_t> &out)
{
    // Patch overlay has highest priority (also for optional DLC overrides /
    // plain Lua scripts dropped into the patch folder).
    if (readPatchFile(name, out)) return true;
    const ArcArchive *a = nullptr;
    const ArcEntry *e = nullptr;
    if (locate(name, kind, a, e)) {
        return a->readEntry(*e, out);
    }
    // last resort: plain file inside the game directory (e.g. ED.dat)
    std::string direct = gameDir_ + "/" + name;
    FILE *f = fopen(direct.c_str(), "rb");
    if (f) {
        fseek(f, 0, SEEK_END);
        long sz = ftell(f);
        fseek(f, 0, SEEK_SET);
        if (sz > 0) {
            out.resize((size_t)sz);
            if (fread(out.data(), 1, out.size(), f) != out.size()) out.clear();
        }
        fclose(f);
        return !out.empty();
    }
    return false;
}

bool ResourceManager::readFromArchive(const std::string &arcName, const std::string &name, ResKind fallbackKind,
                                      std::vector<uint8_t> &out)
{
    if (readPatchFile(name, out)) return true;
    if (!arcName.empty() && !name.empty()) {
        std::string base = lowerAscii(arcName);
        size_t slash = base.find_last_of("\\/");
        if (slash != std::string::npos) base = base.substr(slash + 1);
        if (base.size() < 4 || base.substr(base.size() - 4) != ".arc") base += ".arc";
        const ArcArchive *a = archive(base);
        if (a) {
            const ArcEntry *e = a->find(lowerAscii(name));
            if (e) {
                return a->readEntry(*e, out);
            }
        }
    }
    return read(name, fallbackKind, out);
}

bool ResourceManager::readScript(const std::string &name, std::vector<uint8_t> &out, std::string *sourceArc)
{
    std::string n = name;
    if (!endsWithCI(n, ".ws2")) n += ".ws2";
    std::string lname = lowerAscii(n);
    // Patch overlay: accept either the same ROR2-obfuscated form as archive
    // members or an already de-obfuscated WS2 file.  Pick whichever decodes.
    if (!patchFiles_.empty()) {
        std::vector<uint8_t> raw;
        if (readPatchFile(lname, raw) && !raw.empty()) {
            auto valid = [](const std::vector<uint8_t> &b) -> bool {
                if (b.empty()) return false;
                Script sc;
                std::string e;
                return decodeWs2(b, sc, e, true) && e.empty();
            };
            if (valid(raw)) {
                out = std::move(raw);
            } else {
                std::vector<uint8_t> un = raw;
                for (auto &b : un) b = (uint8_t)((b >> 2) | (b << 6));
                if (valid(un)) out = std::move(un);
                else {
                    logf("arc", "patch script %s failed to decode (tried raw and ROR2)", lname.c_str());
                    out = std::move(un);
                }
            }
            if (sourceArc) *sourceArc = "patch";
            return true;
        }
    }
    const ArcArchive *a = nullptr;
    const ArcEntry *e = nullptr;
    if (!locate(lname, ResKind::Script, a, e)) return false;
    if (!a->readEntry(*e, out)) return false;
    // undo ROR2 obfuscation
    for (auto &b : out) b = (uint8_t)((b >> 2) | (b << 6));
    if (sourceArc) *sourceArc = a->baseName();
    return true;
}

bool ResourceManager::exists(const std::string &name, ResKind kind) const
{
    if (!patchFiles_.empty()) {
        std::string key = lowerAscii(name);
        if (patchFiles_.find(key) != patchFiles_.end()) return true;
        size_t slash = key.find_last_of('/');
        if (slash != std::string::npos && patchFiles_.find(key.substr(slash + 1)) != patchFiles_.end()) return true;
    }
    const ArcArchive *a = nullptr;
    const ArcEntry *e = nullptr;
    return locate(name, kind, a, e);
}

std::vector<std::string> ResourceManager::listMembers(const std::string &arcBaseLower) const
{
    std::vector<std::string> out;
    const ArcArchive *a = archive(arcBaseLower);
    if (!a) return out;
    out.reserve(a->entries().size());
    for (auto &e : a->entries()) out.push_back(e.name);
    return out;
}
