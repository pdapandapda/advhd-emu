#include "ws2.h"
#include "util.h"

#include <cstring>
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

bool decodeWs2(const std::vector<uint8_t> &raw, Script &out, std::string &err, bool utf16)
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
                r.bytes(in.b, 3);
                break;
            case 0x13:
                r.skip(9);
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
                r.bytes(in.b, 6);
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
                r.bytes(in.b + 3, 3);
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
    case 0x37: s += "ClearLayer " + in.s1; break;
    case 0x3F: s += "LayersList " + std::to_string(in.names.size()); break;
    case 0x40: s += "SetMask " + in.s1 + " " + in.s2; break;
    case 0x46: s += "MoveBackground " + in.s1 + " mode=" + std::to_string(in.mode) + " " + F(in.f1) + "," + F(in.f2) + "," + F(in.f3) + "," + F(in.f4); break;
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
