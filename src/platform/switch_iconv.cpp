// Minimal iconv() implementation for the Nintendo Switch build.
//
// devkitA64/newlib ships <iconv.h> but no implementation, so the emulator's
// text layer (GB18030 / CP932 -> UTF-16LE and CP932 <-> UTF-8) needs its own.
// Supported sets: UTF-8, UTF-16LE, CP932 (Shift-JIS), GB18030 (incl. GBK and
// 4-byte sequences).  Conversion tables are generated in
// switch_iconv_tables.h from Python's codecs.
#include "switch_iconv_tables.h"

#include <cerrno>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <iconv.h>

namespace {

enum Encoding { ENC_UNKNOWN = 0, ENC_UTF8, ENC_UTF16LE, ENC_CP932, ENC_GB18030 };

struct SwIconvState {
    int from;
    int to;
};

int parseEncoding(const char *name)
{
    if (!name) return ENC_UNKNOWN;
    char buf[32];
    size_t n = 0;
    for (const char *p = name; *p && n + 1 < sizeof(buf); ++p) {
        char c = *p;
        if (c == '-' || c == '_' || c == ' ') continue;
        if (c >= 'a' && c <= 'z') c = (char)(c - 'a' + 'A');
        buf[n++] = c;
    }
    buf[n] = 0;
    if (!strcmp(buf, "UTF8")) return ENC_UTF8;
    if (!strcmp(buf, "UTF16LE") || !strcmp(buf, "UTF16")) return ENC_UTF16LE;
    if (!strcmp(buf, "CP932") || !strcmp(buf, "SJIS") || !strcmp(buf, "SHIFTJIS") ||
        !strcmp(buf, "MS932") || !strcmp(buf, "WINDOWS31J"))
        return ENC_CP932;
    if (!strcmp(buf, "GB18030") || !strcmp(buf, "GBK") || !strcmp(buf, "CP936") ||
        !strcmp(buf, "GB2312") || !strcmp(buf, "EUCCN"))
        return ENC_GB18030;
    return ENC_UNKNOWN;
}

inline uint16_t lookupCp932(uint16_t key)
{
    unsigned lo = 0, hi = kSwCp932DecCount;
    while (lo < hi) {
        unsigned mid = (lo + hi) / 2;
        uint32_t v = kSwCp932Dec[mid];
        if ((v >> 16) < key) lo = mid + 1;
        else if ((v >> 16) > key) hi = mid;
        else return (uint16_t)(v & 0xFFFF);
    }
    return 0xFFFF;
}

inline uint16_t lookupCp932Enc(uint16_t uni)
{
    unsigned lo = 0, hi = kSwCp932EncCount;
    while (lo < hi) {
        unsigned mid = (lo + hi) / 2;
        uint32_t v = kSwCp932Enc[mid];
        if ((v >> 16) < uni) lo = mid + 1;
        else if ((v >> 16) > uni) hi = mid;
        else return (uint16_t)(v & 0xFFFF);
    }
    return 0;
}

inline uint16_t lookupGb(uint16_t key)
{
    unsigned lo = 0, hi = kSwGb18030DecCount;
    while (lo < hi) {
        unsigned mid = (lo + hi) / 2;
        uint32_t v = kSwGb18030Dec[mid];
        if ((v >> 16) < key) lo = mid + 1;
        else if ((v >> 16) > key) hi = mid;
        else return (uint16_t)(v & 0xFFFF);
    }
    return 0xFFFF;
}

bool gb18030LinearToUni(uint32_t lin, uint32_t &uni)
{
    unsigned lo = 0, hi = kSwGb18030RangeCount;
    // ranges are sorted by linear start; find last range with start <= lin
    while (lo < hi) {
        unsigned mid = (lo + hi) / 2;
        if ((kSwGb18030Ranges[mid] >> 42) <= lin) lo = mid + 1;
        else hi = mid;
    }
    if (lo == 0) return false;
    uint64_t v = kSwGb18030Ranges[lo - 1];
    uint32_t start = (uint32_t)(v >> 42);
    uint32_t base = (uint32_t)((v >> 21) & 0x1FFFFF);
    uint32_t len = (uint32_t)(v & 0x1FFFFF);
    if (lin - start >= len) return false;
    uni = base + (lin - start);
    return true;
}

// Decode one code point from [p, p+il). Returns bytes consumed (0 on error)
// and sets cp.  Incomplete trailing sequences are reported as EINVAL via the
// return value 0 and errno.
size_t decodeOne(int enc, const char *p, size_t il, uint32_t &cp)
{
    const uint8_t *b = (const uint8_t *)p;
    if (il == 0) { errno = EINVAL; return 0; }
    if (enc == ENC_UTF8) {
        uint8_t c = b[0];
        if (c < 0x80) { cp = c; return 1; }
        int n = 0;
        uint32_t v = 0;
        if ((c & 0xE0) == 0xC0) { n = 2; v = c & 0x1F; }
        else if ((c & 0xF0) == 0xE0) { n = 3; v = c & 0x0F; }
        else if ((c & 0xF8) == 0xF0) { n = 4; v = c & 0x07; }
        else { cp = 0xFFFD; return 1; }
        if (il < (size_t)n) { errno = EINVAL; return 0; }
        for (int i = 1; i < n; ++i) {
            if ((b[i] & 0xC0) != 0x80) { cp = 0xFFFD; return 1; }
            v = (v << 6) | (b[i] & 0x3F);
        }
        cp = v;
        return (size_t)n;
    }
    if (enc == ENC_UTF16LE) {
        if (il < 2) { errno = EINVAL; return 0; }
        uint32_t u = (uint32_t)b[0] | ((uint32_t)b[1] << 8);
        if (u >= 0xD800 && u <= 0xDBFF) {
            if (il < 4) { errno = EINVAL; return 0; }
            uint32_t u2 = (uint32_t)b[2] | ((uint32_t)b[3] << 8);
            if (u2 < 0xDC00 || u2 > 0xDFFF) { cp = 0xFFFD; return 2; }
            cp = 0x10000 + ((u - 0xD800) << 10) + (u2 - 0xDC00);
            return 4;
        }
        if (u >= 0xDC00 && u <= 0xDFFF) { cp = 0xFFFD; return 2; }
        cp = u;
        return 2;
    }
    if (enc == ENC_CP932) {
        uint8_t c = b[0];
        if (c < 0x80) { cp = c; return 1; }
        if (c >= 0xA1 && c <= 0xDF) { cp = 0xFF61 + (c - 0xA1); return 1; }
        if ((c >= 0x81 && c <= 0x9F) || (c >= 0xE0 && c <= 0xFC)) {
            if (il < 2) { errno = EINVAL; return 0; }
            uint8_t t = b[1];
            if (!((t >= 0x40 && t <= 0x7E) || (t >= 0x80 && t <= 0xFC))) { cp = 0xFFFD; return 1; }
            uint16_t u = lookupCp932((uint16_t)((c << 8) | t));
            cp = u == 0xFFFF ? 0xFFFD : (uint32_t)u;
            return 2;
        }
        cp = 0xFFFD;
        return 1;
    }
    if (enc == ENC_GB18030) {
        uint8_t c = b[0];
        if (c < 0x80) { cp = c; return 1; }
        if (c == 0x80) { cp = 0x20AC; return 1; }
        if (c >= 0x81 && c <= 0xFE) {
            if (il < 2) { errno = EINVAL; return 0; }
            uint8_t t = b[1];
            if (t >= 0x40 && t <= 0xFE && t != 0x7F) {
                uint16_t u = lookupGb((uint16_t)((c << 8) | t));
                cp = u == 0xFFFF ? 0xFFFD : (uint32_t)u;
                return 2;
            }
            if (t >= 0x30 && t <= 0x39) {
                if (il < 4) { errno = EINVAL; return 0; }
                if (!(b[2] >= 0x81 && b[2] <= 0xFE) || !(b[3] >= 0x30 && b[3] <= 0x39)) {
                    cp = 0xFFFD;
                    return 1;
                }
                uint32_t lin = ((uint32_t)(c - 0x81) * 10 + (t - 0x30)) * 1260u +
                               (uint32_t)(b[2] - 0x81) * 10u + (uint32_t)(b[3] - 0x30);
                uint32_t u;
                cp = gb18030LinearToUni(lin, u) ? u : 0xFFFD;
                return 4;
            }
            cp = 0xFFFD;
            return 1;
        }
        cp = 0xFFFD;
        return 1;
    }
    errno = EINVAL;
    return 0;
}

size_t encodedSize(int enc, uint32_t cp, int &kind)
{
    kind = 0;
    if (enc == ENC_UTF8) {
        if (cp < 0x80) return 1;
        if (cp < 0x800) return 2;
        if (cp < 0x10000) return 3;
        return 4;
    }
    if (enc == ENC_UTF16LE) {
        if (cp >= 0x10000) { kind = 2; return 4; }
        return 2;
    }
    if (enc == ENC_CP932) {
        if (cp < 0x80) { kind = 1; return 1; }
        if (cp >= 0xFF61 && cp <= 0xFF9F) { kind = 2; return 1; }
        kind = 3;
        return lookupCp932Enc((uint16_t)(cp <= 0xFFFF ? cp : '?')) ? 2 : 0;
    }
    if (enc == ENC_GB18030) {
        // Encoding to GB18030 is not needed by the host; treat as unsupported.
        kind = 4;
        return 0;
    }
    return 0;
}

size_t encodeOne(int enc, uint32_t cp, int kind, uint8_t *out)
{
    if (enc == ENC_UTF8) {
        if (cp < 0x80) { out[0] = (uint8_t)cp; return 1; }
        if (cp < 0x800) {
            out[0] = (uint8_t)(0xC0 | (cp >> 6));
            out[1] = (uint8_t)(0x80 | (cp & 0x3F));
            return 2;
        }
        if (cp < 0x10000) {
            out[0] = (uint8_t)(0xE0 | (cp >> 12));
            out[1] = (uint8_t)(0x80 | ((cp >> 6) & 0x3F));
            out[2] = (uint8_t)(0x80 | (cp & 0x3F));
            return 3;
        }
        out[0] = (uint8_t)(0xF0 | (cp >> 18));
        out[1] = (uint8_t)(0x80 | ((cp >> 12) & 0x3F));
        out[2] = (uint8_t)(0x80 | ((cp >> 6) & 0x3F));
        out[3] = (uint8_t)(0x80 | (cp & 0x3F));
        return 4;
    }
    if (enc == ENC_UTF16LE) {
        if (cp >= 0x10000) {
            uint32_t v = cp - 0x10000;
            uint16_t hi = (uint16_t)(0xD800 + (v >> 10));
            uint16_t lo = (uint16_t)(0xDC00 + (v & 0x3FF));
            out[0] = (uint8_t)(hi & 0xFF); out[1] = (uint8_t)(hi >> 8);
            out[2] = (uint8_t)(lo & 0xFF); out[3] = (uint8_t)(lo >> 8);
            return 4;
        }
        out[0] = (uint8_t)(cp & 0xFF);
        out[1] = (uint8_t)((cp >> 8) & 0xFF);
        return 2;
    }
    if (enc == ENC_CP932) {
        if (kind == 1) { out[0] = (uint8_t)cp; return 1; }
        if (kind == 2) { out[0] = (uint8_t)(0xA1 + (cp - 0xFF61)); return 1; }
        uint16_t k = lookupCp932Enc((uint16_t)(cp <= 0xFFFF ? cp : '?'));
        if (!k) k = lookupCp932Enc('?');
        out[0] = (uint8_t)(k >> 8);
        out[1] = (uint8_t)(k & 0xFF);
        return 2;
    }
    return 0;
}

} // namespace

