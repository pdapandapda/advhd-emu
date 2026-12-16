#pragma once
#include <cstdint>
#include <string>
#include <vector>

// ---------------------------------------------------------------------------
// PNA package (PNAP / PNAS variant)
//   0x00 "PNAP" | u32 tableSize | u32 canvasW | u32 canvasH | u32 layerCount
//   0x14: layerCount x 40-byte records
//         <u32 u0> <i32 layerId> <i32 x> <i32 y> <i32 w> <i32 h> <i32 reserved>
//         <f64 opacity> <u32 dataSize>
//   data: layerCount PNG blobs concatenated in record order (only size > 0)
// ---------------------------------------------------------------------------
struct PnaLayer {
    int index = 0;
    int u0 = 0;
    int id = -1;
    int x = 0, y = 0, w = 0, h = 0;
    int reserved = 0;
    double opacity = 1.0;
    uint32_t size = 0;
    std::vector<uint8_t> png;
};

struct PnaFile {
    std::string magic;
    uint32_t canvasW = 0, canvasH = 0;
    std::vector<PnaLayer> layers;
    const PnaLayer *findById(int id) const
    {
        for (auto &l : layers)
            if (l.id == id && !l.png.empty()) return &l;
        return nullptr;
    }
};

bool parsePna(const std::vector<uint8_t> &data, PnaFile &out);
