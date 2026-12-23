#include "config.h"
#include <unordered_map>
#include "nativesave.h"

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <sys/stat.h>
#include <unistd.h>
#include <vector>

bool fileExists(const std::string &path)
{
    struct stat st;
    return stat(path.c_str(), &st) == 0;
}

long long fileMTime(const std::string &path)
{
    struct stat st;
    if (stat(path.c_str(), &st) != 0) return 0;
    return (long long)st.st_mtime;
}

std::string pathJoin(const std::string &a, const std::string &b)
{
    if (a.empty()) return b;
    if (b.empty()) return a;
    if (a.back() == '/') return a + b;
    return a + "/" + b;
}

bool ensureDir(const std::string &path)
{
    if (path.empty()) return false;
    std::string cur;
    size_t i = 0;
    if (path[0] == '/') {
        cur = "/";
        i = 1;
    } else {
        // libnx fsdev path such as "sdmc:/switch/...": the device root itself
        // cannot be created, start creating below it.
        size_t colon = path.find(':');
        if (colon != std::string::npos && colon + 1 < path.size() && path[colon + 1] == '/') {
            cur = path.substr(0, colon + 2);
            i = colon + 2;
        }
    }
    while (i <= path.size()) {
        size_t j = path.find('/', i);
        std::string part = path.substr(i, j == std::string::npos ? std::string::npos : j - i);
        if (!part.empty()) {
            if (cur.empty()) cur = part;
            else if (cur.back() == '/') cur += part;
            else cur += "/" + part;
            if (mkdir(cur.c_str(), 0755) != 0) {
                struct stat st;
                if (stat(cur.c_str(), &st) != 0 || !S_ISDIR(st.st_mode)) return false;
            }
        }
        if (j == std::string::npos) break;
        i = j + 1;
    }
    return true;
}

std::string resolveDataDir(const std::string &gameDir, const std::string &overrideDir)
{
    if (!overrideDir.empty()) {
        ensureDir(overrideDir);
        ensureDir(overrideDir + "/savedata");
        return overrideDir;
    }
    // Default: keep saves/config inside the game folder (the original engine
    // layout: <gameDir>/savedata/SaveNNN.dat ...), so each game is portable
    // and stores its saves alongside the game files.  Fall back to the XDG
    // data directory only when the game folder is not writable.
    {
        std::string dir = gameDir;
        while (!dir.empty() && dir.back() == '/') dir.pop_back();
        if (!dir.empty() && ensureDir(dir) && ensureDir(dir + "/savedata")) {
            ensureDir(dir + "/saves");
            return dir;
        }
    }
    std::string base;
#ifdef __SWITCH__
    base = "sdmc:/switch/advhd-emu/data";
#else
    const char *xdg = getenv("XDG_DATA_HOME");
    if (xdg && *xdg) {
        base = xdg;
    } else {
        const char *home = getenv("HOME");
        base = std::string(home && *home ? home : ".") + "/.local/share";
    }
#endif
    std::string name = gameDir;
    while (!name.empty() && name.back() == '/') name.pop_back();
    size_t sl = name.find_last_of('/');
    if (sl != std::string::npos) name = name.substr(sl + 1);
    if (name.empty()) name = "game";
    std::string dir = base + "/advhd-emu/" + name;
    ensureDir(dir);
    ensureDir(dir + "/saves");
    ensureDir(dir + "/savedata");
    return dir;
}

// Saves live in <dataDir>/savedata/ using the original engine's file layout
// (SaveNNN.dat / SaveNNN.png / QuickSaveNNN.* / AutoSaveNNN.* / Save000 ...).
std::string slotSavePath(const std::string &dataDir, int slot) { return nativesave::slotDatPath(dataDir, slot); }
std::string slotShotPath(const std::string &dataDir, int slot) { return nativesave::slotPngPath(dataDir, slot); }
std::string resumeSavePath(const std::string &dataDir) { return nativesave::resumeDatPath(dataDir); }
std::string resumeShotPath(const std::string &dataDir) { return nativesave::resumePngPath(dataDir); }
std::string selectSavePath(const std::string &dataDir) { return nativesave::selectDatPath(dataDir); }

bool readWholeFile(const std::string &path, std::string &out)
{
    out.clear();
    FILE *f = fopen(path.c_str(), "rb");
    if (!f) return false;
    fseek(f, 0, SEEK_END);
    long sz = ftell(f);
    fseek(f, 0, SEEK_SET);
    if (sz < 0) { fclose(f); return false; }
    out.resize((size_t)sz);
    size_t rd = sz > 0 ? fread(&out[0], 1, (size_t)sz, f) : 0;
    fclose(f);
    out.resize(rd);
    return true;
}

bool writeWholeFile(const std::string &path, const std::string &data)
{
    FILE *f = fopen(path.c_str(), "wb");
    if (!f) return false;
    size_t wr = data.empty() ? 0 : fwrite(data.data(), 1, data.size(), f);
    bool ok = wr == data.size();
    if (fflush(f) != 0) ok = false;
#ifdef __SWITCH__
    // libnx fclose() flushes its fsdev buffer; fsync() makes sure the SD card
    // write actually completed before we report success.
    if (fsync(fileno(f)) != 0) ok = false;
#endif
    if (fclose(f) != 0) ok = false;
    return ok;
}

