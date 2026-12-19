#include "ws2.h"
#include "util.h"

#include <cstring>
#include <cerrno>
#include <iconv.h>
#include <stdexcept>

namespace {

struct Reader {
    const uint8_t *d = nullptr;
    size_t n = 0;
    size_t p = 0;
    bool utf16 = true;

    void need(size_t k) const
    {
        if (p + k > n) throw std::runtime_error("unexpected eof");
    }
    uint8_t u8()
    {
        need(1);
        return d[p++];
    }
    uint8_t peek() const
    {
        return p < n ? d[p] : 0;
    }
    uint16_t u16()
    {
        need(2);
        uint16_t v = (uint16_t)(d[p] | (d[p + 1] << 8));
        p += 2;
        return v;
    }
    uint32_t u32()
    {
        need(4);
        uint32_t v = (uint32_t)d[p] | ((uint32_t)d[p + 1] << 8) | ((uint32_t)d[p + 2] << 16) | ((uint32_t)d[p + 3] << 24);
        p += 4;
        return v;
    }
    float f32()
    {
        uint32_t v = u32();
        float f;
        memcpy(&f, &v, 4);
        return f;
    }
    void skip(size_t k)
    {
        need(k);
        p += k;
    }
    void bytes(uint8_t *out, size_t k)
    {
        need(k);
        memcpy(out, d + p, k);
        p += k;
    }
    std::string cstr()
    {
        if (utf16) {
            std::string out;
            while (true) {
                need(2);
                uint16_t ch = (uint16_t)(d[p] | (d[p + 1] << 8));
                p += 2;
                if (ch == 0) break;
                if (ch >= 0xD800 && ch <= 0xDBFF) {
                    if (p + 2 > n) throw std::runtime_error("eof in surrogate");
                    uint16_t lo = (uint16_t)(d[p] | (d[p + 1] << 8));
                    if (lo >= 0xDC00 && lo <= 0xDFFF) {
                        p += 2;
                        uint32_t cp = 0x10000 + (((uint32_t)(ch - 0xD800) << 10) | (lo - 0xDC00));
                        appendUtf8(out, cp);
                        continue;
                    }
                }
                appendUtf8(out, ch);
            }
            return out;
        }
        size_t s = p;
        while (true) {
            need(1);
            if (d[p] == 0) break;
            ++p;
        }
        std::string out((const char *)d + s, p - s);
        ++p;
        return out;
    }
};

} // namespace