extern "C" {

iconv_t iconv_open(const char *tocode, const char *fromcode)
{
    int to = parseEncoding(tocode);
    int from = parseEncoding(fromcode);
    if (to == ENC_UNKNOWN || from == ENC_UNKNOWN || to == ENC_GB18030) {
        errno = EINVAL;
        return (iconv_t)-1;
    }
    SwIconvState *st = (SwIconvState *)std::malloc(sizeof(SwIconvState));
    if (!st) { errno = ENOMEM; return (iconv_t)-1; }
    st->from = from;
    st->to = to;
    return (iconv_t)st;
}

size_t iconv(iconv_t cd, char **inbuf, size_t *inbytesleft, char **outbuf, size_t *outbytesleft)
{
    if (!cd || !inbuf || !*inbuf || !inbytesleft) { errno = EINVAL; return (size_t)-1; }
    SwIconvState *st = (SwIconvState *)cd;
    char *ip = *inbuf;
    size_t il = *inbytesleft;
    char *op = outbuf ? *outbuf : nullptr;
    size_t ol = outbytesleft ? *outbytesleft : 0;
    while (il > 0) {
        uint32_t cp = 0;
        int savedErr = errno;
        size_t used = decodeOne(st->from, ip, il, cp);
        if (used == 0) {
            if (errno == EINVAL && il > 0 && st->from != ENC_UTF16LE) return (size_t)-1;
            *inbuf = ip; *inbytesleft = il;
            if (outbuf) { *outbuf = op; *outbytesleft = ol; }
            return (size_t)-1;
        }
        errno = savedErr;
        int kind = 0;
        size_t need = encodedSize(st->to, cp, kind);
        if (need == 0) { cp = '?'; need = encodedSize(st->to, cp, kind); if (!need) need = 1; }
        if (ol < need) {
            if (outbuf) { *outbuf = op; *outbytesleft = ol; }
            *inbuf = ip; *inbytesleft = il;
            errno = E2BIG;
            return (size_t)-1;
        }
        encodeOne(st->to, cp, kind, (uint8_t *)op);
        ip += used; il -= used;
        op += need; ol -= need;
    }
    *inbuf = ip; *inbytesleft = il;
    if (outbuf) { *outbuf = op; *outbytesleft = ol; }
    return 0;
}

int iconv_close(iconv_t cd)
{
    std::free(cd);
    return 0;
}

}