bool replaceWholeFile(const std::string &path, const std::string &data)
{
    std::string tmp = path + ".tmp";
    if (!writeWholeFile(tmp, data)) {
        remove(tmp.c_str());
        return false;
    }
#ifdef __SWITCH__
    // Horizon fsFsRenameFile fails when the destination exists; remove first
    // and fall back to a direct overwrite if rename still does not go through.
    remove(path.c_str());
    if (rename(tmp.c_str(), path.c_str()) == 0) return true;
    remove(tmp.c_str());
    return writeWholeFile(path, data);
#else
    if (rename(tmp.c_str(), path.c_str()) == 0) return true;
    remove(tmp.c_str());
    return false;
#endif
}

bool copyFile(const std::string &src, const std::string &dst)
{
    std::string data;
    if (!readWholeFile(src, data)) return false;
    return writeWholeFile(dst, data);
}

// ---------------------------------------------------------------------------
// UserConfig
// ---------------------------------------------------------------------------
bool UserConfig::load(const std::string &path)
{
    std::string text;
    if (!readWholeFile(path, text)) return false;
    size_t pos = 0;
    while (pos < text.size()) {
        size_t eol = text.find('\n', pos);
        if (eol == std::string::npos) eol = text.size();
        std::string line = text.substr(pos, eol - pos);
        pos = eol + 1;
        while (!line.empty() && (line.back() == '\r' || line.back() == ' ')) line.pop_back();
        size_t eq = line.find('=');
        if (eq == std::string::npos) continue;
        std::string k = line.substr(0, eq);
        std::string v = line.substr(eq + 1);
        if (k == "textSpeed") textSpeed = atoi(v.c_str());
        else if (k == "bgmVolume") bgmVolume = atoi(v.c_str());
        else if (k == "seVolume") seVolume = atoi(v.c_str());
        else if (k == "voiceVolume") voiceVolume = atoi(v.c_str());
        else if (k == "autoDelayCs") autoDelayCs = atoi(v.c_str());
        else if (k == "fullscreen") fullscreen = atoi(v.c_str()) != 0;
        else if (k == "skipUnread") skipUnread = atoi(v.c_str()) != 0;
        else if (k == "renderer") {
            if (v == "auto" || v == "opengl" || v == "opengles" || v == "opengles2" || v == "opengles3" || v == "software") renderer = v;
        }
    }
    if (textSpeed < 10) textSpeed = 10;
    if (textSpeed > 240) textSpeed = 240;
    if (bgmVolume < 0) bgmVolume = 0;
    if (bgmVolume > 100) bgmVolume = 100;
    if (seVolume < 0) seVolume = 0;
    if (seVolume > 100) seVolume = 100;
    if (voiceVolume < 0) voiceVolume = 0;
    if (voiceVolume > 100) voiceVolume = 100;
    if (autoDelayCs < 4) autoDelayCs = 4;
    if (autoDelayCs > 60) autoDelayCs = 60;
    return true;
}

bool UserConfig::save(const std::string &path) const
{
    char buf[256];
    std::string text;
    text += "textSpeed=" + std::to_string(textSpeed) + "\n";
    text += "bgmVolume=" + std::to_string(bgmVolume) + "\n";
    text += "seVolume=" + std::to_string(seVolume) + "\n";
    text += "voiceVolume=" + std::to_string(voiceVolume) + "\n";
    text += "autoDelayCs=" + std::to_string(autoDelayCs) + "\n";
    text += "fullscreen=" + std::to_string(fullscreen ? 1 : 0) + "\n";
    text += "skipUnread=" + std::to_string(skipUnread ? 1 : 0) + "\n";
    text += "renderer=" + (renderer.empty() ? std::string("auto") : renderer) + "\n";
    (void)buf;
    return writeWholeFile(path, text);
}

// ---------------------------------------------------------------------------
// save slot metadata
// ---------------------------------------------------------------------------
namespace {
struct SlotMetaCacheEntry {
    long long mtime = 0;
    long long size = 0;
    SaveSlotMeta meta;
};
std::unordered_map<std::string, SlotMetaCacheEntry> g_slotMetaCache;
} // namespace

void invalidateSlotMetaPath(const std::string &path)
{
    g_slotMetaCache.erase(path);
}

SaveSlotMeta readSlotMeta(const std::string &dataDir, int slot)
{
    SaveSlotMeta m;
    m.slot = slot;
    std::string path = slotSavePath(dataDir, slot);
    struct stat st;
    if (stat(path.c_str(), &st) != 0) {
        g_slotMetaCache.erase(path);
        m.exists = false;
        return m;
    }
    auto it = g_slotMetaCache.find(path);
    if (it != g_slotMetaCache.end() && it->second.mtime == (long long)st.st_mtime &&
        it->second.size == (long long)st.st_size) {
        SaveSlotMeta cached = it->second.meta;
        cached.slot = slot;
        cached.hasShot = fileExists(slotShotPath(dataDir, slot));
        return cached;
    }
    nativesave::SaveFile sf;
    if (!nativesave::parseSaveFile(path, sf, false)) {
        g_slotMetaCache.erase(path);
        m.exists = false;
        return m;
    }
    m.exists = true;
    m.mtime = sf.mtime;
    m.hasShot = fileExists(slotShotPath(dataDir, slot));
    m.script = sf.script;
    m.summary = sf.text;
    m.speaker = sf.text;
    g_slotMetaCache[path] = { (long long)st.st_mtime, (long long)st.st_size, m };
    return m;
}

std::string formatSlotTime(long long mtime)
{
    if (mtime <= 0) return std::string();
    time_t t = (time_t)mtime;
    struct tm tmv;
    localtime_r(&t, &tmv);
    char buf[64];
    strftime(buf, sizeof(buf), "%Y-%m-%d %H:%M", &tmv);
    return buf;
}