// ---------------------------------------------------------------------------
// Older AdvHD builds (e.g. SLEEPLESS Nocturne) store WS2 strings as
// single-byte C strings (Shift-JIS or a GBK Chinese patch) and use slightly
// different record padding than the UTF-16LE AdvHD 2.1 scripts.  The argument
// layout is described by the same per-opcode signature table; we transcode
// single-byte chunks into the equivalent UTF-16LE chunk so the regular decoder
// (and the VM) can process them unchanged.
// ---------------------------------------------------------------------------
namespace {
struct Ws2Sig { unsigned char op; const char *codes; };
static const Ws2Sig kWs2Sigs[] = {
    {0x00, ""},
    {0x01, "01544"},
    {0x02, "4"},
    {0x04, "A8"},
    {0x05, ""},
    {0x06, "4"},
    {0x07, "A8"},
    {0x08, "0"},
    {0x09, "015"},
    {0x0a, "15"},
    {0x0b, "10"},
    {0x0c, "1071"},
    {0x0d, "115"},
    {0x0e, "110"},
    {0x0f, "0"},
    {0x11, "6805"},
    {0x12, "680A8"},
    {0x13, ""},
    {0x14, "468680"},
    {0x15, "680"},
    {0x16, "00"},
    {0x17, ""},
    {0x18, "068"},
    {0x19, ""},
    {0x1a, "68"},
    {0x1b, "0"},
    {0x1c, "686810"},
    {0x1d, "1"},
    {0x1e, "68A8551105"},
    {0x1f, "685"},
    {0x20, "6851"},
    {0x21, "68111"},
    {0x22, "680"},
    {0x28, "68A8551101105"},
    {0x29, "685"},
    {0x2a, "6851"},
    {0x2b, "68"},
    {0x2c, "68"},
    {0x2d, "680"},
    {0x2e, ""},
    {0x2f, "6815"},
    {0x30, "685"},
    {0x32, "A8"},
    {0x33, "68A800"},
    {0x34, "68A800"},
    {0x35, "68A8000"},
    {0x36, "68555555500"},
    {0x37, "68"},
    {0x38, "680"},
    {0x39, "680071"},
    {0x3a, "6800"},
    {0x3b, "686811155555555"},
    {0x3c, "68"},
    {0x3d, "1"},
    {0x3e, ""},
    {0x3f, "76"},
    {0x40, "68A80"},
    {0x41, "680"},
    {0x42, "681"},
    {0x43, "68"},
    {0x44, "68680"},
    {0x45, "6815555"},
    {0x46, "68105555"},
    {0x47, "68681005555515"},
    {0x48, "6868100A8"},
    {0x49, "6868A8"},
    {0x4a, "6868"},
    {0x4b, "68115555"},
    {0x4c, "681105555"},
    {0x4d, "686811005555515"},
    {0x4e, "68681100A8"},
    {0x4f, "68681A8"},
    {0x50, "68681"},
    {0x51, "6868150"},
    {0x52, "68685150A8"},
    {0x53, "6868"},
    {0x54, "6868A8"},
    {0x55, "6868"},
    {0x56, "680155555555555055550168168A85"},
    {0x57, "681"},
    {0x58, "6868"},
    {0x59, "68681"},
    {0x5a, "6871"},
    {0x5b, "6810"},
    {0x5c, "68"},
    {0x5d, "68680"},
    {0x5e, "6855"},
    {0x5f, "A8"},
    {0x60, "1111"},
    {0x61, "05555"},
    {0x62, "68"},
    {0x63, "680"},
    {0x64, "0"},
    {0x65, "10550A8"},
    {0x66, "A8"},
    {0x67, "001555550"},
    {0x68, "0"},
    {0x69, "68005555515"},
    {0x6a, "68100A8"},
    {0x6b, "6868"},
    {0x6c, "6855"},
    {0x6d, "6855000"},
    {0x6e, "9868"},
    {0x6f, "98"},
    {0x70, "981"},
    {0x71, ""},
    {0x72, "981198"},
    {0x73, "98981"},
    {0x74, "9898"},
    {0x75, "9868"},
    {0x78, "68A8000"},
    {0x79, "68685"},
    {0x7a, "68A8500A8"},
    {0x7b, "68A8"},
    {0x7c, "68685"},
    {0x7d, "685"},
    {0x7e, "68"},
    {0x7f, "6855555"},
    {0x80, "68"},
    {0x81, "680A8550"},
    {0x82, "68A85"},
    {0x83, "686855"},
    {0x84, "686868515"},
    {0x85, "686805"},
    {0x86, "68555"},
    {0x87, "685"},
    {0x88, "686868515"},
    {0x89, "6855"},
    {0x8a, "6868000"},
    {0x8c, "68A8680068A8"},
    {0x8d, "46868001A8"},
    {0x8e, "46868001A8"},
    {0x8f, "68A8"},
    {0x90, "68"},
    {0x91, ""},
    {0x96, "15555"},
    {0x97, "105555"},
    {0x98, "681005555515"},
    {0x99, "68100A8"},
    {0x9a, ""},
    {0x9b, "68"},
    {0x9c, "68A8"},
    {0x9d, "68"},
    {0x9e, "680"},
    {0x9f, "680"},
    {0xa0, "5555"},
    {0xa1, ""},
    {0xa5, "6855A8A8500"},
    {0xa6, "6811005555515"},
    {0xa7, "681100A8"},
    {0xa8, "686811005555515"},
    {0xa9, "68681100A8"},
    {0xaa, "1005555515"},
    {0xab, "100"},
    {0xac, ""},
    {0xad, "1"},
    {0xae, "681"},
    {0xaf, "115555"},
    {0xb0, "68115555"},
    {0xb4, "68A800"},
    {0xb5, "68680055500A8"},
    {0xb6, "685"},
    {0xb7, "685"},
    {0xb8, "68"},
    {0xb9, "6868"},
    {0xba, "686868"},
    {0xbb, "680"},
    {0xbe, "68A800"},
    {0xbf, "6868"},
    {0xc0, "68680000A8"},
    {0xc1, "68"},
    {0xc2, "686811000"},
    {0xc3, "681168"},
    {0xc8, ""},
    {0xc9, "68681111"},
    {0xca, "6868"},
    {0xcb, "6800"},
    {0xcc, ""},
    {0xcd, "686868686850"},
    {0xce, "0"},
    {0xcf, "68685"},
    {0xd0, "681"},
    {0xd1, "681"},
    {0xd2, "68"},
    {0xd3, "68"},
    {0xd4, "A811"},
    {0xd5, "685"},
    {0xd6, "68A8"},
    {0xdc, "68A8005550"},
    {0xdd, "68555050A8"},
    {0xde, "681555050A8"},
    {0xdf, "68"},
    {0xe0, "681"},
    {0xe6, "44"},
    {0xe7, ""},
    {0xe8, ""},
    {0xe9, "0"},
    {0xf0, "0"},
    {0xf8, ""},
    {0xf9, "0A8"},
    {0xfa, ""},
    {0xfb, "0"},
    {0xfc, "1"},
    {0xfd, ""},
    {0xfe, "68"},
};

static int detectSingleByteEncoding(const std::vector<uint8_t> &d)
{
    // 2 = Shift-JIS (CP932), 1 = GBK/GB18030
    long sjisKana = 0, sjisKanji = 0, gbkCjk = 0;
    for (size_t i = 0; i + 1 < d.size(); ++i) {
        uint8_t a = d[i], b = d[i + 1];
        if ((a == 0x82 && b >= 0xA0 && b <= 0xF1) || (a == 0x83 && b >= 0x40 && b <= 0x96)) ++sjisKana;
        // Shift-JIS kanji: lead 0x81-0x9F (level-1/2 rows); GBK level-1/2 text
        // uses 0xB0-0xF7 leads, so these rows are strong Shift-JIS evidence.
        if (a >= 0x81 && a <= 0x9F && ((b >= 0x40 && b <= 0x7E) || (b >= 0x80 && b <= 0xFC))) ++sjisKanji;
        if (a >= 0xB0 && a <= 0xF7 && b >= 0xA1 && b <= 0xFE) ++gbkCjk;
    }
    // English-localized builds often contain no kana at all, only a few
    // Shift-JIS kanji in resource names (e.g. 麗亜 / 鈴鹿); kana alone is not
    // enough to identify Shift-JIS.
    if (sjisKana >= 3 && sjisKana * 3 > gbkCjk) return 2;
    if (sjisKana * 2 + sjisKanji > gbkCjk * 2) return 2;
    return 1;
}

static bool iconvToUtf16(const std::string &raw, int enc, std::string &out)
{
    if (raw.empty()) { out.clear(); return true; }
    iconv_t cd = iconv_open("UTF-16LE", enc == 2 ? "CP932" : "GB18030");
    if (cd == (iconv_t)-1) return false;
    std::vector<char> buf(raw.size() * 4 + 16);
    char *inp = const_cast<char *>(raw.data());
    size_t inLeft = raw.size();
    char *outp = buf.data();
    size_t outLeft = buf.size();
    size_t rc = iconv(cd, &inp, &inLeft, &outp, &outLeft);
    iconv_close(cd);
    if (rc == (size_t)-1 || inLeft != 0) return false;
    out.assign(buf.data(), buf.size() - outLeft);
    return true;
}

struct Ws2ByteTranscoder {
    const std::vector<uint8_t> &in;
    std::vector<uint8_t> out;
    std::vector<uint32_t> origOffsets; // original single-byte offset of each emitted instruction
    size_t p = 0;
    int enc = 1; // 1 GBK, 2 Shift-JIS
    bool ok = true;
    explicit Ws2ByteTranscoder(const std::vector<uint8_t> &src) : in(src)
    {
        // skip a possible leading zero padding byte when sniffing encoding
        size_t q = 0;
        while (q < in.size() && in[q] == 0) ++q;
        std::vector<uint8_t> sample(in.begin() + q, in.end());
        enc = detectSingleByteEncoding(sample);
    }
    void copyRaw(size_t n)
    {
        if (p + n > in.size()) { ok = false; return; }
        out.insert(out.end(), in.begin() + p, in.begin() + p + n);
        p += n;
    }
    uint8_t takeByte()
    {
        if (p >= in.size()) { ok = false; return 0; }
        uint8_t b = in[p++];
        out.push_back(b);
        return b;
    }
    const char *signature(unsigned char op) const
    {
        for (auto &e : kWs2Sigs) if (e.op == op) return e.codes;
        return nullptr;
    }
    void convertString()
    {
        if (!ok) return;
        size_t start = p;
        while (p < in.size() && in[p] != 0) ++p;
        if (p >= in.size()) { ok = false; return; }
        std::string raw((const char *)&in[start], p - start);
        ++p;
        std::string u16;
        bool conv = iconvToUtf16(raw, enc, u16);
        if (!conv && enc == 1) conv = iconvToUtf16(raw, 2, u16);
        else if (!conv && enc == 2) conv = iconvToUtf16(raw, 1, u16);
        if (!conv) {
            // last resort: widen bytes 1:1 (Latin-1)
            u16.clear();
            for (unsigned char c : raw) { u16.push_back((char)c); u16.push_back(0); }
        }
        out.insert(out.end(), u16.begin(), u16.end());
        out.push_back(0);
        out.push_back(0);
    }
    void convertValue(int tc)
    {
        if (!ok) return;
        switch (tc) {
        case 0: copyRaw(1); break;
        case 1: case 2: copyRaw(2); break;
        case 3: case 4: case 5: copyRaw(4); break;
        case 6: case 9: case 10: convertString(); break;
        case 8: break; // alignment marker, no bytes
        default: ok = false; break;
        }
    }
    bool run()
    {
        while (p < in.size() && in[p] == 0) ++p; // leading zero padding
        while (p < in.size() && ok) {
            uint8_t op = in[p];
            origOffsets.push_back((uint32_t)p);
            if (op == 0x17) {
                // legacy two-byte marker: 0x17 followed by 0x71 (no-op)
                out.push_back(op);
                ++p;
                copyRaw(1);
                continue;
            }
            out.push_back(op);
            ++p;
            if (op == 0xFF) {
                // trailing 8 parameter bytes
                copyRaw(std::min<size_t>(8, in.size() - p));
                p = in.size();
                break;
            }
            if (op == 0x01) { // Condition: operands depend on mode
                if (p >= in.size()) { ok = false; break; }
                uint8_t mode = in[p];
                out.push_back(mode);
                ++p;
                bool hasOperands = (mode == 2 || mode == 128 || mode == 129 || mode == 130 || mode == 192);
                if (!hasOperands && mode == 3 && p < in.size()) {
                    uint8_t nx = in[p];
                    if (nx == 50 || nx == 51 || nx == 125 || nx == 127 || nx == 128) hasOperands = true;
                }
                if (hasOperands) copyRaw(14);
                continue;
            }
            if (op == 0x0F) { // ShowChoice
                if (p >= in.size()) { ok = false; break; }
                uint8_t n = in[p];
                out.push_back(n);
                ++p;
                for (int i = 0; i < n && ok; ++i) {
                    copyRaw(2);           // id
                    convertString();      // text
                    if (p + 4 > in.size()) { ok = false; break; }
                    copyRaw(4);           // op bytes, op[3] is jump op
                    uint8_t opJump = in[p - 1];
                    if (opJump == 6) copyRaw(4);
                    else if (opJump == 7) convertString();
                    else { ok = false; break; }
                }
                continue;
            }
            const char *sig = signature(op);
            if (!sig) { ok = false; break; }
            int i = 0;
            while (sig[i] && ok) {
                int tc = (sig[i] >= 'A') ? (sig[i] - 'A' + 10) : (sig[i] - '0');
                if (tc == 7) {
                    if (p >= in.size()) { ok = false; break; }
                    uint8_t n = in[p];
                    out.push_back(n);
                    ++p;
                    int elem = (sig[i + 1] >= 'A') ? (sig[i + 1] - 'A' + 10) : (sig[i + 1] - '0');
                    for (int k = 0; k < n && ok; ++k) convertValue(elem);
                    i += 2;
                    continue;
                }
                convertValue(tc);
                ++i;
            }
        }
        return ok && !out.empty();
    }
};
} // namespace

