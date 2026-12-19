#pragma once
#include <cstdint>
#include <string>

// ---------------------------------------------------------------------------
// Native AdvHD save format support ("savedata" layout, UKMC snapshots)
//
// File layout (Yukan madam club / Empress, as produced by the original
// AdvHD_CN.exe):
//   <dataDir>/savedata/
//     Save000            775-byte global small-state snapshot
//     Save000Favorite    4 bytes (slot favourites bitmap, 0)
//     Save000GS          4 bytes
//     MessageFlag.dat    per-script read-message bitmap (empty in normal play)
//     SaveNNN.dat        save slot: a chain of "UKMC" snapshot blocks,
//                        block 0 = current state, following blocks = history
//     SaveNNN.png        slot thumbnail
//     QuickSaveNNN.dat/.png   quick save slots
//     AutoSaveNNN.dat/.png    auto save slots
//
// A UKMC snapshot block starts with:
//   +0x00 "UKMC"            +0x04 u32 tick        +0x08 12 zero bytes
//   +0x14 u32 textLen       +0x18 UTF-16LE dialogue text (textLen code units)
//   G = 0x18 + 2*textLen    object graph starts at G
//   The first 0x3b9 bytes of the object graph are a fixed layout that is
//   identical in every snapshot written by the engine.  At G+0x3b9 sits the
//   script cursor: u32 ws2 instruction offset, G+0x3bd = 0, G+0x3c1 = length
//   of the current script name (UTF-16LE), G+0x3c5 = script name.
//
// The emulator writes the same container, header, cursor and a structurally
// complete object-graph tail; its own VM state is kept in a sidecar file
// (<save>.aemu) so the UKMC block itself stays native.  Real saves written by
// the original engine are parsed for their header text, thumbnail and script
// cursor so they can be loaded directly (legacy emulator saves with an
// embedded "AEMU" section are still accepted).
// ---------------------------------------------------------------------------

namespace nativesave {

struct SaveFile {
    std::string path;
    bool exists = false;
    bool native = false;    // UKMC format
    bool legacy = false;    // old advhd-emu text save
    bool hasState = false;  // emulator "AEMU" payload present
    long long mtime = 0;
    uint32_t tick = 0;
    uint32_t textLen = 0;
    std::string text;       // header dialogue text (UTF-8)
    std::string script;     // current script name (may be empty)
    uint32_t pc = 0;        // ws2 offset of next instruction after message
    std::string state;      // embedded/legacy emulator state text
    int blocks = 0;         // number of UKMC blocks visible in the file
};

std::string savedataDir(const std::string &dataDir);
// e.g. 0 -> "Save001", 100 -> "QuickSave001", 105 -> "AutoSave001"
std::string slotStem(int slot);
std::string slotDatPath(const std::string &dataDir, int slot);
std::string slotPngPath(const std::string &dataDir, int slot);
std::string resumeDatPath(const std::string &dataDir);
std::string resumePngPath(const std::string &dataDir);
std::string selectDatPath(const std::string &dataDir);
std::string save000Path(const std::string &dataDir);

// Global persistent flag bitmap stored at the start of Save000: the first
// 375 bytes are the boolean bitmap for global flag ids 1000..3999 (bit i =
// byte[i>>3] & (1<<(i&7)) for flag 1000+i); the remaining 400 bytes hold the
// global float-variable array (preserved untouched).  Total file size 775.
// write preserves the 400-byte float area and the 775-byte size atomically.
constexpr size_t kSave000FlagBytes = 375;
bool readSave000Bitmap(const std::string &dataDir, uint8_t *bitmap);
bool writeSave000Bitmap(const std::string &dataDir, const uint8_t *bitmap);

// Create savedata/ and the companion global files (Save000, ...).
void ensureBaseFiles(const std::string &dataDir);
// Convert old saves/slot_NN.sav (+png) files into savedata/ native files.
void migrateLegacySaves(const std::string &dataDir);

// Parse a .dat file.  Accepts native UKMC saves, emulator saves with an AEMU
// payload, real engine saves, and old advhd-emu text saves.
// needState=false skips reading the emulator state sidecar / embedded AEMU
// payload (slot metadata queries only need the header text and cursor).
bool parseSaveFile(const std::string &path, SaveFile &out, bool needState = true);

// Build a UKMC snapshot block for the emulator's own state.
std::string buildBlock(const std::string &stateText, const std::string &displayText,
                       const std::string &script, uint32_t pc, uint32_t tick);

// Write a native save file (one UKMC block) plus the <path>.aemu sidecar.
bool writeSave(const std::string &path, const std::string &stateText,
               const std::string &displayText, const std::string &script, uint32_t pc, uint32_t tick);

// Returns the emulator VM state text for a save file (either its embedded
// payload or a state synthesized from a real engine snapshot's script cursor).
bool loadStateText(const std::string &path, std::string &stateText, std::string &err, SaveFile *info = nullptr);

// Turn a real engine snapshot into an advhd-emu state text.
bool synthesizeState(const SaveFile &sf, std::string &out);

// Current tick value for newly written snapshots.
uint32_t nowTick();

} // namespace nativesave
