// Built-in game selector frontend (adapted from krkrsdl3's switch_launcher.cpp).
//
// On Nintendo Switch it is entered automatically when the NRO is launched
// without a game directory argument; on desktop it is enabled with --launcher.
// The browser lists directories and AdvHD .arc files:
//   A / Enter : open highlighted directory, or start the game containing the
//               highlighted .arc file (current directory)
//   Y         : run highlighted directory (or current directory) directly
//   B / Esc   : go to parent directory; exit at the filesystem root
//   X / R     : refresh current directory
//   - / Tab   : settings page (also the top-right button / gear-like target)
//   L / R     : page up/down
//   +         : exit
#include "switch_launcher.h"
#include "switch_config.h"
#include "../core/util.h"

#include <SDL.h>
#include <SDL_ttf.h>

#ifdef __SWITCH__
#include <switch.h>
#else
#include <climits>
#endif

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <dirent.h>
#include <string>
#include <sys/stat.h>
#include <unistd.h>
#include <vector>

namespace advhd {
namespace {

enum class EntryType {
    ParentDir, // .. go to parent
    Directory, // normal subdirectory (A open, Y run as game dir)
    LaunchFile // valid AdvHD .arc file inside a game directory (A launch)
};

struct BrowserEntry {
    EntryType type;
    std::string name;      // display name
    std::string full_path; // full path (for ParentDir: target directory)
    std::string tag;       // right-side tag
    bool launchable = false; // directory contains valid AdvHD .arc archives
};

struct TouchTapState {
    bool tapped = false;
    float x = 0.0f; // normalised 0..1
    float y = 0.0f;
};

struct TouchFinger {
    uint64_t id;
    float x;
    float y;
};

static TouchTapState g_tap;
#ifdef __SWITCH__
static std::vector<TouchFinger> g_prev_fingers;
#endif

// UI language: Chinese by default; Switch hosts set to a non-Chinese system
// language (and desktop locales without zh) get the English strings.
static bool g_ui_en = false;
static inline const char *Tr(const char *zh, const char *en) { return g_ui_en ? en : zh; }

// Output scale: layout is always 1280x720 logical; on a 1080p TV output the
// scale is 1.5.  Fonts are opened at base_size * scale and drawn at
// pixel_size / scale so text is rendered at native resolution instead of being
// stretched from 720p.  Mirrors krkrsdl3's switch_launcher.
static float g_ui_scale = 1.0f;

enum class LauncherPage { Browse, Settings };

struct RendererOption {
    const char *key;
    const char *label_zh;
    const char *label_en;
    const char *desc_zh;
    const char *desc_en;
};

static const RendererOption kRendererOptions[] = {
    {"auto", "自动（推荐）", "Auto (recommended)",
     "跟随默认：优先 OpenGL ES，失败时自动回退",
     "Follow the default: prefer OpenGL ES, fall back automatically"},
    {"opengles3", "OpenGL ES 3", "OpenGL ES 3",
     "OpenGL ES 3.0 后端（Mali 等 GPU 推荐）",
     "OpenGL ES 3.0 backend (recommended on Mali GPUs)"},
    {"opengles2", "OpenGL ES 2", "OpenGL ES 2",
     "OpenGL ES 2.0 后端（兼容性更好）",
     "OpenGL ES 2.0 backend (broader compatibility)"},
    {"opengles", "OpenGL ES", "OpenGL ES",
     "通用 OpenGL ES 后端",
     "Generic OpenGL ES backend"},
    {"opengl", "OpenGL", "OpenGL",
     "桌面 OpenGL 后端（Switch 上通常不可用）",
     "Desktop OpenGL backend (usually unavailable on Switch)"},
    {"software", "软件渲染", "Software",
     "CPU 软渲染：最慢，仅作应急",
     "CPU rasterizer: slowest, emergency only"},
};
static constexpr int kRendererOptionCount =
    static_cast<int>(sizeof(kRendererOptions) / sizeof(kRendererOptions[0]));

static int RendererIndexOf(const std::string &value)
{
    if (value.empty() || value == "auto") return 0;
    for (int i = 0; i < kRendererOptionCount; ++i)
        if (value == kRendererOptions[i].key) return i;
    return 0;
}

// Top-right settings button (logical 1280x720 coordinates).
constexpr float kTopBtnX = 1120.0f;
constexpr float kTopBtnY = 15.0f;
constexpr float kTopBtnW = 120.0f;
constexpr float kTopBtnH = 56.0f;
constexpr float kTopBtnInnerX = 1126.0f;
constexpr float kTopBtnInnerY = 23.0f;
constexpr float kTopBtnInnerW = 108.0f;
constexpr float kTopBtnInnerH = 40.0f;

#ifdef __SWITCH__
static int SwitchSystemLanguageIsChinese()
{
    static int cached = -1;
    if (cached >= 0) return cached;
    cached = 0;
    const bool inited = R_SUCCEEDED(setInitialize());
    u64 code = 0;
    SetLanguage lang = SetLanguage_ENUS;
    if (R_SUCCEEDED(setGetSystemLanguage(&code)) && R_SUCCEEDED(setMakeLanguage(code, &lang))) {
        switch (lang) {
        case SetLanguage_ZHCN:
        case SetLanguage_ZHTW:
        case SetLanguage_ZHHANS:
        case SetLanguage_ZHHANT:
            cached = 1;
            break;
        default:
            cached = 0;
            break;
        }
    }
    if (inited) setExit();
    return cached;
}

static void LauncherTouchCallback(uint64_t /*id*/, float x, float y, int type)
{
    if (type == 3) {
        g_tap.tapped = true;
        g_tap.x = x;
        g_tap.y = y;
    }
}

// Native touch pump (SDL touch events are unreliable on Switch).
static void PumpNativeTouch(void (*cb)(uint64_t id, float x, float y, int type))
{
    HidTouchScreenState state = {};
    hidGetTouchScreenStates(&state, 1);

    std::vector<TouchFinger> curr;
    curr.reserve(state.count);
    for (int i = 0; i < state.count; ++i) {
        float nx = (float)state.touches[i].x / 1280.0f;
        float ny = (float)state.touches[i].y / 720.0f;
        if (nx < 0.0f) nx = 0.0f;
        if (nx > 1.0f) nx = 1.0f;
        if (ny < 0.0f) ny = 0.0f;
        if (ny > 1.0f) ny = 1.0f;
        curr.push_back({(uint64_t)state.touches[i].finger_id + 1, nx, ny});
    }

    for (const auto &pf : g_prev_fingers) {
        bool still_down = false;
        for (const auto &cf : curr) {
            if (cf.id == pf.id) { still_down = true; break; }
        }
        if (!still_down) cb(pf.id, pf.x, pf.y, 3); // UP
    }
    for (const auto &cf : curr) {
        bool existed = false;
        for (const auto &pf : g_prev_fingers) {
            if (pf.id == cf.id) { existed = true; break; }
        }
        if (!existed) cb(cf.id, cf.x, cf.y, 1); // DOWN
        else cb(cf.id, cf.x, cf.y, 2);         // MOTION
    }
    g_prev_fingers = std::move(curr);
}
#endif

static const char *RootPath()
{
#ifdef __SWITCH__
    return "sdmc:/";
#else
    return "/";
#endif
}

static bool FileExists(const std::string &path)
{
    struct stat st = {};
    return stat(path.c_str(), &st) == 0 && S_ISREG(st.st_mode);
}

static bool DirExists(const std::string &path)
{
    struct stat st = {};
    return stat(path.c_str(), &st) == 0 && S_ISDIR(st.st_mode);
}

static std::string NormalizeDir(const std::string &path)
{
    const std::string root = RootPath();
    if (path.empty()) return root;
    std::string res = path;
    while (res.size() > root.size() && res.back() == '/') res.pop_back();
    if (res.size() < root.size()) return root;
    return res;
}

static std::string BaseWithSlash(const std::string &dir)
{
    if (dir.empty()) return RootPath();
    if (dir.back() == '/') return dir;
    return dir + "/";
}

static std::string GetParentDir(const std::string &current)
{
    const std::string root = RootPath();
    std::string norm = NormalizeDir(current);
    if (norm == root) return root;
    size_t pos = norm.find_last_of('/');
    if (pos == std::string::npos) return root;
    if (pos + 1 <= root.size()) return root;
    return norm.substr(0, pos);
}

static std::string DefaultStartDir()
{
#ifdef __SWITCH__
    static const char *cands[] = {
        "sdmc:/ROMS/PC",
        "sdmc:/ROMS",
        "sdmc:/switch/advhd-emu/games",
        "sdmc:/switch/advhd-emu",
        "sdmc:/switch",
    };
    for (const char *c : cands)
        if (DirExists(c)) return NormalizeDir(c);
    return "sdmc:/";
#else
    const char *env = getenv("ADVHD_LAUNCHER_DIR");
    if (env && *env) {
        char resolved[PATH_MAX];
        if (realpath(env, resolved)) {
            if (DirExists(resolved)) return NormalizeDir(resolved);
        } else if (DirExists(env)) {
            return NormalizeDir(env);
        }
    }
    char cwd[PATH_MAX];
    if (getcwd(cwd, sizeof(cwd)) && DirExists(cwd)) return NormalizeDir(cwd);
    return "/";
#endif
}

static bool IsLaunchTargetName(const std::string &path)
{
    const size_t slash = path.find_last_of('/');
    const std::string name = (slash == std::string::npos) ? path : path.substr(slash + 1);
    return name.size() > 4 && endsWithCI(name, ".arc");
}

static bool IsEntryArcName(const std::string &name)
{
    const std::string n = lowerAscii(name);
    return n == "advhd.arc" || n == "advhd2.arc" || n == "rio.arc" || n == "rio1.arc" ||
           n == "script.arc" || n == "script2.arc";
}

// Validate the AdvHD ARC header (see core/arc.cpp): u32 count, u32 indexSize,
// each entry at least 10 bytes (8-byte header + UTF-16LE empty terminator).
static bool IsAdvhdArcFile(const std::string &path)
{
    struct stat st = {};
    if (stat(path.c_str(), &st) != 0 || !S_ISREG(st.st_mode) || st.st_size < 18) return false;
    std::FILE *fp = std::fopen(path.c_str(), "rb");
    if (!fp) return false;
    unsigned char h[8] = {};
    const size_t rd = std::fread(h, 1, sizeof(h), fp);
    std::fclose(fp);
    if (rd < 8) return false;
    const uint32_t count = (uint32_t)h[0] | ((uint32_t)h[1] << 8) | ((uint32_t)h[2] << 16) |
                           ((uint32_t)h[3] << 24);
    const uint32_t indexSize = (uint32_t)h[4] | ((uint32_t)h[5] << 8) | ((uint32_t)h[6] << 16) |
                               ((uint32_t)h[7] << 24);
    if (count == 0 || count > 1000000u) return false;
    if ((uint64_t)indexSize + 8ull > (uint64_t)st.st_size) return false;
    if ((uint64_t)count * 10ull > (uint64_t)indexSize) return false;
    return true;
}

static bool HasGameMarker(const std::string &dir_path)
{
    DIR *dir = opendir(dir_path.c_str());
    if (!dir) return false;
    const std::string base = BaseWithSlash(dir_path);
    bool found = false;
    struct dirent *ent = nullptr;
    while ((ent = readdir(dir)) != nullptr) {
        const char *dname = ent->d_name;
        if (dname[0] == '.' || !endsWithCI(dname, ".arc")) continue;
        if (IsAdvhdArcFile(base + dname)) {
            found = true;
            break;
        }
    }
    closedir(dir);
    return found;
}

static std::vector<BrowserEntry> ListDirectory(const std::string &current_dir)
{
    const std::string root = RootPath();
    std::string norm = NormalizeDir(current_dir);
    std::vector<BrowserEntry> entries;

    if (norm != root) {
        entries.push_back({EntryType::ParentDir,
                           std::string(".. ") + Tr("（返回上一级目录）", "(parent directory)"),
                           GetParentDir(norm), Tr("B 返回", "B back"), false});
    }

    DIR *dir = opendir(norm.c_str());
    if (!dir) return entries;

    const std::string base = BaseWithSlash(norm);
    std::vector<BrowserEntry> dirs;
    std::vector<BrowserEntry> files;

    struct dirent *ent = nullptr;
    while ((ent = readdir(dir)) != nullptr) {
        const char *dname = ent->d_name;
        if (dname[0] == '.') continue;
        std::string full = base + dname;
        struct stat st = {};
        if (stat(full.c_str(), &st) != 0) continue;
        if (S_ISDIR(st.st_mode)) {
            bool is_game = HasGameMarker(full);
            dirs.push_back({EntryType::Directory, std::string(dname) + "/", full,
                            is_game ? Tr("[目录 - 可启动]  A打开 / Y运行", "[dir - launchable]  A open / Y run")
                                    : Tr("[目录]  A打开 / Y运行", "[dir]  A open / Y run"),
                            is_game});
        } else if (S_ISREG(st.st_mode)) {
            if (endsWithCI(dname, ".arc") && IsAdvhdArcFile(full)) {
                files.push_back({EntryType::LaunchFile, dname, full,
                                 IsEntryArcName(dname) ? Tr("[入口归档]  A启动", "[entry ARC]  A launch")
                                                       : Tr("[ARC归档]  A启动", "[ARC]  A launch"),
                                 false});
            }
        }
    }
    closedir(dir);

    auto by_name = [](const BrowserEntry &a, const BrowserEntry &b) {
        if (a.launchable != b.launchable) return a.launchable;
        return lowerAscii(a.name) < lowerAscii(b.name);
    };
    std::sort(dirs.begin(), dirs.end(), by_name);
    std::sort(files.begin(), files.end(), by_name);

    entries.insert(entries.end(), dirs.begin(), dirs.end());
    entries.insert(entries.end(), files.begin(), files.end());
    return entries;
}

static void DrawText(SDL_Renderer *renderer, TTF_Font *font, const std::string &text, float x, float y,
                     SDL_Color color)
{
    if (!font || text.empty()) return;
    SDL_Surface *surf = TTF_RenderUTF8_Blended(font, text.c_str(), color);
    if (!surf) return;
    SDL_Texture *tex = SDL_CreateTextureFromSurface(renderer, surf);
    if (tex) {
        const float inv = (g_ui_scale > 0.0f) ? (1.0f / g_ui_scale) : 1.0f;
        SDL_Rect dst{(int)std::lround(x), (int)std::lround(y),
                     (int)std::lround((float)surf->w * inv), (int)std::lround((float)surf->h * inv)};
        SDL_RenderCopy(renderer, tex, nullptr, &dst);
        SDL_DestroyTexture(tex);
    }
    SDL_FreeSurface(surf);
}

static void DrawTextCentered(SDL_Renderer *renderer, TTF_Font *font, const std::string &text, float cx,
                             float cy, SDL_Color color)
{
    if (!font || text.empty()) return;
    int w = 0, h = 0;
    if (TTF_SizeUTF8(font, text.c_str(), &w, &h) != 0) return;
    const float inv = (g_ui_scale > 0.0f) ? (1.0f / g_ui_scale) : 1.0f;
    DrawText(renderer, font, text, cx - (float)w * inv * 0.5f, cy - (float)h * inv * 0.5f, color);
}

static bool TextFits(TTF_Font *font, const std::string &text, float maxLogicalW)
{
    int w = 0, h = 0;
    if (TTF_SizeUTF8(font, text.c_str(), &w, &h) != 0) return true;
    return (float)w <= maxLogicalW * g_ui_scale + 0.5f;
}

// Truncate long names/paths with "...", preserving UTF-8 boundaries.
static std::string FitText(TTF_Font *font, const std::string &text, float maxLogicalW)
{
    if (!font || text.empty() || TextFits(font, text, maxLogicalW)) return text;
    std::string best;
    size_t i = 0;
    while (i < text.size()) {
        nextUtf8(text, i);
        std::string cand = text.substr(0, i) + "...";
        if (!TextFits(font, cand, maxLogicalW)) break;
        best = text.substr(0, i);
    }
    return best + "...";
}

static void DrawTopButton(SDL_Renderer *renderer, TTF_Font *font, const std::string &label, bool hot)
{
    SDL_SetRenderDrawColor(renderer, hot ? 58 : 44, hot ? 115 : 52, hot ? 215 : 72, 255);
    SDL_Rect inner{(int)kTopBtnInnerX, (int)kTopBtnInnerY, (int)kTopBtnInnerW, (int)kTopBtnInnerH};
    SDL_RenderFillRect(renderer, &inner);
    DrawTextCentered(renderer, font, label, kTopBtnX + kTopBtnW * 0.5f, kTopBtnY + kTopBtnH * 0.5f,
                     SDL_Color{240, 244, 255, 255});
}

static bool InTopButton(float px, float py)
{
    return px >= kTopBtnX && px <= kTopBtnX + kTopBtnW && py >= kTopBtnY && py <= kTopBtnY + kTopBtnH;
}

// Renderer creation: explicit driver attempts so it works on both Switch
// (GLES2 via SDL2's opengles2 driver) and desktop fallbacks (GL/software).
static SDL_Renderer *CreateLauncherRenderer(SDL_Window *win)
{
    auto tryOne = [&](const char *name, bool es, int major, int minor, Uint32 flags) -> SDL_Renderer * {
        if (name) SDL_SetHint(SDL_HINT_RENDER_DRIVER, name);
        else SDL_SetHint(SDL_HINT_RENDER_DRIVER, "");
        if (es) {
            SDL_GL_SetAttribute(SDL_GL_CONTEXT_PROFILE_MASK, SDL_GL_CONTEXT_PROFILE_ES);
            SDL_GL_SetAttribute(SDL_GL_CONTEXT_MAJOR_VERSION, major);
            SDL_GL_SetAttribute(SDL_GL_CONTEXT_MINOR_VERSION, minor);
        } else {
            SDL_GL_ResetAttributes();
        }
        SDL_Renderer *r = SDL_CreateRenderer(win, -1, flags);
        if (!r) r = SDL_CreateRenderer(win, -1, 0);
        return r;
    };
    SDL_Renderer *ren = nullptr;
    const Uint32 vsync = SDL_RENDERER_ACCELERATED | SDL_RENDERER_PRESENTVSYNC;
    ren = tryOne("opengles2", true, 2, 0, vsync);
    if (!ren) ren = tryOne("opengles", false, 0, 0, vsync);
    if (!ren) ren = tryOne("opengl", false, 0, 0, vsync);
    if (!ren) ren = tryOne("software", false, 0, 0, 0);
    if (!ren) ren = tryOne(nullptr, false, 0, 0, 0);
    SDL_SetHint(SDL_HINT_RENDER_DRIVER, "");
    return ren;
}

static const char *kFontCandidates[] = {
#ifdef __SWITCH__
    "romfs:/fonts/NotoSansCJK-Regular.ttc",
    "sdmc:/switch/advhd-emu/fonts/NotoSansCJK-Regular.ttc",
    "sdmc:/switch/advhd-emu/fonts/NotoSansCJK-Bold.ttc",
    "sdmc:/switch/fonts/NotoSansCJK-Regular.ttc",
#endif
    "/usr/share/fonts/opentype/noto/NotoSansCJK-Regular.ttc",
    "/usr/share/fonts/opentype/noto/NotoSansCJK-Bold.ttc",
    "/usr/share/fonts/truetype/wqy/wqy-zenhei.ttc",
    "/usr/share/fonts/truetype/wqy/wqy-microhei.ttc",
    "/usr/share/fonts/truetype/droid/DroidSansFallbackFull.ttf",
    "/usr/share/fonts/simsun.ttc",
    "/usr/share/fonts/truetype/arphic/uming.ttc",
};

} // namespace

bool RunLauncher(std::string &out_target_path, LauncherConfig &cfg)
{
    out_target_path.clear();

#ifdef __SWITCH__
    g_ui_en = (SwitchSystemLanguageIsChinese() == 0);
#else
    {
        const char *lang = getenv("LC_ALL");
        if (!lang || !*lang) lang = getenv("LANG");
        g_ui_en = (lang && *lang && !strstr(lang, "zh") && !strstr(lang, "ZH"));
    }
#endif

    if (SDL_Init(SDL_INIT_VIDEO | SDL_INIT_EVENTS) != 0) {
        BootLog("launcher: SDL_Init failed: %s", SDL_GetError());
        return false;
    }
    if (TTF_Init() != 0) {
        BootLog("launcher: TTF_Init failed: %s", TTF_GetError());
        SDL_Quit();
        return false;
    }

    int native_w = 1280, native_h = 720;
#ifdef __SWITCH__
    {
        const AppletOperationMode mode = appletGetOperationMode();
        if (mode != AppletOperationMode_Handheld) {
            native_w = 1920;
            native_h = 1080;
        }
        BootLog("launcher: operation mode=%d native=%dx%d", (int)mode, native_w, native_h);
    }
#endif

    Uint32 winFlags = SDL_WINDOW_RESIZABLE | SDL_WINDOW_OPENGL;
#ifdef __SWITCH__
    winFlags |= SDL_WINDOW_FULLSCREEN;
#endif
    SDL_Window *win = SDL_CreateWindow("AdvHD Emulator Launcher", SDL_WINDOWPOS_CENTERED,
                                       SDL_WINDOWPOS_CENTERED, native_w, native_h, winFlags);
    if (!win) {
        SDL_ClearError();
        SDL_GL_ResetAttributes();
        win = SDL_CreateWindow("AdvHD Emulator Launcher", SDL_WINDOWPOS_CENTERED,
                               SDL_WINDOWPOS_CENTERED, native_w, native_h,
                               winFlags & ~SDL_WINDOW_OPENGL);
    }
    if (!win) {
        BootLog("launcher: SDL_CreateWindow failed: %s", SDL_GetError());
        TTF_Quit();
        SDL_Quit();
        return false;
    }

    SDL_Renderer *renderer = CreateLauncherRenderer(win);
    if (!renderer) {
        BootLog("launcher: no usable SDL render driver: %s", SDL_GetError());
        SDL_DestroyWindow(win);
        TTF_Quit();
        SDL_Quit();
        return false;
    }
    {
        SDL_RendererInfo ri;
        const char *rn = "?";
        if (SDL_GetRendererInfo(renderer, &ri) == 0 && ri.name) rn = ri.name;
        BootLog("launcher: video driver=%s renderer=%s", SDL_GetCurrentVideoDriver(), rn);
    }

    int applied_out_w = 0, applied_out_h = 0;
    auto apply_output_scale = [&]() -> bool {
        int ow = 0, oh = 0;
        SDL_GetRendererOutputSize(renderer, &ow, &oh);
        if (ow <= 0 || oh <= 0) return false;
        if (ow == applied_out_w && oh == applied_out_h) return false;
        applied_out_w = ow;
        applied_out_h = oh;
        const float sx = (float)ow / 1280.0f;
        const float sy = (float)oh / 720.0f;
        SDL_RenderSetViewport(renderer, nullptr);
        SDL_RenderSetScale(renderer, sx, sy);
        g_ui_scale = sx > 0.0f ? sx : 1.0f;
        BootLog("launcher: output=%dx%d scale=%.2fx%.2f (logical 1280x720)", ow, oh, sx, sy);
        return true;
    };
    apply_output_scale();

    std::string font_path;
    for (const char *fp : kFontCandidates) {
        if (FileExists(fp)) {
            font_path = fp;
            break;
        }
    }
    if (font_path.empty()) {
        BootLog("launcher: no CJK font found");
        SDL_DestroyRenderer(renderer);
        SDL_DestroyWindow(win);
        TTF_Quit();
        SDL_Quit();
        return false;
    }

    TTF_Font *font_title = nullptr;
    TTF_Font *font_item = nullptr;
    TTF_Font *font_sub = nullptr;
    float fonts_scale = 0.0f;
    auto open_fonts = [&](float scale) -> bool {
        if (font_title) { TTF_CloseFont(font_title); font_title = nullptr; }
        if (font_item) { TTF_CloseFont(font_item); font_item = nullptr; }
        if (font_sub) { TTF_CloseFont(font_sub); font_sub = nullptr; }
        fonts_scale = scale;
        auto sz = [&](float base) { return std::max(8, (int)std::lround(base * scale)); };
        font_title = TTF_OpenFont(font_path.c_str(), sz(28.0f));
        font_item = TTF_OpenFont(font_path.c_str(), sz(23.0f));
        font_sub = TTF_OpenFont(font_path.c_str(), sz(18.0f));
        return font_title && font_item && font_sub;
    };
    auto ensure_fonts = [&]() -> bool {
        if (font_title && font_item && font_sub && std::fabs(fonts_scale - g_ui_scale) <= 0.01f)
            return true;
        return open_fonts(g_ui_scale);
    };
    if (!ensure_fonts()) {
        BootLog("launcher: TTF_OpenFont failed: %s", TTF_GetError());
        if (font_title) TTF_CloseFont(font_title);
        if (font_item) TTF_CloseFont(font_item);
        if (font_sub) TTF_CloseFont(font_sub);
        SDL_DestroyRenderer(renderer);
        SDL_DestroyWindow(win);
        TTF_Quit();
        SDL_Quit();
        return false;
    }

#ifdef __SWITCH__
    PadState pad;
    padConfigureInput(1, HidNpadStyleSet_NpadStandard);
    padInitializeDefault(&pad);
#endif

    // Initial directory: last launched game's parent (pre-selecting it), or
    // the conventional advhd-emu game folder, or the filesystem root.
    std::string current_dir = DefaultStartDir();
    std::string wanted_path;
    if (!cfg.last_target.empty()) {
        const std::string target = NormalizeDir(cfg.last_target);
        if (IsLaunchTargetName(target)) {
            // Older config might point at an .arc file: highlight its folder.
            const std::string game_dir = GetParentDir(target);
            const std::string grandparent = GetParentDir(game_dir);
            if (DirExists(grandparent)) current_dir = grandparent;
            wanted_path = game_dir;
        } else {
            const std::string parent = GetParentDir(target);
            if (DirExists(parent)) current_dir = parent;
            wanted_path = target;
        }
    }

    std::vector<BrowserEntry> items = ListDirectory(current_dir);
    int selected = 0;
    int scroll_offset = 0;
    const int visible_rows = 8;
    if (!wanted_path.empty() && !items.empty()) {
        for (size_t i = 0; i < items.size(); ++i) {
            if (NormalizeDir(items[i].full_path) == NormalizeDir(wanted_path)) {
                selected = (int)i;
                break;
            }
        }
        if (selected >= visible_rows) scroll_offset = selected - visible_rows + 1;
    } else if (!items.empty() && items[0].type == EntryType::ParentDir && items.size() > 1) {
        // First run: start on the first real entry rather than "..".
        selected = 1;
    }

    Uint32 last_repeat_tick = 0;
    bool prev_stick_up = false;
    bool prev_stick_down = false;
    const Uint32 now0 = SDL_GetTicks();
    Uint32 action_cooldown_until = now0 + 250; // debounce stale loader key presses
    bool accepted = false;
    bool running = true;

    LauncherPage page = LauncherPage::Browse;
    int renderer_idx = RendererIndexOf(cfg.renderer);
    Uint32 settings_saved_tick = 0;

    auto change_dir = [&](const std::string &next_dir) {
        current_dir = NormalizeDir(next_dir);
        items = ListDirectory(current_dir);
        selected = 0;
        scroll_offset = 0;
    };

    while (running) {
        bool req_up = false, req_down = false, req_left = false, req_right = false;
        bool req_pageup = false, req_pagedown = false;
        bool req_confirm = false, req_run = false, req_back = false;
        bool req_refresh = false, req_settings = false, req_exit = false;

        g_tap.tapped = false;

#ifdef __SWITCH__
        if (!appletMainLoop()) {
            running = false;
            break;
        }
        {
            // SDL_PollEvent is not used in this Switch branch, so pump the
            // operation mode here: keep the window/swap chain at 1280x720 in
            // handheld and 1920x1080 in TV mode (docking while in launcher).
            const AppletOperationMode mode = appletGetOperationMode();
            const int want_w = (mode == AppletOperationMode_Handheld) ? 1280 : 1920;
            const int want_h = (mode == AppletOperationMode_Handheld) ? 720 : 1080;
            int ww = 0, wh = 0;
            SDL_GetWindowSize(win, &ww, &wh);
            if (ww != want_w || wh != want_h) {
                SDL_SetWindowSize(win, want_w, want_h);
                applied_out_w = applied_out_h = 0;
                BootLog("launcher: operation mode=%d window=%dx%d", (int)mode, want_w, want_h);
            }
        }
        PumpNativeTouch(LauncherTouchCallback);
        padUpdate(&pad);
        const u64 kDown = padGetButtonsDown(&pad);
        const u64 kHeld = padGetButtons(&pad);
        const Uint32 now = SDL_GetTicks();
        const bool can_act = (now >= action_cooldown_until);

        if (kDown & HidNpadButton_AnyUp) req_up = true;
        if (kDown & HidNpadButton_AnyDown) req_down = true;
        if (kDown & HidNpadButton_AnyLeft) req_left = true;
        if (kDown & HidNpadButton_AnyRight) req_right = true;
        if (can_act) {
            if (kDown & HidNpadButton_L) req_pageup = true;
            if (kDown & HidNpadButton_R) req_pagedown = true;
            if (kDown & HidNpadButton_A) req_confirm = true;
            if (kDown & HidNpadButton_Y) req_run = true;
            if (kDown & HidNpadButton_B) req_back = true;
            if (kDown & HidNpadButton_X) req_refresh = true;
            if (kDown & HidNpadButton_Minus) req_settings = true;
            if (kDown & HidNpadButton_Plus) req_exit = true;
        }
#else
        SDL_Event ev;
        while (SDL_PollEvent(&ev)) {
            if (ev.type == SDL_QUIT) {
                running = false;
            } else if (ev.type == SDL_WINDOWEVENT &&
                       (ev.window.event == SDL_WINDOWEVENT_SIZE_CHANGED ||
                        ev.window.event == SDL_WINDOWEVENT_RESIZED)) {
                applied_out_w = applied_out_h = 0;
            } else if (ev.type == SDL_KEYDOWN) {
                const SDL_Keycode k = ev.key.keysym.sym;
                const bool repeat = ev.key.repeat != 0;
                if (k == SDLK_UP || k == SDLK_w) req_up = true;
                else if (k == SDLK_DOWN || k == SDLK_s) req_down = true;
                else if (!repeat) {
                    switch (k) {
                    case SDLK_LEFT: req_left = true; break;
                    case SDLK_RIGHT: req_right = true; break;
                    case SDLK_PAGEUP: case SDLK_q: req_pageup = true; break;
                    case SDLK_PAGEDOWN: case SDLK_e: req_pagedown = true; break;
                    case SDLK_RETURN: case SDLK_KP_ENTER: case SDLK_SPACE: req_confirm = true; break;
                    case SDLK_y: req_run = true; break;
                    case SDLK_ESCAPE: case SDLK_BACKSPACE: case SDLK_b: req_back = true; break;
                    case SDLK_r: case SDLK_x: req_refresh = true; break;
                    case SDLK_TAB: case SDLK_MINUS: case SDLK_F1: req_settings = true; break;
                    case SDLK_PLUS: case SDLK_KP_PLUS: req_exit = true; break;
                    default: break;
                    }
                }
            } else if (ev.type == SDL_MOUSEBUTTONDOWN && ev.button.button == SDL_BUTTON_LEFT) {
                int ww = 1280, wh = 720;
                SDL_GetWindowSize(win, &ww, &wh);
                if (ww <= 0) ww = 1;
                if (wh <= 0) wh = 1;
                const float lx = (float)ev.button.x * 1280.0f / (float)ww;
                const float ly = (float)ev.button.y * 720.0f / (float)wh;
                g_tap.tapped = true;
                g_tap.x = lx / 1280.0f;
                g_tap.y = ly / 720.0f;
            } else if (ev.type == SDL_MOUSEWHEEL) {
                if (ev.wheel.y > 0) req_up = true;
                else if (ev.wheel.y < 0) req_down = true;
            }
        }
        const Uint32 now = SDL_GetTicks();
        const bool can_act = (now >= action_cooldown_until);
#endif
        // NOTE: the Switch-only kHeld variable is used in the browse repeat
        // logic; desktop key repeat comes from SDL's own repeat events.
        if (!running) break;
        if (!can_act) {
            req_confirm = req_run = req_back = req_refresh = req_settings = req_exit = false;
        }

        // ------------------------------------------------------------------
        // Settings page
        // ------------------------------------------------------------------
        if (page == LauncherPage::Settings) {
            if (g_tap.tapped) {
                const float px = g_tap.x * 1280.0f;
                const float py = g_tap.y * 720.0f;
                g_tap.tapped = false;
                if (InTopButton(px, py)) {
                    action_cooldown_until = now + 180;
                    page = LauncherPage::Browse;
                    continue;
                }
                if (py >= 140.0f && py <= 218.0f) {
                    action_cooldown_until = now + 180;
                    renderer_idx = (renderer_idx + 1) % kRendererOptionCount;
                    cfg.renderer = kRendererOptions[renderer_idx].key;
                    SaveLauncherConfig(cfg);
                    settings_saved_tick = now;
                    BootLog("launcher: renderer -> %s (touch)", cfg.renderer.c_str());
                    continue;
                }
            }
            if (req_exit) {
                running = false;
                break;
            }
            if (can_act && (req_back || req_settings)) {
                action_cooldown_until = now + 180;
                page = LauncherPage::Browse;
                continue;
            }
            const bool next = req_confirm || req_right;
            const bool prev = req_left;
            if (can_act && (next || prev)) {
                action_cooldown_until = now + 180;
                renderer_idx =
                    (renderer_idx + (next ? 1 : kRendererOptionCount - 1)) % kRendererOptionCount;
                cfg.renderer = kRendererOptions[renderer_idx].key;
                SaveLauncherConfig(cfg);
                settings_saved_tick = now;
                BootLog("launcher: renderer -> %s (saved to %s)", cfg.renderer.c_str(),
                     LauncherConfigPath().c_str());
                continue;
            }

            apply_output_scale();
            ensure_fonts();
            SDL_SetRenderDrawColor(renderer, 20, 24, 34, 255);
            SDL_RenderClear(renderer);
            SDL_SetRenderDrawColor(renderer, 30, 36, 52, 255);
            SDL_Rect s_header{0, 0, 1280, 86};
            SDL_RenderFillRect(renderer, &s_header);
            DrawText(renderer, font_title, Tr("设置", "Settings"), 50.0f, 20.0f,
                     SDL_Color{240, 244, 255, 255});
            DrawText(renderer, font_sub,
                     FitText(font_sub, std::string(Tr("保存到 ", "Saved to ")) + LauncherConfigPath(), 1060.0f),
                     50.0f, 56.0f, SDL_Color{150, 162, 185, 255});
            DrawTopButton(renderer, font_sub, Tr("返回", "Back"), true);

            SDL_Rect card{50, 140, 1180, 78};
            SDL_SetRenderDrawColor(renderer, 58, 115, 215, 255);
            SDL_RenderFillRect(renderer, &card);
            DrawText(renderer, font_item, Tr("渲染后端", "Renderer"), 74.0f, 164.0f,
                     SDL_Color{255, 255, 255, 255});
            DrawText(renderer, font_item,
                     Tr(kRendererOptions[renderer_idx].label_zh, kRendererOptions[renderer_idx].label_en),
                     760.0f, 164.0f, SDL_Color{255, 255, 255, 255});

            std::string desc = std::string(Tr("说明: ", "Note: ")) +
                               Tr(kRendererOptions[renderer_idx].desc_zh,
                                  kRendererOptions[renderer_idx].desc_en) +
                               Tr("    （右 / A: 下一个，左: 上一个）",
                                  "    (right / A: next, left: previous)");
            DrawText(renderer, font_sub, FitText(font_sub, desc, 1180.0f), 50.0f, 242.0f,
                     SDL_Color{185, 198, 224, 255});
            DrawText(renderer, font_sub, Tr("A / 右: 切换渲染后端    左: 下一个     B: 返回列表",
                                            "A / right: cycle renderer    left: previous    B: back"),
                     50.0f, 276.0f, SDL_Color{150, 162, 185, 255});

            std::string last_line = Tr("上次运行: ", "Last played: ");
            last_line += cfg.last_target.empty() ? std::string(Tr("（无）", "(none)")) : cfg.last_target;
            DrawText(renderer, font_sub, FitText(font_sub, last_line, 1180.0f), 50.0f, 320.0f,
                     SDL_Color{150, 162, 185, 255});

            if (settings_saved_tick != 0 && (now - settings_saved_tick) < 2000) {
                DrawText(renderer, font_sub, Tr("已保存", "Saved"), 760.0f, 276.0f,
                         SDL_Color{140, 235, 170, 255});
            }

            SDL_SetRenderDrawColor(renderer, 26, 31, 44, 255);
            SDL_Rect s_footer{0, 650, 1280, 70};
            SDL_RenderFillRect(renderer, &s_footer);
            DrawText(renderer, font_sub,
                     Tr("B: 返回列表    +: 退出    改动立即写入 ini，下次启动继续生效",
                        "B: back to list    +: exit    changes are saved to ini immediately"),
                     50.0f, 664.0f, SDL_Color{185, 198, 224, 255});

            SDL_RenderPresent(renderer);
            SDL_Delay(16);
            continue;
        }

        // ------------------------------------------------------------------
        // Browse page
        // ------------------------------------------------------------------
        if (g_tap.tapped) {
            const float px = g_tap.x * 1280.0f;
            const float py = g_tap.y * 720.0f;
            if (InTopButton(px, py)) {
                g_tap.tapped = false;
                action_cooldown_until = now + 180;
                page = LauncherPage::Settings;
                continue;
            }
        }

        if (req_exit) {
            running = false;
            break;
        }
        if (req_back) {
            action_cooldown_until = now + 180;
            if (current_dir != RootPath()) {
                change_dir(GetParentDir(current_dir));
                continue;
            }
            running = false;
            break;
        }
        if (req_refresh) {
            action_cooldown_until = now + 180;
            change_dir(current_dir);
            continue;
        }
        if (req_settings) {
            action_cooldown_until = now + 180;
            page = LauncherPage::Settings;
            continue;
        }

        if (!items.empty()) {
            const int total = (int)items.size();

            bool move_up = req_up;
            bool move_down = req_down;
#ifdef __SWITCH__
            // Stick/d-pad hold repeat, same timing as krkrsdl3's launcher.
            float sy = (float)padGetStickPos(&pad, 0).y / 32767.0f;
            if (sy < -1.0f) sy = -1.0f;
            if (sy > 1.0f) sy = 1.0f;
            const bool stick_up = (sy > 0.5f);
            const bool stick_down = (sy < -0.5f);
            move_up = move_up || (stick_up && !prev_stick_up);
            move_down = move_down || (stick_down && !prev_stick_down);
            prev_stick_up = stick_up;
            prev_stick_down = stick_down;

            if (move_up || move_down) {
                last_repeat_tick = now + 320;
            } else if (now >= last_repeat_tick) {
                if ((kHeld & HidNpadButton_AnyUp) || stick_up) {
                    move_up = true;
                    last_repeat_tick = now + 150;
                } else if ((kHeld & HidNpadButton_AnyDown) || stick_down) {
                    move_down = true;
                    last_repeat_tick = now + 150;
                }
            }
#endif
            if (move_up) {
                selected = (selected - 1 + total) % total;
            } else if (move_down) {
                selected = (selected + 1) % total;
            } else if (req_pageup) {
                selected = std::max(0, selected - visible_rows);
            } else if (req_pagedown) {
                selected = std::min(total - 1, selected + visible_rows);
            }

            if (selected < scroll_offset) scroll_offset = selected;
            if (selected >= scroll_offset + visible_rows) scroll_offset = selected - visible_rows + 1;

            const BrowserEntry &cur = items[selected];

            // Touch tap on a list row: main area = A, right 230px on a
            // directory = Y (run directory directly), same as krkrsdl3.
            if (g_tap.tapped) {
                const float px = g_tap.x * 1280.0f;
                const float py = g_tap.y * 720.0f;
                const float list_x = 50.0f, list_w = 1180.0f;
                const float list_y0 = 104.0f, row_h = 64.0f;
                if (px >= list_x && px <= list_x + list_w && py >= list_y0 &&
                    py < list_y0 + visible_rows * row_h) {
                    const int row = (int)((py - list_y0) / row_h);
                    const int idx = scroll_offset + row;
                    if (row >= 0 && row < visible_rows && idx < total) {
                        selected = idx;
                        const BrowserEntry &tapped_item = items[idx];
                        if (tapped_item.type == EntryType::ParentDir) {
                            action_cooldown_until = now + 180;
                            change_dir(tapped_item.full_path);
                            g_tap.tapped = false;
                            continue;
                        } else if (tapped_item.type == EntryType::Directory) {
                            action_cooldown_until = now + 180;
                            if (px >= list_x + list_w - 230.0f) {
                                out_target_path = tapped_item.full_path;
                                accepted = true;
                                running = false;
                            } else {
                                change_dir(tapped_item.full_path);
                                g_tap.tapped = false;
                                continue;
                            }
                        } else {
                            out_target_path = NormalizeDir(current_dir);
                            accepted = true;
                            running = false;
                        }
                    }
                }
            }

            if (running && req_confirm) {
                action_cooldown_until = now + 180;
                if (cur.type == EntryType::ParentDir || cur.type == EntryType::Directory) {
                    change_dir(cur.full_path);
                    continue;
                }
                out_target_path = NormalizeDir(current_dir);
                accepted = true;
                running = false;
            }
            if (running && req_run) {
                action_cooldown_until = now + 180;
                if (cur.type == EntryType::Directory) {
                    out_target_path = cur.full_path;
                    accepted = true;
                    running = false;
                } else if (current_dir != RootPath()) {
                    out_target_path = NormalizeDir(current_dir);
                    accepted = true;
                    running = false;
                }
            }
        }
        if (!running) break;

        apply_output_scale();
        ensure_fonts();
        SDL_SetRenderDrawColor(renderer, 20, 24, 34, 255);
        SDL_RenderClear(renderer);

        SDL_SetRenderDrawColor(renderer, 30, 36, 52, 255);
        SDL_Rect header{0, 0, 1280, 86};
        SDL_RenderFillRect(renderer, &header);

        DrawText(renderer, font_title,
                 std::string(Tr("当前目录: ", "Directory: ")) + FitText(font_title, current_dir, 1030.0f),
                 50.0f, 24.0f, SDL_Color{240, 244, 255, 255});
        DrawTopButton(renderer, font_sub, Tr("设置", "Settings"), false);

        if (items.empty()) {
            DrawText(renderer, font_item,
                     Tr("（当前目录为空，按 B 键返回上一级目录）",
                        "(empty directory - press B to go up)"),
                     80.0f, 220.0f, SDL_Color{255, 190, 120, 255});
        } else {
            const int total = (int)items.size();
            const int end = std::min(total, scroll_offset + visible_rows);
            for (int i = scroll_offset; i < end; ++i) {
                const int row = i - scroll_offset;
                const float y = 104.0f + row * 64.0f;
                const bool is_sel = (i == selected);
                const BrowserEntry &item = items[i];

                SDL_Rect card{50, (int)y, 1180, 56};
                if (is_sel) SDL_SetRenderDrawColor(renderer, 58, 115, 215, 255);
                else SDL_SetRenderDrawColor(renderer, 34, 40, 56, 255);
                SDL_RenderFillRect(renderer, &card);

                if (item.type == EntryType::Directory) {
                    SDL_Rect run_btn{50 + 1180 - 220, (int)y + 6, 210, 44};
                    SDL_SetRenderDrawColor(renderer, is_sel ? 38 : 44, is_sel ? 160 : 120, 96, 255);
                    SDL_RenderFillRect(renderer, &run_btn);
                    DrawText(renderer, font_sub, Tr("Y / 点此直接运行", "Y / tap to run"),
                             run_btn.x + 22.0f, y + 15.0f, SDL_Color{255, 255, 255, 255});
                }

                SDL_Color name_color = SDL_Color{230, 235, 245, 255};
                if (item.type == EntryType::Directory)
                    name_color = is_sel ? SDL_Color{255, 255, 255, 255} : SDL_Color{150, 210, 255, 255};
                else if (item.type == EntryType::LaunchFile)
                    name_color = is_sel ? SDL_Color{255, 255, 255, 255} : SDL_Color{170, 245, 190, 255};

                const bool is_dir = (item.type == EntryType::Directory);
                const float name_max_w = is_dir ? (item.launchable ? 790.0f : 900.0f) : 840.0f;
                DrawText(renderer, font_item, FitText(font_item, item.name, name_max_w), 74.0f,
                         y + 12.0f, name_color);

                if (is_dir && item.launchable) {
                    DrawText(renderer, font_sub, Tr("[可启动]", "[launchable]"), 888.0f, y + 16.0f,
                             is_sel ? SDL_Color{235, 242, 255, 255} : SDL_Color{140, 235, 170, 255});
                } else if (!is_dir) {
                    DrawText(renderer, font_sub, FitText(font_sub, item.tag, 300.0f), 960.0f,
                             y + 16.0f,
                             is_sel ? SDL_Color{235, 242, 255, 255}
                                    : SDL_Color{150, 162, 185, 255});
                }
            }
        }

        SDL_SetRenderDrawColor(renderer, 26, 31, 44, 255);
        SDL_Rect footer{0, 650, 1280, 70};
        SDL_RenderFillRect(renderer, &footer);
#ifdef __SWITCH__
        DrawText(renderer, font_sub,
                 Tr("A: 打开目录/启动归档   Y: 直接运行高亮目录   B: 返回上级(根目录退出)   X: 刷新",
                    "A: open / launch   Y: run highlighted dir   B: up (exit at root)   X: refresh"),
                 50.0f, 664.0f, SDL_Color{185, 198, 224, 255});
        DrawText(renderer, font_sub,
                 Tr("摇杆 / D-pad: 选择    L / R: 翻页    -: 设置(或点右上角)    +: 退出",
                    "Stick / D-pad: select    L / R: page    -: settings (or top-right)    +: exit"),
                 50.0f, 692.0f, SDL_Color{140, 155, 182, 255});
#else
        DrawText(renderer, font_sub,
                 Tr("Enter: 打开目录/启动归档   Y: 直接运行高亮目录   Esc: 返回上级(根目录退出)   R: 刷新",
                    "Enter: open / launch   Y: run highlighted dir   Esc: up (exit at root)   R: refresh"),
                 50.0f, 664.0f, SDL_Color{185, 198, 224, 255});
        DrawText(renderer, font_sub,
                 Tr("方向键: 选择    PgUp/PgDn: 翻页    Tab: 设置(或点右上角)    鼠标点击即可操作",
                    "Arrows: select    PgUp/PgDn: page    Tab: settings (or top-right)    mouse click"),
                 50.0f, 692.0f, SDL_Color{140, 155, 182, 255});
#endif

        SDL_RenderPresent(renderer);
        SDL_Delay(16);
    }

    if (accepted) {
        cfg.last_target = out_target_path;
        SaveLauncherConfig(cfg);
        BootLog("launcher: target=%s renderer=%s (saved to %s)", cfg.last_target.c_str(),
             cfg.renderer.c_str(), LauncherConfigPath().c_str());
    } else {
        BootLog("launcher: cancelled by user");
    }

    if (font_title) TTF_CloseFont(font_title);
    if (font_item) TTF_CloseFont(font_item);
    if (font_sub) TTF_CloseFont(font_sub);
    SDL_DestroyRenderer(renderer);
    SDL_DestroyWindow(win);
    TTF_Quit();
    SDL_Quit();
    return accepted;
}

} // namespace advhd