static bool decodeWs2Enc(const std::vector<uint8_t> &raw, Script &out, std::string &err, bool utf16)
{
    out.code.clear();
    out.offToIndex.clear();
    Reader r;
    r.d = raw.data();
    r.n = raw.size();
    r.utf16 = utf16;
    while (r.p < r.n && r.d[r.p] == 0) ++r.p;   // leading zero padding (e.g. title.ws2)

    try {
        while (r.p < r.n) {
            Instr in;
            in.off = (uint32_t)r.p;
            in.op = r.u8();
            switch (in.op) {
            case 0x01: {
                in.mode = r.u8();
                bool hasOperands = (in.mode == 2 || in.mode == 128 || in.mode == 129 ||
                                    in.mode == 130 || in.mode == 192);
                if (!hasOperands && in.mode == 3) {
                    uint8_t nx = r.peek();
                    if (nx == 50 || nx == 51 || nx == 125 || nx == 127 || nx == 128) hasOperands = true;
                }
                if (hasOperands) {
                    in.gid = r.u16();
                    in.fval = r.f32();
                    in.ptrA = r.u32();
                    in.ptrB = r.u32();
                }
                break;
            }
            case 0x02:
            case 0x06:
                in.ptrA = r.u32();
                break;
            case 0x04:
            case 0x07:
            case 0x1A:
            case 0x32:
            case 0x37:
            case 0x43:
            case 0x5C:
            case 0x66:
            case 0x6F:
                in.s1 = r.cstr();
                break;
            case 0x05:
            case 0x2E:
            case 0x3E:
            case 0xFD:
                break;
            case 0x08:
            case 0x17:
            case 0x1B:
            case 0x64:
            case 0x68:
            case 0xF0:
            case 0xFB:
                in.b[0] = r.u8();
                break;
            case 0x09:
                in.mode = r.u8();
                in.gid = r.u16();
                in.fval = r.f32();
                break;
            case 0x0A:
                r.skip(22);
                break;
            case 0x0B:
                in.gid = r.u16();
                in.b[0] = r.u8();
                break;
            case 0x0D:
                r.skip(8);
                break;
            case 0x0E:
                r.bytes(in.b, 5);
                break;
            case 0x0F: {
                uint8_t n = r.u8();
                for (int i = 0; i < n; ++i) {
                    ChoiceEntry c;
                    c.id = r.u16();
                    c.text = r.cstr();
                    r.bytes(c.op, 4);
                    if (c.op[3] == 6) {
                        c.jumpPtr = r.u32();
                    } else if (c.op[3] == 7) {
                        c.target = r.cstr();
                    } else {
                        throw std::runtime_error("choice sub-op " + std::to_string(c.op[3]) + " at " + std::to_string(in.off));
                    }
                    in.choices.push_back(std::move(c));
                }
                break;
            }
            case 0x11:
                in.s1 = r.cstr();
                in.b[0] = r.u8();
                in.fval = r.f32();
                break;
            case 0x12:
                in.s1 = r.cstr();
                in.b[0] = r.u8();
                in.s2 = r.cstr(); // secondary timer name (usually empty)
                break;
            case 0x13:
            case 0x00:
            case 0x71:
                break;
            case 0x14:
                in.u1 = r.u32();
                in.s2 = r.cstr();
                in.s1 = r.cstr();
                in.b[0] = r.u8();
                break;
            case 0x15:
                in.s1 = r.cstr();
                in.b[0] = r.u8();
                break;
            case 0x16:
                r.bytes(in.b, 2);
                break;
            case 0x18:
                in.b[0] = r.u8();
                in.s1 = r.cstr();
                break;
            case 0x19:
                r.skip(4);
                break;
            case 0x1C:
                in.s1 = r.cstr();
                in.s2 = r.cstr();
                r.bytes(in.b, 3);
                break;
            case 0x1D:
            case 0x3D:
                r.skip(2);
                break;
            case 0x1E:
                in.s1 = r.cstr();
                in.s2 = r.cstr();
                r.skip(17);
                break;
            case 0x1F:
            case 0x29:
            case 0x30:
                in.s1 = r.cstr();
                in.f1 = r.f32();
                break;
            case 0x20:
                in.s1 = r.cstr();
                in.f1 = r.f32();
                in.u1 = r.u16();
                break;
            case 0x28:
                in.s1 = r.cstr();
                in.s2 = r.cstr();
                in.f1 = r.f32();
                in.f2 = r.f32();
                r.skip(14);
                break;
            case 0x2A:
                in.s1 = r.cstr();
                in.f1 = r.f32();
                r.bytes(in.b, 2);
                break;
            case 0x33:
                // SetBackground: two strings + two flag bytes (AdvHD 2.1 layout)
                in.s1 = r.cstr();
                in.s2 = r.cstr();
                r.bytes(in.b, 2);
                break;
            case 0x4A:
            case 0x53:
            case 0x58:
            case 0x6B:
            case 0x6E:
            case 0x75:
            case 0x7B:
                in.s1 = r.cstr();
                in.s2 = r.cstr();
                break;
            case 0x34:
            case 0x73:
                in.s1 = r.cstr();
                in.s2 = r.cstr();
                r.bytes(in.b, 2);
                break;
            case 0x57:
                in.s1 = r.cstr();
                r.bytes(in.b, 2);
                break;
            case 0x35:
                in.s1 = r.cstr();
                in.s2 = r.cstr();
                r.bytes(in.b, 3);
                break;
            case 0x36:
                in.s1 = r.cstr();
                in.f1 = r.f32(); in.f2 = r.f32(); in.f3 = r.f32(); in.f4 = r.f32();
                r.skip(12);
                r.bytes(in.b, 2);
                break;
            case 0x38:
            case 0x41:
                in.s1 = r.cstr();
                in.b[0] = r.u8();
                break;
            case 0x39:
                in.s1 = r.cstr();
                r.bytes(in.b, 3);
                for (int i = 0; i < in.b[2]; ++i) in.frames.push_back(r.u16());
                break;
            case 0x3A:
            case 0x42:
                in.s1 = r.cstr();
                r.bytes(in.b, 2);
                break;
            case 0x3B:
                in.s1 = r.cstr();
                in.s2 = r.cstr();
                in.u1 = r.u16();
                in.u2 = r.u32();
                in.f1 = r.f32(); in.f2 = r.f32(); in.f3 = r.f32(); in.f4 = r.f32();
                r.skip(16);
                break;
            case 0x3F: {
                uint8_t n = r.u8();
                for (int i = 0; i < n; ++i) in.names.push_back(r.cstr());
                break;
            }
            case 0x40:
                in.s1 = r.cstr();
                in.s2 = r.cstr();
                in.b[0] = r.u8();
                break;
            case 0x44:
                in.s1 = r.cstr();
                in.s2 = r.cstr();
                in.b[0] = r.u8();
                break;
            case 0x45:
                in.s1 = r.cstr();
                r.bytes(in.b, 2);
                in.f1 = r.f32(); in.f2 = r.f32(); in.f3 = r.f32(); in.f4 = r.f32();
                break;
            case 0x46:
                in.s1 = r.cstr();
                in.mode = r.u8();
                in.b[1] = r.u8();
                in.b[2] = r.u8();
                in.f1 = r.f32(); in.f2 = r.f32(); in.f3 = r.f32(); in.f4 = r.f32();
                break;
            case 0x47:
                in.s1 = r.cstr();
                in.s2 = r.cstr();
                r.bytes(in.b, 4);
                in.f1 = r.f32(); in.f2 = r.f32(); in.f3 = r.f32();
                in.f4 = r.f32(); in.f5 = r.f32();
                in.u1 = r.u16();
                in.f6 = r.f32();
                break;
            case 0x48:
                in.s1 = r.cstr();
                in.s2 = r.cstr();
                in.b[0] = r.u8();
                in.b[1] = r.u8();
                in.b[2] = r.u8();
                in.b[3] = r.u8();
                in.s3 = r.cstr();
                break;
            case 0x51:
                in.s1 = r.cstr();
                in.s2 = r.cstr();
                r.skip(7);
                break;
            case 0x52:
                in.s1 = r.cstr();
                in.s2 = r.cstr();
                in.f1 = r.f32();
                r.skip(7);
                in.s3 = r.cstr();
                break;
            case 0x56:
                in.s1 = r.cstr();
                r.skip(7);
                in.f1 = r.f32(); in.f2 = r.f32(); in.f3 = r.f32(); in.f4 = r.f32();
                r.skip(24);
                in.u1 = r.u32(); in.u2 = r.u32(); in.u3 = r.u32();
                r.skip(8);
                in.s2 = r.cstr();
                r.skip(2);
                in.s3 = r.cstr();
                in.names.push_back(r.cstr());
                r.skip(4);
                break;
            case 0x5B:
                in.s1 = r.cstr();
                in.u1 = r.u16();
                in.b[0] = r.u8();
                break;
            case 0x65:
                r.bytes(in.b, 3);
                in.f1 = r.f32();
                in.f2 = r.f32();
                in.b[3] = r.u8();
                in.s3 = r.cstr();
                break;
            case 0x67:
                r.bytes(in.b, 4);
                in.f1 = r.f32(); in.f2 = r.f32(); in.f3 = r.f32(); in.f4 = r.f32(); in.f5 = r.f32();
                in.b[4] = r.u8();
                break;
            case 0x78:
                in.s1 = r.cstr();
                in.s2 = r.cstr();
                r.skip(3);
                break;
            case 0x7A:
                in.s1 = r.cstr();
                in.s2 = r.cstr();
                in.f1 = r.f32();
                r.skip(3);
                break;
            case 0x84:
                in.s1 = r.cstr();
                in.s2 = r.cstr();
                in.s3 = r.cstr();
                in.f1 = r.f32();
                r.skip(2);
                in.f2 = r.f32();
                break;
            case 0x97:
                r.skip(3);
                in.f1 = r.f32(); in.f2 = r.f32(); in.f3 = r.f32(); in.f4 = r.f32();
                break;
            case 0x98:
                in.s1 = r.cstr();
                r.u16(); r.u16();
                in.f1 = r.f32(); in.f2 = r.f32(); in.f3 = r.f32(); in.f4 = r.f32();
                r.skip(8);
                r.u16();
                break;
            case 0x99:
                in.s1 = r.cstr();
                r.u16(); r.u16(); r.u16();
                break;
            case 0xAF:
                r.u32();
                in.f1 = r.f32(); in.f2 = r.f32(); in.f3 = r.f32(); in.f4 = r.f32();
                break;
            case 0xB0:
                in.s1 = r.cstr();
                r.skip(4);
                in.f1 = r.f32(); in.f2 = r.f32(); in.f3 = r.f32(); in.f4 = r.f32();
                break;
            case 0xE6:
                in.ptrA = r.u32();
                in.ptrB = r.u32();
                break;
            case 0xFC:
                r.bytes(in.b, 2);
                break;
            case 0xFF:
                in.u1 = r.u32();
                r.skip(4);
                break;
            default:
                throw std::runtime_error("unknown opcode " + std::to_string((int)in.op) +
                                         " at offset " + std::to_string(in.off));
            }
            out.offToIndex[in.off] = out.code.size();
            out.code.push_back(std::move(in));
        }
    } catch (const std::exception &e) {
        err = e.what();
        out.offToIndex.clear();
        for (size_t i = 0; i < out.code.size(); ++i) out.offToIndex[out.code[i].off] = i;
        return out.code.empty() ? false : true;
    }
    return true;
}

