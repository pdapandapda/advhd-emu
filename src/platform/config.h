#pragma once
#include <string>

// ---------------------------------------------------------------------------
// Persistent user settings + save-slot management (platform side)
// ---------------------------------------------------------------------------

struct UserConfig {
    int textSpeed = 60;      // typewriter speed, characters per second (10..240)
    int bgmVolume = 90;      // 0..100
    int seVolume = 85;       // 0..100
    int voiceVolume = 100;   // 0..100
    int autoDelayCs = 12;    // autoplay delay in 1/100 s (4..60)
    bool fullscreen = false;
    bool skipUnread = true;
    std::string renderer = "auto"; // auto | opengles3 | opengles2 | opengles | opengl | software

    bool load(const std::string &path);
    bool save(const std::string &path) const;
};

struct SaveSlotMeta {
    int slot = -1;
    bool exists = false;
    bool hasShot = false;
    std::string script;
    std::string speaker;
    std::string summary;
    std::string bgm;
    long long mtime = 0;
};

// Save slot map (matches the game script):
//   normal save slots : 1..100 -> internal 0..99
//   quick save slots  : 1..5   -> internal 100..104
//   auto  save slots  : 1..5   -> internal 105..109
constexpr int kNormalSlotCount = 100;
constexpr int kQuickSlotBase = 100;
constexpr int kAutoSlotBase = 105;
constexpr int kQuickSlotCount = 5;
constexpr int kAutoSlotCount = 5;
constexpr int kSaveSlotCount = kNormalSlotCount + kQuickSlotCount + kAutoSlotCount;

// $XDG_DATA_HOME/advhd-emu/<game basename> or ~/.local/share/advhd-emu/<game basename>
std::string resolveDataDir(const std::string &gameDir, const std::string &overrideDir);
bool ensureDir(const std::string &path);
std::string pathJoin(const std::string &a, const std::string &b);

std::string slotSavePath(const std::string &dataDir, int slot);
std::string slotShotPath(const std::string &dataDir, int slot);
std::string resumeSavePath(const std::string &dataDir);
std::string resumeShotPath(const std::string &dataDir);
// "Return to previous choice" checkpoint, refreshed each time a choice menu is shown
std::string selectSavePath(const std::string &dataDir);

bool readWholeFile(const std::string &path, std::string &out);
bool writeWholeFile(const std::string &path, const std::string &data);
// tmp 文件 + rename 覆盖；Switch 上先 remove 目标（Horizon 不允许 rename 覆盖），
// 失败时退回直接覆盖写入。
bool replaceWholeFile(const std::string &path, const std::string &data);
bool copyFile(const std::string &src, const std::string &dst);
bool fileExists(const std::string &path);
long long fileMTime(const std::string &path);

SaveSlotMeta readSlotMeta(const std::string &dataDir, int slot);
// Drop the cached metadata for a save file (called when a save is rewritten).
void invalidateSlotMetaPath(const std::string &path);
std::string formatSlotTime(long long mtime);
