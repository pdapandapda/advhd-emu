#include "nativesave.h"
#include "nativesave_tpl.h"
#include "config.h"
#include "../core/util.h"

#include <cstdio>
#include <cstring>
#include <ctime>
#include <vector>

namespace nativesave {
namespace {

constexpr uint32_t kFixedAreaSize = 0x3b9;
constexpr uint32_t kPcRel = 0x3b9;

uint32_t rd32(const std::string &s, size_t off)
{
    if (off + 4 > s.size()) return 0;
    const unsigned char *p = (const unsigned char *)s.data() + off;
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

void put32(std::string &s, uint32_t v)
{
    s.push_back((char)(v & 0xff));
    s.push_back((char)((v >> 8) & 0xff));
    s.push_back((char)((v >> 16) & 0xff));
    s.push_back((char)((v >> 24) & 0xff));
}

void appendUtf16(std::string &out, const std::string &utf8)
{
    auto put16 = [&](uint32_t u) {
        out.push_back((char)(u & 0xff));
        out.push_back((char)((u >> 8) & 0xff));
    };
    for (size_t i = 0; i < utf8.size();) {
        uint32_t cp = nextUtf8(utf8, i);
        if (cp <= 0xFFFF) {
            put16(cp);
        } else {
            cp -= 0x10000;
            put16(0xD800 + (cp >> 10));
            put16(0xDC00 + (cp & 0x3FF));
        }
    }
}

std::string utf16Bytes(const std::string &utf8)
{
    std::string tmp;
    appendUtf16(tmp, utf8);
    return tmp;
}

bool isPlausibleScript(const std::string &s)
{
    if (s.empty() || s.size() > 64) return false;
    for (unsigned char c : s) {
        if (!((c >= '0' && c <= '9') || (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || c == '_' ||
              c == '.' || c == '-'))
            return false;
    }
    return true;
}

std::string escField(const std::string &s)
{
    std::string o;
    for (char c : s) {
        switch (c) {
        case '\\': o += "\\\\"; break;
        case '\n': o += "\\n"; break;
        case '\r': o += "\\r"; break;
        case '\t': o += "\\t"; break;
        default: o.push_back(c); break;
        }
    }
    return o;
}

std::string unescField(const std::string &s)
{
    std::string o;
    for (size_t i = 0; i < s.size(); ++i) {
        if (s[i] == '\\' && i + 1 < s.size()) {
            char c = s[++i];
            if (c == 'n') o.push_back('\n');
            else if (c == 'r') o.push_back('\r');
            else if (c == 't') o.push_back('\t');
            else o.push_back(c);
        } else {
            o.push_back(s[i]);
        }
    }
    return o;
}

// Parse block header at `off`; returns false if it does not look like a
// snapshot block.
bool parseBlockHeader(const std::string &data, size_t off, uint32_t &tick, uint32_t &textLen, std::string &text)
{
    if (off + 0x18 > data.size()) return false;
    if (memcmp(data.data() + off, "UKMC", 4) != 0) return false;
    tick = rd32(data, off + 4);
    for (size_t i = 8; i < 0x14; ++i)
        if (data[off + i] != 0) return false;
    textLen = rd32(data, off + 0x14);
    if (textLen > 8192) return false;
    if (off + 0x18 + (size_t)textLen * 2 > data.size()) return false;
    text = utf16leToUtf8((const uint8_t *)data.data() + off + 0x18, (size_t)textLen * 2);
    return true;
}

void parseLegacyText(const std::string &data, SaveFile &out)
{
    out.legacy = true;
    out.hasState = true;
    out.state = data;
    size_t p = 0;
    std::string lastFrame;
    std::string msgText;
    bool first = true;
    while (p < data.size()) {
        size_t e = data.find('\n', p);
        if (e == std::string::npos) e = data.size();
        std::string line = data.substr(p, e - p);
        if (!line.empty() && line.back() == '\r') line.pop_back();
        p = e + 1;
        if (first) {
            first = false;
            continue;
        }
        size_t eq = line.find('=');
        if (eq == std::string::npos) continue;
        std::string k = line.substr(0, eq), v = line.substr(eq + 1);
        if (k == "frame") lastFrame = v;
        else if (k == "msgText") msgText = unescField(v);
    }
    if (!lastFrame.empty()) {
        size_t bar = lastFrame.find('|');
        if (bar != std::string::npos) {
            out.script = unescField(lastFrame.substr(0, bar));
            out.pc = (uint32_t)strtoul(lastFrame.substr(bar + 1).c_str(), nullptr, 10);
        }
    }
    out.text = msgText;
}

void extractCursor(const std::string &data, size_t G, SaveFile &out)
{
    if (G + 0x3c5 > data.size()) return;
    uint32_t pcField = rd32(data, G + kPcRel);
    uint32_t zero = rd32(data, G + kPcRel + 4);
    uint32_t slen = rd32(data, G + kPcRel + 8);
    if (zero != 0 || pcField >= 0x10000000u) return;
    if (slen == 0 || slen > 64) return;
    if (G + 0x3c5 + (size_t)slen * 2 > data.size()) return;
    std::string script =
        utf16leToUtf8((const uint8_t *)data.data() + G + 0x3c5, (size_t)slen * 2);
    if (!isPlausibleScript(script)) return;
    out.script = script;
    out.pc = pcField;
}

} // namespace

std::string savedataDir(const std::string &dataDir) { return dataDir + "/savedata"; }

std::string slotStem(int slot)
{
    char buf[64];
    if (slot >= 0 && slot < kNormalSlotCount) {
        snprintf(buf, sizeof(buf), "Save%03d", slot + 1);
    } else if (slot >= kQuickSlotBase && slot < kQuickSlotBase + kQuickSlotCount) {
        snprintf(buf, sizeof(buf), "QuickSave%03d", slot - kQuickSlotBase + 1);
    } else if (slot >= kAutoSlotBase && slot < kAutoSlotBase + kAutoSlotCount) {
        snprintf(buf, sizeof(buf), "AutoSave%03d", slot - kAutoSlotBase + 1);
    } else {
        snprintf(buf, sizeof(buf), "Save%03d", slot + 1);
    }
    return buf;
}

std::string slotDatPath(const std::string &dataDir, int slot)
{
    return savedataDir(dataDir) + "/" + slotStem(slot) + ".dat";
}

std::string slotPngPath(const std::string &dataDir, int slot)
{
    return savedataDir(dataDir) + "/" + slotStem(slot) + ".png";
}

std::string resumeDatPath(const std::string &dataDir) { return savedataDir(dataDir) + "/Resume.dat"; }
std::string resumePngPath(const std::string &dataDir) { return savedataDir(dataDir) + "/Resume.png"; }
std::string selectDatPath(const std::string &dataDir) { return savedataDir(dataDir) + "/SelectSave.dat"; }
std::string save000Path(const std::string &dataDir) { return savedataDir(dataDir) + "/Save000"; }

namespace {
constexpr size_t kSave000Size = sizeof(nativesave_tpl::kSave000);
constexpr size_t kSave000Bitmap = kSave000FlagBytes;   // 375 bytes = 3000 flags
} // namespace

bool readSave000Bitmap(const std::string &dataDir, uint8_t *bitmap)
{
    if (!bitmap) return false;
    std::string data;
    if (!readWholeFile(save000Path(dataDir), data) || data.size() < kSave000Size) return false;
    memcpy(bitmap, data.data(), kSave000Bitmap);
    return true;
}

bool writeSave000Bitmap(const std::string &dataDir, const uint8_t *bitmap)
{
    if (!bitmap) return false;
    ensureBaseFiles(dataDir);
    std::string p = save000Path(dataDir);
    std::string old;
    bool haveOld = readWholeFile(p, old);
    std::string out(kSave000Size, '\0');
    if (haveOld && old.size() >= kSave000Size)
        memcpy(&out[0], old.data(), kSave000Size);
    else
        memcpy(&out[0], nativesave_tpl::kSave000, kSave000Size);
    memcpy(&out[0], bitmap, kSave000Bitmap);
    if (haveOld && old.size() == out.size() && memcmp(old.data(), out.data(), out.size()) == 0) return true;
    std::string tmp = p + ".tmp";
    if (!writeWholeFile(tmp, out)) return false;
    if (rename(tmp.c_str(), p.c_str()) != 0) {
        remove(tmp.c_str());
        return false;
    }
    return true;
}

uint32_t nowTick()
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint32_t)((uint64_t)ts.tv_sec * 1000ull + (uint64_t)ts.tv_nsec / 1000000ull);
}

void ensureBaseFiles(const std::string &dataDir)
{
    std::string dir = savedataDir(dataDir);
    ensureDir(dataDir);
    ensureDir(dir);
    std::string p = dir + "/Save000";
    if (!fileExists(p)) writeWholeFile(p, std::string((const char *)nativesave_tpl::kSave000, sizeof(nativesave_tpl::kSave000)));
    p = dir + "/Save000Favorite";
    if (!fileExists(p)) writeWholeFile(p, std::string(4, '\0'));
    p = dir + "/Save000GS";
    if (!fileExists(p)) writeWholeFile(p, std::string(4, '\0'));
    p = dir + "/MessageFlag.dat";
    if (!fileExists(p)) writeWholeFile(p, std::string());
}

std::string buildBlock(const std::string &stateText, const std::string &displayText,
                       const std::string &script, uint32_t pc, uint32_t tick)
{
    std::string text16 = utf16Bytes(displayText);
    size_t units = text16.size() / 2;
    std::string b;
    b.reserve(0x18 + text16.size() + kFixedAreaSize + 0x40 + script.size() + stateText.size() + 16);
    b.append("UKMC", 4);
    put32(b, tick);
    b.append(12, '\0');
    put32(b, (uint32_t)units);
    b.append(text16);
    // fixed object-graph area (same layout as the original engine)
    b.append((const char *)nativesave_tpl::kSnapshotFixed, sizeof(nativesave_tpl::kSnapshotFixed));
    // script cursor area (matches the engine: u32 pc, u32 zero, wstring script)
    put32(b, pc);
    put32(b, 0);
    std::string script16 = utf16Bytes(script);
    put32(b, (uint32_t)(script16.size() / 2));
    b.append(script16);
    // Scene-dependent tail of the object graph, in the same layout the engine
    // writes after the cursor.  (The emulator's own VM state lives in a
    // sidecar file so the UKMC block itself stays structurally native.)
    b.append((const char *)nativesave_tpl::kSnapshotTail, sizeof(nativesave_tpl::kSnapshotTail));
    (void)stateText;
    return b;
}

bool writeSave(const std::string &path, const std::string &stateText,
               const std::string &displayText, const std::string &script, uint32_t pc, uint32_t tick)
{
    std::string dir = path.substr(0, path.find_last_of('/'));
    if (!dir.empty()) ensureDir(dir);
    std::string block = buildBlock(stateText, displayText, script, pc, tick);
    std::string tmp = path + ".tmp";
    if (!writeWholeFile(tmp, block)) return false;
    if (rename(tmp.c_str(), path.c_str()) != 0) {
        remove(tmp.c_str());
        return false;
    }
    invalidateSlotMetaPath(path);
    // Emulator VM state is stored next to the save (<file>.aemu) instead of
    // inside the native UKMC block.
    std::string sidecar = path + ".aemu";
    std::string stmp = sidecar + ".tmp";
    if (!stateText.empty() && stateText.compare(0, 15, "ADVHD-EMU-SAVE ") == 0) {
        if (writeWholeFile(stmp, stateText) && rename(stmp.c_str(), sidecar.c_str()) == 0) return true;
        remove(stmp.c_str());
        return false;
    }
    remove(sidecar.c_str());
    return true;
}

bool parseSaveFile(const std::string &path, SaveFile &out, bool needState)
{
    out = SaveFile();
    out.path = path;
    std::string data;
    if (!readWholeFile(path, data)) return false;
    out.exists = true;
    out.mtime = fileMTime(path);

    if (data.size() >= 8 && data.compare(0, 4, "UKMC") == 0) {
        out.native = true;
        if (!parseBlockHeader(data, 0, out.tick, out.textLen, out.text)) return false;
        size_t G = 0x18 + (size_t)out.textLen * 2;
        extractCursor(data, G, out);
        // Look for the emulator payload right after the script name, or scan
        // the early part of the block otherwise.
        size_t scanFrom = G + 0x3c1;
        if (!out.script.empty()) scanFrom = G + 0x3c5 + out.script.size() * 2;
        // 1) sidecar VM state written by the emulator
        if (needState) {
            std::string sidecar, sdata;
            if (readWholeFile(path + ".aemu", sdata) &&
                sdata.compare(0, 15, "ADVHD-EMU-SAVE ") == 0) {
                out.hasState = true;
                out.state = sdata;
            }
        }
        // 2) legacy emulator saves that embedded state inside the block
        if (needState && !out.hasState) {
            size_t pos = std::string::npos;
            if (scanFrom + 8 <= data.size() && data.compare(scanFrom, 4, "AEMU") == 0) {
                pos = scanFrom;
            } else {
                size_t limit = G + 0x10000;
                if (limit > data.size()) limit = data.size();
                pos = data.find("AEMU", G);
                if (pos == std::string::npos || pos >= limit + 4) pos = std::string::npos;
            }
            if (pos != std::string::npos && pos + 8 <= data.size()) {
                uint32_t len = rd32(data, pos + 4);
                if ((size_t)len <= data.size() - (pos + 8)) {
                    std::string payload = data.substr(pos + 8, len);
                    if (payload.compare(0, 15, "ADVHD-EMU-SAVE ") == 0) {
                        out.hasState = true;
                        out.state = payload;
                    }
                }
            }
        }
        // Count visible snapshot blocks (UKMC chains in plain files; real
        // compressed saves only expose block 0 in the raw prefix).
        int blocks = 0;
        size_t p = 0;
        while (needState && p + 0x18 <= data.size()) {
            size_t q = data.find("UKMC", p);
            if (q == std::string::npos) break;
            uint32_t t, l;
            std::string s;
            if (parseBlockHeader(data, q, t, l, s)) {
                ++blocks;
                p = q + 4;
            } else {
                p = q + 4;
            }
        }
        out.blocks = blocks > 0 ? blocks : 1;
        return true;
    }
    if (data.compare(0, 15, "ADVHD-EMU-SAVE ") == 0) {
        parseLegacyText(data, out);
        return true;
    }
    return false;
}

bool synthesizeState(const SaveFile &sf, std::string &out)
{
    if (!sf.native || sf.script.empty()) return false;
    out = "ADVHD-EMU-SAVE 1\n";
    out += "script=" + escField(sf.script) + "\n";
    out += "frames=1\n";
    out += "frame=" + escField(sf.script) + "|" + std::to_string(sf.pc) + "\n";
    out += "msgId=0\n";
    out += "msgText=" + escField(sf.text) + "\n";
    return true;
}

bool loadStateText(const std::string &path, std::string &stateText, std::string &err, SaveFile *info)
{
    SaveFile sf;
    if (!parseSaveFile(path, sf)) {
        err = "not a recognized save file";
        return false;
    }
    if (info) *info = sf;
    if (sf.hasState) {
        stateText = sf.state;
        return true;
    }
    if (sf.native && synthesizeState(sf, stateText)) return true;
    err = "unsupported save data";
    return false;
}

void migrateLegacySaves(const std::string &dataDir)
{
    ensureBaseFiles(dataDir);
    std::string oldDir = dataDir + "/saves";
    auto convert = [&](const std::string &src, const std::string &dstDat, const std::string &dstPng,
                       const std::string &srcPng) {
        if (!fileExists(src) || fileExists(dstDat)) return;
        SaveFile sf;
        if (!parseSaveFile(src, sf)) return;
        if (!writeSave(dstDat, sf.state, sf.text, sf.script, sf.pc, nowTick())) return;
        if (fileExists(srcPng) && !fileExists(dstPng)) copyFile(srcPng, dstPng);
        logf("save", "migrated legacy save %s -> %s", src.c_str(), dstDat.c_str());
    };
    for (int slot = 0; slot < kSaveSlotCount; ++slot) {
        char old[64];
        snprintf(old, sizeof(old), "/slot_%02d.sav", slot);
        char oldPng[64];
        snprintf(oldPng, sizeof(oldPng), "/slot_%02d.png", slot);
        convert(oldDir + old, slotDatPath(dataDir, slot), slotPngPath(dataDir, slot), oldDir + oldPng);
    }
    convert(oldDir + "/resume.sav", resumeDatPath(dataDir), resumePngPath(dataDir), oldDir + "/resume.png");
    convert(oldDir + "/select.sav", selectDatPath(dataDir), selectDatPath(dataDir) + ".png", "");
}

} // namespace nativesave