static bool looksLikeUtf16Chunk(const std::vector<uint8_t> &raw)
{
    // AdvHD 2.1 WS2 strings are UTF-16LE: ASCII text shows up as
    // [printable, 0x00] pairs.  Older single-byte chunks (Shift-JIS/GBK) lack
    // those long alternating runs.
    int maxRun = 0;
    double bestRatio = 0.0;
    for (int start = 0; start < 2 && start + 1 < (int)raw.size(); ++start) {
        int cur = 0, pairs = 0;
        for (int i = start; i + 1 < (int)raw.size();) {
            if (raw[i] >= 0x20 && raw[i] < 0x7f && raw[i + 1] == 0) {
                ++cur;
                ++pairs;
                if (cur > maxRun) maxRun = cur;
                i += 2;
            } else {
                cur = 0;
                ++i;
            }
        }
        double ratio = raw.empty() ? 0.0 : (double)pairs / (double)raw.size();
        if (ratio > bestRatio) bestRatio = ratio;
    }
    return maxRun >= 4 || bestRatio >= 0.18;
}

bool decodeWs2(const std::vector<uint8_t> &raw, Script &out, std::string &err, bool utf16)
{
    // Candidate 1: the chunk already in the target 64-bit/UTF-16 layout
    // (AdvHD 2.1).  Candidate 2: older single-byte-string chunk transcoded to
    // UTF-16LE (GBK/Shift-JIS decoded) with jump offsets remapped.
    // decodeWs2Enc fills a fresh Script, so preserve the caller-assigned name
    // (used for save frames and NextFile bookkeeping).
    const std::string keepName = out.name;
    auto tryDirect = [&]() -> bool {
        Script sc;
        sc.name = keepName;
        std::string e;
        bool ok = decodeWs2Enc(raw, sc, e, utf16);
        if (ok && e.empty()) {
            out = std::move(sc);
            err.clear();
            return true;
        }
        // keep partial result for diagnostics
        out = std::move(sc);
        err = e;
        return false;
    };
    auto tryTranscoded = [&]() -> bool {
        Ws2ByteTranscoder tc(raw);
        if (!tc.run()) return false;
        Script sc;
        sc.name = keepName;
        std::string e;
        bool ok = decodeWs2Enc(tc.out, sc, e, true);
        if (!ok || !e.empty()) return false;
        if (sc.code.size() == tc.origOffsets.size()) {
            // Jump pointers are byte offsets into the original single-byte
            // stream; remap instruction offsets back to those originals.
            sc.offToIndex.clear();
            for (size_t i = 0; i < sc.code.size(); ++i) {
                sc.code[i].off = tc.origOffsets[i];
                sc.offToIndex[sc.code[i].off] = i;
            }
        }
        out = std::move(sc);
        err.clear();
        return true;
    };

    bool preferUtf16 = utf16 && looksLikeUtf16Chunk(raw);
    if (preferUtf16) {
        if (tryDirect()) return true;
        if (tryTranscoded()) return true;
    } else {
        if (tryTranscoded()) return true;
        if (tryDirect()) return true;
    }
    return !out.code.empty();
}

