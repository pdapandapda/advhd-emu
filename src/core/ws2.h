#pragma once
#include <cstdint>
#include <string>
#include <vector>
#include <unordered_map>

// ---------------------------------------------------------------------------
// WS2 script bytecode (AdvHD 2.11, UTF-16LE inline strings)
// Decoded instruction with named operand slots.  Every opcode that exists in
// the corpus is decoded with the exact byte length; unknown opcodes abort.
// ---------------------------------------------------------------------------
struct ChoiceEntry {
    uint16_t id = 0;
    std::string text;
    uint8_t op[4] = {0, 0, 0, 0};
    uint32_t jumpPtr = 0;
    std::string target;
};

struct Instr {
    uint32_t off = 0;
    uint8_t op = 0;

    int mode = 0;            // Condition / LayerConfig / MoveBackground ...
    uint32_t gid = 0;        // variable / flag id (also SetTimer... not used)
    float fval = 0.f;        // Condition value / LayerConfig value / SetTimer value
    uint32_t ptrA = 0, ptrB = 0;   // jump targets
    float f1 = 0, f2 = 0, f3 = 0, f4 = 0, f5 = 0, f6 = 0;
    uint32_t u1 = 0, u2 = 0, u3 = 0;
    uint8_t b[8] = {0, 0, 0, 0, 0, 0, 0, 0};
    std::string s1, s2, s3;

    std::vector<uint16_t> frames;          // 0x39
    std::vector<ChoiceEntry> choices;      // 0x0f
    std::vector<std::string> names;        // 0x3f
};

struct Script {
    std::string name;
    std::vector<Instr> code;
    std::unordered_map<uint32_t, size_t> offToIndex;

    size_t indexOf(uint32_t off) const
    {
        auto it = offToIndex.find(off);
        return it == offToIndex.end() ? code.size() : it->second;
    }
};

// raw: de-obfuscated script bytes.  Leading zero bytes are skipped.
bool decodeWs2(const std::vector<uint8_t> &raw, Script &out, std::string &err, bool utf16 = true);

// Apply an AdvHD language overlay (.lng): <u32 count><u16 sizes[count]>
// followed by count XOR-0x2A UTF-16LE strings.  The strings replace, in code
// order, every DisplayMessage text and every ShowChoice option text.
bool applyLngOverlay(const std::vector<uint8_t> &raw, Script &out, std::string &err);

// human readable one-instruction text (for --dump-script)
std::string disasmInstr(const Instr &in);
