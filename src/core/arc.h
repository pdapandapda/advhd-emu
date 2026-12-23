#pragma once
#include <cstdint>
#include <cstdio>
#include <string>
#include <vector>
#include <unordered_map>
#include <memory>

// ---------------------------------------------------------------------------
// AdvHD ARC archive (UTF-16LE member names)
//   header : <u32 count> <u32 indexSize>
//   entries: count x { <u32 size> <u32 relOffset> <UTF-16LE name> 00 00 }
//   data   : starts at 8 + indexSize, offsets are relative to that
// ---------------------------------------------------------------------------
struct ArcEntry {
    std::string name;      // lowercase
    uint64_t offset = 0;   // absolute offset in file
    uint32_t size = 0;
};

class ArcArchive {
public:
    ArcArchive() = default;
    ~ArcArchive();
    ArcArchive(const ArcArchive &) = delete;
    ArcArchive &operator=(const ArcArchive &) = delete;

    bool open(const std::string &path);
    bool readEntry(const ArcEntry &e, std::vector<uint8_t> &out) const;
    const ArcEntry *find(const std::string &lowerName) const;
    const uint8_t *data() const { return data_; }
    size_t dataSize() const { return size_; }
    const std::string &path() const { return path_; }
    const std::string &baseName() const { return baseName_; }   // lowercase file name
    const std::vector<ArcEntry> &entries() const { return entries_; }
    bool contains(const std::string &lowerName) const { return find(lowerName) != nullptr; }

private:
    std::string path_;
    std::string baseName_;
    uint8_t *data_ = nullptr;
    FILE *fp_ = nullptr;
    size_t size_ = 0;
    std::vector<ArcEntry> entries_;
    std::unordered_map<std::string, size_t> index_;
};

// ---------------------------------------------------------------------------
// Resource manager: virtual file system over all archives of the game dir,
// implementing the AdvHD archive dispatch rules (ArcFileName.lua) with a
// global fallback search so that missing Lua files never break a lookup.
// ---------------------------------------------------------------------------
enum class ResKind { Script, Graphic, Sound, Any };

class ResourceManager {
public:
    bool init(const std::string &gameDir);

    // Register a directory whose files override archive members (lowercase
    // path / basename match, e.g. <gameDir>/patch/LegacyGame.lua or
    // <dataDir>/patch/00_SCN002A.ws2).  Directories added later take
    // precedence.  Recursively scans subdirectories; missing dirs are ignored.
    void addPatchDir(const std::string &dir);

    // Find member and return pointer/size inside the mapped archive.
    bool locate(const std::string &name, ResKind kind,
                const ArcArchive *&arcOut, const ArcEntry *&entOut) const;

    // Copy member bytes. Returns empty vector when not found.
    bool read(const std::string &name, ResKind kind, std::vector<uint8_t> &out);

    // Read a member from a specific archive (e.g. "Se1.arc" from ArcFileName.lua),
    // falling back to the normal kind-based lookup when the archive has no such member.
    bool readFromArchive(const std::string &arcName, const std::string &name, ResKind fallbackKind,
                         std::vector<uint8_t> &out);

    // Read a WS2 script and undo the ROR2 byte obfuscation.
    bool readScript(const std::string &name, std::vector<uint8_t> &out, std::string *sourceArc = nullptr);

    bool exists(const std::string &name, ResKind kind) const;

    // All member names of an archive (lowercase), empty when the archive is missing.
    std::vector<std::string> listMembers(const std::string &arcBaseLower) const;

    // Optional per-patch character substitution map loaded from
    // <patch>/charsub.txt: two UTF-8 lines holding equal-length strings
    // (source characters / target characters, 1:1 per codepoint).  Chinese
    // patches for CP932 engines encode simplified characters as rare kanji
    // and normally remap them at draw time; this reproduces that mapping.
    bool hasCharSub() const { return !charSub_.empty(); }
    std::string applyCharSub(const std::string &utf8) const;

    // Optional NameTable.txt (UTF-16LE "source\ttarget" lines) loaded from a
    // patch dir.  Replaces script display-name tokens such as %LFMakise with
    // their localized form.
    std::string applyNameTable(const std::string &utf8) const;

    const std::string &gameDir() const { return gameDir_; }
    const std::vector<std::string> &archiveNames() const { return archiveNames_; }

private:
    std::string gameDir_;
    std::vector<std::unique_ptr<ArcArchive>> archives_;
    std::vector<std::string> archiveNames_;               // lowercase base names in load order
    std::unordered_map<std::string, const ArcArchive *> byName_;

    // patch overlay: normalized member name -> full path on disk
    std::unordered_map<std::string, std::string> patchFiles_;
    std::vector<std::string> patchDirs_;
    std::unordered_map<uint32_t, uint32_t> charSub_;
    std::vector<std::pair<std::string, std::string>> nameTable_; // sorted longest key first

    const ArcArchive *archive(const std::string &baseLower) const;
    void buildOrder(const std::string &lname, ResKind kind, std::vector<const ArcArchive *> &out) const;
    bool readPatchFile(const std::string &name, std::vector<uint8_t> &out) const;
};