bool applyLngOverlay(const std::vector<uint8_t> &raw, Script &out, std::string &err)
{
    err.clear();
    if (raw.size() < 4) { err = "lng: truncated header"; return false; }
    uint32_t count = (uint32_t)raw[0] | ((uint32_t)raw[1] << 8) | ((uint32_t)raw[2] << 16) | ((uint32_t)raw[3] << 24);
    if (count > 100000 || 4ull + 2ull * count > raw.size()) { err = "lng: bad count"; return false; }
    size_t p = 4 + (size_t)count * 2;
    std::vector<std::string> texts;
    texts.reserve(count);
    for (uint32_t i = 0; i < count; ++i) {
        uint32_t sz = (uint32_t)raw[4 + i * 2] | ((uint32_t)raw[5 + i * 2] << 8);
        if (p + sz > raw.size()) { err = "lng: truncated chunk " + std::to_string(i); return false; }
        std::string u;
        for (uint32_t j = 0; j + 1 < sz; j += 2) {
            uint8_t b0 = raw[p + j] ^ 0x2A, b1 = raw[p + j + 1] ^ 0x2A;
            uint32_t ch = (uint32_t)b0 | ((uint32_t)b1 << 8);
            if (ch == 0) break;
            appendUtf8(u, ch);
        }
        texts.push_back(std::move(u));
        p += sz;
    }
    size_t idx = 0, used = 0;
    for (auto &in : out.code) {
        if (in.op == 0x14) {
            if (idx < texts.size()) in.s1 = texts[idx];
            ++idx; ++used;
        } else if (in.op == 0x0F) {
            for (auto &c : in.choices) {
                if (idx < texts.size()) c.text = texts[idx];
                ++idx; ++used;
            }
        }
    }
    if (idx != texts.size()) {
        err = "lng: " + std::to_string(texts.size()) + " chunks for " + std::to_string(idx) + " text slots";
        return false;
    }
    return used > 0 || texts.empty();
}

