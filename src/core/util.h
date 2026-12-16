#pragma once
#include <cstdint>
#include <cstdarg>
#include <cstdio>
#include <string>
#include <vector>
#include <algorithm>
#include <cstring>

// ---------------------------------------------------------------------------
// Small string / encoding helpers shared by all modules
// ---------------------------------------------------------------------------

inline std::string lowerAscii(std::string s)
{
    for (auto &c : s)
        if (c >= 'A' && c <= 'Z') c = (char)(c - 'A' + 'a');
    return s;
}

inline std::string upperAscii(std::string s)
{
    for (auto &c : s)
        if (c >= 'a' && c <= 'z') c = (char)(c - 'a' + 'A');
    return s;
}

inline bool endsWithCI(const std::string &s, const std::string &suffix)
{
    if (s.size() < suffix.size()) return false;
    return lowerAscii(s.substr(s.size() - suffix.size())) == lowerAscii(suffix);
}

inline bool startsWith(const std::string &s, const char *prefix)
{
    size_t n = strlen(prefix);
    return s.size() >= n && s.compare(0, n, prefix) == 0;
}

inline std::string stripExtension(const std::string &s)
{
    size_t p = s.find_last_of('.');
    if (p == std::string::npos) return s;
    return s.substr(0, p);
}

inline void appendUtf8(std::string &out, uint32_t cp)
{
    if (cp <= 0x7F) {
        out.push_back((char)cp);
    } else if (cp <= 0x7FF) {
        out.push_back((char)(0xC0 | (cp >> 6)));
        out.push_back((char)(0x80 | (cp & 0x3F)));
    } else if (cp <= 0xFFFF) {
        out.push_back((char)(0xE0 | (cp >> 12)));
        out.push_back((char)(0x80 | ((cp >> 6) & 0x3F)));
        out.push_back((char)(0x80 | (cp & 0x3F)));
    } else {
        out.push_back((char)(0xF0 | (cp >> 18)));
        out.push_back((char)(0x80 | ((cp >> 12) & 0x3F)));
        out.push_back((char)(0x80 | ((cp >> 6) & 0x3F)));
        out.push_back((char)(0x80 | (cp & 0x3F)));
    }
}

// decode a UTF-16LE string (without terminator) into UTF-8
inline std::string utf16leToUtf8(const uint8_t *p, size_t bytes)
{
    std::string out;
    size_t n = bytes / 2;
    for (size_t i = 0; i < n; ++i) {
        uint32_t ch = (uint32_t)p[i * 2] | ((uint32_t)p[i * 2 + 1] << 8);
        if (ch >= 0xD800 && ch <= 0xDBFF && i + 1 < n) {
            uint32_t lo = (uint32_t)p[i * 2 + 2] | ((uint32_t)p[i * 2 + 3] << 8);
            if (lo >= 0xDC00 && lo <= 0xDFFF) {
                ch = 0x10000 + (((ch - 0xD800) << 10) | (lo - 0xDC00));
                ++i;
            }
        }
        appendUtf8(out, ch);
    }
    return out;
}

// decode one codepoint from a UTF-8 string starting at i, advance i
inline uint32_t nextUtf8(const std::string &s, size_t &i)
{
    uint8_t c = (uint8_t)s[i];
    if (c < 0x80) { ++i; return c; }
    auto cont = [&](size_t k) -> uint32_t {
        return (i + k < s.size()) ? ((uint8_t)s[i + k] & 0x3F) : 0;
    };
    if ((c & 0xE0) == 0xC0 && i + 1 < s.size()) {
        uint32_t cp = ((c & 0x1F) << 6) | cont(1);
        i += 2;
        return cp;
    }
    if ((c & 0xF0) == 0xE0 && i + 2 < s.size()) {
        uint32_t cp = ((c & 0x0F) << 12) | (cont(1) << 6) | cont(2);
        i += 3;
        return cp;
    }
    if ((c & 0xF8) == 0xF0 && i + 3 < s.size()) {
        uint32_t cp = ((c & 0x07) << 18) | (cont(1) << 12) | (cont(2) << 6) | cont(3);
        i += 4;
        return cp;
    }
    ++i;
    return '?';
}

// number of unicode codepoints in a UTF-8 string
inline size_t utf8Length(const std::string &s)
{
    size_t n = 0;
    for (size_t i = 0; i < s.size();) {
        uint8_t c = (uint8_t)s[i];
        if (c < 0x80) i += 1;
        else if ((c & 0xE0) == 0xC0) i += 2;
        else if ((c & 0xF0) == 0xE0) i += 3;
        else if ((c & 0xF8) == 0xF0) i += 4;
        else i += 1;
        ++n;
    }
    return n;
}

// byte offset of the first `n` codepoints of a UTF-8 string
inline size_t utf8PrefixBytes(const std::string &s, size_t n)
{
    size_t i = 0, count = 0;
    while (i < s.size() && count < n) {
        uint8_t c = (uint8_t)s[i];
        if (c < 0x80) i += 1;
        else if ((c & 0xE0) == 0xC0) i += 2;
        else if ((c & 0xF0) == 0xE0) i += 3;
        else if ((c & 0xF8) == 0xF0) i += 4;
        else i += 1;
        ++count;
    }
    if (i > s.size()) i = s.size();
    return i;
}

// ---------------------------------------------------------------------------
// Logging
// ---------------------------------------------------------------------------
// level 0 = quiet, 1 = normal (default), 2 = verbose
extern int g_logLevel;

void logf(const char *cat, const char *fmt, ...);
