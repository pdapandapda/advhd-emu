#include "pna.h"
#include "util.h"

#include <cstring>

bool parsePna(const std::vector<uint8_t> &data, PnaFile &out)
{
    out = PnaFile();
    if (data.size() < 0x14) return false;
    out.magic.assign((const char *)data.data(), 4);
    if (out.magic != "PNAP" && out.magic != "PNAS") return false;

    auto rd32 = [&](size_t off) -> uint32_t {
        uint32_t v;
        memcpy(&v, data.data() + off, 4);
        return v;
    };
    auto rd32s = [&](size_t off) -> int32_t {
        int32_t v;
        memcpy(&v, data.data() + off, 4);
        return v;
    };

    uint32_t layerCount = rd32(12);
    out.canvasW = rd32(4);
    out.canvasH = rd32(8);
    // The header's 2nd u32 is "table size" in some variants and the canvas
    // dimensions are stored differently; detect the standard layout:
    //   PNAP: [4..8]=tablesize, [8..12]=w, [12..16]=h, [16..20]=count
    // Real layout (verified against SYS_Title.pna):
    //   magic, u32 tableSize, u32 w, u32 h, u32 count  -> w at 8, h at 12, count at 16
    out.canvasW = rd32(8);
    out.canvasH = rd32(12);
    layerCount = rd32(16);

    if (layerCount > 100000) return false;
    size_t recStart = 0x14;
    size_t recEnd = recStart + (size_t)layerCount * 40;
    if (recEnd > data.size()) return false;

    struct Raw {
        int u0, id, x, y, w, h, reserved;
        double opacity;
        uint32_t size;
    };
    std::vector<Raw> raws(layerCount);
    for (uint32_t i = 0; i < layerCount; ++i) {
        size_t o = recStart + (size_t)i * 40;
        Raw r;
        r.u0 = rd32s(o + 0);
        r.id = rd32s(o + 4);
        r.x = rd32s(o + 8);
        r.y = rd32s(o + 12);
        r.w = rd32s(o + 16);
        r.h = rd32s(o + 20);
        r.reserved = rd32s(o + 24);
        memcpy(&r.opacity, data.data() + o + 28, 8);
        r.size = rd32(o + 36);
        raws[i] = r;
    }
    size_t pos = recEnd;
    out.layers.reserve(layerCount);
    for (uint32_t i = 0; i < layerCount; ++i) {
        PnaLayer l;
        l.index = (int)i;
        l.u0 = raws[i].u0;
        l.id = raws[i].id;
        l.x = raws[i].x;
        l.y = raws[i].y;
        l.w = raws[i].w;
        l.h = raws[i].h;
        l.reserved = raws[i].reserved;
        l.opacity = raws[i].opacity;
        l.size = raws[i].size;
        if (l.size > 0) {
            if (pos + l.size > data.size()) return false;
            l.png.assign(data.begin() + pos, data.begin() + pos + l.size);
            pos += l.size;
        }
        out.layers.push_back(std::move(l));
    }
    return true;
}