std::string disasmInstr(const Instr &in)
{
    char buf[64];
    snprintf(buf, sizeof(buf), "%06x %02x ", in.off, in.op);
    std::string s = buf;
    auto F = [](float v) {
        char b[32];
        snprintf(b, sizeof(b), "%g", v);
        return std::string(b);
    };
    switch (in.op) {
    case 0x01:
        s += "Condition mode=" + std::to_string(in.mode);
        if (in.gid || in.fval != 0 || in.ptrA || in.ptrB) {
            s += " id=" + std::to_string(in.gid) + " val=" + F(in.fval) +
                 " a=" + std::to_string(in.ptrA) + " b=" + std::to_string(in.ptrB);
        }
        break;
    case 0x02: case 0x06: s += (in.op == 0x02 ? "Jump2 " : "Jump ") + std::to_string(in.ptrA); break;
    case 0x04: s += "RunFile " + in.s1; break;
    case 0x07: s += "NextFile " + in.s1; break;
    case 0x09: s += "LayerConfig mode=" + std::to_string(in.mode) + " id=" + std::to_string(in.gid) + " v=" + F(in.fval); break;
    case 0x0B: s += "SetFlag " + std::to_string(in.gid) + " " + std::to_string((int)in.b[0]); break;
    case 0x0F: {
        s += "ShowChoice " + std::to_string(in.choices.size());
        for (auto &c : in.choices)
            s += " [" + std::to_string(c.id) + " " + c.text + " -> " + (c.target.empty() ? std::to_string(c.jumpPtr) : c.target) + "]";
        break;
    }
    case 0x11: s += "SetTimer " + in.s1 + " " + F(in.fval); break;
    case 0x12: s += "StartTimer " + in.s1; break;
    case 0x14: s += "DisplayMessage " + std::to_string(in.u1) + " [" + in.s2 + "] " + in.s1; break;
    case 0x15: s += "SetDisplayName [" + in.s1 + "]"; break;
    case 0x16: s += "BlockStart " + std::to_string((int)in.b[0]) + " " + std::to_string((int)in.b[1]); break;
    case 0x1A: s += "OpenTitle " + in.s1; break;
    case 0x1C: s += "ExecuteFunction " + in.s1 + " [" + in.s2 + "]"; break;
    case 0x1E: s += "PlayMusic " + in.s1 + " " + in.s2; break;
    case 0x1F: s += "StopMusic " + in.s1 + " " + F(in.f1); break;
    case 0x28: s += "SoundEffect " + in.s1 + " " + in.s2; break;
    case 0x29: s += "StopSound " + in.s1 + " " + F(in.f1); break;
    case 0x33: s += "SetBackground " + in.s1 + " " + in.s2; break;
    case 0x34: s += "SetGraphic " + in.s1 + " " + in.s2; break;
    case 0x37: s += "ClearLayer " + in.s1; break;
    case 0x39: {
        s += "CharacterImage " + in.s1 + " b=" + std::to_string((int)in.b[0]) + "," + std::to_string((int)in.b[1]) + "," + std::to_string((int)in.b[2]) + " frames=";
        for (size_t i = 0; i < in.frames.size(); ++i) { if (i) s += ","; s += std::to_string((int)in.frames[i]); }
        break;
    }
    case 0x3F: s += "LayersList " + std::to_string(in.names.size()); break;
    case 0x40: s += "SetMask " + in.s1 + " " + in.s2; break;
    case 0x46: s += "MoveBackground " + in.s1 + " mode=" + std::to_string(in.mode) + " " + F(in.f1) + "," + F(in.f2) + "," + F(in.f3) + "," + F(in.f4); break;
    case 0x5B: s += "Op5B [" + in.s1 + "] u1=" + std::to_string(in.u1) + " b0=" + std::to_string((int)in.b[0]); break;
    case 0x6E: s += "Op6E [" + in.s1 + "] [" + in.s2 + "]"; break;
    case 0x73: s += "Op73 [" + in.s1 + "] [" + in.s2 + "] b=" + std::to_string((int)in.b[0]) + "," + std::to_string((int)in.b[1]); break;
    case 0x75: s += "Op75 [" + in.s1 + "] [" + in.s2 + "]"; break;
    case 0x64: s += "Unk64 " + std::to_string((int)in.b[0]); break;
    case 0x65: s += "C65 t=" + F(in.f1) + " m=" + std::to_string((int)in.b[3]); break;
    case 0x66: s += "ShowGraphic " + in.s1; break;
    case 0x67: s += "Unk67 " + F(in.f1) + " " + F(in.f2); break;
    case 0xFF: s += "FileEnd"; break;
    default:
        if (!in.s1.empty()) s += "[" + in.s1 + "]";
        if (!in.s2.empty()) s += " [" + in.s2 + "]";
        break;
    }
    return s;
}
