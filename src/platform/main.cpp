// AdvHD compatibility runtime - SDL3 host (rendering / audio / input / title UI)
#include "config.h"
#include "nativesave.h"
#include "movie.h"
#include "luaui.h"
#include "core/pna.h"
#include "core/util.h"
#include "core/vm.h"

#include "sdlcompat.h"
#include "audio.h"
#include <png.h>

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <map>
#include <memory>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>
#include <sys/stat.h>
#include <unistd.h>
#include <dirent.h>

#ifdef __SWITCH__
#include <switch.h>
// libnx 新进程入口钩子：把 stdout/stderr 重定向到 nxlink -s 的日志服务器。
static int g_vn_romfs_ok = 0;
extern "C" void userAppInit(void)
{
    socketInitializeDefault();
    nxlinkStdio();
    hidInitializeTouchScreen();
    setvbuf(stdout, NULL, _IONBF, 0);
    setvbuf(stderr, NULL, _IONBF, 0);
}
extern "C" void userAppExit(void)
{
    socketExit();
    if (g_vn_romfs_ok) { romfsExit(); g_vn_romfs_ok = 0; }
}
extern "C" void __appExit(void)
{
    if (g_vn_romfs_ok) { romfsExit(); g_vn_romfs_ok = 0; }
    fsdevUnmountAll();
    fsExit();
    timeExit();
    hidExit();
    appletExit();
    smExit();
    socketExit();
}

/* Return to the vnrun frontend after the game exits: hbmenu's loader chain-
   loads whatever envSetNextLoad() names once the current NRO ends. */
static int vn_file_is_regular(const char *p) {
    struct stat st;
    return p && p[0] && stat(p, &st) == 0 && S_ISREG(st.st_mode);
}
static void vn_switch_return_to_frontend(const char *self_path) {
    if (!envHasNextLoad()) return;
    char dir[640];
    dir[0] = 0;
    if (self_path && self_path[0]) {
        const char *slash = strrchr(self_path, '/');
        if (slash) {
            size_t n = (size_t)(slash - self_path);
            if (n >= sizeof(dir)) n = sizeof(dir) - 1;
            memcpy(dir, self_path, n);
            dir[n] = 0;
        }
    }
    int want_debug = 0;
    if (self_path) {
        const char *b = strrchr(self_path, '/');
        b = b ? b + 1 : self_path;
        if (strstr(b, "debug")) want_debug = 1;
    }
    static const char *const names[4] = {
        "vnrun.nro", "vnrun-debug.nro",
        "vnrun_switch.nro", "vnrun_switch-debug.nro"
    };
    /* debug kernels prefer the debug frontend, normal kernels prefer vnrun.nro */
    static const int order_norm[4] = { 0, 1, 2, 3 };
    static const int order_dbg[4] = { 1, 0, 3, 2 };
    const int *ord = want_debug ? order_dbg : order_norm;
    /* derive the parent directory cleanly (strip a trailing "/kernels");
       never pass a path containing ".." to envSetNextLoad */
    char parent[640];
    parent[0] = 0;
    if (dir[0]) {
        size_t dl = strlen(dir);
        const char *ks = "/kernels";
        size_t kl = strlen(ks);
        if (dl > kl && strcmp(dir + dl - kl, ks) == 0) {
            size_t n = dl - kl;
            if (n >= sizeof(parent)) n = sizeof(parent) - 1;
            memcpy(parent, dir, n); parent[n] = 0;
        } else {
            const char *s2 = strrchr(dir, '/');
            if (s2 && s2 != dir) {
                size_t n = (size_t)(s2 - dir);
                if (n >= sizeof(parent)) n = sizeof(parent) - 1;
                memcpy(parent, dir, n); parent[n] = 0;
            }
        }
    }
    const char *dirs[4] = { dir, parent, "sdmc:/switch/vnrun", "sdmc:/switch" };
    char cand[800];
    char front[800];
    front[0] = 0;
    for (int d = 0; d < 4 && !front[0]; ++d) {
        if (!dirs[d] || !dirs[d][0]) continue;
        for (int i = 0; i < 4 && !front[0]; ++i) {
            snprintf(cand, sizeof(cand), "%s/%s", dirs[d], names[ord[i]]);
            if (vn_file_is_regular(cand)) { snprintf(front, sizeof(front), "%s", cand); break; }
        }
    }
    if (!front[0]) {
        const char *fb = "sdmc:/switch/vnrun/vnrun.nro";
        if (vn_file_is_regular(fb)) snprintf(front, sizeof(front), "%s", fb);
    }
    if (!front[0]) return;
    char args[900];
    snprintf(args, sizeof(args), "\"%s\"", front);
    envSetNextLoad(front, args);
}

// NWindow / EGL surface 必须匹配主机操作模式：掌机 1280x720，TV 1920x1080。
static void switchNativeSize(int &w, int &h)
{
    if (appletGetOperationMode() == AppletOperationMode_Handheld) {
        w = 1280;
        h = 720;
    } else {
        w = 1920;
        h = 1080;
    }
}

// ---- 摇杆模拟鼠标光标 + 手柄按键（与 krkr 同款方案） ---------------------
// 左摇杆 0.55 屏/秒（径向 15% 死区、单帧上限 0.015），右摇杆上下滚轮（110ms/格）；
// A=左键，B=右键，Y=Ctrl（跳过）；首次大幅推杆后显示光标，触摸接管后隐藏。
static PadState g_pad_state;
static int g_pad_inited = 0;
static float g_pad_cx = 0.5f, g_pad_cy = 0.5f;
static int g_pad_visible = 0, g_pad_armed = 1;
static int g_pad_left_down = 0, g_pad_right_down = 0;
static Uint64 g_pad_last_ms = 0, g_pad_last_scroll = 0;
static void sw_pad_deadzone(Sint16 rx, Sint16 ry, float &ox, float &oy) {
    const float dz = 0.15f;
    float x = (float)rx / 32767.0f, y = (float)ry / 32767.0f;
    float mag = std::sqrt(x * x + y * y);
    if (mag <= dz) { ox = oy = 0.0f; return; }
    if (mag > 1.0f) { x /= mag; y /= mag; mag = 1.0f; }
    float k = ((mag - dz) / (1.0f - dz)) / mag;
    ox = x * k; oy = y * k;
}
static void sw_pad_motion(SDL_Window *win) {
    if (!win) return;
    int ww = 1280, wh = 720;
    SDL_GetWindowSize(win, &ww, &wh);
    SDL_Event ev; SDL_zero(ev);
    ev.type = SDL_EVENT_MOUSE_MOTION;
    ev.motion.windowID = SDL_GetWindowID(win);
    ev.motion.x = g_pad_cx * (float)(ww > 0 ? ww - 1 : 0);
    ev.motion.y = g_pad_cy * (float)(wh > 0 ? wh - 1 : 0);
    ev.motion.state = (g_pad_left_down ? SDL_BUTTON_LMASK : 0) | (g_pad_right_down ? SDL_BUTTON_RMASK : 0);
    SDL_PushEvent(&ev);
}
static void sw_pad_button(SDL_Window *win, int button, int down) {
    if (!win) return;
    sw_pad_motion(win);
    int ww = 1280, wh = 720;
    SDL_GetWindowSize(win, &ww, &wh);
    SDL_Event ev; SDL_zero(ev);
    ev.type = down ? SDL_EVENT_MOUSE_BUTTON_DOWN : SDL_EVENT_MOUSE_BUTTON_UP;
    ev.button.windowID = SDL_GetWindowID(win);
    ev.button.button = (Uint8)button;
    ev.button.down = down ? true : false;
    ev.button.clicks = 1;
    ev.button.x = g_pad_cx * (float)(ww > 0 ? ww - 1 : 0);
    ev.button.y = g_pad_cy * (float)(wh > 0 ? wh - 1 : 0);
    SDL_PushEvent(&ev);
}
static void sw_pad_key(SDL_Keycode key, SDL_Scancode sc, int down) {
    SDL_Event ev; SDL_zero(ev);
    ev.type = down ? SDL_EVENT_KEY_DOWN : SDL_EVENT_KEY_UP;
    ev.key.key = key;
    ev.key.scancode = sc;
    ev.key.down = down ? true : false;
    ev.key.mod = down ? SDL_KMOD_LCTRL : 0;
    SDL_PushEvent(&ev);
}
static void sw_pad_hide_cursor(void) { g_pad_visible = 0; g_pad_armed = 0; }
static void sw_pad_poll(SDL_Window *win) {
    if (!win) return;
    if (!g_pad_inited) {
        padConfigureInput(1, HidNpadStyleSet_NpadStandard);
        padInitializeDefault(&g_pad_state);
        g_pad_inited = 1;
    }
    padUpdate(&g_pad_state);
    static int conn_logged = -1;
    int conn = padIsConnected(&g_pad_state) ? 1 : 0;
    if (conn != conn_logged) { conn_logged = conn; fprintf(stderr, "[SW_PAD] connected=%d\n", conn); }
    if (!conn) return;
    HidAnalogStickState L = padGetStickPos(&g_pad_state, 0);
    HidAnalogStickState R = padGetStickPos(&g_pad_state, 1);
    float lx = 0, ly = 0, rx = 0, ry = 0;
    sw_pad_deadzone((Sint16)L.x, (Sint16)L.y, lx, ly);
    sw_pad_deadzone((Sint16)R.x, (Sint16)R.y, rx, ry);
    ly = -ly; ry = -ry; // 摇杆 Y 向上为正 -> 屏幕向下为正
    float mag = std::sqrt(lx * lx + ly * ly);
    if (g_pad_armed) { if (mag > 0.0f) g_pad_visible = 1; }
    else if (mag > 0.5f) { g_pad_armed = 1; g_pad_visible = 1; }

    Uint64 now = SDL_GetTicks();
    if (g_pad_last_ms == 0) g_pad_last_ms = now;
    float dt = (float)(now - g_pad_last_ms) / 1000.0f;
    g_pad_last_ms = now;
    if (dt > 0.033f) dt = 0.033f;
    if (!g_pad_left_down && !g_pad_right_down && g_pad_visible && (lx != 0 || ly != 0)) {
        float dx = lx * 0.55f * dt, dy = ly * 0.55f * dt;
        float sm = std::sqrt(dx * dx + dy * dy);
        if (sm > 0.015f) { dx *= 0.015f / sm; dy *= 0.015f / sm; }
        float nx = std::max(0.0f, std::min(1.0f, g_pad_cx + dx));
        float ny = std::max(0.0f, std::min(1.0f, g_pad_cy + dy));
        if ((nx - g_pad_cx) * (nx - g_pad_cx) + (ny - g_pad_cy) * (ny - g_pad_cy) >= 0.002f * 0.002f) {
            g_pad_cx = nx; g_pad_cy = ny;
            sw_pad_motion(win);
        }
    }
    if (ry != 0.0f && now - g_pad_last_scroll >= 110) {
        int dy = ry < 0.0f ? 1 : -1;
        int ww = 1280, wh = 720;
        SDL_GetWindowSize(win, &ww, &wh);
        SDL_Event ev; SDL_zero(ev);
        ev.type = SDL_EVENT_MOUSE_WHEEL;
        ev.wheel.windowID = SDL_GetWindowID(win);
        ev.wheel.y = (float)dy;
        ev.wheel.direction = SDL_MOUSEWHEEL_NORMAL;
        ev.wheel.mouse_x = g_pad_cx * (float)(ww > 0 ? ww - 1 : 0);
        ev.wheel.mouse_y = g_pad_cy * (float)(wh > 0 ? wh - 1 : 0);
        SDL_PushEvent(&ev);
        g_pad_last_scroll = now;
    }

    Uint64 bd = padGetButtonsDown(&g_pad_state), bu = padGetButtonsUp(&g_pad_state);
    if ((bd | bu) & (HidNpadButton_A | HidNpadButton_B)) {
        if (bd & (HidNpadButton_A | HidNpadButton_B)) { g_pad_armed = 1; g_pad_visible = 1; }
        if (g_pad_visible) {
            if (bd & HidNpadButton_A) { g_pad_left_down = 1; sw_pad_button(win, SDL_BUTTON_LEFT, 1); }
            if (bu & HidNpadButton_A) { g_pad_left_down = 0; sw_pad_button(win, SDL_BUTTON_LEFT, 0); }
            if (bd & HidNpadButton_B) { g_pad_right_down = 1; sw_pad_button(win, SDL_BUTTON_RIGHT, 1); }
            if (bu & HidNpadButton_B) { g_pad_right_down = 0; sw_pad_button(win, SDL_BUTTON_RIGHT, 0); }
        }
    }
    if (bd & HidNpadButton_Y) sw_pad_key(SDLK_LCTRL, SDL_SCANCODE_LCTRL, 1);
    if (bu & HidNpadButton_Y) sw_pad_key(SDLK_LCTRL, SDL_SCANCODE_LCTRL, 0);
}
static unsigned char *g_cur_rgba = nullptr;
static int g_cur_w = 0, g_cur_h = 0, g_cur_hx = 0, g_cur_hy = 0, g_cur_state = 0;
static SDL_Texture *g_cur_tex = nullptr;
static SDL_Renderer *g_cur_ren = nullptr;
static uint32_t sw_cur_u32(const unsigned char *p) {
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}
static int sw_cur_load(void) {
    if (g_cur_state) return g_cur_state == 1;
    g_cur_state = 2;
    FILE *f = fopen("romfs:/default.cur", "rb");
    if (!f) f = fopen("sdmc:/switch/vnrun/default.cur", "rb");
    if (!f) return 0;
    fseek(f, 0, SEEK_END); long len = ftell(f); fseek(f, 0, SEEK_SET);
    if (len < 22) { fclose(f); return 0; }
    unsigned char *d = (unsigned char *)malloc((size_t)len);
    if (!d || fread(d, 1, (size_t)len, f) != (size_t)len) { free(d); fclose(f); return 0; }
    fclose(f);
    uint16_t type = (uint16_t)(d[2] | (d[3] << 8));
    uint16_t count = (uint16_t)(d[4] | (d[5] << 8));
    if (type != 2 || count == 0 || 6 + (size_t)count * 16 > (size_t)len) { free(d); return 0; }
    int best = 0, bestArea = -1;
    for (int i = 0; i < (int)count; ++i) {
        const unsigned char *e = d + 6 + i * 16;
        int w = e[0] ? e[0] : 256, h = e[1] ? e[1] : 256;
        if (w * h > bestArea) { bestArea = w * h; best = i; }
    }
    const unsigned char *e = d + 6 + best * 16;
    int hotX = e[4] | (e[5] << 8), hotY = e[6] | (e[7] << 8);
    uint32_t off = sw_cur_u32(e + 12);
    if ((size_t)off + 40 > (size_t)len) { free(d); return 0; }
    const unsigned char *bmp = d + off;
    int w = (int)sw_cur_u32(bmp + 4), bh = (int)sw_cur_u32(bmp + 8);
    uint16_t bpp = (uint16_t)(bmp[14] | (bmp[15] << 8));
    uint32_t comp = sw_cur_u32(bmp + 16);
    if (sw_cur_u32(bmp) != 40 || comp != 0 || bpp != 32) { free(d); return 0; }
    int h = bh / 2;
    if (w <= 0 || h <= 0) { free(d); return 0; }
    size_t xorBytes = (size_t)w * (size_t)h * 4;
    size_t maskPitch = ((((size_t)w + 7) / 8) + 3) / 4 * 4;
    size_t maskBytes = maskPitch * (size_t)h;
    if ((size_t)off + 40 + xorBytes + maskBytes > (size_t)len) { free(d); return 0; }
    const unsigned char *xorPix = bmp + 40, *mask = xorPix + xorBytes;
    unsigned char *rgba = (unsigned char *)malloc((size_t)w * (size_t)h * 4);
    if (!rgba) { free(d); return 0; }
    for (int y = 0; y < h; ++y) {
        int sy = h - 1 - y;
        const unsigned char *src = xorPix + (size_t)sy * (size_t)w * 4;
        const unsigned char *mrow = mask + (size_t)sy * maskPitch;
        unsigned char *dst = rgba + (size_t)y * (size_t)w * 4;
        for (int x = 0; x < w; ++x) {
            unsigned char b = src[x*4], g = src[x*4+1], r = src[x*4+2], a = src[x*4+3];
            int masked = (mrow[x >> 3] >> (7 - (x & 7))) & 1;
            if (masked) a = 0; else if (a == 0) a = 255;
            dst[x*4] = r; dst[x*4+1] = g; dst[x*4+2] = b; dst[x*4+3] = a;
        }
    }
    free(d);
    g_cur_rgba = rgba; g_cur_w = w; g_cur_h = h; g_cur_hx = hotX; g_cur_hy = hotY;
    g_cur_state = 1;
    fprintf(stderr, "[CURSOR] default.cur loaded: %dx%d hotspot=(%d,%d)\n", w, h, hotX, hotY);
    return 1;
}
static void sw_pad_draw(SDL_Renderer *ren) {
    if (!ren || !g_pad_visible) return;
    int ow = 0, oh = 0;
    SDL_GetRendererOutputSize(ren, &ow, &oh);
    if (ow <= 0 || oh <= 0) return;
    float wx = g_pad_cx * (float)(ow - 1), wy = g_pad_cy * (float)(oh - 1);
    if (sw_cur_load()) {
        if (!g_cur_tex || g_cur_ren != ren) {
            if (g_cur_tex) SDL_DestroyTexture(g_cur_tex);
            g_cur_ren = ren;
            g_cur_tex = SDL_CreateTexture(ren, SDL_PIXELFORMAT_RGBA32, SDL_TEXTUREACCESS_STATIC, g_cur_w, g_cur_h);
            if (g_cur_tex) {
                SDL_UpdateTexture(g_cur_tex, nullptr, g_cur_rgba, g_cur_w * 4);
                SDL_SetTextureBlendMode(g_cur_tex, SDL_BLENDMODE_BLEND);
                SDL_SetTextureScaleMode(g_cur_tex, SDL_SCALEMODE_NEAREST);
            }
        }
        if (g_cur_tex) {
            float wx0 = wx - (float)g_cur_hx, wy0 = wy - (float)g_cur_hy;
            float lx0 = 0, ly0 = 0, lx1 = 0, ly1 = 0;
            if (SDL_RenderCoordinatesFromWindow(ren, wx0, wy0, &lx0, &ly0) &&
                SDL_RenderCoordinatesFromWindow(ren, wx0 + g_cur_w, wy0 + g_cur_h, &lx1, &ly1)) {
                SDL_FRect dst{lx0, ly0, lx1 - lx0, ly1 - ly0};
                SDL_SetTextureColorMod(g_cur_tex, 255, 255, 255);
                SDL_SetTextureAlphaMod(g_cur_tex, 255);
                SDL_RenderTexture(ren, g_cur_tex, nullptr, &dst);
                return;
            }
        }
    }
    float lx = 0, ly = 0, lx2 = 0, ly2 = 0;
    if (!SDL_RenderCoordinatesFromWindow(ren, wx, wy, &lx, &ly)) return;
    if (!SDL_RenderCoordinatesFromWindow(ren, wx + 14, wy + 14, &lx2, &ly2)) return;
    float w = lx2 - lx, h = ly2 - ly;
    if (w <= 0) w = 12; if (h <= 0) h = 12;
    SDL_FRect b{lx - w * 0.75f, ly - h * 0.75f, w * 1.5f, h * 1.5f};
    SDL_FRect f{lx - w * 0.5f, ly - h * 0.5f, w, h};
    SDL_SetRenderDrawColor(ren, 0, 0, 0, 200); SDL_RenderFillRect(ren, &b);
    SDL_SetRenderDrawColor(ren, 255, 255, 255, 255); SDL_RenderFillRect(ren, &f);
    SDL_SetRenderDrawColor(ren, 0, 0, 0, 255); SDL_RenderRect(ren, &f);
}
#endif

namespace {

const int SCREEN_W = 1920;
const int SCREEN_H = 1080;

struct Options {
    std::string gameDir;
    std::string script;
    std::string dumpScript;
    std::string shotsDir;
    std::string dataDir;
    std::string patchDir; // extra loose-file patch overlay (highest priority)
    std::string overlay;
    std::string clicks;
    std::string rclicks;
    std::string moves;
    std::string drags;
    std::string movieTest;
    std::string renderer; // auto|opengles3|opengles2|opengles|opengl|software (empty: env/config)
    std::string rdrags;   // scripted right-button drags (gesture tests)
    double overlayDelay = 0.6;
    bool continueAtStart = false;
    double autosaveAt = -1.0;
    int autoSaveSlot = 0;
    bool autoplay = false;
    double timeScale = 1.0;
    int autoChoice = 0;
    std::vector<int> choicePick; // per-choice autoplay picks (test: --choice-pick)
    double autoDelay = 0.12;
    bool autoDelaySet = false;
    double choiceDelay = 0.05;
    double timerScale = 20.0;
    int titleAction = 0;
    double duration = 0;
    bool noRender = false; // test helper: skip drawing (fast logic-only autoplay)
    double shotInterval = 1.0;
    bool noAudio = false;
    bool legacyUi = false;
    bool fullscreen = false;
    bool noTypewriter = false;
    bool logMessages = false;
    bool verbose = false;
    int width = 1280;
    int height = 720;
};

double nowSec()
{
    static timespec ts0 = {0, 0};
    timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    if (ts0.tv_sec == 0) ts0 = ts;
    return (double)(ts.tv_sec - ts0.tv_sec) + (double)(ts.tv_nsec - ts0.tv_nsec) / 1e9;
}

bool inRect(float mx, float my, int x, int y, int w, int h)
{
    return mx >= x && my >= y && mx < x + w && my < y + h;
}

// ---------------------------------------------------------------------------
// Host
// ---------------------------------------------------------------------------
class Host {
public:
    Host(Game &g, const Options &o) : game_(g), opts_(o) {}
    ~Host() { shutdown(); }

    bool init();
    int run();

private:
    struct Tex {
        SDL_Texture *t = nullptr;
        int w = 0, h = 0;
        bool failed = false;
        uint64_t lastUsed = 0;
    };
    struct BodyLine {
        SDL_Texture *t = nullptr;
        int w = 0, h = 0;
    };
    struct PnaTex {
        SDL_Texture *t = nullptr;
        int x = 0, y = 0, w = 0, h = 0;
        bool ok = false;
    };

    Game &game_;
    Options opts_;

    SDL_Window *win_ = nullptr;
    SDL_Renderer *ren_ = nullptr;
    bool running_ = true;
    double startTime_ = 0;
    bool inTitle_ = false;
    LuaUI luaUi_;
    bool luaReady_ = false;
    bool luaTitleOpened_ = false;
    bool luaPaused_ = false;
    bool luaOverlayHandled_ = false;
    bool pendingTitleResume_ = false;
    bool luaModalWait_ = false;
    double luaUiStart_ = 0;
    bool luaInitTried_ = false;
    bool luaMsgOpen_ = false;
    bool luaButtonsPending_ = false;
    bool luaMenuTrackInit_ = false;
    float luaMenuTrackX_ = 0.f, luaMenuTrackY_ = 0.f;
    bool luaMsgOutEndSent_ = false;
    bool cmdTextInputOn_ = false;
    uint64_t luaMsgSerial_ = 0;
    // read-message tracking for the script's skip rules (skip read only /
    // stop skip at unread messages) persisted in <dataDir>/readstate.txt
    std::unordered_set<std::string> readMsgs_;
    bool readStateDirty_ = false;
    int readStatePending_ = 0;
    std::string curMsgKey_;
    bool curMsgWasRead_ = true;
    bool pendingLogVoice_ = false;
    // Backlog scene thumbnail pending capture (insertLogPreviewLayer): the
    // scene snapshot for the log line appended on the last update is grabbed
    // on the next render pass (before the Lua UI is drawn).
    bool pendingLogThumb_ = false;
    int pendingLogThumbIndex_ = -1;
    std::string lastVoiceFile_;
    void loadReadState();
    void saveReadState();
    std::string readStatePath() const { return pathJoin(dataDir_, "readstate.txt"); }
    size_t luaMsgReveal_ = (size_t)-1;
    bool luaPrevSkip_ = false;
    bool luaPrevAuto_ = false;
    bool choiceSnapSaved_ = false;
    size_t choicePickIdx_ = 0; // next entry of --choice-pick
    bool luaSelectHandled_ = false; // choice menu is drawn/clicked by Lua UI
    bool luaSelectAvail_ = false;
    bool selectDataDirty_ = true;
    int selectRefreshFrames_ = 0;
    std::string luaMsgName_, luaMsgBody_;
    void updateLuaMessageWindow();
    void captureLogThumbnail();
    double titleEnter_ = 0;
    int titleSub_ = 0;          // 0 = main title, 1 = gallery sub-menu
    double mouseDownTime_ = 0;
    float mouseX_ = 0, mouseY_ = 0;
    bool mouseDown_ = false;

#ifdef __SWITCH__
    int switchMode_ = -1;
    Uint32 touchFingerId_ = 0;
    bool touchActive_ = false;
    bool touchWaitRelease_ = false;
    float touchLastNx_ = 0.f, touchLastNy_ = 0.f;
    void syncSwitchWindowSize();
    void pumpSwitchTouch();
#endif

    // fonts
    TTF_Font *fontBody_ = nullptr;
    TTF_Font *fontName_ = nullptr;
    TTF_Font *fontChoice_ = nullptr;
    TTF_Font *fontUi_ = nullptr;
    TTF_Font *fontSmall_ = nullptr;
    TTF_Font *fontBig_ = nullptr;

    // textures
    std::unordered_map<std::string, Tex> texCache_;
    uint64_t frameStamp_ = 1;
    SDL_Texture *dialogTex_ = nullptr;
    int dialogW_ = 0, dialogH_ = 0;
    // offscreen logical frame texture + wide-screen presentation (config "宽屏模式")
    // Logical canvas size defaults to 1920x1080; newer AdvHD titles build their
    // UI/scenes for a different internal size (e.g. 1280x720, exposed through
    // APP_INTERNAL_WIDTH/HEIGHT), which is read from the script suite at init.
    int logicalW_ = 1920, logicalH_ = 1080;
    // Engine generation reported by the game's own script suite
    // (legacygame.lua getGameEngineVersion()): 1.x (e.g. 110, 1.998) vs
    // AdvHD2 2.x (e.g. 210).  Used for version-specific native conventions.
    double engineVersion_ = 0;
    SDL_Texture *frameTex_ = nullptr;
    int frameTexW_ = 0, frameTexH_ = 0;
    float frameScaleX_ = 1.f, frameScaleY_ = 1.f;
    bool useFrameTarget_ = false;
    int aspectMode_ = 0; // 0 letterbox, 1 full stretch, 2 side cut (cover), 3 no scaling
    int lastOutW_ = 0, lastOutH_ = 0;
    int scriptedEvents_ = 0; // scripted test events carry logical coords already

    // body text state
    uint64_t lastSerial_ = 0;
    size_t totalChars_ = 0;
    size_t lastReveal_ = (size_t)-1;
    bool forceReveal_ = false;
    std::vector<std::string> lines_;
    std::vector<BodyLine> bodyLines_;

    // name cache
    std::string lastName_;
    SDL_Texture *nameTex_ = nullptr;
    int nameW_ = 0, nameH_ = 0;

    // choices
    size_t choiceHash_ = 0;
    std::vector<BodyLine> choiceTex_;
    std::vector<BodyLine> choiceBoxTex_;

    // title
    bool titleLoaded_ = false;
    bool titleLoadTried_ = false;
    std::unordered_map<int, PnaTex> titleTex_;
    bool titleMusicOn_ = false;

    // toast
    std::string toast_;
    double toastUntil_ = 0;

    // audio
    bool audioOk_ = false;
    std::string curBgm_;
    std::string curBgmSlot_;
    bool curBgmFromLua_ = false;
    std::vector<uint8_t> bgmData_;
    Mix_Music *music_ = nullptr;
    std::vector<uint8_t> voiceData_;
    Mix_Chunk *voiceChunk_ = nullptr;
    struct SeSlot {
        int channel = -1;
        Mix_Chunk *chunk = nullptr;
    };
    std::map<std::string, SeSlot> seSlots_;

    // screenshots
    int shotIndex_ = 0;
    double lastShot_ = -100;

    // ------------------------------------------------------------------
    // system UI (config / save-load / gallery / in-game menu)
    // ------------------------------------------------------------------
public:
    enum class Overlay { None, Config, Load, Save, GameMenu, GalleryCg, CgView, GalleryScene, GalleryMusic };

private:
    Overlay overlay_ = Overlay::None;
    Overlay overlayFrom_ = Overlay::None;
    bool overlayTriggered_ = false;
    bool autoSaved_ = false;
    bool returnToGallery_ = false;
    UserConfig cfg_;
    std::string dataDir_;
    std::string cfgPath_;
    // master volume / mute set by the script's Config -> Sound page
    int masterVolume_ = 100;
    bool masterMute_ = false;

    // save/load screen
    int slotPage_ = 0;
    std::vector<SaveSlotMeta> slotMeta_;
    std::unordered_map<std::string, SDL_Texture *> slotThumb_;
    std::vector<uint8_t> pendingShot_;
    int pendingShotW_ = 0, pendingShotH_ = 0;

    // config screen
    int dragSlider_ = -1;

    // UI backdrops
    bool uiBgTried_ = false;
    SDL_Texture *galleryBg_ = nullptr;
    int galleryBgX_ = 0, galleryBgY_ = 0, galleryBgW_ = 0, galleryBgH_ = 0;
    SDL_Texture *configBg_ = nullptr;
    int configBgW_ = 0, configBgH_ = 0;

    // CG gallery
    bool cgLoaded_ = false;
    std::vector<std::string> cgList_;
    int cgPage_ = 0;
    int cgViewIdx_ = -1;
    std::unordered_map<std::string, SDL_Texture *> thumbs_;
    int thumbBudget_ = 0;

    // scene replay gallery
    struct SceneItem {
        int id = 0;
        std::string script;
        std::string summary;
        bool summaryTried = false;
    };
    bool sceneLoaded_ = false;
    std::vector<SceneItem> sceneList_;
    int scenePage_ = 0;

    // music gallery
    bool bgmListLoaded_ = false;
    std::vector<std::string> bgmList_;
    std::string musicSel_;

    // scripted clicks (headless UI tests): "<t>:<x>,<y>;..."
    struct ScriptedClick {
        double t = 0;
        int x = 0, y = 0;
        bool done = false;
        int button = SDL_BUTTON_LEFT;
    };
    struct ScriptedDrag {
        double t = 0;
        int x1 = 0, y1 = 0, x2 = 0, y2 = 0;
        int stage = 0;
        double nextT = 0;
        bool done = false;
        int button = SDL_BUTTON_LEFT;
    };
    std::vector<ScriptedClick> clicks_;
    std::vector<ScriptedClick> rclicks_;
    std::vector<ScriptedClick> moves_;
    std::vector<ScriptedDrag> drags_;
    std::vector<ScriptedDrag> rdrags_;
    void parseClicks(const std::string &spec, std::vector<ScriptedClick> &out, int button = SDL_BUTTON_LEFT);
    void parseMoves(const std::string &spec);
    void parseDrags(const std::string &spec, std::vector<ScriptedDrag> &out);
    // right-button gesture swipe tracking
    bool rButtonTracking_ = false;
    bool rGestureEnabled_ = false;
    int rStartX_ = 0, rStartY_ = 0;
    int rGestureDir_ = -1;
    double rDownTime_ = 0.0;

    // movie playback (PlayMovie / ED.dat)
    MoviePlayer movie_;
    bool movieActive_ = false;
    bool movieTestMode_ = false;
    bool movieTestStarted_ = false;
    SDL_Texture *movieTex_ = nullptr;
    int movieTexW_ = 0, movieTexH_ = 0;
    uint64_t movieSerial_ = 0;
    void updateMovie(double dt);
    bool startMovie(const std::string &file);
    void finishMovie(bool skipped);
    void skipMovie();
    void renderMovie();
    std::string resolveGameFile(const std::string &name) const;

    // helpers ------------------------------------------------------------
    void shutdown();
    SDL_Texture *makeTextureFromMemory(const std::vector<uint8_t> &bytes, int &w, int &h);
    SDL_Texture *loadTexFromFile(const std::string &path);
    Tex *getTex(ResKind kind, const std::string &name);
    Tex *getSceneTex(const std::string &image, const std::vector<uint16_t> &frames);
    void loadDialogFrame();
    void loadTitle();
    void evictTextures();

    void handleEvent(const SDL_Event &ev);
    void onPrimaryClick();
    void onTitleClick();
    void onOverlayClick();
    void onEscape();
    void openNamedOverlay(const std::string &name);
    void processAudio();
    void audioPlayBgm(const std::string &file, const std::string &archive = std::string(),
                      const std::string &slot = std::string(), bool fromLua = false);
    void audioStopBgm(float fade, const std::string &slot = "*", int source = 0);
    void loadGlobalFlags();
    void saveGlobalFlags();
    void audioPlayVoice(const std::string &file);
    void audioPlaySe(const std::string &slot, const std::string &file, const std::string &archive = std::string());
    void audioStopChannel(const std::string &slot, float fade);
    void applyConfig(bool applyFullscreen);
    int effectiveVolume(int base) const { return masterMute_ ? 0 : base * masterVolume_ / 100; }
    void applyAudioVolumes();
    void syncLuaVolume(const std::string &kind);
    void toggleFullscreen();
    void computePresentRect(int ow, int oh, SDL_Rect &dst) const;
    void presentFrame();
    void setLogicalSize(int w, int h);
    // Recreate/resize the offscreen frame target to match the current window
    // presentation scale (>=1, capped) so UI text can be rasterised at the
    // real output pixel density instead of being upscaled from the logical
    // canvas.
    void ensureFrameTarget();
    void windowToLogical(float wx, float wy, float &lx, float &ly) const;
    void applyWindowSize(int w, int h);
    void notifyScreenChanged();
    int latestExistingSlot(int base, int count) const;
    bool capturingShot_ = false;
    Uint32 lastCaptureMs_ = 0;
    bool luaPrevHopup_ = false;
    bool luaPrevHopupInit_ = false;
    int pendingSavePageRefresh_ = 0; // frames left to tell the save page to rebuild after saving
    bool pendingStopSkip_ = false;
    std::string registryPath() const { return pathJoin(dataDir_, "lua_registry.txt"); }

    // overlays / persistence
    void openConfig(Overlay from);
    void openLoad(Overlay from);
    void openSave(Overlay from);
    void closeOverlay();
    void refreshSlots();
    void clearSlotThumbs();
    void capturePendingShot();
    bool doSaveSlot(int slot);
    bool doLoadFile(const std::string &path, const char *okToast = "读取成功");
    void doContinue();
    void returnToTitle();
    void updateConfigSlider(int idx);

    void openGalleryCg();
    void openGalleryScene();
    void openGalleryMusic();
    void closeGalleryMusic();
    void startReplay(int id);
    void ensureUiBackgrounds();
    void ensureCgList();
    void ensureSceneList();
    void ensureBgmList();
    void ensureSceneSummary(SceneItem &it);
    SDL_Texture *getThumb(const std::string &name, bool &pending);
    void cgStep(int delta);

    void updateBody();
    size_t revealedChars() const;
    std::vector<std::string> wrapText(TTF_Font *font, const std::string &text, int maxW);
    void drawTextShaded(const std::string &s, TTF_Font *font, int x, int y, SDL_Color col, int shadow = 2);
    void drawText(const std::string &s, TTF_Font *font, int x, int y, SDL_Color col, bool center = false, bool shadow = true);
    void drawTextureRect(SDL_Texture *t, int x, int y, int w, int h, int pivotMode = 0, float alpha = 1.f, float rot = 0.f,
                         float colR = 1.f, float colG = 1.f, float colB = 1.f);
    void fillRect(int x, int y, int w, int h, Uint8 r, Uint8 g, Uint8 b, Uint8 a);
    void drawRectOutline(int x, int y, int w, int h, SDL_Color c, int thickness = 2);
    void drawButton(int x, int y, int w, int h, const std::string &label, bool hover, bool active = false, bool enabled = true);
    void resetBodyCache();
    void resetChoiceCache();

    void render();
    void renderScene();
    void renderMessage();
    void renderChoices();
    void renderTitle();
    void renderToast();
    void renderConfig();
    void renderSlots();
    void renderGameMenu();
    void renderGalleryCg();
    void renderCgView();
    void renderGalleryScene();
    void renderGalleryMusic();
    void saveScreenshot(const std::string &path);
    void toast(const std::string &msg) { toast_ = msg; toastUntil_ = nowSec() + 2.2; }
};

static const char *glString(unsigned int name)
{
    typedef const unsigned char *(*GetStringFn)(unsigned int);
    GetStringFn fn = (GetStringFn)(void *)SDL_GL_GetProcAddress("glGetString");
    if (!fn) return nullptr;
    return (const char *)fn(name);
}

// ---------------------------------------------------------------------------
bool Host::init()
{
    // Prefer native Wayland when a compositor is present; fall back to X11/XWayland.
    bool preferWayland = false;
    const char *waylandDisp = getenv("WAYLAND_DISPLAY");
    if (!getenv("SDL_VIDEODRIVER") && waylandDisp && *waylandDisp) {
        preferWayland = true;
        SDL_SetHint(SDL_HINT_VIDEO_DRIVER, "wayland");
    }
    if (!SDL_Init(SDL_INIT_VIDEO | SDL_INIT_EVENTS)) {
        if (preferWayland) {
            SDL_SetHint(SDL_HINT_VIDEO_DRIVER, "x11");
            if (SDL_Init(SDL_INIT_VIDEO | SDL_INIT_EVENTS)) preferWayland = false;
        }
        if (preferWayland) {
            fprintf(stderr, "SDL_Init failed: %s\n", SDL_GetError());
            return false;
        }
        fprintf(stderr, "SDL_Init failed: %s\n", SDL_GetError());
    }
    // Renderer backend selection: CLI --renderer > env ADVHD_RENDERER >
    // config.txt renderer= > auto.
    // Priority (same as lune / krkr): Vulkan > OpenGL ES 3 > OpenGL ES 2 > OpenGL > software.
    std::string req = opts_.renderer;
    if (req.empty()) {
        const char *env = getenv("ADVHD_RENDERER");
        if (env && *env) req = env;
    }
    if (req.empty()) {
        std::string dd = resolveDataDir(game_.resources().gameDir(), opts_.dataDir);
        UserConfig tmp;
        if (tmp.load(pathJoin(dd, "config.txt"))) req = tmp.renderer;
    }
    for (auto &c : req) c = (char)tolower((unsigned char)c);
    if (req == "gl") req = "opengl";
    else if (req == "vulkan" || req == "vk") req = "vulkan";
    else if (req == "gles" || req == "gles1" || req == "opengles") req = "opengles";
    else if (req == "gles2" || req == "glesv2" || req == "opengles2") req = "opengles2";
    else if (req == "gles3" || req == "glesv3" || req == "opengles3" || req == "es3") req = "opengles3";
    else if (req == "sw" || req == "cpu") req = "software";
    if (req != "vulkan" && req != "opengl" && req != "opengles" && req != "opengles2" &&
        req != "opengles3" && req != "software")
        req = "auto";

    // GL-capable video backends need a window created with SDL_WINDOW_OPENGL:
    // SDL's GLES renderer keeps pre-set SDL_GL context attributes (ES 3.0)
    // only when the window already has that flag (otherwise it resets to ES 2).
    // Fall back to a plain window when the video driver has no GL support.
    {
#ifdef __SWITCH__
        // 触摸由 pumpSwitchTouch() 原生转成鼠标事件，关闭 SDL 自己的合成避免双触发；
        // 窗口尺寸固定为当前操作模式分辨率（忽略 --width/--height 与 config 保存值）。
        SDL_SetHint(SDL_HINT_TOUCH_MOUSE_EVENTS, "0");
        switchNativeSize(opts_.width, opts_.height);
        fprintf(stderr, "[ui] Switch native window %dx%d (operation mode=%d)\n",
                opts_.width, opts_.height, (int)appletGetOperationMode());
#endif
        SDL_WindowFlags wflags = SDL_WINDOW_RESIZABLE;
        if (req != "software") {
            win_ = SDL_CreateWindow("AdvHD Emulator", opts_.width, opts_.height, wflags | SDL_WINDOW_OPENGL);
            if (!win_) {
                SDL_ClearError();
                SDL_GL_ResetAttributes();
            }
        }
        if (!win_) {
            win_ = SDL_CreateWindow("AdvHD Emulator", opts_.width, opts_.height, wflags);
        }
        if (!win_) {
            fprintf(stderr, "SDL_CreateWindow failed: %s\n", SDL_GetError());
            return false;
        }
    }
    {
        // SDL3 takes the renderer driver name directly in SDL_CreateRenderer();
        // OpenGL ES 3/2 contexts are requested through the GL attribute probe
        // (opengles2 renderer) like before, "opengl" is the desktop GL
        // renderer, "software" the CPU renderer.
        auto tryRenderer = [&](const char *drv, bool vsync) -> SDL_Renderer * {
            SDL_Renderer *r = SDL_CreateRenderer(win_, drv);
            if (!r) {
                logf("ui", "renderer '%s' unavailable: %s", drv ? drv : "auto", SDL_GetError());
                return nullptr;
            }
            SDL_SetRenderVSync(r, vsync ? 1 : 0);
            return r;
        };
        auto tryGles = [&](int major, int minor) -> SDL_Renderer * {
            SDL_GL_SetAttribute(SDL_GL_CONTEXT_PROFILE_MASK, SDL_GL_CONTEXT_PROFILE_ES);
            SDL_GL_SetAttribute(SDL_GL_CONTEXT_MAJOR_VERSION, major);
            SDL_GL_SetAttribute(SDL_GL_CONTEXT_MINOR_VERSION, minor);
            SDL_Renderer *r = tryRenderer("opengles2", true);
            if (!r) r = tryRenderer("opengles2", false);
            return r;
        };
        auto tryNamed = [&](const std::string &name) -> SDL_Renderer * {
            if (name == "vulkan") {
                SDL_GL_ResetAttributes();
                SDL_Renderer *r = tryRenderer("vulkan", true);
                if (!r) r = tryRenderer("vulkan", false);
                return r;
            }
            if (name == "opengles3") {
                SDL_Renderer *r = tryGles(3, 0);
                if (r) {
                    const char *v = glString(0x1F02);
                    if (v && strncmp(v, "OpenGL ES 3", 11) != 0) {
                        logf("ui", "OpenGL ES 3 context not provided (%s), falling back to ES2", v ? v : "?");
                        SDL_DestroyRenderer(r);
                        r = tryGles(2, 0);
                    } else if (r) {
                        logf("ui", "OpenGL ES 3 context active (%s)", v ? v : "ES3");
                    }
                } else {
                    r = tryGles(2, 0);
                }
                return r;
            }
            if (name == "opengles2") {
                return tryGles(2, 0);
            }
            if (name == "opengles") {
                SDL_GL_ResetAttributes();
                return tryRenderer("opengles2", true);
            }
            if (name == "opengl") {
                SDL_GL_ResetAttributes();
                SDL_Renderer *r = tryRenderer("opengl", true);
                if (!r) r = tryRenderer("opengl", false);
                return r;
            }
            if (name == "software") {
                SDL_GL_ResetAttributes();
                return tryRenderer("software", false);
            }
            return nullptr;
        };

        if (req != "auto") {
            ren_ = tryNamed(req);
            if (!ren_) logf("ui", "requested renderer '%s' failed, falling back to auto priority", req.c_str());
        }
        if (!ren_) {
            static const char *const kPriority[] = {"vulkan", "opengles3", "opengles2", "opengl", "software"};
            for (const char *cand : kPriority) {
                if (req == cand) continue; // already tried above
                ren_ = tryNamed(cand);
                if (ren_) break;
            }
            if (!ren_) {
                SDL_GL_ResetAttributes();
                ren_ = tryRenderer(nullptr, false);
            }
        }
        if (!ren_) {
            fprintf(stderr, "SDL_CreateRenderer failed: %s\n", SDL_GetError());
            return false;
        }
        logf("ui", "renderer requested=%s", req.c_str());
    }
    SDL_SetRenderDrawBlendMode(ren_, SDL_BLENDMODE_BLEND);
    // Render the 1920x1080 logical frame into an offscreen target so the
    // "宽屏模式" presentation modes (stretch / cover-crop / 1:1) can be applied
    // when blitting to the window.  Fall back to SDL logical presentation if
    // the renderer does not support target textures.
    frameTex_ = SDL_CreateTexture(ren_, SDL_PIXELFORMAT_ARGB8888, SDL_TEXTUREACCESS_TARGET, SCREEN_W, SCREEN_H);
    if (frameTex_ && SDL_SetRenderTarget(ren_, frameTex_)) {
        SDL_SetRenderTarget(ren_, nullptr);
        SDL_SetTextureBlendMode(frameTex_, SDL_BLENDMODE_NONE);
        frameTexW_ = SCREEN_W;
        frameTexH_ = SCREEN_H;
        useFrameTarget_ = true;
    } else {
        if (frameTex_) { SDL_DestroyTexture(frameTex_); frameTex_ = nullptr; }
        useFrameTarget_ = false;
        SDL_RenderSetLogicalSize(ren_, SCREEN_W, SCREEN_H);
    }
    {
        const char *rn = SDL_GetRendererName(ren_);
        if (!rn) rn = "?";
        int ow = 0, oh = 0;
        SDL_GetRendererOutputSize(ren_, &ow, &oh);
        const char *glv = nullptr;
        if (strstr(rn, "vulkan")) {
            glv = "vulkan";
        } else if (strstr(rn, "opengl") || strstr(rn, "opengles")) {
            glv = glString(0x1F02);
        }
        logf("ui", "video driver: %s, renderer: %s (%s), frameTarget=%d output=%dx%d", SDL_GetCurrentVideoDriver(),
             rn, glv && glv[0] ? glv : "software", (int)useFrameTarget_, ow, oh);
    }

    if (!TTF_Init()) {
        fprintf(stderr, "TTF_Init failed: %s\n", SDL_GetError());
        return false;
    }
    const char *fontCandidates[] = {
        "romfs:/DroidSansFallback.ttf",
        "sdmc:/switch/vnrun/DroidSansFallback.ttf",
        "/usr/share/fonts/opentype/noto/NotoSansCJK-Regular.ttc",
        "/usr/share/fonts/opentype/noto/NotoSansCJK-Bold.ttc",
        "/usr/share/fonts/truetype/wqy/wqy-zenhei.ttc",
        "/usr/share/fonts/truetype/wqy/wqy-microhei.ttc",
        "/usr/share/fonts/truetype/droid/DroidSansFallbackFull.ttf",
        "/usr/share/fonts/simsun.ttc",
        "/usr/share/fonts/truetype/arphic/uming.ttc",
    };
    std::string fontPath;
    for (auto p : fontCandidates)
        if (fileExists(p)) { fontPath = p; break; }
    if (fontPath.empty()) {
        fprintf(stderr, "no CJK font found\n");
        return false;
    }
    fontBody_ = TTF_OpenFont(fontPath.c_str(), 34);
    fontName_ = TTF_OpenFont(fontPath.c_str(), 40);
    fontChoice_ = TTF_OpenFont(fontPath.c_str(), 38);
    fontUi_ = TTF_OpenFont(fontPath.c_str(), 28);
    fontSmall_ = TTF_OpenFont(fontPath.c_str(), 22);
    fontBig_ = TTF_OpenFont(fontPath.c_str(), 46);
    if (!fontBody_ || !fontName_ || !fontChoice_ || !fontUi_ || !fontSmall_ || !fontBig_) {
        fprintf(stderr, "TTF_OpenFont failed: %s\n", SDL_GetError());
        return false;
    }
    loadDialogFrame();

    // user data dir + persistent settings
    dataDir_ = resolveDataDir(game_.resources().gameDir(), opts_.dataDir);
    // Optional per-user patch overlay (<dataDir>/patch) on top of the game's
    // own <gameDir>/patch; --patch overrides both.  Missing dirs are ignored.
    game_.resources().addPatchDir(pathJoin(dataDir_, "patch"));
    if (!opts_.patchDir.empty()) game_.resources().addPatchDir(opts_.patchDir);
    nativesave::ensureBaseFiles(dataDir_);
    nativesave::migrateLegacySaves(dataDir_);
    loadGlobalFlags();
    loadReadState();
    cfgPath_ = pathJoin(dataDir_, "config.txt");
    cfg_ = UserConfig();
    if (cfg_.load(cfgPath_)) logf("ui", "loaded settings from %s", cfgPath_.c_str());
    if (opts_.fullscreen) cfg_.fullscreen = true;
    if (opts_.autoDelaySet) {
        int cs = (int)lround(opts_.autoDelay * 100.0);
        cfg_.autoDelayCs = std::max(4, std::min(60, cs));
    }
    parseClicks(opts_.clicks, clicks_);
    parseClicks(opts_.rclicks, rclicks_, SDL_BUTTON_RIGHT);
    parseMoves(opts_.moves);
    parseDrags(opts_.drags, drags_);
    parseDrags(opts_.rdrags, rdrags_);
    for (auto &d : rdrags_) d.button = SDL_BUTTON_RIGHT;

    if (!opts_.noAudio) {
        if (Mix_Init(MIX_INIT_OGG) & MIX_INIT_OGG) {
            if (Mix_OpenAudio(44100, MIX_DEFAULT_FORMAT, 2, 2048)) {
                Mix_AllocateChannels(16);
                audioOk_ = true;
            } else {
                logf("audio", "Mix_OpenAudio failed: %s", Mix_GetError());
            }
        } else {
            logf("audio", "OGG decoder not available: %s", Mix_GetError());
        }
    }
    applyConfig(false);
    if (cfg_.fullscreen) applyConfig(true);
    startTime_ = nowSec();
    lastShot_ = startTime_;
    if (!opts_.legacyUi) {
        LuaUI::Callbacks cb;
        cb.onRequest = [this](int code, int arg) {
            enum { RQ_CHANGELANGUAGE = 1, RQ_GAME_PAUSED = 2, RQ_GAME_UNPAUSED = 3, RQ_RESUMEGAME = 4,
                   RQ_RTSNAP = 5, RQ_SAVEGAME = 6, RQ_LOADGAME = 7, RQ_QUICKSAVEGAME = 8,
                   RQ_QUICKLOADGAME = 9, RQ_TITLE = 10, RQ_QUIT = 11, RQ_SCREENMODE = 12,
                   RQ_UPDATEDATA = 13, RQ_MOUSEMOVE = 14, RQ_ASPECTMODE = 15, RQ_BACKGAME = 16,
                   RQ_AUTOLOADGAME = 17, RQ_LOG_VOICEPLAY = 18, RQ_MINIMIZED = 19, RQ_NISMODE = 20,
                   RQ_SELECTLOADGAME = 21, RQ_SELECTSAVEGAME = 22, RQ_UPDATEBGMCUT = 23, RQ_UPDATEBGV = 24,
                   RQ_UPDATEMSGSPEED = 25, RQ_VOICEREPEAT = 26, RQ_WINDOWDBYDSIZE = 27,
                   RQ_WINDOWMINIMUMSIZE = 28 };
            switch (code) {
            case RQ_GAME_PAUSED:
                luaPaused_ = true;
                luaModalWait_ = true;
                game_.requestLuaSuspend();
                break;
            case RQ_GAME_UNPAUSED:
                // A confirm dialog that closes on top of the config screen also
                // sends GAME_UNPAUSED; keep the script suspended while a modal
                // config screen is still active.
                if (luaUi_.hasLayerSet("configBase") || luaUi_.hasLayerSet("dialog")) break;
                luaPaused_ = false;
                luaModalWait_ = false;
                break;
            case RQ_QUIT: running_ = false; break;
            case RQ_TITLE: returnToTitle(); break;
            case RQ_SCREENMODE: toggleFullscreen(); break;
            case RQ_ASPECTMODE:
                // config System page "宽屏模式": 0 letterbox / 1 full size /
                // 2 side cut / 3 no scaling
                aspectMode_ = (arg >= 0 && arg <= 3) ? arg : 0;
                luaUi_.setRegistryDword("zoomMode", aspectMode_);
                luaUi_.setRegistryDword("KeepAspectRatio", aspectMode_);
                if (luaReady_) luaUi_.callInt("aspectChangeNotification", aspectMode_);
                logf("ui", "aspect mode=%d", aspectMode_);
                break;
            case RQ_WINDOWDBYDSIZE:  // 全高清: window client 1920x1080 (clamped)
                applyWindowSize(1920, 1080);
                break;
            case RQ_WINDOWMINIMUMSIZE:  // 通常: window client 1280x720
                applyWindowSize(1280, 720);
                break;
            case RQ_SAVEGAME:
                // script saves 1-based normal slot numbers (1..100)
                if (arg >= 1 && arg <= kNormalSlotCount) {
                    capturePendingShot();
                    if (doSaveSlot(arg - 1)) pendingSavePageRefresh_ = 12; // poke script SaveJob for ~1s until page active
                }
                break;
            case RQ_QUICKSAVEGAME: {
                // quick save: use quick slot 1 (internal 100)
                capturePendingShot();
                if (doSaveSlot(kQuickSlotBase)) pendingSavePageRefresh_ = 12;
                break;
            }
            case RQ_LOADGAME:
                if (arg >= 1 && arg <= kNormalSlotCount)
                    doLoadFile(slotSavePath(dataDir_, arg - 1));
                break;
            case RQ_QUICKLOADGAME: {
                int slot = -1;
                if (arg >= 1 && arg <= kQuickSlotCount) slot = kQuickSlotBase + (arg - 1);
                else {
                    int s = latestExistingSlot(kQuickSlotBase, kQuickSlotCount);
                    if (s >= 0) slot = s;
                }
                if (slot >= 0) doLoadFile(slotSavePath(dataDir_, slot));
                break;
            }
            case RQ_AUTOLOADGAME: {
                int slot = -1;
                if (arg >= 1 && arg <= kAutoSlotCount) slot = kAutoSlotBase + (arg - 1);
                else {
                    int s = latestExistingSlot(kAutoSlotBase, kAutoSlotCount);
                    if (s >= 0) slot = s;
                }
                if (slot >= 0) doLoadFile(slotSavePath(dataDir_, slot));
                break;
            }
            case RQ_RESUMEGAME: doLoadFile(resumeSavePath(dataDir_)); break;
            case RQ_LOG_VOICEPLAY: {
                // backlog voice replay: arg is the backlog line index
                std::string v = luaUi_.logVoiceAt(arg);
                if (opts_.verbose) logf("audio", "backlog voice replay #%d/%d: '%s'", arg, luaUi_.logCount(), v.c_str());
                if (!v.empty()) audioPlayVoice(v);
                break;
            }
            case RQ_VOICEREPEAT: {
                // message-window repeat button: replay the current message's
                // voice (fall back to the last played voice when the current
                // message has none)
                std::string v;
                int n = luaUi_.logCount();
                if (n > 0) v = luaUi_.logVoiceAt(n - 1);
                if (v.empty()) v = lastVoiceFile_;
                if (opts_.verbose) logf("audio", "voice repeat: '%s'", v.c_str());
                if (!v.empty()) audioPlayVoice(v);
                break;
            }
            case RQ_SELECTSAVEGAME: {
                // script reports that a choice menu is being shown: keep a
                // snapshot of the VM at that ShowChoice instruction.
                std::string snap;
                if (game_.canSave() && game_.saveState(snap)) {
                    ensureDir(dataDir_ + "/saves");
                    nativesave::ensureBaseFiles(dataDir_);
                    uint32_t off = game_.currentOff();
                    if (off == 0xFFFFFFFFu) off = 0;
                    if (nativesave::writeSave(selectSavePath(dataDir_), snap, game_.msgText(),
                                              game_.currentScript(), off, nativesave::nowTick())) {
                        logf("save", "select save updated (%s)", game_.currentScript().c_str());
                        selectDataDirty_ = true;
                    }
                }
                break;
            }
            case RQ_SELECTLOADGAME: {
                std::string sp = selectSavePath(dataDir_);
                if (!fileExists(sp)) {
                    toast("没有可返回的选项");
                    // the script disabled its message window before asking;
                    // reopen it so the toolbar buttons accept clicks again
                    luaMsgOpen_ = false;
                    break;
                }
                if (!doLoadFile(sp, "已返回上一个选项")) luaMsgOpen_ = false;
                break;
            }
            case RQ_UPDATEDATA:
                // the save-data changed: let the script rebuild sort order / UI state
                luaUi_.callVoid("onUpdateDataState");
                if (!luaUi_.ok()) logf("lua", "onUpdateDataState error: %s", luaUi_.lastError().c_str());
                luaUi_.syncConfigTabs();
                if (opts_.verbose) luaUi_.dumpState();
                break;
            default: break;
            }
        };
        cb.onRequestTitleResume = [this]() {
            if (game_.state() == RunState::TitleMenu) pendingTitleResume_ = true;
        };
        cb.onInterruptScript = [this](const std::string &name) {
            if (!game_.runInterruptScript(name)) logf("vm", "interrupt script failed: %s", name.c_str());
        };
        cb.onGetVariable = [this](int id) -> double { return game_.var(id); };
        cb.onSetVariable = [this](int id, double v) { game_.setVar(id, (float)v); };
        cb.onGetFlag = [this](int id) -> bool { return game_.getFlag(id); };
        cb.onSetFlag = [this](int id, bool v) { game_.setFlag(id, v ? 1 : 0); };
        game_.onExecuteFunction = [this](const std::string &name, const std::string &arg, int iarg) {
            if (g_logLevel >= 2)
                logf("lua", "ExecuteFunction %s(%s) vmState=%d var99=%.0f var103=%.0f", name.c_str(), arg.c_str(),
                     (int)game_.state(), game_.var(99), game_.var(103));
            else
                logf("lua", "ExecuteFunction %s(%s)", name.c_str(), arg.c_str());
            if (name == "deleteResumeData") {
                // the script asks the engine to drop the auto-resume save
                remove(resumeSavePath(dataDir_).c_str());
                remove(resumeShotPath(dataDir_).c_str());
                return;
            }
            auto modal = [this]() {
                game_.requestLuaSuspend();
                luaModalWait_ = true;
                luaPaused_ = true;
            };
            if (name == "openTitle") {
                luaUi_.callVoid("openTitle");
                if (!luaPaused_) modal();
            } else if (name == "openGalleryTitle") {
                luaUi_.callVoid("openGalleryTitle");
                if (luaUi_.hasLayerSet("GalleryTitle")) modal();
            } else if (name == "openGallery") {
                luaUi_.callVoid("openGallery");
                if (luaUi_.hasLayerSet("Gallery") || luaUi_.hasLayers()) modal();
            } else if (name == "openConfig") {
                int page = 0;
                if (arg == "101") page = 5;        // Load page
                else if (arg == "102") page = 0;   // Config (default page)
                else if (!arg.empty()) page = atoi(arg.c_str());
                luaUi_.callIntInt("openConfig", page, 0);
                if (luaUi_.hasLayers()) modal();
            } else if (name == "openConfirm") {
                int id = 0;
                if (!arg.empty()) id = atoi(arg.c_str());
                luaUi_.callInt("openConfirm", id);
                if (luaUi_.hasLayers()) modal();
            } else if (name == "openMessageLog") {
                luaUi_.callVoid("openMessageLog");
                if (luaUi_.hasLayers()) modal();
            } else if (name == "openNameInput") {
                luaUi_.callVoid("openNameInput");
                if (luaUi_.hasLayers()) modal();
            } else if (name == "openCgBrowser") {
                // CG_PAGE script calls openCgBrowser(<cg image>) for every
                // unlocked CG; the Lua menu must take over and suspend the VM
                // until the viewer is closed.
                luaUi_.callString("openCgBrowser", arg);
                if (luaUi_.hasLayerSet("CgBrowser")) modal();
            } else if (luaUi_.hasFunction(name.c_str())) {
                // Generic ExecuteFunction bridge: the native engine calls the
                // Lua function as fn(stringArg, intArg) (GetMsgSkip(flag),
                // DisableSC(flag), SetStopSkip(), ArcGraphicOpenTest(file),
                // ...).  A boolean return value is stored into flag intArg
                // (flag 999 is the standard result flag used by the scripts).
                bool isBool = false, ret = false;
                luaUi_.callStringIntRet(name.c_str(), arg, iarg, isBool, ret);
                if (isBool && iarg != 0) game_.setFlag(iarg, ret ? 1 : 0);
            }
            if (!luaUi_.ok()) logf("lua", "lua error: %s", luaUi_.lastError().c_str());
            if (opts_.verbose) luaUi_.dumpState();
        };
        cb.onSaveQuery = [this](int slot, std::string &date, std::string &text, bool &isResume) -> bool {
            (void)isResume;
            SaveSlotMeta m = readSlotMeta(dataDir_, slot);
            if (!m.exists) return false;
            date = formatSlotTime(m.mtime);
            text = m.summary;
            return true;
        };
        cb.onSoundPlay = [this](const std::string &kind, const std::string &slot, const std::string &archive,
                                const std::string &file, int volume, bool loop) {
            if (g_logLevel >= 2)
                logf("audio", "lua %s play slot=%s arc=%s file=%s vol=%d%s", kind.c_str(), slot.c_str(),
                     archive.c_str(), file.c_str(), volume, loop ? " loop" : "");
            if (kind == "bgm") audioPlayBgm(file, archive, slot, true);
            else audioPlaySe(slot, file, archive);
        };
        cb.onSoundStop = [this](const std::string &kind, const std::string &slot) {
            if (kind == "bgm") audioStopBgm(0.f, slot, 2);
            else audioStopChannel(slot, 0.f);
        };
        cb.onMasterVolume = [this](int volume, bool mute) {
            masterVolume_ = std::max(0, std::min(100, volume));
            masterMute_ = mute;
            if (opts_.verbose) logf("audio", "master volume=%d mute=%d", masterVolume_, (int)masterMute_);
            applyAudioVolumes();
        };
        cb.onVolumeUpdate = [this](const std::string &kind) {
            syncLuaVolume(kind);
            applyAudioVolumes();
            if (!cfgPath_.empty()) cfg_.save(cfgPath_);
        };
        cb.onSelectItem = [this](int idx) {
            if (game_.state() == RunState::WaitingChoice) game_.choose(idx);
        };
        cb.onSelectText = [this](int n) -> std::string {
            switch (n) {
            case 1: return "存档"; case 2: return "读档"; case 3: return "快进";
            case 4: return "自动"; case 5: return "回放"; case 6: return "快速存档";
            case 7: return "快速读档"; case 8: return "设置"; case 9: return "返回";
            default: return "";
            }
        };
        luaReady_ = luaUi_.init(game_.resources(), game_.resources().gameDir(), dataDir_, ren_, cb);
        luaUi_.setLog(opts_.verbose);
        if (luaReady_) {
            // Newer script suites declare their logical canvas size as
            // APP_INTERNAL_WIDTH/HEIGHT (1920x1080 in older titles, 1280x720
            // in newer ones).  Match the offscreen frame / input mapping to it.
            int lw = (int)std::lround(luaUi_.getGlobalNumber("APP_INTERNAL_WIDTH", logicalW_));
            int lh = (int)std::lround(luaUi_.getGlobalNumber("APP_INTERNAL_HEIGHT", logicalH_));
            if (lw >= 320 && lh >= 180 && (lw != logicalW_ || lh != logicalH_)) setLogicalSize(lw, lh);
            engineVersion_ = luaUi_.callNumber("getGameEngineVersion", 0.0);
            luaUi_.setEngineVersion(engineVersion_);
            if (opts_.verbose) logf("lua", "game engine version=%.2f", engineVersion_);
            luaUiStart_ = nowSec();
            // restore persisted script settings (confirm-dialog flags, text/auto
            // speed, boolean toggles written by finalizeLegacyGame)
            luaUi_.loadRegistryFile(registryPath());
            // One-time repair: data dirs written by older builds could end up
            // with every confirmation-dialog "don't ask again" flag set
            // (InfoDisableFlag1..9 = 1), which silently suppresses the
            // overwrite/load/quit confirmation prompts.  Reset them once so the
            // overwrite confirmation works again; afterwards the dialog's
            // checkbox can set individual flags and they persist normally.
            if (luaUi_.getRegistryDword("InfoDisableFlagReset", 0) < 2) {
                for (int i = 1; i <= 9; ++i)
                    luaUi_.setRegistryDword(("InfoDisableFlag" + std::to_string(i)).c_str(), 0);
                luaUi_.setRegistryDword("InfoDisableFlagReset", 2);
            }
            // script convention: screenMode 0 = fullscreen, 1 = windowed
            // (newer scripts read "screenMode", older AdvHD reads "ScreenMode")
            luaUi_.setRegistryDword("screenMode", cfg_.fullscreen ? 0 : 1);
            luaUi_.setRegistryDword("ScreenMode", cfg_.fullscreen ? 0 : 1);
            // Toolbar hop-up default follows the loaded script suite's design:
            //  - newer two-row toolbar suite (defines g_MenuMsgUseMenu2, e.g.
            //    Yukan / newer AdvHD2): responsive toolbar (slides in/out with
            //    the cursor) is the native default -> MswMenuHopup = 1.
            //  - older single-row suite (SLEEPLESS / Great Deceiver): pinned
            //    toolbar with fixed close button is the native default -> 0.
            // The in-game lock button toggles it afterwards and the user's
            // choice persists; the marker only migrates registries written by
            // older builds that hardcoded the other suite's default.
            int hopupDefault = luaUi_.hasGlobal("g_useNISFilter") ? 1 : 0;
            luaUi_.setRegistryDefault("MswMenuHopup", hopupDefault);
            if (luaUi_.getRegistryDword("MswMenuHopupDefault", 0) < 4) {
                luaUi_.setRegistryDword("MswMenuHopup", hopupDefault);
                luaUi_.setRegistryDword("MswMenuHopupDefault", 4);
            }
            // wide-screen (aspect) mode is persisted in the Lua registry
            // (newer scripts use "zoomMode", older AdvHD uses "KeepAspectRatio")
            aspectMode_ = luaUi_.getRegistryDword("zoomMode", -1);
            if (aspectMode_ < 0) aspectMode_ = luaUi_.getRegistryDword("KeepAspectRatio", 0);
            if (aspectMode_ < 0 || aspectMode_ > 3) aspectMode_ = 0;
            luaUi_.setRegistryDword("zoomMode", aspectMode_);
            luaUi_.setRegistryDword("KeepAspectRatio", aspectMode_);
            // The "return to previous choice" (RtpC) button is enabled only
            // when a choice checkpoint exists.
            luaSelectAvail_ = fileExists(selectSavePath(dataDir_));
            luaUi_.setGameState(5, luaSelectAvail_); // LUA_STATE_ENABLESELECTLOAD
            selectDataDirty_ = false;
            // Newer script suites require the native version-check hook to run
            // first (sets g_checkInit=true); otherwise initLegacyGame returns
            // early without creating g_mixer / loading fonts etc.
            if (luaUi_.hasFunction("checkInitVersion")) luaUi_.callVoid("checkInitVersion");
            bool a = luaUi_.callString("initLegacyGame", "config");
            bool b = luaUi_.callVoid("initSystemScreen");
            luaUi_.installMenuCompat();
            bool c = luaUi_.callVoid("changeLanguage");
            logf("lua", "init sequence: initLegacyGame=%d initSystemScreen=%d changeLanguage=%d", (int)a, (int)b, (int)c);
            if (!luaUi_.lastError().empty()) logf("lua", "last error: %s", luaUi_.lastError().c_str());
            masterVolume_ = std::max(0, std::min(100, luaUi_.getRegistryDword("MasterVolume", 100)));
            masterMute_ = luaUi_.getRegistryDword("MasterMute", 0) != 0;
            syncLuaVolume("bgm");
            syncLuaVolume("se");
            syncLuaVolume("char");
            applyAudioVolumes();
        } else {
            logf("lua", "LuaUI init failed: %s", luaUi_.lastError().c_str());
        }
    }

    return true;
}

void Host::shutdown()
{
    if (!dataDir_.empty()) {
        saveGlobalFlags();
        saveReadState();
    }
    if (luaReady_) {
        // let the scripts write their settings (InfoDisableFlag*, skipConfirm, ...)
        // into the registry before the Lua state is torn down, then persist it
        luaUi_.callVoid("finalizeLegacyGame");
        if (!luaUi_.ok()) logf("lua", "finalizeLegacyGame error: %s", luaUi_.lastError().c_str());
        luaUi_.saveRegistryFile(registryPath());
        luaUi_.shutdown();
        luaReady_ = false;
    }
    for (auto &kv : texCache_)
        if (kv.second.t) SDL_DestroyTexture(kv.second.t);
    texCache_.clear();
    for (auto &kv : titleTex_)
        if (kv.second.t) SDL_DestroyTexture(kv.second.t);
    titleTex_.clear();
    for (auto &b : bodyLines_)
        if (b.t) SDL_DestroyTexture(b.t);
    bodyLines_.clear();
    for (auto &b : choiceTex_)
        if (b.t) SDL_DestroyTexture(b.t);
    choiceTex_.clear();
    for (auto &b : choiceBoxTex_)
        if (b.t) SDL_DestroyTexture(b.t);
    choiceBoxTex_.clear();
    if (nameTex_) SDL_DestroyTexture(nameTex_);
    nameTex_ = nullptr;
    for (auto &kv : slotThumb_)
        if (kv.second) SDL_DestroyTexture(kv.second);
    slotThumb_.clear();
    for (auto &kv : thumbs_)
        if (kv.second) SDL_DestroyTexture(kv.second);
    thumbs_.clear();
    if (galleryBg_) SDL_DestroyTexture(galleryBg_);
    galleryBg_ = nullptr;
    if (configBg_) SDL_DestroyTexture(configBg_);
    configBg_ = nullptr;
    if (dialogTex_) SDL_DestroyTexture(dialogTex_);
    dialogTex_ = nullptr;
    movie_.close();
    if (movieTex_) SDL_DestroyTexture(movieTex_);
    movieTex_ = nullptr;
    if (voiceChunk_) Mix_FreeChunk(voiceChunk_);
    voiceChunk_ = nullptr;
    for (auto &kv : seSlots_)
        if (kv.second.chunk) Mix_FreeChunk(kv.second.chunk);
    seSlots_.clear();
    if (music_) Mix_FreeMusic(music_);
    music_ = nullptr;
    if (audioOk_) {
        Mix_CloseAudio();
        Mix_Quit();
    }
    if (fontBody_) TTF_CloseFont(fontBody_);
    if (fontName_) TTF_CloseFont(fontName_);
    if (fontChoice_) TTF_CloseFont(fontChoice_);
    if (fontUi_) TTF_CloseFont(fontUi_);
    if (fontSmall_) TTF_CloseFont(fontSmall_);
    if (fontBig_) TTF_CloseFont(fontBig_);
    fontBody_ = fontName_ = fontChoice_ = fontUi_ = fontSmall_ = fontBig_ = nullptr;
    if (ren_) SDL_DestroyRenderer(ren_);
    if (win_) SDL_DestroyWindow(win_);
    ren_ = nullptr;
    win_ = nullptr;
    TTF_Quit();
    SDL_Quit();
}

// Images packed in AdvHD archives / PNA layers by WillPlus tools are stored
// with *premultiplied* alpha (RGB already scaled by A), matching the game's
// GDI+ AlphaBlend compositing.  SDL blends straight alpha, so feeding the raw
// pixels directly double-multiplies anti-aliased edges and leaves dark seam
// lines where a face/expression patch is pasted over the body sprite.
// Un-premultiply once right after decoding so every blend path is correct.
static SDL_Surface *unpremultipliedCopy(SDL_Surface *src)
{
    if (!src) return nullptr;
    SDL_Surface *c = SDL_ConvertSurfaceFormat(src, SDL_PIXELFORMAT_ABGR8888, 0);
    if (!c) return nullptr;
    if (!SDL_LockSurface(c)) return c;
    Uint8 *p = (Uint8 *)c->pixels;
    for (int y = 0; y < c->h; ++y) {
        Uint8 *row = p + (size_t)y * c->pitch;
        for (int x = 0; x < c->w; ++x) {
            Uint8 *px = row + (size_t)x * 4;
            unsigned a = px[3];
            if (a == 0 || a == 255) continue;
            for (int k = 0; k < 3; ++k)
                px[k] = (Uint8)std::min(255u, ((unsigned)px[k] * 255u + a / 2u) / a);
        }
    }
    SDL_UnlockSurface(c);
    return c;
}

SDL_Texture *Host::makeTextureFromMemory(const std::vector<uint8_t> &bytes, int &w, int &h)
{
    w = h = 0;
    if (bytes.empty()) return nullptr;
    SDL_RWops *rw = SDL_RWFromConstMem(bytes.data(), (int)bytes.size());
    if (!rw) return nullptr;
    SDL_Surface *surf = IMG_Load_RW(rw, 1);
    if (!surf) return nullptr;
    SDL_Surface *unp = unpremultipliedCopy(surf);
    if (unp) { SDL_FreeSurface(surf); surf = unp; }
    w = surf->w;
    h = surf->h;
    SDL_Texture *t = SDL_CreateTextureFromSurface(ren_, surf);
    SDL_FreeSurface(surf);
    if (t) {
        SDL_SetTextureBlendMode(t, SDL_BLENDMODE_BLEND);
        SDL_SetTextureScaleMode(t, SDL_SCALEMODE_LINEAR);
    }
    return t;
}

void Host::loadGlobalFlags()
{
    uint8_t bm[375];
    if (nativesave::readSave000Bitmap(dataDir_, bm)) {
        game_.setGlobalFlagBitmap(bm, sizeof(bm));
    }
}

void Host::saveGlobalFlags()
{
    uint8_t bm[375];
    game_.exportGlobalFlags(bm, sizeof(bm));
    if (!nativesave::writeSave000Bitmap(dataDir_, bm))
        logf("save", "failed to write Save000 global flags");
}

void Host::loadReadState()
{
    readMsgs_.clear();
    readStateDirty_ = false;
    readStatePending_ = 0;
    std::string data;
    if (!readWholeFile(readStatePath(), data)) return;
    size_t p = 0;
    while (p < data.size()) {
        size_t e = data.find('\n', p);
        if (e == std::string::npos) e = data.size();
        if (e > p) readMsgs_.insert(data.substr(p, e - p));
        p = e + 1;
    }
}

void Host::saveReadState()
{
    if (!readStateDirty_ || dataDir_.empty()) return;
    std::string out;
    out.reserve(readMsgs_.size() * 20);
    for (auto &k : readMsgs_) {
        out += k;
        out += '\n';
    }
    std::string path = readStatePath();
    std::string tmp = path + ".tmp";
    if (writeWholeFile(tmp, out) && rename(tmp.c_str(), path.c_str()) == 0) {
        readStateDirty_ = false;
        readStatePending_ = 0;
    } else {
        remove(tmp.c_str());
    }
}

Host::Tex *Host::getTex(ResKind kind, const std::string &rawName)
{
    std::string key = upperAscii(rawName);
    auto it = texCache_.find(key);
    if (it != texCache_.end()) {
        it->second.lastUsed = frameStamp_;
        return &it->second;
    }
    Tex tex;
    tex.lastUsed = frameStamp_;
    std::vector<uint8_t> bytes;
    if (game_.resources().read(key, kind, bytes)) {
        tex.t = makeTextureFromMemory(bytes, tex.w, tex.h);
    }
    if (!tex.t) {
        tex.failed = true;
        if (game_.logMissing) logf("tex", "missing or bad image: %s", key.c_str());
    }
    auto res = texCache_.emplace(key, tex);
    return &res.first->second;
}

// PNA records with reserved==3 are soft shade overlays (e.g. crying-face
// under-eye/cheek shadow) meant to be composited with an overlay blend, not
// normal alpha: normal alpha turns the dark brown shade into gray "panda eye"
// smudges.  Overlay keeps the skin hue and produces the intended flushed look.
static void blitSurfaceOverlay(SDL_Surface *dst, SDL_Surface *src, int dx, int dy, float alphaMul)
{
    if (!dst || !src || !dst->pixels || !src->pixels) return;
    if (src->format != SDL_PIXELFORMAT_ABGR8888) {
        SDL_Surface *conv = SDL_ConvertSurfaceFormat(src, SDL_PIXELFORMAT_ABGR8888, 0);
        if (!conv) return;
        blitSurfaceOverlay(dst, conv, dx, dy, alphaMul);
        SDL_FreeSurface(conv);
        return;
    }
    if (!SDL_LockSurface(dst)) return;
    if (!SDL_LockSurface(src)) { SDL_UnlockSurface(dst); return; }
    const Uint8 *sp = (const Uint8 *)src->pixels;
    Uint8 *dp = (Uint8 *)dst->pixels;
    for (int y = 0; y < src->h; ++y) {
        int ty = dy + y;
        if (ty < 0 || ty >= dst->h) continue;
        const Uint8 *srow = sp + (size_t)y * src->pitch;
        Uint8 *drow = dp + (size_t)ty * dst->pitch;
        for (int x = 0; x < src->w; ++x) {
            int tx = dx + x;
            if (tx < 0 || tx >= dst->w) continue;
            const Uint8 *s = srow + (size_t)x * 4;
            Uint8 *d = drow + (size_t)tx * 4;
            float a = (s[3] / 255.0f) * alphaMul;
            if (a <= 0.0f) continue;
            for (int c = 0; c < 3; ++c) {
                float D = d[c] / 255.0f;
                float S = s[c] / 255.0f;
                float B = (D < 0.5f) ? (2.0f * D * S) : (1.0f - 2.0f * (1.0f - D) * (1.0f - S));
                float O = D * (1.0f - a) + B * a;
                int v = (int)(O * 255.0f + 0.5f);
                d[c] = (Uint8)(v < 0 ? 0 : (v > 255 ? 255 : v));
            }
            float da = d[3]; // keep destination alpha unchanged (surfaces are opaque unless clipped)
            (void)da;
            int na = (int)(s[3] * alphaMul + d[3]);
            d[3] = (Uint8)(na > 255 ? 255 : na);
        }
    }
    SDL_UnlockSurface(src);
    SDL_UnlockSurface(dst);
}

Host::Tex *Host::getSceneTex(const std::string &image, const std::vector<uint16_t> &frames)
{
    // Plain PNG/BMP scene images use the normal cache.
    if (!endsWithCI(image, ".PNA")) return getTex(ResKind::Graphic, image);
    // PNA character/event graphics: only the sublayers selected by the script's
    // CharacterImage (0x39) instructions are visible.  Composite them (PNA
    // record order is front-to-back, so draw from last record to first) into a
    // single canvas texture and cache it by image + frame set.
    std::vector<uint16_t> keyFrames = frames;
    std::sort(keyFrames.begin(), keyFrames.end());
    keyFrames.erase(std::unique(keyFrames.begin(), keyFrames.end()), keyFrames.end());
    std::string key = upperAscii(image) + "#";
    for (size_t i = 0; i < keyFrames.size(); ++i) { if (i) key += ","; key += std::to_string(keyFrames[i]); }
    auto it = texCache_.find(key);
    if (it != texCache_.end()) {
        it->second.lastUsed = frameStamp_;
        return &it->second;
    }
    Tex tex;
    tex.lastUsed = frameStamp_;
    std::vector<uint8_t> bytes;
    if (game_.resources().read(upperAscii(image), ResKind::Graphic, bytes)) {
        PnaFile pna;
        if (parsePna(bytes, pna)) {
            int W = (int)pna.canvasW, H = (int)pna.canvasH;
            if (W <= 0 || H <= 0) {
                for (auto &l : pna.layers) {
                    W = std::max(W, l.x + l.w);
                    H = std::max(H, l.y + l.h);
                }
            }
            if (W > 0 && H > 0) {
                SDL_Surface *surf = SDL_CreateRGBSurfaceWithFormat(0, W, H, 32, SDL_PIXELFORMAT_ABGR8888);
                if (surf) {
                    SDL_FillRect(surf, nullptr, SDL_MapRGBA(surf->format, 0, 0, 0, 0));
                    for (int i = (int)pna.layers.size() - 1; i >= 0; --i) {
                        const PnaLayer &pl = pna.layers[i];
                        if (pl.png.empty() || pl.id < 0) continue;
                        // CharacterImage (0x39) frame numbers are PNA record
                        // indices (same numbering the Lua UI uses for sublayers).
                        if (!frames.empty() && std::find(frames.begin(), frames.end(), (uint16_t)pl.index) == frames.end())
                            continue;
                        SDL_RWops *rw = SDL_RWFromConstMem(pl.png.data(), (int)pl.png.size());
                        if (!rw) continue;
                        SDL_Surface *src = IMG_Load_RW(rw, 1);
                        if (!src) continue;
                        SDL_Surface *unp = unpremultipliedCopy(src);
                        if (unp) { SDL_FreeSurface(src); src = unp; }
                        SDL_SetSurfaceBlendMode(src, SDL_BLENDMODE_BLEND);
                        if (pl.opacity > 0.0 && pl.opacity < 0.999)
                            SDL_SetSurfaceAlphaMod(src, (Uint8)std::max(0, std::min(255, (int)lround(pl.opacity * 255.0))));
                        SDL_Rect dst{pl.x, pl.y, pl.w > 0 ? pl.w : src->w, pl.h > 0 ? pl.h : src->h};
                        if (pl.reserved == 3) {
                            // Soft shade overlay (crying face under-eye flush)
                            SDL_Surface *scaled = src;
                            if (src->w != dst.w || src->h != dst.h) {
                                scaled = SDL_CreateRGBSurfaceWithFormat(0, dst.w, dst.h, 32, SDL_PIXELFORMAT_ABGR8888);
                                if (scaled) {
                                    SDL_SetSurfaceBlendMode(src, SDL_BLENDMODE_NONE);
                                    SDL_BlitScaled(src, nullptr, scaled, nullptr);
                                }
                            }
                            if (scaled) {
                                float am = (pl.opacity > 0.0 && pl.opacity < 0.999) ? (float)pl.opacity : 1.0f;
                                blitSurfaceOverlay(surf, scaled, pl.x, pl.y, am);
                            }
                            if (scaled != src) SDL_FreeSurface(scaled);
                        } else if (src->w == dst.w && src->h == dst.h) SDL_BlitSurface(src, nullptr, surf, &dst);
                        else SDL_BlitScaled(src, nullptr, surf, &dst);
                        SDL_FreeSurface(src);
                    }
                    tex.t = SDL_CreateTextureFromSurface(ren_, surf);
                    tex.w = W;
                    tex.h = H;
                    if (tex.t) SDL_SetTextureBlendMode(tex.t, SDL_BLENDMODE_BLEND);
                    SDL_FreeSurface(surf);
                }
            }
        }
    }
    if (!tex.t) {
        tex.failed = true;
        logf("tex", "missing or bad scene PNA: %s", key.c_str());
    }
    auto res = texCache_.emplace(key, tex);
    return &res.first->second;
}

void Host::loadDialogFrame()
{
    std::vector<uint8_t> data;
    if (!game_.resources().read("Sys_Dialog.pna", ResKind::Graphic, data)) return;
    PnaFile pna;
    if (!parsePna(data, pna)) return;
    const PnaLayer *best = nullptr;
    for (auto &l : pna.layers) {
        if (l.png.empty()) continue;
        if (!best || l.png.size() > best->png.size()) best = &l;
    }
    if (!best) return;
    dialogTex_ = makeTextureFromMemory(best->png, dialogW_, dialogH_);
    logf("ui", "dialog frame layer idx=%d id=%d box=%d,%d %dx%d png=%zu tex=%dx%d %s", best->index, best->id,
         best->x, best->y, best->w, best->h, best->png.size(), dialogW_, dialogH_, dialogTex_ ? "ok" : SDL_GetError());
}

void Host::applyAudioVolumes()
{
    if (!audioOk_) return;
    Mix_VolumeMusic(effectiveVolume(cfg_.bgmVolume) * MIX_MAX_VOLUME / 100);
    Mix_Volume(0, effectiveVolume(cfg_.voiceVolume) * MIX_MAX_VOLUME / 100);
    for (auto &kv : seSlots_) {
        if (kv.second.channel >= 0) Mix_Volume(kv.second.channel, effectiveVolume(cfg_.seVolume) * MIX_MAX_VOLUME / 100);
    }
}

void Host::syncLuaVolume(const std::string &kind)
{
    int v = luaUi_.soundVolume(kind);
    if (v < 0) return;
    v = std::max(0, std::min(100, v / 10));
    if (kind == "bgm") cfg_.bgmVolume = v;
    else if (kind == "se") cfg_.seVolume = v;
    else if (kind == "char") cfg_.voiceVolume = v;
}

void Host::loadTitle()
{
    if (titleLoaded_ || titleLoadTried_) return;
    titleLoadTried_ = true;
    std::vector<uint8_t> data;
    if (!game_.resources().read("SYS_Title.pna", ResKind::Graphic, data)) {
        logf("title", "SYS_Title.pna not found");
        return;
    }
    PnaFile pna;
    if (!parsePna(data, pna)) {
        logf("title", "SYS_Title.pna parse failed");
        return;
    }
    for (auto &l : pna.layers) {
        if (l.png.empty()) continue;
        PnaTex pt;
        pt.x = l.x;
        pt.y = l.y;
        pt.w = l.w;
        pt.h = l.h;
        pt.t = makeTextureFromMemory(l.png, pt.w, pt.h);
        pt.ok = pt.t != nullptr;
        if (pt.ok) {
            auto it = titleTex_.find(l.id);
            if (it == titleTex_.end()) titleTex_.emplace(l.id, pt);
            else SDL_DestroyTexture(pt.t);
        }
    }
    titleLoaded_ = true;
    logf("title", "loaded %zu title layers", titleTex_.size());
}

// ---------------------------------------------------------------------------
// audio
// ---------------------------------------------------------------------------
void Host::audioPlayBgm(const std::string &file, const std::string &archive,
                        const std::string &slot, bool fromLua)
{
    if (!audioOk_ || file.empty()) return;
    if (curBgm_ == file && music_ && Mix_PlayingMusic()) {
        curBgmSlot_ = slot;
        curBgmFromLua_ = fromLua;
        return;
    }
    if (music_) {
        Mix_HaltMusic();
        Mix_FreeMusic(music_);
        music_ = nullptr;
    }
    bgmData_.clear();
    if (!game_.resources().readFromArchive(archive, file, ResKind::Sound, bgmData_)) {
        if (game_.logMissing) logf("audio", "missing bgm: %s", file.c_str());
        curBgm_.clear();
        curBgmSlot_.clear();
        curBgmFromLua_ = false;
        return;
    }
    SDL_RWops *rw = SDL_RWFromConstMem(bgmData_.data(), (int)bgmData_.size());
    if (!rw) return;
    music_ = Mix_LoadMUS_RW(rw, SDL_TRUE);
    if (!music_) {
        if (game_.logMissing) logf("audio", "bgm decode failed: %s (%s)", file.c_str(), Mix_GetError());
        curBgm_.clear();
        curBgmSlot_.clear();
        curBgmFromLua_ = false;
        return;
    }
    Mix_VolumeMusic(effectiveVolume(cfg_.bgmVolume) * MIX_MAX_VOLUME / 100);
    if (Mix_PlayMusic(music_, -1) != 0) logf("audio", "Mix_PlayMusic failed: %s", Mix_GetError());
    logf("audio", "playing bgm %s", file.c_str());
    curBgm_ = file;
    curBgmSlot_ = slot;
    curBgmFromLua_ = fromLua;
    // release raw data: Mix_LoadMUS_RW needs the RWops source alive while playing,
    // so keep bgmData_ until the music changes (done above).
}

// source: 0 = host (unconditional), 1 = VM StopMusic, 2 = Lua BgmStop
void Host::audioStopBgm(float fade, const std::string &slot, int source)
{
    if (source == 1 && curBgmFromLua_) {
        if (g_logLevel >= 2) logf("audio", "ignore VM bgm stop (current bgm is Lua slot=%s)", curBgmSlot_.c_str());
        return;
    }
    if (source == 1 && slot != "*" && !startsWith(lowerAscii(slot), "bgm") && slot != curBgmSlot_) return;
    if (source == 2 && slot != "*" && slot != curBgmSlot_) {
        if (g_logLevel >= 2) logf("audio", "ignore Lua bgm stop slot=%s (current slot=%s)", slot.c_str(), curBgmSlot_.c_str());
        return;
    }
    if (!audioOk_) return;
    if (fade > 0.01f) Mix_FadeOutMusic((int)(fade * 1000));
    else Mix_HaltMusic();
    if (!curBgm_.empty()) logf("audio", "stop bgm %s", curBgm_.c_str());
    curBgm_.clear();
    curBgmSlot_.clear();
    curBgmFromLua_ = false;
}

void Host::audioPlayVoice(const std::string &file)
{
    if (!audioOk_ || file.empty() || file == "-1") return;
    lastVoiceFile_ = file;
    if (voiceChunk_) {
        Mix_HaltChannel(0);
        Mix_FreeChunk(voiceChunk_);
        voiceChunk_ = nullptr;
    }
    std::vector<uint8_t> data;
    if (!game_.resources().read(file, ResKind::Sound, data)) {
        if (game_.logMissing) logf("audio", "missing voice: %s", file.c_str());
        return;
    }
    SDL_RWops *rw = SDL_RWFromConstMem(data.data(), (int)data.size());
    if (!rw) return;
    voiceChunk_ = Mix_LoadWAV_RW(rw, 1);
    if (!voiceChunk_) {
        if (game_.logMissing) logf("audio", "voice decode failed: %s (%s)", file.c_str(), Mix_GetError());
        return;
    }
    Mix_Volume(0, effectiveVolume(cfg_.voiceVolume) * MIX_MAX_VOLUME / 100);
    Mix_PlayChannel(0, voiceChunk_, 0);
}

void Host::audioPlaySe(const std::string &slot, const std::string &file, const std::string &archive)
{
    if (!audioOk_ || file.empty() || file == "-1") return;
    auto it = seSlots_.find(slot);
    if (it != seSlots_.end()) {
        if (it->second.channel >= 0) Mix_HaltChannel(it->second.channel);
        if (it->second.chunk) Mix_FreeChunk(it->second.chunk);
        seSlots_.erase(it);
    }
    std::vector<uint8_t> data;
    if (!game_.resources().readFromArchive(archive, file, ResKind::Sound, data)) {
        if (game_.logMissing) logf("audio", "missing se: %s", file.c_str());
        return;
    }
    SDL_RWops *rw = SDL_RWFromConstMem(data.data(), (int)data.size());
    if (!rw) return;
    Mix_Chunk *chunk = Mix_LoadWAV_RW(rw, 1);
    if (!chunk) {
        if (game_.logMissing) logf("audio", "se decode failed: %s (%s)", file.c_str(), Mix_GetError());
        return;
    }
    int ch = Mix_PlayChannel(-1, chunk, 0);
    if (ch >= 0) Mix_Volume(ch, effectiveVolume(cfg_.seVolume) * MIX_MAX_VOLUME / 100);
    SeSlot s;
    s.channel = ch;
    s.chunk = chunk;
    seSlots_[slot] = s;
}

int Host::latestExistingSlot(int base, int count) const
{
    for (int i = count - 1; i >= 0; --i) {
        if (fileExists(slotSavePath(dataDir_, base + i))) return base + i;
    }
    return -1;
}

void Host::toggleFullscreen()
{
    cfg_.fullscreen = !cfg_.fullscreen;
    applyConfig(true);
    cfg_.save(cfgPath_);
    int mode = cfg_.fullscreen ? 0 : 1;   // 0 = fullscreen, 1 = windowed
    if (luaReady_) {
        luaUi_.setRegistryDword("screenMode", mode);
        luaUi_.setRegistryDword("ScreenMode", mode);
        luaUi_.callInt("screenChangeNotification", mode);
        if (!luaUi_.ok()) logf("lua", "screenChangeNotification error: %s", luaUi_.lastError().c_str());
    }
    logf("ui", "fullscreen=%d", (int)cfg_.fullscreen);
}

void Host::ensureFrameTarget()
{
    if (!useFrameTarget_) return;
    if (SDL_GetRenderTarget(ren_) != nullptr) return; // only when drawing to the window
    int ow = 0, oh = 0;
    SDL_GetRendererOutputSize(ren_, &ow, &oh);
    if (ow <= 0 || oh <= 0 || logicalW_ <= 0 || logicalH_ <= 0) return;
    SDL_Rect dst;
    computePresentRect(ow, oh, dst);
    float s = 1.f;
    if (dst.w > 0 && dst.h > 0)
        s = std::max((float)dst.w / (float)logicalW_, (float)dst.h / (float)logicalH_);
    if (s < 1.f) s = 1.f;
    if (s > 2.f) s = 2.f;
    int nw = std::max(1, (int)std::lround(logicalW_ * s));
    int nh = std::max(1, (int)std::lround(logicalH_ * s));
    if (frameTex_ && nw == frameTexW_ && nh == frameTexH_) {
        frameScaleX_ = (float)frameTexW_ / (float)logicalW_;
        frameScaleY_ = (float)frameTexH_ / (float)logicalH_;
        luaUi_.setRenderScale((frameScaleX_ + frameScaleY_) * 0.5f);
        return;
    }
    SDL_SetRenderTarget(ren_, nullptr);
    if (frameTex_) { SDL_DestroyTexture(frameTex_); frameTex_ = nullptr; }
    frameTex_ = SDL_CreateTexture(ren_, SDL_PIXELFORMAT_ARGB8888, SDL_TEXTUREACCESS_TARGET, nw, nh);
    if (!frameTex_) {
        useFrameTarget_ = false;
        SDL_RenderSetLogicalSize(ren_, logicalW_, logicalH_);
        return;
    }
    SDL_SetTextureBlendMode(frameTex_, SDL_BLENDMODE_NONE);
    frameTexW_ = nw;
    frameTexH_ = nh;
    frameScaleX_ = (float)nw / (float)logicalW_;
    frameScaleY_ = (float)nh / (float)logicalH_;
    luaUi_.setRenderScale((frameScaleX_ + frameScaleY_) * 0.5f);
    logf("ui", "render scale %.3f target %dx%d", frameScaleX_, nw, nh);
}

void Host::setLogicalSize(int w, int h)
{
    if (w < 320 || h < 180) return;
    logicalW_ = w;
    logicalH_ = h;
    lastOutW_ = lastOutH_ = 0;
    if (useFrameTarget_) {
        SDL_SetRenderTarget(ren_, nullptr);
        if (frameTex_) { SDL_DestroyTexture(frameTex_); frameTex_ = nullptr; }
        frameTexW_ = frameTexH_ = 0;
        frameTex_ = SDL_CreateTexture(ren_, SDL_PIXELFORMAT_ARGB8888, SDL_TEXTUREACCESS_TARGET, w, h);
        if (!frameTex_) {
            useFrameTarget_ = false;
            SDL_RenderSetLogicalSize(ren_, w, h);
        } else {
            SDL_SetTextureBlendMode(frameTex_, SDL_BLENDMODE_NONE);
            frameTexW_ = w;
            frameTexH_ = h;
            frameScaleX_ = frameScaleY_ = 1.f;
            ensureFrameTarget();
        }
    } else {
        SDL_RenderSetLogicalSize(ren_, w, h);
    }
    logf("ui", "logical canvas %dx%d", w, h);
}

void Host::computePresentRect(int ow, int oh, SDL_Rect &dst) const
{
    if (ow <= 0 || oh <= 0) { dst = SDL_Rect{0, 0, 0, 0}; return; }
    // 宽屏模式 only applies to borderless fullscreen ([无边框窗口]); windowed
    // mode always scales the frame uniformly to the window (letterboxed).
#ifdef __SWITCH__
    // 主机屏幕固定为操作模式分辨率：始终等比适配，避免裁剪。
    int mode = 0;
#else
    int mode = cfg_.fullscreen ? aspectMode_ : 0;
#endif
    if (mode == 1) {
        // 全尺寸: stretch the 1920x1080 frame to the whole window
        dst = SDL_Rect{0, 0, ow, oh};
    } else if (mode == 2) {
        // 边缘裁剪: keep aspect, scale to cover, crop the overflow
        double s = std::max((double)ow / logicalW_, (double)oh / logicalH_);
        int w = (int)std::lround(logicalW_ * s), h = (int)std::lround(logicalH_ * s);
        dst = SDL_Rect{(ow - w) / 2, (oh - h) / 2, w, h};
    } else if (mode == 3) {
        // 无修正: native 1920x1080 pixels, centered without scaling
        dst = SDL_Rect{(ow - logicalW_) / 2, (oh - logicalH_) / 2, logicalW_, logicalH_};
    } else {
        // 信箱模式: letterbox, keep aspect
        double s = std::min((double)ow / logicalW_, (double)oh / logicalH_);
        int w = (int)std::lround(logicalW_ * s), h = (int)std::lround(logicalH_ * s);
        dst = SDL_Rect{(ow - w) / 2, (oh - h) / 2, w, h};
    }
}

void Host::presentFrame()
{
    if (!useFrameTarget_ || !frameTex_) return;
    // leave the 1920x1080 frame target first: SDL_GetRendererOutputSize reports
    // the target dimensions while a render target is active
    SDL_SetRenderTarget(ren_, nullptr);
    SDL_RenderSetScale(ren_, 1.f, 1.f);
    SDL_RenderSetViewport(ren_, nullptr);
    int ow = 0, oh = 0;
    SDL_GetRendererOutputSize(ren_, &ow, &oh);
    if (ow != lastOutW_ || oh != lastOutH_) logf("ui", "present output %dx%d aspect=%d", ow, oh, aspectMode_);
    lastOutW_ = ow;
    lastOutH_ = oh;
    SDL_SetRenderDrawColor(ren_, 0, 0, 0, 255);
    SDL_RenderClear(ren_);
    SDL_Rect dst;
    computePresentRect(ow, oh, dst);
    if (dst.w > 0 && dst.h > 0) SDL_RenderCopy(ren_, frameTex_, nullptr, &dst);
}

void Host::windowToLogical(float wx, float wy, float &lx, float &ly) const
{
    if (!useFrameTarget_) {
        // SDL_RenderSetLogicalSize already converts pointer events to logical coords
        lx = wx;
        ly = wy;
        return;
    }
    int ow = lastOutW_, oh = lastOutH_;
    if (ow <= 0 || oh <= 0) SDL_GetRendererOutputSize(ren_, &ow, &oh);
    if (ow <= 0 || oh <= 0) { lx = wx; ly = wy; return; }
    SDL_Rect dst;
    computePresentRect(ow, oh, dst);
    if (dst.w <= 0 || dst.h <= 0) { lx = wx; ly = wy; return; }
    lx = (wx - (float)dst.x) * (float)logicalW_ / (float)dst.w;
    ly = (wy - (float)dst.y) * (float)logicalH_ / (float)dst.h;
}

void Host::notifyScreenChanged()
{
    // Called when the output size changes without a fullscreen toggle (window
    // resize, 通常/全高清).  Older AdvHD scripts implement
    // screenChangeNotification() as a *toggle* of g_screenMode (ignoring the
    // argument), so it must only be invoked from toggleFullscreen(); resize
    // notifications go through aspectChangeNotification(zoomMode), which both
    // script generations handle idempotently.
    if (!luaReady_) return;
    luaUi_.callInt("aspectChangeNotification", aspectMode_);
    if (!luaUi_.ok()) logf("lua", "aspectChangeNotification error: %s", luaUi_.lastError().c_str());
}

#ifdef __SWITCH__
void Host::syncSwitchWindowSize()
{
    if (!win_) return;
    int nw = 1280, nh = 720;
    switchNativeSize(nw, nh);
    const int mode = (int)appletGetOperationMode();
    if (mode != switchMode_) {
        switchMode_ = mode;
        logf("ui", "Switch operation mode=%d native=%dx%d", mode, nw, nh);
    }
    int ww = 0, wh = 0;
    SDL_GetWindowSize(win_, &ww, &wh);
    if (ww == nw && wh == nh) return;
    SDL_SetWindowSize(win_, nw, nh);
    lastOutW_ = lastOutH_ = 0;
    logf("ui", "Switch window %dx%d -> %dx%d", ww, wh, nw, nh);
    notifyScreenChanged();
}

void Host::pumpSwitchTouch()
{
    if (!win_) return;
    HidTouchScreenState state = {};
    hidGetTouchScreenStates(&state, 1);
    const int count = state.count;

    auto clampPx = [&](float nx, float ny, int &px, int &py) {
        int ww = 1280, wh = 720;
        SDL_GetWindowSize(win_, &ww, &wh);
        if (ww <= 0) ww = 1280;
        if (wh <= 0) wh = 720;
        px = std::max(0, std::min(ww - 1, (int)std::lround(nx * (float)ww)));
        py = std::max(0, std::min(wh - 1, (int)std::lround(ny * (float)wh)));
    };
    auto sendMotion = [&](int px, int py, Uint32 stateMask) {
        SDL_Event ev;
        SDL_zero(ev);
        ev.type = SDL_EVENT_MOUSE_MOTION;
        ev.motion.windowID = SDL_GetWindowID(win_);
        ev.motion.which = 0;
        ev.motion.state = stateMask;
        ev.motion.x = (float)px;
        ev.motion.y = (float)py;
        handleEvent(ev);
    };
    auto sendButton = [&](bool down, int px, int py) {
        SDL_Event ev;
        SDL_zero(ev);
        ev.type = down ? SDL_EVENT_MOUSE_BUTTON_DOWN : SDL_EVENT_MOUSE_BUTTON_UP;
        ev.button.windowID = SDL_GetWindowID(win_);
        ev.button.which = 0;
        ev.button.button = SDL_BUTTON_LEFT;
        ev.button.down = down;
        ev.button.clicks = 1;
        ev.button.x = (float)px;
        ev.button.y = (float)py;
        handleEvent(ev);
    };
    auto releaseTouch = [&]() {
        int px = 0, py = 0;
        clampPx(touchLastNx_, touchLastNy_, px, py);
        sendMotion(px, py, 0);
        sendButton(false, px, py);
        touchActive_ = false;
        logf("ui", "Switch touch up (%d,%d)", px, py);
    };

    const HidTouchState *h = nullptr;
    if (touchActive_) {
        for (int i = 0; i < count; ++i) {
            if (state.touches[i].finger_id == touchFingerId_) { h = &state.touches[i]; break; }
        }
        if (!h) {
            releaseTouch();
            touchWaitRelease_ = count > 0;
            return;
        }
    } else {
        if (count <= 0) {
            touchWaitRelease_ = false;
            return;
        }
        if (touchWaitRelease_) return;
        h = &state.touches[0];
        touchFingerId_ = h->finger_id;
    }

    // 触摸面板固定 1280x720，映射到当前窗口/输出矩形。
    float nx = std::max(0.0f, std::min(1.0f, (float)h->x / 1280.0f));
    float ny = std::max(0.0f, std::min(1.0f, (float)h->y / 720.0f));
    int px = 0, py = 0;
    clampPx(nx, ny, px, py);
    if (!touchActive_) {
        touchActive_ = true;
        touchLastNx_ = nx;
        touchLastNy_ = ny;
        sw_pad_hide_cursor();
        sendMotion(px, py, 0);
        sendButton(true, px, py);
        logf("ui", "Switch touch down (%d,%d)", px, py);
    } else if (nx != touchLastNx_ || ny != touchLastNy_) {
        touchLastNx_ = nx;
        touchLastNy_ = ny;
        sendMotion(px, py, SDL_BUTTON_LMASK);
    }
}
#endif

void Host::applyWindowSize(int w, int h)
{
    if (!win_) return;
#ifdef __SWITCH__
    // 主机屏幕固定为操作模式分辨率，脚本请求的窗口尺寸只影响逻辑画布缩放。
    switchNativeSize(w, h);
    SDL_SetWindowSize(win_, w, h);
    lastOutW_ = lastOutH_ = 0;
    logf("ui", "Switch window size -> %dx%d", w, h);
    notifyScreenChanged();
    return;
#endif
    if (cfg_.fullscreen) return; // game size is for windowed mode only
    // clamp to the usable display area keeping the 16:9 ratio ("如果屏幕尺寸
    // 未达到规定要求，将自动调整为最接近的尺寸")
    int dw = w, dh = h;
    SDL_DisplayID disp = SDL_GetDisplayForWindow(win_);
    SDL_Rect ub;
    if (SDL_GetDisplayUsableBounds(disp, &ub) && ub.w > 0 && ub.h > 0) { dw = ub.w; dh = ub.h; }
    else if (const SDL_DisplayMode *dm = SDL_GetCurrentDisplayMode(disp); dm && dm->w > 0 && dm->h > 0) { dw = dm->w; dh = dm->h; }
    if (dw > 0 && dh > 0 && (w > dw || h > dh)) {
        double sc = std::min((double)dw / w, (double)dh / h);
        w = std::max(320, (int)(w * sc));
        h = std::max(180, (int)(h * sc));
    }
    SDL_SetWindowSize(win_, w, h);
    SDL_SetWindowPosition(win_, SDL_WINDOWPOS_CENTERED, SDL_WINDOWPOS_CENTERED);
    logf("ui", "window size -> %dx%d", w, h);
    notifyScreenChanged();
}

void Host::applyConfig(bool applyFullscreen)
{
    game_.autoplayMsgDelay = cfg_.autoDelayCs / 100.0;
    if (audioOk_) applyAudioVolumes();
    if (applyFullscreen && win_) {
        SDL_SetWindowFullscreen(win_, cfg_.fullscreen);
    }
}

void Host::audioStopChannel(const std::string &slot, float fade)
{
    if (!audioOk_) return;
    if (slot == "*" || lowerAscii(slot).rfind("char", 0) == 0 || lowerAscii(slot).rfind("bgv", 0) == 0) {
        Mix_HaltChannel(0);
        if (slot == "*") {
            for (auto &kv : seSlots_) {
                if (kv.second.channel >= 0) Mix_HaltChannel(kv.second.channel);
            }
        }
        return;
    }
    auto it = seSlots_.find(slot);
    if (it != seSlots_.end()) {
        if (it->second.channel >= 0) Mix_HaltChannel(it->second.channel);
        if (it->second.chunk) Mix_FreeChunk(it->second.chunk);
        seSlots_.erase(it);
    }
}

void Host::processAudio()
{
    for (auto &e : game_.takeAudio()) {
        switch (e.kind) {
        case AudioEvent::PlayBgm:
            titleMusicOn_ = false;
            audioPlayBgm(e.file, std::string(), e.slot, false);
            break;
        case AudioEvent::StopBgm:
            audioStopBgm(e.fade, e.slot, 1);
            break;
        case AudioEvent::PlayVoice:
            if (pendingLogVoice_) {
                luaUi_.setLastLogVoice(e.file);
                pendingLogVoice_ = false;
            }
            audioPlayVoice(e.file);
            break;
        case AudioEvent::PlaySe:
            audioPlaySe(e.slot, e.file);
            break;
        case AudioEvent::StopChannel:
            audioStopChannel(e.slot, e.fade);
            break;
        }
    }
    // a newly displayed message without a voice event in the same frame has no voice
    pendingLogVoice_ = false;
}

// ---------------------------------------------------------------------------
// movie playback
// ---------------------------------------------------------------------------
std::string Host::resolveGameFile(const std::string &name) const
{
    if (name.empty()) return std::string();
    std::string gameDir = game_.resources().gameDir();
    // absolute or explicit relative path
    if (name.find('/') != std::string::npos) {
        if (fileExists(name)) return name;
        // maybe relative to the game dir
        std::string p = pathJoin(gameDir, name);
        if (fileExists(p)) return p;
        return std::string();
    }
    std::string exact = pathJoin(gameDir, name);
    if (fileExists(exact)) return exact;
    std::string lname = lowerAscii(name);
    DIR *d = opendir(gameDir.c_str());
    if (d) {
        struct dirent *de;
        while ((de = readdir(d)) != nullptr) {
            if (lowerAscii(de->d_name) == lname) {
                std::string p = pathJoin(gameDir, de->d_name);
                closedir(d);
                return p;
            }
        }
        closedir(d);
    }
    return std::string();
}

bool Host::startMovie(const std::string &file)
{
    std::string path = resolveGameFile(file);
    if (path.empty()) {
        logf("movie", "movie file not found: %s", file.c_str());
        if (movieTestMode_) running_ = false;
        else game_.finishMovie();
        return false;
    }
    std::string err;
    if (!movie_.open(path, !opts_.noAudio, err)) {
        logf("movie", "cannot play %s: %s", path.c_str(), err.c_str());
        if (movieTestMode_) running_ = false;
        else game_.finishMovie();
        return false;
    }
    movieActive_ = true;
    movieSerial_ = 0;
    logf("movie", "start %s at +%.1fs", file.c_str(), nowSec() - startTime_);
    // silence BGM / SE / voices while the movie plays
    audioStopBgm(0);
    audioStopChannel("*", 0);
    titleMusicOn_ = false;
    return true;
}

void Host::finishMovie(bool skipped)
{
    if (!movieActive_) return;
    double pos = movie_.position();
    movie_.close();
    movieActive_ = false;
    if (movieTex_) {
        SDL_DestroyTexture(movieTex_);
        movieTex_ = nullptr;
        movieTexW_ = movieTexH_ = 0;
    }
    logf("movie", "movie %s at %.1fs (wall +%.1fs)", skipped ? "skipped" : "finished", pos, nowSec() - startTime_);
    if (movieTestMode_) {
        running_ = false;
        return;
    }
    game_.finishMovie();
}

void Host::skipMovie()
{
    finishMovie(true);
}

void Host::updateMovie(double dt)
{
    if (!opts_.movieTest.empty() && !movieTestStarted_) {
        movieTestStarted_ = true;
        movieTestMode_ = true;
        startMovie(opts_.movieTest);
        if (!movieActive_) return;
    }
    if (!movieActive_) {
        if (game_.state() == RunState::WaitingMovie) {
            startMovie(game_.movieFile());
            if (!movieActive_) return;
        } else {
            return;
        }
    }
    movie_.update(dt, cfg_.bgmVolume / 100.0f);
    if (movie_.finished()) finishMovie(false);
}

void Host::renderMovie()
{
    if (!ren_ || !movie_.frameData()) return;
    int w = movie_.width(), h = movie_.height();
    if (!movieTex_ || movieTexW_ != w || movieTexH_ != h) {
        if (movieTex_) SDL_DestroyTexture(movieTex_);
        movieTex_ = SDL_CreateTexture(ren_, SDL_PIXELFORMAT_RGBA32, SDL_TEXTUREACCESS_STREAMING, w, h);
        movieTexW_ = w;
        movieTexH_ = h;
        movieSerial_ = 0;
    }
    if (movieTex_ && movie_.frameSerial() != movieSerial_) {
        SDL_UpdateTexture(movieTex_, nullptr, movie_.frameData(), w * 4);
        movieSerial_ = movie_.frameSerial();
    }
    SDL_SetRenderDrawColor(ren_, 0, 0, 0, 255);
    SDL_RenderClear(ren_);
    if (movieTex_) {
        double sc = std::min((double)logicalW_ / w, (double)logicalH_ / h);
        int dw = (int)lround(w * sc), dh = (int)lround(h * sc);
        SDL_Rect dst{(logicalW_ - dw) / 2, (logicalH_ - dh) / 2, dw, dh};
        SDL_RenderCopy(ren_, movieTex_, nullptr, &dst);
    }
    if (movie_.position() < 8.0) {
        drawTextShaded("点击 / 按键跳过", fontSmall_, logicalW_ - 250, logicalH_ - 40,
                       SDL_Color{235, 235, 235, 190}, 1);
    }
}

// ---------------------------------------------------------------------------
// input
// ---------------------------------------------------------------------------
void Host::handleEvent(const SDL_Event &ev)
{
    if (ev.type == SDL_EVENT_QUIT) {
        running_ = false;
        return;
    }
    if (movieActive_) {
        // any click / key skips the movie (after a short grace period)
        if (ev.type == SDL_EVENT_KEY_DOWN ||
            (ev.type == SDL_EVENT_MOUSE_BUTTON_DOWN && (ev.button.button == SDL_BUTTON_LEFT || ev.button.button == SDL_BUTTON_RIGHT))) {
            if (movie_.position() > 0.25) skipMovie();
        }
        return;
    }
    if (ev.type == SDL_EVENT_WINDOW_RESIZED || ev.type == SDL_EVENT_WINDOW_PIXEL_SIZE_CHANGED) {
        // refresh aspect-dependent script previews (config System page)
        if (luaReady_ && luaUi_.hasLayerSet("configBase")) notifyScreenChanged();
        return;
    }
    if (ev.type == SDL_EVENT_TEXT_INPUT) {
        if (luaReady_ && luaUi_.commandLineActive()) {
            luaUi_.commandLineInput(ev.text.text);
            return;
        }
    }
    if (ev.type == SDL_EVENT_KEY_DOWN) {
        SDL_Keycode k = ev.key.key;
        if (k == SDLK_F11 || (k == SDLK_RETURN && (ev.key.mod & SDL_KMOD_ALT))) {
            toggleFullscreen();
            return;
        }
        if (luaReady_ && luaUi_.commandLineActive()) {
            if (k == SDLK_RETURN || k == SDLK_KP_ENTER) luaUi_.commandLineCommit();
            else if (k == SDLK_BACKSPACE) luaUi_.commandLineBackspace();
            return;
        }
        if (luaReady_ && luaUi_.onKey((int)k, true)) return;
        if (k == SDLK_ESCAPE) {
            // In Lua-UI mode the legacy overlay stack/state is not rendered;
            // entering Overlay::GameMenu here would freeze the VM invisibly.
            if (luaReady_) return;
            onEscape();
        } else if (overlay_ != Overlay::None) {
            // overlay keyboard navigation
            bool prevKey = (k == SDLK_LEFT || k == SDLK_PAGEUP || k == SDLK_A || k == SDLK_Q);
            bool nextKey = (k == SDLK_RIGHT || k == SDLK_PAGEDOWN || k == SDLK_D || k == SDLK_E);
            if (overlay_ == Overlay::Load || overlay_ == Overlay::Save) {
                int maxPage = (kSaveSlotCount - 1) / 6;
                if (prevKey && slotPage_ > 0) { --slotPage_; refreshSlots(); }
                else if (nextKey && slotPage_ < maxPage) { ++slotPage_; refreshSlots(); }
            } else if (overlay_ == Overlay::GalleryCg) {
                int pages = ((int)cgList_.size() + 11) / 12;
                if (prevKey && cgPage_ > 0) --cgPage_;
                else if (nextKey && cgPage_ + 1 < pages) ++cgPage_;
            } else if (overlay_ == Overlay::CgView) {
                if (prevKey) cgStep(-1);
                else if (nextKey) cgStep(1);
                else if (k == SDLK_RETURN || k == SDLK_SPACE || k == SDLK_BACKSPACE) overlay_ = Overlay::GalleryCg;
            } else if (overlay_ == Overlay::GalleryScene) {
                int pages = ((int)sceneList_.size() + 15) / 16;
                if (prevKey && scenePage_ > 0) --scenePage_;
                else if (nextKey && scenePage_ + 1 < pages) ++scenePage_;
            } else if (overlay_ == Overlay::Config) {
                // left/right cycle the focused slider
                int dir = (k == SDLK_LEFT) ? -1 : (k == SDLK_RIGHT ? 1 : 0);
                if (dir != 0) {
                    int idx = dragSlider_ >= 0 ? dragSlider_ : 0;
                    if (idx == 0) cfg_.textSpeed = std::max(10, std::min(240, cfg_.textSpeed + dir * 5));
                    else if (idx == 1) cfg_.autoDelayCs = std::max(4, std::min(60, cfg_.autoDelayCs + dir));
                    else if (idx == 2) cfg_.bgmVolume = std::max(0, std::min(100, cfg_.bgmVolume + dir * 5));
                    else if (idx == 3) cfg_.seVolume = std::max(0, std::min(100, cfg_.seVolume + dir * 5));
                    else if (idx == 4) cfg_.voiceVolume = std::max(0, std::min(100, cfg_.voiceVolume + dir * 5));
                    applyConfig(false);
                }
            }
        } else if (k == SDLK_SPACE || k == SDLK_RETURN || k == SDLK_KP_ENTER) {
            if (game_.state() == RunState::WaitingMessage || game_.state() == RunState::WaitingTimer)
                onPrimaryClick();
        } else if (k >= SDLK_1 && k <= SDLK_9) {
            if (game_.state() == RunState::WaitingChoice) game_.choose(k - SDLK_1);
        }
    } else if (ev.type == SDL_EVENT_MOUSE_MOTION) {
        float lx = 0, ly = 0;
        if (scriptedEvents_ > 0) {
            --scriptedEvents_;
            lx = (float)ev.motion.x; ly = (float)ev.motion.y;
        } else {
            windowToLogical((float)ev.motion.x, (float)ev.motion.y, lx, ly);
        }
        mouseX_ = lx;
        mouseY_ = ly;
        if (luaReady_) luaUi_.onMouseMove((int)lx, (int)ly);
        if (rButtonTracking_ && rGestureEnabled_) {
            int dx = (int)lx - rStartX_, dy = (int)ly - rStartY_;
            const int kGestureThreshold = 60;
            if (rGestureDir_ < 0 && (std::abs(dx) >= kGestureThreshold || std::abs(dy) >= kGestureThreshold)) {
                if (std::abs(dx) >= std::abs(dy)) rGestureDir_ = dx > 0 ? 1 : 3; // right / left
                else rGestureDir_ = dy > 0 ? 2 : 0;                             // down / up
                if (opts_.verbose) logf("ui", "gesture direction=%d (%d,%d)", rGestureDir_, (int)lx, (int)ly);
            }
            double elapsedMs = (nowSec() - rDownTime_) * 1000.0;
            luaUi_.setGestureOverlay(rGestureDir_ >= 0 ? rGestureDir_ : 0, rGestureDir_ >= 0, (int)elapsedMs);
        }
        if (overlay_ == Overlay::Config && mouseDown_ && dragSlider_ >= 0) updateConfigSlider(dragSlider_);
    } else if (ev.type == SDL_EVENT_MOUSE_BUTTON_DOWN) {
        float wx = (float)ev.button.x, wy = (float)ev.button.y;
        float lx = wx, ly = wy;
        if (scriptedEvents_ > 0) --scriptedEvents_;
        else windowToLogical(wx, wy, lx, ly);
        logf("ui", "mouse down (%d,%d) btn=%d", (int)lx, (int)ly, ev.button.button);
        mouseX_ = lx;
        mouseY_ = ly;
        bool consumes = false;
        // Right-button swipe gestures (Config -> Gesture): when the script's
        // isGesture("system") allows gestures, defer the right press until
        // release; a swipe fires onGesture(dir) instead of a plain right click.
        if (ev.button.button == SDL_BUTTON_RIGHT && luaReady_ && !opts_.legacyUi &&
            overlay_ == Overlay::None && !luaPaused_ && !luaModalWait_ &&
            game_.state() != RunState::TitleMenu && game_.state() != RunState::Idle &&
            game_.state() != RunState::Ended && luaUi_.hasFunction("isGesture")) {
            bool isBool = false, ret = false;
            if (luaUi_.callStringIntRet("isGesture", "system", 0, isBool, ret) && isBool && ret) {
                rButtonTracking_ = true;
                rGestureEnabled_ = true;
                rStartX_ = (int)lx;
                rStartY_ = (int)ly;
                rGestureDir_ = -1;
                rDownTime_ = nowSec();
                luaUi_.setGestureOverlay(0, false, 0);
                if (opts_.verbose) logf("ui", "gesture tracking start (%d,%d)", (int)lx, (int)ly);
                consumes = true;
            }
        }
        bool consumed = false;
        // A mouse click while the script's skip mode is active stops skipping
        // (SetStopSkip is the script's hook for the native engine). Defer the
        // stop until the button is released so clicking the script's own Skip
        // toggle still toggles skip off instead of being re-enabled; the press
        // that cancels skip must not also advance the message.  Any button
        // (including right-click gesture presses) stops skip.
        bool wasSkipping = luaReady_ && luaUi_.getGameState(12); // LUA_STATE_MSGSKIP
        if (wasSkipping) pendingStopSkip_ = true;
        if (consumes) {
            // right-button press is tracked for swipe gestures (no Lua dispatch yet)
        } else {
        if (wasSkipping && ev.button.button == SDL_BUTTON_LEFT) consumed = true;
        if (luaReady_) consumed = luaUi_.onMouseDown((int)lx, (int)ly, ev.button.button) || consumed;
        // Script-drawn choice window (SelWnd layers): pick the choice under
        // the cursor even though the script's own button event mapping uses
        // native sublayer ids we don't reproduce exactly.
        if (ev.button.button == SDL_BUTTON_LEFT && luaSelectHandled_ &&
            game_.state() == RunState::WaitingChoice &&
            overlay_ == Overlay::None && !luaPaused_ && !luaModalWait_) {
            int idx = luaUi_.selectItemAt((int)lx, (int)ly);
            if (idx >= 0 && idx < (int)game_.choices().size()) {
                if (opts_.verbose) logf("ui", "choice picked %d (script select window)", idx);
                game_.choose(idx);
            }
            consumes = true;
        }
        }
        if (ev.button.button == SDL_BUTTON_LEFT) {
            mouseDown_ = true;
            mouseDownTime_ = nowSec();
            if (!consumed) onPrimaryClick();
        } else if (ev.button.button == SDL_BUTTON_RIGHT) {
            if (!consumed) {
                if (overlay_ != Overlay::None) {
                    onEscape();
                } else if (luaReady_ && luaUi_.hasLayers()) {
                    // Lua-driven UI handles right-click itself; do not fall
                    // back to the legacy C++ game menu.
                } else if (game_.state() != RunState::TitleMenu && game_.state() != RunState::Ended &&
                           game_.state() != RunState::Idle) {
                    overlay_ = Overlay::GameMenu;
                }
            }
        }
    } else if (ev.type == SDL_EVENT_MOUSE_BUTTON_UP) {
        float wx = (float)ev.button.x, wy = (float)ev.button.y;
        float lx = wx, ly = wy;
        if (scriptedEvents_ > 0) --scriptedEvents_;
        else windowToLogical(wx, wy, lx, ly);
        mouseX_ = lx;
        mouseY_ = ly;
        bool wasGestureRelease = false;
        if (ev.button.button == SDL_BUTTON_RIGHT && rButtonTracking_ && rGestureEnabled_) {
            rButtonTracking_ = false;
            rGestureEnabled_ = false;
            wasGestureRelease = true;
            luaUi_.setGestureOverlay(0, false, 0);
            if (rGestureDir_ >= 0) {
                if (opts_.verbose) logf("ui", "fire gesture dir=%d", rGestureDir_);
                bool ok = luaUi_.callOnGesture(rGestureDir_);
                if (!ok && opts_.verbose) logf("lua", "onGesture error: %s", luaUi_.lastError().c_str());
            } else {
                // no swipe: plain right click reaches the script's onRButtonUp
                // (which routes to onRButtonDownMessageWindow) exactly once.
                if (luaReady_) luaUi_.onMouseUp((int)lx, (int)ly, SDL_BUTTON_RIGHT);
            }
            rGestureDir_ = -1;
        }
        if (!wasGestureRelease && luaReady_) luaUi_.onMouseUp((int)lx, (int)ly, ev.button.button);
        if (pendingStopSkip_) {
            pendingStopSkip_ = false;
            if (luaReady_ && luaUi_.getGameState(12)) luaUi_.callVoid("SetStopSkip");
        }
        if (ev.button.button == SDL_BUTTON_LEFT) {
            mouseDown_ = false;
            dragSlider_ = -1;
        }
    } else if (ev.type == SDL_EVENT_MOUSE_WHEEL) {
        if (luaReady_) luaUi_.onMouseWheel(ev.wheel.y);
    }
}

void Host::onPrimaryClick()
{
    if (overlay_ != Overlay::None) {
        onOverlayClick();
        return;
    }
    RunState st = game_.state();
    // Native engine: while the script message window is hidden (user hide:
    // LUA_STATE_MSGHIDE / right-click or Close button), a primary click calls
    // hideMessageWindow(0) to bring the window back instead of advancing the
    // script (see native SetMessageHidden helper calling the Lua global).
    if (luaReady_ && luaUi_.getGameState(10) && st != RunState::TitleMenu) {
        luaUi_.callInt("hideMessageWindow", 0);
        luaUi_.setMessageHidden(false);
        return;
    }
    // Clicking (or pressing advance) while the script's auto mode is active
    // cancels auto mode, matching the native engine; the click that stops auto
    // must not also advance the message.
    if (luaReady_ && luaUi_.getGameState(8) && // LUA_STATE_MSGAUTO
        (st == RunState::WaitingMessage || st == RunState::WaitingTimer)) {
        luaUi_.setGameState(8, false);
        return;
    }
    if (st == RunState::TitleMenu) {
        onTitleClick();
        return;
    }
    if (st == RunState::WaitingChoice) {
        if (luaSelectHandled_) return; // Lua select window handles its own clicks
        // hit test choice buttons
        const auto &ch = game_.choices();
        int boxW = 1000, boxH = 72, gap = 20;
        int total = (int)ch.size() * boxH + ((int)ch.size() - 1) * gap;
        int y0 = (logicalH_ - total) / 2;
        int x0 = (logicalW_ - boxW) / 2;
        for (int i = 0; i < (int)ch.size(); ++i) {
            int y = y0 + i * (boxH + gap);
            if (inRect(mouseX_, mouseY_, x0, y, boxW, boxH)) {
                game_.choose(i);
                return;
            }
        }
        return;
    }
    if (st == RunState::WaitingMessage) {
        if (!opts_.noTypewriter && !forceReveal_ && revealedChars() < totalChars_) {
            forceReveal_ = true;
            return;
        }
        game_.advance();
        return;
    }
    if (st == RunState::WaitingTimer) {
        game_.advance();
        return;
    }
}

void Host::onTitleClick()
{
    if (titleSub_ == 0) {
        struct Btn { int hover, normal, pressed, action; };
        static const Btn btns[] = {
            {57, 56, 55, 0},   // Start
            {52, 51, 50, 1},   // Load
            {47, 46, 45, 2},   // Continue
            {42, 41, 40, 3},   // Config
            {37, 36, 35, 4},   // Gallery
            {32, 31, 30, 5},   // Quit
        };
        for (auto &b : btns) {
            auto it = titleTex_.find(b.hover);
            if (it == titleTex_.end()) continue;
            if (inRect(mouseX_, mouseY_, it->second.x, it->second.y, it->second.w, it->second.h)) {
                switch (b.action) {
                case 0:
                case 5:
                    game_.titleAction(b.action);
                    inTitle_ = false;
                    return;
                case 1:   // Load
                    openLoad(Overlay::None);
                    return;
                case 2:   // Continue
                    doContinue();
                    return;
                case 3:   // Config
                    openConfig(Overlay::None);
                    return;
                case 4:   // Gallery
                    titleSub_ = 1;
                    return;
                }
            }
        }
        auto sv = titleTex_.find(4);
        if (sv != titleTex_.end() && inRect(mouseX_, mouseY_, sv->second.x, sv->second.y, sv->second.w, sv->second.h)) {
            toast("在线问卷调查：暂不支持（需联网）");
            return;
        }
    } else {
        struct Btn { int hover, normal, pressed, action; };
        static const Btn btns[] = {
            {25, 24, 23, 0},   // Graphic
            {20, 19, 18, 1},   // Scene
            {15, 14, 13, 2},   // Music
            {10, 9, 8, 3},     // Back
        };
        for (auto &b : btns) {
            auto it = titleTex_.find(b.hover);
            if (it == titleTex_.end()) continue;
            if (inRect(mouseX_, mouseY_, it->second.x, it->second.y, it->second.w, it->second.h)) {
                if (b.action == 0) openGalleryCg();
                else if (b.action == 1) openGalleryScene();
                else if (b.action == 2) openGalleryMusic();
                else titleSub_ = 0;
                return;
            }
        }
    }
}

// ---------------------------------------------------------------------------
// text helpers
// ---------------------------------------------------------------------------
std::vector<std::string> Host::wrapText(TTF_Font *font, const std::string &text, int maxW)
{
    std::vector<std::string> out;
    std::string cur;
    for (size_t i = 0; i < text.size();) {
        size_t start = i;
        uint32_t cp = nextUtf8(text, i);
        if (cp == '\n') {
            out.push_back(cur);
            cur.clear();
            continue;
        }
        std::string unit = text.substr(start, i - start);
        std::string cand = cur + unit;
        int w = 0, h = 0;
        TTF_SizeUTF8(font, cand.c_str(), &w, &h);
        if (w > maxW && !cur.empty()) {
            out.push_back(cur);
            cur = unit;
        } else {
            cur = cand;
        }
    }
    if (!cur.empty()) out.push_back(cur);
    return out;
}

size_t Host::revealedChars() const
{
    if (opts_.noTypewriter || forceReveal_) return totalChars_;
    double elapsed = game_.clock() - game_.msgStart();
    if (elapsed < 0) elapsed = 0;
    double speed = cfg_.textSpeed > 0 ? (double)cfg_.textSpeed : 60.0;
    size_t n = (size_t)(elapsed * speed) + 4;
    return n > totalChars_ ? totalChars_ : n;
}

void Host::updateBody()
{
    if (game_.msgSerial() != lastSerial_) {
        lastSerial_ = game_.msgSerial();
        forceReveal_ = false;
        lines_ = wrapText(fontBody_, game_.msgText(), 1600);
        totalChars_ = utf8Length(game_.msgText());
        lastReveal_ = (size_t)-1;
    }
    size_t rev = revealedChars();
    if (rev == lastReveal_) return;
    lastReveal_ = rev;
    for (auto &b : bodyLines_)
        if (b.t) SDL_DestroyTexture(b.t);
    bodyLines_.clear();
    size_t remaining = rev;
    for (auto &line : lines_) {
        size_t n = utf8Length(line);
        size_t take = remaining < n ? remaining : n;
        remaining -= take;
        if (take == 0) break;
        std::string sub = line.substr(0, utf8PrefixBytes(line, take));
        SDL_Surface *s = TTF_RenderUTF8_Blended(fontBody_, sub.c_str(), SDL_Color{246, 246, 246, 255});
        if (!s) continue;
        BodyLine bl;
        bl.t = SDL_CreateTextureFromSurface(ren_, s);
        bl.w = s->w;
        bl.h = s->h;
        SDL_FreeSurface(s);
        if (bl.t) {
            SDL_SetTextureBlendMode(bl.t, SDL_BLENDMODE_BLEND);
            bodyLines_.push_back(bl);
        }
    }
}

void Host::drawTextShaded(const std::string &s, TTF_Font *font, int x, int y, SDL_Color col, int shadow)
{
    if (s.empty()) return;
    SDL_Surface *surf = TTF_RenderUTF8_Blended(font, s.c_str(), col);
    if (!surf) return;
    SDL_Texture *t = SDL_CreateTextureFromSurface(ren_, surf);
    int w = surf->w, h = surf->h;
    SDL_FreeSurface(surf);
    if (!t) return;
    SDL_SetTextureBlendMode(t, SDL_BLENDMODE_BLEND);
    SDL_Rect dst{x + shadow, y + shadow, w, h};
    SDL_SetTextureColorMod(t, 0, 0, 0);
    SDL_SetTextureAlphaMod(t, 170);
    SDL_RenderCopy(ren_, t, nullptr, &dst);
    SDL_SetTextureColorMod(t, 255, 255, 255);
    SDL_SetTextureAlphaMod(t, 255);
    dst.x = x;
    dst.y = y;
    SDL_RenderCopy(ren_, t, nullptr, &dst);
    SDL_DestroyTexture(t);
}

void Host::drawTextureRect(SDL_Texture *t, int x, int y, int w, int h, int pivotMode, float alpha, float rot,
                           float colR, float colG, float colB)
{
    if (!t) return;
    SDL_Rect dst{x, y, w, h};
    if (pivotMode == 1) {   // centre on screen + offset : x,y are centre offsets
        dst.x = logicalW_ / 2 + x - w / 2;
        dst.y = logicalH_ / 2 + y - h / 2;
    }
    auto c8 = [](float v) -> Uint8 {
        if (v < 0.f) v = 0.f;
        if (v > 1.f) v = 1.f;
        return (Uint8)(v * 255.f + 0.5f);
    };
    SDL_SetTextureAlphaMod(t, c8(alpha));
    SDL_SetTextureColorMod(t, c8(colR), c8(colG), c8(colB));
    if (rot != 0.f) SDL_RenderCopyEx(ren_, t, nullptr, &dst, rot, nullptr, SDL_FLIP_NONE);
    else SDL_RenderCopy(ren_, t, nullptr, &dst);
    SDL_SetTextureAlphaMod(t, 255);
    SDL_SetTextureColorMod(t, 255, 255, 255);
}

void Host::evictTextures()
{
    if (texCache_.size() <= 30) return;
    for (auto it = texCache_.begin(); it != texCache_.end();) {
        if (it->second.lastUsed < frameStamp_ && texCache_.size() > 14) {
            if (it->second.t) SDL_DestroyTexture(it->second.t);
            it = texCache_.erase(it);
        } else {
            ++it;
        }
    }
}

void Host::resetChoiceCache()
{
    for (auto &b : choiceTex_)
        if (b.t) SDL_DestroyTexture(b.t);
    choiceTex_.clear();
    for (auto &b : choiceBoxTex_)
        if (b.t) SDL_DestroyTexture(b.t);
    choiceBoxTex_.clear();
    choiceHash_ = 0;
}

// ---------------------------------------------------------------------------
// system UI: drawing helpers
// ---------------------------------------------------------------------------
namespace ui {
const int CFG_X = 280, CFG_Y = 205, CFG_W = 1360, CFG_H = 700;
const int CFG_ROW_Y0 = 300, CFG_ROW_STEP = 74;
const int CFG_SLIDER_X = 760, CFG_SLIDER_W = 560;
const int CFG_ROWS = 5;
inline int cfgRowY(int i) { return CFG_ROW_Y0 + i * CFG_ROW_STEP; }
const int SLOT_X[2] = {140, 1020};
const int SLOT_Y[3] = {170, 410, 650};
const int SLOT_W = 760, SLOT_H = 216;
const int SLOT_PREV_X = 560, SLOT_NEXT_X = 1120, SLOT_BTN_Y = 930, SLOT_BTN_W = 240, SLOT_BTN_H = 60;
const int SLOT_BACK_X = 1620, SLOT_BACK_W = 220;
const int MENU_X = 680, MENU_Y0 = 370, MENU_W = 560, MENU_H = 68, MENU_STEP = 84;
const int CG_COLS_X[4] = {173, 589, 1005, 1421};
const int CG_ROWS_Y[3] = {267, 478, 689};
const int CG_CELL_W = 326, CG_CELL_H = 193;
const int GAL_BACK_X = 1610, GAL_BACK_Y = 132, GAL_BACK_W = 180, GAL_BACK_H = 58;
const int GAL_PREV_X = 173, GAL_NEXT_X = 1487, GAL_PAGE_Y = 900, GAL_PAGE_W = 260, GAL_PAGE_H = 58;
const int SCENE_X0 = 140, SCENE_Y0 = 215, SCENE_W = 380, SCENE_H = 140, SCENE_DX = 410, SCENE_DY = 158;
const int MUS_X[2] = {220, 1000}, MUS_Y0 = 220, MUS_W = 700, MUS_H = 64, MUS_STEP = 78;
const int MUS_STOP_X = 140, MUS_STOP_Y = 900, MUS_STOP_W = 260, MUS_STOP_H = 58;
} // namespace ui

void Host::fillRect(int x, int y, int w, int h, Uint8 r, Uint8 g, Uint8 b, Uint8 a)
{
    SDL_SetRenderDrawColor(ren_, r, g, b, a);
    SDL_Rect rc{x, y, w, h};
    SDL_RenderFillRect(ren_, &rc);
}

void Host::drawRectOutline(int x, int y, int w, int h, SDL_Color c, int thickness)
{
    SDL_SetRenderDrawColor(ren_, c.r, c.g, c.b, c.a);
    for (int i = 0; i < thickness; ++i) {
        SDL_Rect rc{x + i, y + i, w - 2 * i, h - 2 * i};
        SDL_RenderDrawRect(ren_, &rc);
    }
}

void Host::drawText(const std::string &s, TTF_Font *font, int x, int y, SDL_Color col, bool center, bool shadow)
{
    if (s.empty() || !font) return;
    SDL_Surface *surf = TTF_RenderUTF8_Blended(font, s.c_str(), col);
    if (!surf) return;
    SDL_Texture *t = SDL_CreateTextureFromSurface(ren_, surf);
    int w = surf->w, h = surf->h;
    SDL_FreeSurface(surf);
    if (!t) return;
    SDL_SetTextureBlendMode(t, SDL_BLENDMODE_BLEND);
    int dx = center ? x - w / 2 : x;
    if (shadow) {
        SDL_Rect sh{dx + 2, y + 2, w, h};
        SDL_SetTextureColorMod(t, 0, 0, 0);
        SDL_SetTextureAlphaMod(t, 180);
        SDL_RenderCopy(ren_, t, nullptr, &sh);
        SDL_SetTextureColorMod(t, 255, 255, 255);
        SDL_SetTextureAlphaMod(t, 255);
    }
    SDL_Rect dst{dx, y, w, h};
    SDL_RenderCopy(ren_, t, nullptr, &dst);
    SDL_DestroyTexture(t);
}

void Host::drawButton(int x, int y, int w, int h, const std::string &label, bool hover, bool active, bool enabled)
{
    Uint8 fr = 46, fg = 14, fb = 20, fa = 235;
    if (active) { fr = 112; fg = 52; fb = 34; }
    if (hover && enabled) { fr = 104; fg = 28; fb = 36; }
    if (!enabled) { fr = 30; fg = 24; fb = 26; fa = 220; }
    fillRect(x, y, w, h, fr, fg, fb, fa);
    SDL_Color border = active ? SDL_Color{255, 214, 140, 255}
                              : (enabled ? SDL_Color{214, 176, 120, 255} : SDL_Color{110, 96, 96, 255});
    drawRectOutline(x, y, w, h, border, 2);
    drawRectOutline(x + 4, y + 4, w - 8, h - 8, SDL_Color{110, 70, 60, 255}, 1);
    SDL_Color tc = enabled ? SDL_Color{250, 236, 214, 255} : SDL_Color{140, 130, 130, 255};
    int tw = 0, th = 0;
    TTF_SizeUTF8(fontUi_, label.c_str(), &tw, &th);
    drawText(label, fontUi_, x + (w - tw) / 2, y + (h - th) / 2, tc, false, enabled);
}

SDL_Texture *Host::loadTexFromFile(const std::string &path)
{
    SDL_Surface *s = IMG_Load(path.c_str());
    if (!s) return nullptr;
    SDL_Texture *t = SDL_CreateTextureFromSurface(ren_, s);
    SDL_FreeSurface(s);
    if (t) SDL_SetTextureBlendMode(t, SDL_BLENDMODE_BLEND);
    return t;
}

void Host::parseClicks(const std::string &spec, std::vector<ScriptedClick> &out, int button)
{
    out.clear();
    size_t p = 0;
    while (p < spec.size()) {
        size_t semi = spec.find(';', p);
        std::string item = spec.substr(p, semi == std::string::npos ? std::string::npos : semi - p);
        p = semi == std::string::npos ? spec.size() : semi + 1;
        size_t c1 = item.find(':');
        size_t c2 = item.find(',');
        if (c1 == std::string::npos || c2 == std::string::npos || c2 < c1) continue;
        ScriptedClick sc;
        sc.t = atof(item.substr(0, c1).c_str());
        sc.x = atoi(item.substr(c1 + 1, c2 - c1 - 1).c_str());
        sc.y = atoi(item.substr(c2 + 1).c_str());
        sc.button = button;
        out.push_back(sc);
    }
}

void Host::parseMoves(const std::string &spec)
{
    moves_.clear();
    size_t p = 0;
    while (p < spec.size()) {
        size_t semi = spec.find(';', p);
        std::string item = spec.substr(p, semi == std::string::npos ? std::string::npos : semi - p);
        p = semi == std::string::npos ? spec.size() : semi + 1;
        size_t c1 = item.find(':');
        size_t c2 = item.find(',');
        if (c1 == std::string::npos || c2 == std::string::npos || c2 < c1) continue;
        ScriptedClick sc;
        sc.t = atof(item.substr(0, c1).c_str());
        sc.x = atoi(item.substr(c1 + 1, c2 - c1 - 1).c_str());
        sc.y = atoi(item.substr(c2 + 1).c_str());
        moves_.push_back(sc);
    }
}

void Host::parseDrags(const std::string &spec, std::vector<ScriptedDrag> &out)
{
    out.clear();
    size_t p = 0;
    while (p < spec.size()) {
        size_t semi = spec.find(';', p);
        std::string item = spec.substr(p, semi == std::string::npos ? std::string::npos : semi - p);
        p = semi == std::string::npos ? spec.size() : semi + 1;
        if (item.empty()) continue;
        ScriptedDrag d;
        if (sscanf(item.c_str(), "%lf:%d,%d>%d,%d", &d.t, &d.x1, &d.y1, &d.x2, &d.y2) == 5) out.push_back(d);
    }
}

// ---------------------------------------------------------------------------
// system UI: overlay control + persistence
// ---------------------------------------------------------------------------
void Host::openConfig(Overlay from)
{
    overlayFrom_ = from;
    overlay_ = Overlay::Config;
    dragSlider_ = -1;
}

void Host::openLoad(Overlay from)
{
    overlayFrom_ = from;
    overlay_ = Overlay::Load;
    slotPage_ = 0;
    refreshSlots();
}

void Host::openSave(Overlay from)
{
    if (!game_.canSave()) {
        toast("当前场景无法保存进度");
        return;
    }
    capturePendingShot();
    overlayFrom_ = from;
    overlay_ = Overlay::Save;
    slotPage_ = 0;
    refreshSlots();
}

void Host::closeOverlay()
{
    overlay_ = overlayFrom_;
    overlayFrom_ = Overlay::None;
    dragSlider_ = -1;
}

void Host::openNamedOverlay(const std::string &name)
{
    if (name == "config") openConfig(overlay_ == Overlay::GameMenu ? Overlay::GameMenu : Overlay::None);
    else if (name == "load") openLoad(overlay_ == Overlay::GameMenu ? Overlay::GameMenu : Overlay::None);
    else if (name == "save") openSave(Overlay::None);
    else if (name == "game-menu") {
        if (game_.state() != RunState::TitleMenu && game_.state() != RunState::Ended)
            overlay_ = Overlay::GameMenu;
        else
            logf("ui", "game-menu needs a running script");
    } else if (name == "gallery-cg") openGalleryCg();
    else if (name == "gallery-scene") openGalleryScene();
    else if (name == "gallery-music") openGalleryMusic();
    else if (name == "cg-view") {
        openGalleryCg();
        if (!cgList_.empty()) {
            cgViewIdx_ = 0;
            overlay_ = Overlay::CgView;
        }
    } else {
        logf("ui", "unknown overlay: %s", name.c_str());
    }
}

void Host::clearSlotThumbs()
{
    for (auto &kv : slotThumb_)
        if (kv.second) SDL_DestroyTexture(kv.second);
    slotThumb_.clear();
}

void Host::refreshSlots()
{
    slotMeta_.resize(kSaveSlotCount);
    for (int i = 0; i < kSaveSlotCount; ++i) slotMeta_[i] = readSlotMeta(dataDir_, i);
    clearSlotThumbs();
    int base = slotPage_ * 6;
    for (int k = 0; k < 6; ++k) {
        int slot = base + k;
        if (slot >= kSaveSlotCount) break;
        if (!slotMeta_[slot].exists || !slotMeta_[slot].hasShot) continue;
        std::string p = slotShotPath(dataDir_, slot);
        SDL_Texture *t = loadTexFromFile(p);
        if (t) slotThumb_[p] = t;
    }
}

// Fast PNG writer for save screenshots.  SDL_image's IMG_SavePNG encodes the
// full-resolution frame at libpng's default compression level, which takes
// hundreds of milliseconds to seconds at 1080p on ARM devices and blocked the
// save action.  Save thumbnails are displayed in the small slot frame (a few
// hundred pixels), so downscale the captured frame before encoding and use a
// low compression level.
static constexpr int kSaveThumbMaxW = 480;

static void pngWriteMemory(png_structp png, png_bytep data, png_size_t len)
{
    std::string *out = (std::string *)png_get_io_ptr(png);
    out->append((const char *)data, len);
}

static bool encodePngSurface(SDL_Surface *surf, std::string &out, int level)
{
    if (!surf || surf->w <= 0 || surf->h <= 0) return false;
    SDL_Surface *s = surf;
    SDL_Surface *conv = nullptr;
    if (s->format != SDL_PIXELFORMAT_ABGR8888) {
        conv = SDL_ConvertSurfaceFormat(s, SDL_PIXELFORMAT_ABGR8888, 0);
        if (!conv) return false;
        s = conv;
    }
    out.clear();
    bool ok = false;
    if (SDL_LockSurface(s)) {
        png_structp png = png_create_write_struct(PNG_LIBPNG_VER_STRING, nullptr, nullptr, nullptr);
        png_infop info = png ? png_create_info_struct(png) : nullptr;
        if (png && info) {
            if (setjmp(png_jmpbuf(png)) == 0) {
                png_set_write_fn(png, &out, pngWriteMemory, nullptr);
                png_set_compression_level(png, level);
                png_set_IHDR(png, info, (png_uint_32)s->w, (png_uint_32)s->h, 8, PNG_COLOR_TYPE_RGBA,
                             PNG_INTERLACE_NONE, PNG_COMPRESSION_TYPE_DEFAULT, PNG_FILTER_TYPE_DEFAULT);
                png_write_info(png, info);
                std::vector<png_bytep> rows((size_t)s->h);
                for (int y = 0; y < s->h; ++y)
                    rows[(size_t)y] = (png_bytep)((const uint8_t *)s->pixels + (size_t)y * s->pitch);
                png_write_image(png, rows.data());
                png_write_end(png, nullptr);
                ok = true;
            }
        }
        if (png) png_destroy_write_struct(&png, info ? &info : nullptr);
        SDL_UnlockSurface(s);
    }
    if (conv) SDL_FreeSurface(conv);
    return ok;
}

// Encode the captured frame once (downscaled to thumbnail size) and write it
// to both the slot thumbnail and Resume.png.  Resume.png is identical to the
// slot thumbnail; hard-linking avoids writing the same bytes twice.
static bool saveShotPng(const std::vector<uint8_t> &pixels, int w, int h,
                        const std::string &slotPath, const std::string &resumePath)
{
    if (pixels.empty() || w <= 0 || h <= 0) return false;
    SDL_Surface *src = SDL_CreateRGBSurfaceWithFormatFrom((void *)pixels.data(), w, h, 32, w * 4,
                                                          SDL_PIXELFORMAT_ABGR8888);
    if (!src) return false;
    SDL_SetSurfaceBlendMode(src, SDL_BLENDMODE_NONE);
    SDL_Surface *dst = src;
    SDL_Surface *scaled = nullptr;
    if (w > kSaveThumbMaxW) {
        int tw = kSaveThumbMaxW;
        int th = (int)std::lround((double)h * (double)tw / (double)w);
        if (th < 1) th = 1;
        scaled = SDL_CreateRGBSurfaceWithFormat(0, tw, th, 32, SDL_PIXELFORMAT_ABGR8888);
        if (scaled) {
            SDL_BlitScaled(src, nullptr, scaled, nullptr);
            dst = scaled;
        }
    }
    std::string png;
    bool ok = encodePngSurface(dst, png, 1);
    if (scaled) SDL_FreeSurface(scaled);
    SDL_FreeSurface(src);
    if (!ok) return false;
    if (!writeWholeFile(slotPath, png)) return false;
    if (!resumePath.empty()) {
        remove(resumePath.c_str());
        if (link(slotPath.c_str(), resumePath.c_str()) != 0) writeWholeFile(resumePath, png);
    }
    return true;
}

void Host::capturePendingShot()
{
    Uint32 capT0 = SDL_GetTicks();
    // render the pure game scene (without any system overlay)
    Overlay savedOverlay = overlay_;
    overlay_ = Overlay::None;
    capturingShot_ = true;
    render();
    capturingShot_ = false;
    overlay_ = savedOverlay;
    int ow = 0, oh = 0;
    if (useFrameTarget_ && frameTex_) {
        // The scene is rendered into the offscreen frame target.  Compose the
        // save thumbnail on the GPU (downscale to kSaveThumbMaxW) and only read
        // back that small tile for PNG encoding, instead of a full-frame
        // readback + CPU downscale.
        int fw = frameTexW_ > 0 ? frameTexW_ : logicalW_;
        int fh = frameTexH_ > 0 ? frameTexH_ : logicalH_;
        int tw = fw, th = fh;
        if (fw > kSaveThumbMaxW) {
            tw = kSaveThumbMaxW;
            th = (int)std::lround((double)fh * (double)tw / (double)fw);
            if (th < 1) th = 1;
        }
        SDL_Texture *thumbTex = SDL_CreateTexture(ren_, SDL_PIXELFORMAT_ARGB8888,
                                                  SDL_TEXTUREACCESS_TARGET, tw, th);
        bool readOk = false;
        if (thumbTex && sdlGpuCopyTexture(ren_, frameTex_, thumbTex, nullptr, nullptr, true)) {
            pendingShot_.resize((size_t)tw * (size_t)th * 4);
            readOk = sdlReadTexturePixels(ren_, thumbTex, SDL_PIXELFORMAT_ABGR8888,
                                          pendingShot_.data(), tw * 4) == 0;
            if (readOk) { ow = tw; oh = th; }
        }
        if (thumbTex) SDL_DestroyTexture(thumbTex);
        if (!readOk) {
            logf("save", "capture screenshot failed: %s", SDL_GetError());
            pendingShot_.clear();
            pendingShotW_ = pendingShotH_ = 0;
            lastCaptureMs_ = SDL_GetTicks() - capT0;
            return;
        }
    } else {
        SDL_GetRendererOutputSize(ren_, &ow, &oh);
        if (ow <= 0 || oh <= 0) {
            pendingShot_.clear();
            pendingShotW_ = pendingShotH_ = 0;
            lastCaptureMs_ = SDL_GetTicks() - capT0;
            return;
        }
        pendingShot_.resize((size_t)ow * oh * 4);
        if (sdlReadRenderPixels(ren_, nullptr, SDL_PIXELFORMAT_ABGR8888, pendingShot_.data(), ow * 4) != 0) {
            logf("save", "capture screenshot failed: %s", SDL_GetError());
            pendingShot_.clear();
            pendingShotW_ = pendingShotH_ = 0;
            lastCaptureMs_ = SDL_GetTicks() - capT0;
            return;
        }
    }
    pendingShotW_ = ow;
    pendingShotH_ = oh;
    lastCaptureMs_ = SDL_GetTicks() - capT0;
}

bool Host::doSaveSlot(int slot)
{
    if (slot < 0 || slot >= kSaveSlotCount) return false;
    Uint32 saveT0 = SDL_GetTicks();
    std::string state;
    if (!game_.saveState(state)) {
        toast("当前无法保存进度");
        return false;
    }
    ensureDir(dataDir_ + "/saves");
    nativesave::ensureBaseFiles(dataDir_);
    std::string sp = slotSavePath(dataDir_, slot);
    uint32_t off = game_.currentOff();
    if (off == 0xFFFFFFFFu) off = 0;
    // Script-provided comment (LegacyGame__lua_SetSaveComment) overrides the
    // raw message text as the slot summary when present.
    std::string summary = game_.msgText();
    std::string cmt = luaUi_.saveComment();
    if (!cmt.empty()) summary = cmt;
    if (!nativesave::writeSave(sp, state, summary, game_.currentScript(), off, nativesave::nowTick())) {
        toast("写入存档失败");
        logf("save", "failed to write %s", sp.c_str());
        return false;
    }
    saveGlobalFlags();
    if (!pendingShot_.empty() && pendingShotW_ > 0 && pendingShotH_ > 0) {
        if (!saveShotPng(pendingShot_, pendingShotW_, pendingShotH_, slotShotPath(dataDir_, slot),
                         resumeShotPath(dataDir_)))
            logf("save", "screenshot save failed");
    }
    nativesave::writeSave(resumeSavePath(dataDir_), state, summary, game_.currentScript(), off,
                          nativesave::nowTick());
    int shotW = pendingShotW_, shotH = pendingShotH_;
    luaUi_.clearSaveComment();
    pendingShot_.clear();
    pendingShotW_ = pendingShotH_ = 0;
    luaUi_.setLastSavedSlot(slot);
    // Refresh only the slot that was just written instead of rescanning all
    // slots and reloading the page's thumbnails.
    slotMeta_.resize(kSaveSlotCount);
    slotMeta_[slot] = readSlotMeta(dataDir_, slot);
    {
        std::string tp = slotShotPath(dataDir_, slot);
        auto it = slotThumb_.find(tp);
        if (it != slotThumb_.end()) {
            if (it->second) SDL_DestroyTexture(it->second);
            slotThumb_.erase(it);
        }
        int base = slotPage_ * 6;
        if (slot >= base && slot < base + 6 && slotMeta_[slot].exists && slotMeta_[slot].hasShot) {
            if (SDL_Texture *t = loadTexFromFile(tp)) slotThumb_[tp] = t;
        }
    }
    logf("save", "saved slot %d (%s) in %ums (capture %ums, shot %dx%d)", slot, game_.currentScript().c_str(),
         (unsigned)(SDL_GetTicks() - saveT0), (unsigned)lastCaptureMs_, shotW, shotH);
    return true;
}

bool Host::doLoadFile(const std::string &path, const char *okToast)
{
    std::string data, err;
    nativesave::SaveFile info;
    if (!nativesave::loadStateText(path, data, err, &info)) {
        logf("save", "load failed %s: %s", path.c_str(), err.c_str());
        toast("读取失败：" + err);
        return false;
    }
    if (!info.hasState && g_logLevel >= 1)
        logf("save", "native snapshot: script=%s pc=%u text=%.24s", info.script.c_str(), info.pc, info.text.c_str());
    if (!game_.loadState(data, err)) {
        logf("save", "load failed %s: %s", path.c_str(), err.c_str());
        toast("读取失败：" + err);
        return false;
    }
    loadGlobalFlags();
    overlay_ = Overlay::None;
    overlayFrom_ = Overlay::None;
    dragSlider_ = -1;
    inTitle_ = false;
    titleSub_ = 0;
    returnToGallery_ = false;
    audioStopBgm(0);
    audioStopChannel("*", 0);
    titleMusicOn_ = false;
    if (!game_.currentBgm().empty()) audioPlayBgm(game_.currentBgm());
    logf("save", "loaded %s (%s)", path.c_str(), game_.currentScript().c_str());
    toast(okToast);
    // The script's load-confirm path disables g_MenuMsgWin.MenuInf while the
    // old message is torn down; after a load the message window must be
    // reopened through the script's own openMessageWindow so the toolbar
    // buttons accept clicks again (same as loading from the title screen).
    luaMsgOpen_ = false;
    return true;
}

void Host::doContinue()
{
    std::string p = resumeSavePath(dataDir_);
    if (!fileExists(p)) {
        logf("save", "continue: no resume data at %s", p.c_str());
        toast("没有可继续的存档，请先保存进度");
        return;
    }
    if (!doLoadFile(p)) return;
    // Engine-initiated load from the title screen: the title's openTitle()
    // put the Lua UI / host into modal-wait; loading bypassed the script's
    // own load-confirm path, so close the title layers and release the wait
    // here.  Script-requested loads (Request(LOADGAME) / QuickLoad from the
    // Lua UI) must NOT do this: they run inside a Lua callback and the script
    // itself tears down its menus and unpauses afterwards.
    luaPaused_ = false;
    luaModalWait_ = false;
    if (luaReady_) {
        luaUi_.clearPaused();
        luaUi_.dropModalMenus();
    }
}

void Host::returnToTitle()
{
    overlay_ = Overlay::None;
    overlayFrom_ = Overlay::None;
    dragSlider_ = -1;
    audioStopBgm(0);
    audioStopChannel("*", 0);
    titleMusicOn_ = false;
    inTitle_ = false;
    titleSub_ = 0;
    returnToGallery_ = false;
    // Drop any still-open config/confirm modal layers before restarting the
    // title script; otherwise their deferred GAME_UNPAUSED would resume the
    // freshly started title script and skip past the title screen.
    if (luaReady_) luaUi_.dropModalMenus();
    saveGlobalFlags();
    game_.startScript("title");
    logf("host", "returned to title");
}

void Host::updateConfigSlider(int idx)
{
    int vmin = 0, vmax = 100;
    if (idx == 0) { vmin = 10; vmax = 240; }
    else if (idx == 1) { vmin = 4; vmax = 60; }
    float rel = (mouseX_ - ui::CFG_SLIDER_X) / (float)ui::CFG_SLIDER_W;
    if (rel < 0) rel = 0;
    if (rel > 1) rel = 1;
    int val = vmin + (int)lround(rel * (vmax - vmin));
    switch (idx) {
    case 0: cfg_.textSpeed = val; break;
    case 1: cfg_.autoDelayCs = val; break;
    case 2: cfg_.bgmVolume = val; break;
    case 3: cfg_.seVolume = val; break;
    case 4: cfg_.voiceVolume = val; break;
    default: break;
    }
    applyConfig(false);
}

// ---------------------------------------------------------------------------
// system UI: galleries
// ---------------------------------------------------------------------------
void Host::openGalleryCg()
{
    ensureCgList();
    ensureUiBackgrounds();
    overlayFrom_ = Overlay::None;
    overlay_ = Overlay::GalleryCg;
    cgPage_ = 0;
    cgViewIdx_ = -1;
}

void Host::openGalleryScene()
{
    ensureSceneList();
    ensureUiBackgrounds();
    overlayFrom_ = Overlay::None;
    overlay_ = Overlay::GalleryScene;
    scenePage_ = 0;
}

void Host::openGalleryMusic()
{
    ensureBgmList();
    ensureUiBackgrounds();
    overlayFrom_ = Overlay::None;
    overlay_ = Overlay::GalleryMusic;
}

void Host::closeGalleryMusic()
{
    if (!musicSel_.empty() || !titleMusicOn_) {
        audioStopBgm(0);
        musicSel_.clear();
        audioPlayBgm("BGM01.OGG");
        titleMusicOn_ = true;
    }
}

void Host::startReplay(int id)
{
    overlay_ = Overlay::None;
    overlayFrom_ = Overlay::None;
    titleSub_ = 0;
    inTitle_ = false;
    returnToGallery_ = true;
    audioStopBgm(0);
    audioStopChannel("*", 0);
    titleMusicOn_ = false;
    Game::StartOverrides ov;
    ov.vars.push_back({110, (float)id});
    ov.flags.push_back({127, 1});
    game_.startScript("REPLAY_EXE", &ov);
    logf("gallery", "starting scene replay #%d", id);
}

void Host::ensureUiBackgrounds()
{
    if (uiBgTried_) return;
    uiBgTried_ = true;
    {
        std::vector<uint8_t> data;
        if (game_.resources().read("SYS_GalleryBase.pna", ResKind::Graphic, data)) {
            PnaFile pna;
            if (parsePna(data, pna)) {
                for (auto &l : pna.layers) {
                    if (l.id == 1 && !l.png.empty()) {
                        int w = 0, h = 0;
                        galleryBg_ = makeTextureFromMemory(l.png, w, h);
                        galleryBgX_ = l.x;
                        galleryBgY_ = l.y;
                        galleryBgW_ = l.w;
                        galleryBgH_ = l.h;
                        logf("ui", "gallery backdrop %dx%d at %d,%d", l.w, l.h, l.x, l.y);
                        break;
                    }
                }
            }
        }
        if (!galleryBg_) logf("ui", "gallery backdrop unavailable, using flat colour");
    }
    {
        std::vector<uint8_t> data;
        if (game_.resources().read("sys_config_P1.pna", ResKind::Graphic, data)) {
            PnaFile pna;
            if (parsePna(data, pna)) {
                const PnaLayer *best = nullptr;
                for (auto &l : pna.layers) {
                    if (l.png.empty() || l.id != 0) continue;
                    if (l.w >= 1900 && l.h >= 1000) { best = &l; break; }
                    if (!best) best = &l;
                }
                if (best) {
                    configBg_ = makeTextureFromMemory(best->png, configBgW_, configBgH_);
                    logf("ui", "config backdrop %dx%d", configBgW_, configBgH_);
                }
            }
        }
    }
}

void Host::ensureCgList()
{
    if (cgLoaded_) return;
    cgLoaded_ = true;
    cgList_.clear();
    std::vector<uint8_t> raw;
    if (game_.resources().readScript("CG_PAGE", raw)) {
        Script sc;
        std::string err;
        if (decodeWs2(raw, sc, err, true)) {
            for (auto &in : sc.code) {
                if (in.op == 0x1C && in.s1 == "openCgBrowser" && !in.s2.empty())
                    cgList_.push_back(upperAscii(in.s2));
            }
        }
    }
    if (cgList_.empty()) {
        for (auto &arc : {std::string("chip5.arc"), std::string("chip6.arc")}) {
            for (auto &n : game_.resources().listMembers(arc)) {
                if (startsWith(n, "ee") && endsWithCI(n, ".png")) cgList_.push_back(upperAscii(n));
            }
        }
        std::sort(cgList_.begin(), cgList_.end());
    }
    logf("gallery", "CG list: %zu images in %zu pages", cgList_.size(), (cgList_.size() + 11) / 12);
}

void Host::ensureSceneList()
{
    if (sceneLoaded_) return;
    sceneLoaded_ = true;
    sceneList_.clear();
    std::vector<uint8_t> raw;
    if (game_.resources().readScript("REPLAY_EXE", raw)) {
        Script sc;
        std::string err;
        if (decodeWs2(raw, sc, err, true)) {
            int curId = -1;
            for (auto &in : sc.code) {
                if (in.op == 0x01 && in.mode == 130 && in.gid == 110) {
                    curId = (int)in.fval;
                } else if (in.op == 0x07 && !in.s1.empty()) {
                    if (curId > 0) {
                        SceneItem it;
                        it.id = curId;
                        it.script = upperAscii(in.s1);
                        sceneList_.push_back(it);
                    }
                    curId = -1;
                }
            }
        }
    }
    logf("gallery", "scene replay list: %zu entries in %zu pages", sceneList_.size(), (sceneList_.size() + 15) / 16);
}

void Host::ensureSceneSummary(SceneItem &it)
{
    it.summaryTried = true;
    std::vector<uint8_t> raw;
    if (!game_.resources().readScript(it.script, raw)) return;
    Script sc;
    std::string err;
    if (!decodeWs2(raw, sc, err, true)) return;
    for (auto &in : sc.code) {
        if (in.op != 0x14 || in.s1.empty()) continue;
        std::string clean;
        const std::string &t = in.s1;
        for (size_t i = 0; i < t.size(); ++i) {
            if (t[i] == '%' && i + 1 < t.size()) {
                char c = t[i + 1];
                if (c == 'K' || c == 'P' || c == 'N') { ++i; continue; }
            }
            clean.push_back(t[i]);
        }
        size_t b = 0;
        while (b + 2 < clean.size() && (unsigned char)clean[b] == 0xE3 &&
               (unsigned char)clean[b + 1] == 0x80 && (unsigned char)clean[b + 2] == 0x80)
            b += 3;
        while (b < clean.size()) {
            size_t save = b;
            uint32_t cp = nextUtf8(clean, b);
            if (cp != ' ' && cp != '\t' && cp != '\r' && cp != '\n') { b = save; break; }
        }
        if (b >= clean.size()) continue;
        std::string s = clean.substr(b);
        size_t maxCP = 14;
        if (utf8Length(s) > maxCP) s = s.substr(0, utf8PrefixBytes(s, maxCP)) + "…";
        it.summary = s;
        return;
    }
}

void Host::ensureBgmList()
{
    if (bgmListLoaded_) return;
    bgmListLoaded_ = true;
    bgmList_.clear();
    for (auto &n : game_.resources().listMembers("bgm.arc")) {
        if (endsWithCI(n, ".ogg")) bgmList_.push_back(upperAscii(n));
    }
    std::sort(bgmList_.begin(), bgmList_.end());
    logf("gallery", "music list: %zu tracks", bgmList_.size());
}

SDL_Texture *Host::getThumb(const std::string &name, bool &pending)
{
    pending = false;
    auto it = thumbs_.find(name);
    if (it != thumbs_.end()) return it->second;
    if (thumbBudget_ <= 0) {
        pending = true;
        return nullptr;
    }
    --thumbBudget_;
    SDL_Texture *t = nullptr;
    std::vector<uint8_t> bytes;
    if (game_.resources().read(name, ResKind::Graphic, bytes) && !bytes.empty()) {
        SDL_RWops *rw = SDL_RWFromConstMem(bytes.data(), (int)bytes.size());
        SDL_Surface *big = rw ? IMG_Load_RW(rw, 1) : nullptr;
        if (big) {
            SDL_Surface *small = SDL_CreateRGBSurfaceWithFormat(0, ui::CG_CELL_W, ui::CG_CELL_H, 32, SDL_PIXELFORMAT_ARGB8888);
            if (small) {
                SDL_FillRect(small, nullptr, SDL_MapRGB(small->format, 0, 0, 0));
                SDL_BlitScaled(big, nullptr, small, nullptr);
                t = SDL_CreateTextureFromSurface(ren_, small);
                SDL_FreeSurface(small);
                if (t) SDL_SetTextureBlendMode(t, SDL_BLENDMODE_BLEND);
            }
            SDL_FreeSurface(big);
        }
    }
    if (!t && g_logLevel >= 2) logf("gallery", "thumbnail failed: %s", name.c_str());
    thumbs_.emplace(name, t);
    return t;
}

void Host::cgStep(int delta)
{
    int n = (int)cgList_.size();
    if (n <= 0) return;
    if (cgViewIdx_ < 0) cgViewIdx_ = 0;
    cgViewIdx_ = std::max(0, std::min(n - 1, cgViewIdx_ + delta));
    cgPage_ = cgViewIdx_ / 12;
}

// ---------------------------------------------------------------------------
// system UI: input
// ---------------------------------------------------------------------------
void Host::onEscape()
{
    switch (overlay_) {
    case Overlay::Config:
        cfg_.save(cfgPath_);
        applyConfig(true);
        closeOverlay();
        toast("设置已保存");
        return;
    case Overlay::CgView:
        overlay_ = Overlay::GalleryCg;
        return;
    case Overlay::GalleryMusic:
        closeGalleryMusic();
        overlay_ = Overlay::None;
        titleSub_ = 1;
        return;
    case Overlay::GalleryCg:
    case Overlay::GalleryScene:
        overlay_ = Overlay::None;
        titleSub_ = 1;
        return;
    case Overlay::Load:
    case Overlay::Save:
    case Overlay::GameMenu:
        closeOverlay();
        return;
    case Overlay::None:
        break;
    }
    if (game_.state() == RunState::TitleMenu) {
        if (titleSub_ != 0) {
            titleSub_ = 0;
            return;
        }
        running_ = false;
        return;
    }
    if (game_.state() == RunState::Ended || game_.state() == RunState::Idle) {
        running_ = false;
        return;
    }
    overlay_ = Overlay::GameMenu;
}

void Host::onOverlayClick()
{
    switch (overlay_) {
    case Overlay::Config: {
        if (inRect(mouseX_, mouseY_, 1180, 800, 320, 64)) {
            cfg_.save(cfgPath_);
            applyConfig(true);
            closeOverlay();
            toast("设置已保存");
            return;
        }
        if (inRect(mouseX_, mouseY_, 420, 800, 280, 64)) {
            bool fs = cfg_.fullscreen;
            cfg_ = UserConfig();
            cfg_.fullscreen = fs;
            applyConfig(false);
            toast("已恢复默认设置");
            return;
        }
        int sy = ui::cfgRowY(5) - 12;
        if (inRect(mouseX_, mouseY_, ui::CFG_SLIDER_X, sy, 220, 54)) {
            cfg_.fullscreen = !cfg_.fullscreen;
            applyConfig(true);
            return;
        }
        for (int i = 0; i < ui::CFG_ROWS; ++i) {
            int y = ui::cfgRowY(i);
            if (inRect(mouseX_, mouseY_, ui::CFG_SLIDER_X - 20, y - 10, ui::CFG_SLIDER_W + 40, 48)) {
                dragSlider_ = i;
                updateConfigSlider(i);
                return;
            }
        }
        return;
    }
    case Overlay::Load:
    case Overlay::Save: {
        int pages = (kSaveSlotCount + 5) / 6;
        if (inRect(mouseX_, mouseY_, ui::SLOT_PREV_X, ui::SLOT_BTN_Y, ui::SLOT_BTN_W, ui::SLOT_BTN_H)) {
            if (slotPage_ > 0) { --slotPage_; refreshSlots(); }
            return;
        }
        if (inRect(mouseX_, mouseY_, ui::SLOT_NEXT_X, ui::SLOT_BTN_Y, ui::SLOT_BTN_W, ui::SLOT_BTN_H)) {
            if (slotPage_ + 1 < pages) { ++slotPage_; refreshSlots(); }
            return;
        }
        if (inRect(mouseX_, mouseY_, ui::SLOT_BACK_X, ui::SLOT_BTN_Y, ui::SLOT_BACK_W, ui::SLOT_BTN_H)) {
            closeOverlay();
            return;
        }
        for (int k = 0; k < 6; ++k) {
            int slot = slotPage_ * 6 + k;
            if (slot >= kSaveSlotCount) break;
            int x = ui::SLOT_X[k % 2], y = ui::SLOT_Y[k / 2];
            if (!inRect(mouseX_, mouseY_, x, y, ui::SLOT_W, ui::SLOT_H)) continue;
            if (overlay_ == Overlay::Save) {
                if (doSaveSlot(slot)) toast("已保存到存档 " + std::to_string(slot + 1));
            } else {
                if (slotMeta_[slot].exists) {
                    doLoadFile(slotSavePath(dataDir_, slot));
                } else {
                    toast("这个存档位是空的");
                }
            }
            return;
        }
        return;
    }
    case Overlay::GameMenu: {
        for (int i = 0; i < 5; ++i) {
            int y = ui::MENU_Y0 + i * ui::MENU_STEP;
            if (!inRect(mouseX_, mouseY_, ui::MENU_X, y, ui::MENU_W, ui::MENU_H)) continue;
            if (i == 0) openSave(Overlay::GameMenu);
            else if (i == 1) openLoad(Overlay::GameMenu);
            else if (i == 2) openConfig(Overlay::GameMenu);
            else if (i == 3) returnToTitle();
            else if (i == 4) running_ = false;
            return;
        }
        // click outside panel: return to game
        if (!inRect(mouseX_, mouseY_, 510, 240, 900, 620)) overlay_ = Overlay::None;
        return;
    }
    case Overlay::GalleryCg: {
        if (inRect(mouseX_, mouseY_, ui::GAL_BACK_X, ui::GAL_BACK_Y, ui::GAL_BACK_W, ui::GAL_BACK_H)) {
            overlay_ = Overlay::None;
            titleSub_ = 1;
            return;
        }
        int pages = ((int)cgList_.size() + 11) / 12;
        if (inRect(mouseX_, mouseY_, ui::GAL_PREV_X, ui::GAL_PAGE_Y, ui::GAL_PAGE_W, ui::GAL_PAGE_H)) {
            if (cgPage_ > 0) --cgPage_;
            return;
        }
        if (inRect(mouseX_, mouseY_, ui::GAL_NEXT_X, ui::GAL_PAGE_Y, ui::GAL_PAGE_W, ui::GAL_PAGE_H)) {
            if (cgPage_ + 1 < pages) ++cgPage_;
            return;
        }
        for (int k = 0; k < 12; ++k) {
            int idx = cgPage_ * 12 + k;
            if (idx >= (int)cgList_.size()) break;
            int x = ui::CG_COLS_X[k % 4], y = ui::CG_ROWS_Y[k / 4];
            if (inRect(mouseX_, mouseY_, x, y, ui::CG_CELL_W, ui::CG_CELL_H)) {
                cgViewIdx_ = idx;
                overlay_ = Overlay::CgView;
                return;
            }
        }
        return;
    }
    case Overlay::CgView: {
        if (mouseX_ < 560) cgStep(-1);
        else if (mouseX_ > 1360) cgStep(1);
        else overlay_ = Overlay::GalleryCg;
        return;
    }
    case Overlay::GalleryScene: {
        if (inRect(mouseX_, mouseY_, ui::GAL_BACK_X, ui::GAL_BACK_Y, ui::GAL_BACK_W, ui::GAL_BACK_H)) {
            overlay_ = Overlay::None;
            titleSub_ = 1;
            return;
        }
        int pages = ((int)sceneList_.size() + 15) / 16;
        if (inRect(mouseX_, mouseY_, ui::GAL_PREV_X, ui::GAL_PAGE_Y, ui::GAL_PAGE_W, ui::GAL_PAGE_H)) {
            if (scenePage_ > 0) --scenePage_;
            return;
        }
        if (inRect(mouseX_, mouseY_, ui::GAL_NEXT_X, ui::GAL_PAGE_Y, ui::GAL_PAGE_W, ui::GAL_PAGE_H)) {
            if (scenePage_ + 1 < pages) ++scenePage_;
            return;
        }
        for (int k = 0; k < 16; ++k) {
            int idx = scenePage_ * 16 + k;
            if (idx >= (int)sceneList_.size()) break;
            int x = ui::SCENE_X0 + (k % 4) * ui::SCENE_DX;
            int y = ui::SCENE_Y0 + (k / 4) * ui::SCENE_DY;
            if (inRect(mouseX_, mouseY_, x, y, ui::SCENE_W, ui::SCENE_H)) {
                startReplay(sceneList_[idx].id);
                return;
            }
        }
        return;
    }
    case Overlay::GalleryMusic: {
        if (inRect(mouseX_, mouseY_, ui::GAL_BACK_X, ui::GAL_BACK_Y, ui::GAL_BACK_W, ui::GAL_BACK_H)) {
            closeGalleryMusic();
            overlay_ = Overlay::None;
            titleSub_ = 1;
            return;
        }
        if (inRect(mouseX_, mouseY_, ui::MUS_STOP_X, ui::MUS_STOP_Y, ui::MUS_STOP_W, ui::MUS_STOP_H)) {
            audioStopBgm(0);
            musicSel_.clear();
            titleMusicOn_ = false;
            return;
        }
        for (int i = 0; i < (int)bgmList_.size(); ++i) {
            int col = i / 8, row = i % 8;
            if (col > 1) break;
            int x = ui::MUS_X[col], y = ui::MUS_Y0 + row * ui::MUS_STEP;
            if (inRect(mouseX_, mouseY_, x, y, ui::MUS_W, ui::MUS_H)) {
                musicSel_ = bgmList_[i];
                audioStopBgm(0);
                audioPlayBgm(musicSel_);
                return;
            }
        }
        return;
    }
    default:
        return;
    }
}

// ---------------------------------------------------------------------------
// rendering
// ---------------------------------------------------------------------------
void Host::renderConfig()
{
    ensureUiBackgrounds();
    if (configBg_) {
        SDL_Rect dst{0, 0, SCREEN_W, SCREEN_H};
        SDL_RenderCopy(ren_, configBg_, nullptr, &dst);
        fillRect(0, 0, SCREEN_W, SCREEN_H, 0, 0, 0, 70);
    } else {
        fillRect(0, 0, SCREEN_W, SCREEN_H, 14, 6, 8, 255);
    }
    fillRect(ui::CFG_X, ui::CFG_Y, ui::CFG_W, ui::CFG_H, 14, 7, 9, 208);
    drawRectOutline(ui::CFG_X, ui::CFG_Y, ui::CFG_W, ui::CFG_H, SDL_Color{214, 176, 120, 230}, 2);
    drawRectOutline(ui::CFG_X + 6, ui::CFG_Y + 6, ui::CFG_W - 12, ui::CFG_H - 12, SDL_Color{110, 66, 58, 255}, 1);
    drawText("系统设置", fontName_, SCREEN_W / 2, ui::CFG_Y + 20, SDL_Color{255, 226, 170, 255}, true);

    const char *labels[ui::CFG_ROWS] = {"文字速度", "自动播放间隔", "BGM 音量", "音效音量", "语音音量"};
    int values[ui::CFG_ROWS] = {cfg_.textSpeed, cfg_.autoDelayCs, cfg_.bgmVolume, cfg_.seVolume, cfg_.voiceVolume};
    int vmins[ui::CFG_ROWS] = {10, 4, 0, 0, 0};
    int vmaxs[ui::CFG_ROWS] = {240, 60, 100, 100, 100};
    char vtexts[ui::CFG_ROWS][32];
    snprintf(vtexts[0], 32, "%d 字/秒", cfg_.textSpeed);
    snprintf(vtexts[1], 32, "%.2f 秒", cfg_.autoDelayCs / 100.0);
    snprintf(vtexts[2], 32, "%d%%", cfg_.bgmVolume);
    snprintf(vtexts[3], 32, "%d%%", cfg_.seVolume);
    snprintf(vtexts[4], 32, "%d%%", cfg_.voiceVolume);
    for (int i = 0; i < ui::CFG_ROWS; ++i) {
        int y = ui::cfgRowY(i);
        int sx = ui::CFG_SLIDER_X, sw = ui::CFG_SLIDER_W;
        drawText(labels[i], fontUi_, 340, y, SDL_Color{246, 232, 212, 255});
        fillRect(sx, y + 14, sw, 10, 46, 24, 28, 255);
        drawRectOutline(sx, y + 14, sw, 10, SDL_Color{120, 78, 70, 255}, 1);
        float rel = (values[i] - vmins[i]) / (float)(vmaxs[i] - vmins[i]);
        int fillW = (int)lround(rel * sw);
        if (fillW > 0) fillRect(sx, y + 14, fillW, 10, 214, 150, 92, 255);
        bool hov = inRect(mouseX_, mouseY_, sx - 14, y - 8, sw + 28, 44) || dragSlider_ == i;
        SDL_Color kc = hov ? SDL_Color{255, 236, 190, 255} : SDL_Color{232, 200, 150, 255};
        SDL_SetRenderDrawColor(ren_, kc.r, kc.g, kc.b, 255);
        SDL_Rect kr{sx + fillW - 9, y + 4, 20, 30};
        SDL_RenderFillRect(ren_, &kr);
        drawRectOutline(kr.x, kr.y, kr.w, kr.h, SDL_Color{90, 40, 30, 255}, 2);
        drawText(vtexts[i], fontUi_, 1360, y, SDL_Color{255, 214, 150, 255});
    }
    {
        int y = ui::cfgRowY(5);
        drawText("全屏显示", fontUi_, 340, y, SDL_Color{246, 232, 212, 255});
        bool hov = inRect(mouseX_, mouseY_, ui::CFG_SLIDER_X, y - 12, 220, 54);
        drawButton(ui::CFG_SLIDER_X, y - 12, 220, 54, cfg_.fullscreen ? "开启" : "关闭", hov, cfg_.fullscreen);
    }
    bool hovDef = inRect(mouseX_, mouseY_, 420, 800, 280, 64);
    drawButton(420, 800, 280, 64, "恢复默认", hovDef);
    bool hovBack = inRect(mouseX_, mouseY_, 1180, 800, 320, 64);
    drawButton(1180, 800, 320, 64, "保存并返回", hovBack);
    drawText("拖动滑条或按 ←/→ 调整 · Esc 保存返回", fontSmall_, SCREEN_W / 2, 872, SDL_Color{200, 182, 164, 220}, true, false);
}

void Host::renderSlots()
{
    ensureUiBackgrounds();
    bool saveMode = (overlay_ == Overlay::Save);
    if (galleryBg_) {
        SDL_Rect bg{galleryBgX_, galleryBgY_, galleryBgW_, galleryBgH_};
        SDL_RenderCopy(ren_, galleryBg_, nullptr, &bg);
        fillRect(0, 0, SCREEN_W, SCREEN_H, 0, 0, 0, 110);
    } else {
        fillRect(0, 0, SCREEN_W, SCREEN_H, 12, 6, 8, 255);
    }
    drawText(saveMode ? "保存进度" : "读取进度", fontBig_, SCREEN_W / 2, 48, SDL_Color{255, 226, 170, 255}, true);
    int pages = (kSaveSlotCount + 5) / 6;
    char pbuf[96];
    snprintf(pbuf, sizeof(pbuf), "第 %d / %d 页 · 点击存档位%s", slotPage_ + 1, pages, saveMode ? "保存（覆盖）" : "读取");
    drawText(pbuf, fontUi_, SCREEN_W / 2, 114, SDL_Color{226, 206, 184, 235});

    auto cut = [](const std::string &s, size_t startCp, size_t countCp) {
        size_t a = utf8PrefixBytes(s, startCp);
        size_t b = utf8PrefixBytes(s, startCp + countCp);
        return s.substr(a, b - a);
    };

    for (int k = 0; k < 6; ++k) {
        int slot = slotPage_ * 6 + k;
        if (slot >= kSaveSlotCount) break;
        int x = ui::SLOT_X[k % 2];
        int y = ui::SLOT_Y[k / 2];
        bool hov = inRect(mouseX_, mouseY_, x, y, ui::SLOT_W, ui::SLOT_H);
        const SaveSlotMeta &m = slotMeta_[slot];
        fillRect(x, y, ui::SLOT_W, ui::SLOT_H, hov ? 46 : 22, hov ? 16 : 8, hov ? 20 : 10, 228);
        SDL_Color bc = hov ? SDL_Color{255, 218, 150, 255} : SDL_Color{150, 104, 84, 255};
        drawRectOutline(x, y, ui::SLOT_W, ui::SLOT_H, bc, hov ? 3 : 2);
        int tx = x + 20, ty = y + 24, tw = 300, th = 169;
        fillRect(tx, ty, tw, th, 8, 5, 6, 255);
        drawRectOutline(tx, ty, tw, th, SDL_Color{110, 76, 66, 255}, 1);
        if (m.exists && m.hasShot) {
            auto it = slotThumb_.find(slotShotPath(dataDir_, slot));
            if (it != slotThumb_.end() && it->second) {
                SDL_Rect dst{tx, ty, tw, th};
                SDL_RenderCopy(ren_, it->second, nullptr, &dst);
            }
        }
        int lx = x + 344;
        char head[64];
        snprintf(head, sizeof(head), "存档 %02d", slot + 1);
        drawText(head, fontUi_, lx, y + 20, SDL_Color{255, 220, 156, 255});
        if (m.exists) {
            std::string tstr = formatSlotTime(m.mtime);
            int sw2 = 0, sh2 = 0;
            TTF_SizeUTF8(fontSmall_, tstr.c_str(), &sw2, &sh2);
            drawText(tstr, fontSmall_, x + ui::SLOT_W - 24 - sw2, y + 28, SDL_Color{196, 178, 160, 235}, false, false);
            drawText(m.script, fontSmall_, lx, y + 64, SDL_Color{206, 188, 172, 235}, false, false);
            std::string full = m.speaker.empty() ? m.summary : (m.speaker + "：" + m.summary);
            size_t total = utf8Length(full);
            std::string line1 = cut(full, 0, 12);
            std::string line2;
            if (total > 12) {
                line2 = cut(full, 12, 12);
                if (total > 24) line2 += "…";
            }
            drawText(line1, fontUi_, lx, y + 100, SDL_Color{248, 240, 230, 255});
            if (!line2.empty()) drawText(line2, fontUi_, lx, y + 140, SDL_Color{248, 240, 230, 255});
        } else {
            drawText("— 空存档位 —", fontUi_, lx, y + 104, SDL_Color{150, 132, 126, 235}, false, false);
        }
    }
    bool hovPrev = inRect(mouseX_, mouseY_, ui::SLOT_PREV_X, ui::SLOT_BTN_Y, ui::SLOT_BTN_W, ui::SLOT_BTN_H);
    bool hovNext = inRect(mouseX_, mouseY_, ui::SLOT_NEXT_X, ui::SLOT_BTN_Y, ui::SLOT_BTN_W, ui::SLOT_BTN_H);
    bool hovBack = inRect(mouseX_, mouseY_, ui::SLOT_BACK_X, ui::SLOT_BTN_Y, ui::SLOT_BACK_W, ui::SLOT_BTN_H);
    drawButton(ui::SLOT_PREV_X, ui::SLOT_BTN_Y, ui::SLOT_BTN_W, ui::SLOT_BTN_H, "< 上一页", hovPrev, false, slotPage_ > 0);
    drawButton(ui::SLOT_NEXT_X, ui::SLOT_BTN_Y, ui::SLOT_BTN_W, ui::SLOT_BTN_H, "下一页 >", hovNext, false, slotPage_ + 1 < pages);
    drawButton(ui::SLOT_BACK_X, ui::SLOT_BTN_Y, ui::SLOT_BACK_W, ui::SLOT_BTN_H, "返回", hovBack);
    drawText("PageUp / PageDown 翻页 · Esc 返回", fontSmall_, SCREEN_W / 2, 1010, SDL_Color{200, 184, 168, 220}, true, false);
}

void Host::renderGameMenu()
{
    fillRect(0, 0, SCREEN_W, SCREEN_H, 0, 0, 0, 160);
    const int px = 510, py = 240, pw = 900, ph = 620;
    fillRect(px, py, pw, ph, 16, 8, 10, 236);
    drawRectOutline(px, py, pw, ph, SDL_Color{220, 182, 126, 255}, 2);
    drawRectOutline(px + 6, py + 6, pw - 12, ph - 12, SDL_Color{110, 66, 58, 255}, 1);
    drawText("游戏菜单", fontBig_, SCREEN_W / 2, py + 24, SDL_Color{255, 226, 170, 255}, true);
    const char *labels[5] = {"保存进度", "读取进度", "系统设置", "返回标题", "退出游戏"};
    for (int i = 0; i < 5; ++i) {
        int y = ui::MENU_Y0 + i * ui::MENU_STEP;
        drawButton(ui::MENU_X, y, ui::MENU_W, ui::MENU_H, labels[i],
                   inRect(mouseX_, mouseY_, ui::MENU_X, y, ui::MENU_W, ui::MENU_H));
    }
    drawText("Esc / 右键 返回游戏", fontSmall_, SCREEN_W / 2, py + ph - 48, SDL_Color{190, 172, 156, 220}, true, false);
}

void Host::renderGalleryCg()
{
    ensureUiBackgrounds();
    thumbBudget_ = 2;
    if (thumbs_.size() > 96) {
        for (auto &kv : thumbs_)
            if (kv.second) SDL_DestroyTexture(kv.second);
        thumbs_.clear();
    }
    if (galleryBg_) {
        SDL_Rect bg{galleryBgX_, galleryBgY_, galleryBgW_, galleryBgH_};
        SDL_RenderCopy(ren_, galleryBg_, nullptr, &bg);
    } else {
        fillRect(0, 0, SCREEN_W, SCREEN_H, 14, 6, 8, 255);
    }
    drawText("CG 鉴赏", fontBig_, 140, 122, SDL_Color{255, 226, 170, 255});
    drawButton(ui::GAL_BACK_X, ui::GAL_BACK_Y, ui::GAL_BACK_W, ui::GAL_BACK_H, "返回",
               inRect(mouseX_, mouseY_, ui::GAL_BACK_X, ui::GAL_BACK_Y, ui::GAL_BACK_W, ui::GAL_BACK_H));
    int n = (int)cgList_.size();
    for (int k = 0; k < 12; ++k) {
        int idx = cgPage_ * 12 + k;
        if (idx >= n) break;
        int x = ui::CG_COLS_X[k % 4], y = ui::CG_ROWS_Y[k / 4];
        bool hov = inRect(mouseX_, mouseY_, x, y, ui::CG_CELL_W, ui::CG_CELL_H);
        fillRect(x, y, ui::CG_CELL_W, ui::CG_CELL_H, 28, 10, 14, 225);
        bool pending = false;
        SDL_Texture *t = getThumb(cgList_[idx], pending);
        if (t) {
            SDL_Rect dst{x, y, ui::CG_CELL_W, ui::CG_CELL_H};
            SDL_RenderCopy(ren_, t, nullptr, &dst);
            fillRect(x, y + ui::CG_CELL_H - 26, 104, 26, 0, 0, 0, 160);
            drawText(cgList_[idx], fontSmall_, x + 6, y + ui::CG_CELL_H - 25, SDL_Color{240, 230, 220, 235}, false, false);
        } else {
            drawText("…", fontUi_, x + ui::CG_CELL_W / 2, y + ui::CG_CELL_H / 2 - 16, SDL_Color{160, 132, 120, 255}, true, false);
        }
        drawRectOutline(x, y, ui::CG_CELL_W, ui::CG_CELL_H,
                        hov ? SDL_Color{255, 220, 150, 255} : SDL_Color{110, 66, 58, 255}, hov ? 3 : 1);
    }
    int pages = (n + 11) / 12;
    if (pages < 1) pages = 1;
    bool hovPrev = inRect(mouseX_, mouseY_, ui::GAL_PREV_X, ui::GAL_PAGE_Y, ui::GAL_PAGE_W, ui::GAL_PAGE_H);
    bool hovNext = inRect(mouseX_, mouseY_, ui::GAL_NEXT_X, ui::GAL_PAGE_Y, ui::GAL_PAGE_W, ui::GAL_PAGE_H);
    drawButton(ui::GAL_PREV_X, ui::GAL_PAGE_Y, ui::GAL_PAGE_W, ui::GAL_PAGE_H, "< 上一页", hovPrev, false, cgPage_ > 0);
    drawButton(ui::GAL_NEXT_X, ui::GAL_PAGE_Y, ui::GAL_PAGE_W, ui::GAL_PAGE_H, "下一页 >", hovNext, false, cgPage_ + 1 < pages);
    char pbuf[96];
    snprintf(pbuf, sizeof(pbuf), "第 %d / %d 页（共 %d 张）", cgPage_ + 1, pages, n);
    drawText(pbuf, fontUi_, SCREEN_W / 2, ui::GAL_PAGE_Y + 12, SDL_Color{250, 230, 200, 255}, true);
    drawText("点击缩略图查看大图 · ←/→ 翻页 · Esc 返回", fontSmall_, SCREEN_W / 2, 992, SDL_Color{205, 186, 168, 220}, true, false);
}

void Host::renderCgView()
{
    fillRect(0, 0, SCREEN_W, SCREEN_H, 0, 0, 0, 255);
    if (cgViewIdx_ < 0 || cgViewIdx_ >= (int)cgList_.size()) return;
    const std::string &name = cgList_[cgViewIdx_];
    Tex *tx = getTex(ResKind::Graphic, name);
    if (tx && tx->t) {
        float s = std::min((float)SCREEN_W / tx->w, (float)SCREEN_H / tx->h);
        int w = (int)lround(tx->w * s), h = (int)lround(tx->h * s);
        drawTextureRect(tx->t, (SCREEN_W - w) / 2, (SCREEN_H - h) / 2, w, h, 0, 1.f, 0.f);
    } else {
        drawText("图片加载失败：" + name, fontUi_, SCREEN_W / 2, SCREEN_H / 2, SDL_Color{230, 180, 160, 255}, true);
    }
    if (mouseX_ < 560 && cgViewIdx_ > 0) {
        fillRect(20, 480, 90, 120, 0, 0, 0, 130);
        drawText("<", fontBig_, 65, 500, SDL_Color{255, 226, 170, 255}, true);
    }
    if (mouseX_ > 1360 && cgViewIdx_ + 1 < (int)cgList_.size()) {
        fillRect(SCREEN_W - 110, 480, 90, 120, 0, 0, 0, 130);
        drawText(">", fontBig_, SCREEN_W - 65, 500, SDL_Color{255, 226, 170, 255}, true);
    }
    fillRect(0, 1010, SCREEN_W, 70, 0, 0, 0, 155);
    char buf[160];
    snprintf(buf, sizeof(buf), "%s    %d / %d", name.c_str(), cgViewIdx_ + 1, (int)cgList_.size());
    drawText(buf, fontUi_, 32, 1026, SDL_Color{245, 232, 214, 255});
    std::string hint = "←/→ 切换 · 点击两侧切换 · 点击中间或 Esc 返回列表";
    int tw = 0, th = 0;
    TTF_SizeUTF8(fontSmall_, hint.c_str(), &tw, &th);
    drawText(hint, fontSmall_, SCREEN_W - 32 - tw, 1032, SDL_Color{200, 184, 168, 230}, false, false);
}

void Host::renderGalleryScene()
{
    ensureUiBackgrounds();
    if (galleryBg_) {
        SDL_Rect bg{galleryBgX_, galleryBgY_, galleryBgW_, galleryBgH_};
        SDL_RenderCopy(ren_, galleryBg_, nullptr, &bg);
    } else {
        fillRect(0, 0, SCREEN_W, SCREEN_H, 14, 6, 8, 255);
    }
    drawText("场景回放", fontBig_, 140, 122, SDL_Color{255, 226, 170, 255});
    drawButton(ui::GAL_BACK_X, ui::GAL_BACK_Y, ui::GAL_BACK_W, ui::GAL_BACK_H, "返回",
               inRect(mouseX_, mouseY_, ui::GAL_BACK_X, ui::GAL_BACK_Y, ui::GAL_BACK_W, ui::GAL_BACK_H));
    int n = (int)sceneList_.size();
    int loadedThisFrame = 0;
    for (int k = 0; k < 16; ++k) {
        int idx = scenePage_ * 16 + k;
        if (idx >= n) break;
        SceneItem &it = sceneList_[idx];
        if (!it.summaryTried && loadedThisFrame < 2) {
            ensureSceneSummary(it);
            ++loadedThisFrame;
        }
        int x = ui::SCENE_X0 + (k % 4) * ui::SCENE_DX;
        int y = ui::SCENE_Y0 + (k / 4) * ui::SCENE_DY;
        bool hov = inRect(mouseX_, mouseY_, x, y, ui::SCENE_W, ui::SCENE_H);
        fillRect(x, y, ui::SCENE_W, ui::SCENE_H, hov ? 52 : 22, hov ? 18 : 8, hov ? 22 : 10, 228);
        drawRectOutline(x, y, ui::SCENE_W, ui::SCENE_H,
                        hov ? SDL_Color{255, 220, 150, 255} : SDL_Color{140, 92, 78, 255}, hov ? 3 : 2);
        char head[32];
        snprintf(head, sizeof(head), "#%d", it.id);
        drawText(head, fontName_, x + 16, y + 12, SDL_Color{255, 214, 150, 255});
        drawText(it.script, fontSmall_, x + 92, y + 24, SDL_Color{214, 198, 180, 240}, false, false);
        fillRect(x + 16, y + 76, ui::SCENE_W - 32, 1, 110, 74, 64, 200);
        if (!it.summary.empty()) {
            drawText(it.summary, fontSmall_, x + 16, y + 88, SDL_Color{244, 236, 224, 245}, false, false);
        } else if (!it.summaryTried) {
            drawText("读取中…", fontSmall_, x + 16, y + 88, SDL_Color{150, 134, 124, 230}, false, false);
        }
    }
    int pages = (n + 15) / 16;
    if (pages < 1) pages = 1;
    bool hovPrev = inRect(mouseX_, mouseY_, ui::GAL_PREV_X, ui::GAL_PAGE_Y, ui::GAL_PAGE_W, ui::GAL_PAGE_H);
    bool hovNext = inRect(mouseX_, mouseY_, ui::GAL_NEXT_X, ui::GAL_PAGE_Y, ui::GAL_PAGE_W, ui::GAL_PAGE_H);
    drawButton(ui::GAL_PREV_X, ui::GAL_PAGE_Y, ui::GAL_PAGE_W, ui::GAL_PAGE_H, "< 上一页", hovPrev, false, scenePage_ > 0);
    drawButton(ui::GAL_NEXT_X, ui::GAL_PAGE_Y, ui::GAL_PAGE_W, ui::GAL_PAGE_H, "下一页 >", hovNext, false, scenePage_ + 1 < pages);
    char pbuf[96];
    snprintf(pbuf, sizeof(pbuf), "第 %d / %d 页（共 %d 个回放场景）", scenePage_ + 1, pages, n);
    drawText(pbuf, fontUi_, SCREEN_W / 2, ui::GAL_PAGE_Y + 12, SDL_Color{250, 230, 200, 255}, true);
    drawText("点击场景卡片开始回放 · ←/→ 翻页 · Esc 返回", fontSmall_, SCREEN_W / 2, 992, SDL_Color{205, 186, 168, 220}, true, false);
}

void Host::renderGalleryMusic()
{
    ensureUiBackgrounds();
    if (galleryBg_) {
        SDL_Rect bg{galleryBgX_, galleryBgY_, galleryBgW_, galleryBgH_};
        SDL_RenderCopy(ren_, galleryBg_, nullptr, &bg);
    } else {
        fillRect(0, 0, SCREEN_W, SCREEN_H, 14, 6, 8, 255);
    }
    drawText("音乐鉴赏", fontBig_, 140, 122, SDL_Color{255, 226, 170, 255});
    drawButton(ui::GAL_BACK_X, ui::GAL_BACK_Y, ui::GAL_BACK_W, ui::GAL_BACK_H, "返回",
               inRect(mouseX_, mouseY_, ui::GAL_BACK_X, ui::GAL_BACK_Y, ui::GAL_BACK_W, ui::GAL_BACK_H));
    for (int i = 0; i < (int)bgmList_.size(); ++i) {
        int col = i / 8, row = i % 8;
        if (col > 1) break;
        int x = ui::MUS_X[col], y = ui::MUS_Y0 + row * ui::MUS_STEP;
        bool sel = (bgmList_[i] == musicSel_);
        bool hov = inRect(mouseX_, mouseY_, x, y, ui::MUS_W, ui::MUS_H);
        fillRect(x, y, ui::MUS_W, ui::MUS_H, sel ? 92 : (hov ? 52 : 22), sel ? 36 : (hov ? 18 : 8),
                 sel ? 26 : (hov ? 22 : 10), 232);
        SDL_Color bc = sel ? SDL_Color{255, 220, 150, 255}
                           : (hov ? SDL_Color{230, 190, 140, 255} : SDL_Color{126, 84, 72, 255});
        drawRectOutline(x, y, ui::MUS_W, ui::MUS_H, bc, sel ? 3 : 2);
        drawText(bgmList_[i], fontUi_, x + 28, y + 15, sel ? SDL_Color{255, 226, 160, 255} : SDL_Color{242, 232, 218, 255});
        if (sel) {
            int tw = 0, th = 0;
            TTF_SizeUTF8(fontSmall_, "正在播放", &tw, &th);
            drawText("正在播放", fontSmall_, x + ui::MUS_W - 24 - tw, y + 21, SDL_Color{255, 214, 150, 255}, false, false);
        }
    }
    bool hovStop = inRect(mouseX_, mouseY_, ui::MUS_STOP_X, ui::MUS_STOP_Y, ui::MUS_STOP_W, ui::MUS_STOP_H);
    drawButton(ui::MUS_STOP_X, ui::MUS_STOP_Y, ui::MUS_STOP_W, ui::MUS_STOP_H, "停止播放", hovStop, false, !musicSel_.empty());
    std::string st = musicSel_.empty() ? "未播放" : ("正在播放：" + musicSel_);
    drawText(st, fontUi_, SCREEN_W / 2, ui::MUS_STOP_Y + 12, SDL_Color{250, 230, 200, 255}, true);
    drawText("点击曲目播放（循环）· Esc 返回", fontSmall_, SCREEN_W / 2, 992, SDL_Color{205, 186, 168, 220}, true, false);
}

// ---------------------------------------------------------------------------
// rendering
// ---------------------------------------------------------------------------
void Host::renderScene()
{
    SDL_SetRenderDrawColor(ren_, 0, 0, 0, 255);
    SDL_RenderClear(ren_);
    for (const LayerState *L : game_.orderedLayers()) {
        if (!L->visible || L->image.empty()) continue;
        // CharacterImage (0x39) selects the current outfit/body frame plus
        // face frame(s).  CASTOFF's 0x5B instructions toggle which body frames
        // are allowed for the current clothing mode (dressed / underwear /
        // cast-off); if the selected body frame is disabled, swap it for the
        // enabled one while keeping the selected face frame(s).
        std::vector<uint16_t> frames = L->frames;
        if (!L->frameEnabled.empty()) {
            bool bodySelected = false, bodyOk = false;
            for (uint16_t f : frames) {
                auto fit = L->frameEnabled.find(f);
                if (fit != L->frameEnabled.end()) {
                    bodySelected = true;
                    if (fit->second) bodyOk = true;
                }
            }
            if (bodySelected && !bodyOk) {
                frames.erase(std::remove_if(frames.begin(), frames.end(),
                                            [&](uint16_t f) { return L->frameEnabled.count(f) != 0; }),
                             frames.end());
                uint16_t best = 0;
                bool have = false;
                for (auto &kv : L->frameEnabled)
                    if (kv.second && (!have || kv.first < best)) { best = kv.first; have = true; }
                if (have) frames.push_back(best);
            }
        }
        Tex *tx = getSceneTex(L->image, frames);
        if (!tx || !tx->t) continue;
        int w = (int)lround(tx->w * L->sx);
        int h = (int)lround(tx->h * L->sy);
        // Scene coordinate convention follows the engine generation declared
        // by the game's script suite (getGameEngineVersion()).  Suites report
        // either an integer-style version (110, 200, 210) or a float one
        // (1.96, 1.99), so normalise both to the 110/200 scale first.
        //  - Very old AdvHD 1.1x (Yukan 110): (x, y) is an offset from the
        //    canvas centre (zoom effects scale around the screen centre).
        //  - AdvHD 1.96+ / AdvHD2 (Great Deceiver 1.96, Aphrodisiac 1.99,
        //    SLEEPLESS 2.00, Ryu 2.10): the layer's top-left corner is placed
        //    at (x, y) on the internal canvas.  GD exposes this via its
        //    1920x1200 backgrounds/tachie-e (pivot 0 puts BG_02A_S at y=0
        //    and the 772x1638 E鬼作兄弟 PNA at (635,85), matching the native
        //    engine; a centre anchor shifted them up 60px / right-up by
        //    (574,279) respectively).
        double verNorm = engineVersion_ <= 10.0 ? engineVersion_ * 100.0 : engineVersion_;
        int pivot = (verNorm > 0.0 && verNorm < 150.0) ? 1 : 0;
        drawTextureRect(tx->t, (int)lround(L->x), (int)lround(L->y), w, h, pivot, L->alpha, L->rot,
                        L->p[0], L->p[1], L->p[2]);
    }
    float oa = game_.overlayAlpha();
    if (oa > 0.001f && !game_.overlayImage().empty()) {
        Tex *ot = getTex(ResKind::Graphic, game_.overlayImage());
        if (ot && ot->t) {
            SDL_Rect dst{0, 0, logicalW_, logicalH_};
            SDL_SetTextureAlphaMod(ot->t, (Uint8)(oa * 255.f));
            SDL_RenderCopy(ren_, ot->t, nullptr, &dst);
            SDL_SetTextureAlphaMod(ot->t, 255);
        }
    }
}

// Drive the game's own Lua message window (LegacyGame.initSystemScreen creates
// g_MenuMsgWin from Sys_Msw.pna; openMessageWindow / MenuEffect / text layers are
// all script logic).  The emulator only supplies visibility and text content.
void Host::updateLuaMessageWindow()
{
    if (!luaReady_) return;
    bool inGame = game_.state() != RunState::TitleMenu &&
                  game_.state() != RunState::WaitingLua;
    bool vis = game_.textVisible() && inGame;
    // While skip/auto advances, the script closes the text block between lines;
    // the message window itself stays open and only its text changes.  Closing
    // and reopening it per line restarts WndDisp/hop effects every frame and
    // leaves the toolbar buttons disabled (checkOverlayFunction sees the
    // transient effect/closed state).
    bool advancing = luaUi_.getGameState(12) || luaUi_.getGameState(8); // MSGSKIP / MSGAUTO
    if (!vis && advancing && luaMsgOpen_ && inGame) vis = true;
    luaUi_.setMessageOpen(vis);
    if (!luaUi_.hasMessageWindow()) return;
    // The toolbar layer (MsgMenu01) also moves when it hops up on hover
    // (Ryu: y 554 -> 514).  bt_init caches each button's DRAW_POS at the old
    // position, so hover/click selection fails after the hop until the script
    // rebuilds the buttons.  Track the layer position and rebuild once the
    // move/slide effect has settled.
    if (luaMsgOpen_) {
        float mx = 0.f, my = 0.f;
        if (luaUi_.layerPos("system", "MsgMenu01", mx, my)) {
            if (!luaMenuTrackInit_) {
                luaMenuTrackInit_ = true;
                luaMenuTrackX_ = mx; luaMenuTrackY_ = my;
            } else if (std::fabs(mx - luaMenuTrackX_) > 0.25f || std::fabs(my - luaMenuTrackY_) > 0.25f) {
                luaMenuTrackX_ = mx; luaMenuTrackY_ = my;
                luaButtonsPending_ = true;
            }
        }
    } else {
        luaMenuTrackInit_ = false;
    }
    if (luaButtonsPending_ && luaMsgOpen_ &&
        !luaUi_.hasActiveEffect("system", "Msg01", nullptr) &&
        !luaUi_.hasActiveEffect("system", "MsgMenu01", nullptr)) {
        luaButtonsPending_ = false;
        if (luaUi_.hasFunction("openMessageWindowWoEffect")) {
            bool okW = luaUi_.callVoid("openMessageWindowWoEffect");
            if (opts_.verbose)
                logf("lua", "openMessageWindowWoEffect ok=%d err=%s", (int)okW, luaUi_.lastError().c_str());
            if (luaUi_.hasFunction("refreshCursorPos"))
                luaUi_.callVoid("refreshCursorPos");
        }
    }
    if (vis && !luaMsgOpen_) {
        luaUi_.setMessageHidden(false);
        bool okOpen = luaUi_.callBool("openMessageWindow", true);
        luaMsgOpen_ = true;
        luaMsgSerial_ = (uint64_t)-1;
        luaMsgOutEndSent_ = false;
        // Native engine rebuilds the message-window buttons (MakeWindowBut /
        // SetList / InitButton -> bt_init caches each button rect) through the
        // script's openMessageWindowWoEffect.  openMessageWindow() alone only
        // flips MenuInf.enabled, so without this the toolbar has empty
        // MenuButtonData and no hover/click ever matches (lock/skip/save dead).
        // However openMessageWindow slides MsgMenu01 in from MswPos.y+move
        // (1080) to its resting position (770) with the WndDisp effect, and
        // bt_init snapshots the layer rect at that instant: calling it right
        // away caches the off-screen rect and the toolbar buttons can never be
        // hovered/clicked after the slide.  Defer until WndDisp has finished
        // (see updateLuaMessageWindow), like the script's own
        // changeMessageWindow does after the window layout settles.
        luaButtonsPending_ = true;
        luaMenuTrackInit_ = false;
        if (opts_.verbose) logf("lua", "openMessageWindow=%d err=%s", (int)okOpen, luaUi_.lastError().c_str());
    } else if (!vis && luaMsgOpen_) {
        luaUi_.callVoid("closeMessageWindow");
        luaMsgOpen_ = false;
        if (opts_.verbose) logf("lua", "closeMessageWindow");
    }
    if (!vis || !luaMsgOpen_) return;
    if (game_.msgSerial() != luaMsgSerial_) {
        luaMsgSerial_ = game_.msgSerial();
        luaMsgOutEndSent_ = false;
        forceReveal_ = false;
        totalChars_ = utf8Length(game_.msgText());
        luaMsgReveal_ = (size_t)-1;
        luaMsgName_ = game_.msgName();
        luaUi_.setMessageHidden(false);
        // Native engine contract: the script decides the name plate visibility
        // through this global (it also toggles the Msg01 name-back sublayers).
        if (luaUi_.hasFunction("nameWindowVisible"))
            luaUi_.callInt("nameWindowVisible", luaMsgName_.empty() ? 0 : 1);
        luaUi_.appendLog(game_.msgName(), game_.msgText());
        pendingLogThumb_ = true;
        pendingLogThumbIndex_ = luaUi_.logCount() - 1;
        pendingLogVoice_ = true; // bind the VM's PlayVoice event (same frame) to this line
        luaUi_.setMessageText(luaMsgName_, std::string());
        {
            // Track whether this message had already been read before now
            // (used by the script's skip-read / skip-all settings).
            std::string key = game_.currentScript() + "#" + std::to_string(game_.msgId());
            curMsgKey_ = key;
            curMsgWasRead_ = readMsgs_.count(key) != 0;
            if (!curMsgWasRead_) {
                readMsgs_.insert(key);
                readStateDirty_ = true;
                if (++readStatePending_ >= 32) saveReadState();
            }
        }
    }
    size_t rev = revealedChars();
    if (rev != luaMsgReveal_) {
        luaMsgReveal_ = rev;
        const std::string &full = game_.msgText();
        std::string part;
        if (rev >= totalChars_) part = full;
        else {
            size_t bytes = utf8PrefixBytes(full, rev);
            part = full.substr(0, bytes);
        }
        if (part != luaMsgBody_) {
            luaMsgBody_ = part;
            luaUi_.setMessageText(luaMsgName_, luaMsgBody_);
        }
    }
    // Native engine notifies the script once the message has been fully drawn
    // (onMessageOutEnd -> AutoModeTimer / config preview timers, etc.).
    if (!luaMsgOutEndSent_ && rev >= totalChars_) {
        luaMsgOutEndSent_ = true;
        if (luaUi_.hasFunction("onMessageOutEnd"))
            luaUi_.callString("onMessageOutEnd", "system");
    }
}

// Grab a 16:9 scene thumbnail for the backlog line appended on the last
// update (insertLogPreviewLayer / LogPreview hover preview).  Called right
// after renderScene() drew the scene, before the Lua message UI is drawn.
void Host::captureLogThumbnail()
{
    pendingLogThumb_ = false;
    if (!luaReady_ || !ren_ || pendingLogThumbIndex_ < 0) return;
    const int tw = 192, th = 108;
    SDL_Rect src;
    const double targetAspect = 16.0 / 9.0;
    // Preferred path: compose the 16:9 cropped thumbnail on the GPU straight
    // from the active render-target frame into a small TARGET texture and let
    // LuaUI own that texture (no full-frame CPU readback).
    SDL_Texture *srcTarget = SDL_GetRenderTarget(ren_);
    if (srcTarget) {
        float sfw = 0.f, sfh = 0.f;
        SDL_GetTextureSize(srcTarget, &sfw, &sfh);
        int sw = (int)sfw, sh = (int)sfh;
        if (sw > 0 && sh > 0) {
            const double aspect = (double)sw / (double)sh;
            if (aspect > targetAspect) {
                src.h = sh;
                src.w = (int)std::lround((double)sh * targetAspect);
            } else {
                src.w = sw;
                src.h = (int)std::lround((double)sw / targetAspect);
            }
            if (src.w > sw) src.w = sw;
            if (src.h > sh) src.h = sh;
            src.x = (sw - src.w) / 2;
            src.y = (sh - src.h) / 2;
            SDL_Rect dst{0, 0, tw, th};
            SDL_Texture *thumbTex = SDL_CreateTexture(ren_, SDL_PIXELFORMAT_ARGB8888,
                                                      SDL_TEXTUREACCESS_TARGET, tw, th);
            if (thumbTex && sdlGpuCopyTexture(ren_, srcTarget, thumbTex, &src, &dst, true)) {
                SDL_SetTextureBlendMode(thumbTex, SDL_BLENDMODE_BLEND);
                luaUi_.setLogThumbnailTexture(pendingLogThumbIndex_, thumbTex, tw, th);
                return;
            }
            if (thumbTex) SDL_DestroyTexture(thumbTex);
        }
    }
    // Fallback (renderer draws straight to the window): CPU readback + scale.
    int sw = 0, sh = 0;
    SDL_GetRendererOutputSize(ren_, &sw, &sh); // active target size when a target is set
    if (sw <= 0 || sh <= 0) return;
    std::vector<uint8_t> px((size_t)sw * (size_t)sh * 4);
    if (sdlReadRenderPixels(ren_, nullptr, SDL_PIXELFORMAT_ABGR8888, px.data(), sw * 4) != 0) return;
    SDL_Surface *full = SDL_CreateRGBSurfaceWithFormatFrom(px.data(), sw, sh, 32, sw * 4, SDL_PIXELFORMAT_ABGR8888);
    if (!full) return;
    SDL_Surface *small = SDL_CreateRGBSurfaceWithFormat(0, tw, th, 32, SDL_PIXELFORMAT_ABGR8888);
    if (!small) { SDL_FreeSurface(full); return; }
    const double aspect = (double)sw / (double)sh;
    if (aspect > targetAspect) {
        src.h = sh;
        src.w = (int)std::lround((double)sh * targetAspect);
    } else {
        src.w = sw;
        src.h = (int)std::lround((double)sw / targetAspect);
    }
    if (src.w > sw) src.w = sw;
    if (src.h > sh) src.h = sh;
    src.x = (sw - src.w) / 2;
    src.y = (sh - src.h) / 2;
    SDL_Rect dst{0, 0, tw, th};
    SDL_BlitScaled(full, &src, small, &dst);
    luaUi_.setLogThumbnail(pendingLogThumbIndex_, tw, th, small->pixels);
    SDL_FreeSurface(small);
    SDL_FreeSurface(full);
}

void Host::renderMessage()
{
    if (!game_.textVisible()) return;
    const int DLG_X = -1, DLG_Y = 680, DLG_W = 1921, DLG_H = 400;
    if (dialogTex_) {
        SDL_Rect dst{DLG_X, DLG_Y, DLG_W, DLG_H};
        SDL_RenderCopy(ren_, dialogTex_, nullptr, &dst);
    } else {
        SDL_SetRenderDrawColor(ren_, 20, 14, 18, 215);
        SDL_Rect r{60, DLG_Y + 20, SCREEN_W - 120, DLG_H - 40};
        SDL_RenderFillRect(ren_, &r);
    }
    // name
    const std::string &nm = game_.msgName();
    if (!nm.empty()) {
        if (nm != lastName_) {
            if (nameTex_) SDL_DestroyTexture(nameTex_);
            nameTex_ = nullptr;
            SDL_Surface *s = TTF_RenderUTF8_Blended(fontName_, nm.c_str(), SDL_Color{255, 228, 170, 255});
            if (s) {
                nameTex_ = SDL_CreateTextureFromSurface(ren_, s);
                nameW_ = s->w;
                nameH_ = s->h;
                SDL_FreeSurface(s);
                if (nameTex_) SDL_SetTextureBlendMode(nameTex_, SDL_BLENDMODE_BLEND);
            }
            lastName_ = nm;
        }
        if (nameTex_) {
            SDL_Rect sh{262, 714, nameW_, nameH_};
            SDL_SetTextureColorMod(nameTex_, 0, 0, 0);
            SDL_SetTextureAlphaMod(nameTex_, 180);
            SDL_RenderCopy(ren_, nameTex_, nullptr, &sh);
            SDL_SetTextureColorMod(nameTex_, 255, 255, 255);
            SDL_SetTextureAlphaMod(nameTex_, 255);
            SDL_Rect dst{260, 712, nameW_, nameH_};
            SDL_RenderCopy(ren_, nameTex_, nullptr, &dst);
        }
    }
    // body
    updateBody();
    int y = 772;
    for (auto &bl : bodyLines_) {
        if (!bl.t) continue;
        SDL_Rect sh{170, y + 2, bl.w, bl.h};
        SDL_SetTextureColorMod(bl.t, 0, 0, 0);
        SDL_SetTextureAlphaMod(bl.t, 170);
        SDL_RenderCopy(ren_, bl.t, nullptr, &sh);
        SDL_SetTextureColorMod(bl.t, 255, 255, 255);
        SDL_SetTextureAlphaMod(bl.t, 255);
        SDL_Rect dst{168, y, bl.w, bl.h};
        SDL_RenderCopy(ren_, bl.t, nullptr, &dst);
        y += 52;
        if (y > 1045) break;
    }
}

void Host::renderChoices()
{
    const auto &ch = game_.choices();
    if (ch.empty()) return;
    // rebuild cached textures when the choice set changes
    size_t h = 1469598103934665603ull;
    for (auto &c : ch) {
        for (unsigned char cc : c.text) { h ^= cc; h *= 1099511628211ull; }
        h ^= 0xff; h *= 1099511628211ull;
    }
    if (h != choiceHash_) {
        resetChoiceCache();
        choiceHash_ = h;
        for (auto &c : ch) {
            BodyLine bl;
            SDL_Surface *s = TTF_RenderUTF8_Blended(fontChoice_, c.text.c_str(), SDL_Color{255, 250, 240, 255});
            if (s) {
                bl.t = SDL_CreateTextureFromSurface(ren_, s);
                bl.w = s->w;
                bl.h = s->h;
                SDL_FreeSurface(s);
                if (bl.t) SDL_SetTextureBlendMode(bl.t, SDL_BLENDMODE_BLEND);
            }
            choiceTex_.push_back(bl);
        }
    }
    int boxW = 1000, boxH = 72, gap = 20;
    int n = (int)ch.size();
    int total = n * boxH + (n - 1) * gap;
    int y0 = (logicalH_ - total) / 2;
    int x0 = (logicalW_ - boxW) / 2;
    for (int i = 0; i < n; ++i) {
        int y = y0 + i * (boxH + gap);
        bool hov = inRect(mouseX_, mouseY_, x0, y, boxW, boxH);
        SDL_SetRenderDrawColor(ren_, hov ? 96 : 40, hov ? 26 : 14, hov ? 34 : 22, 238);
        SDL_Rect r{x0, y, boxW, boxH};
        SDL_RenderFillRect(ren_, &r);
        SDL_SetRenderDrawColor(ren_, 215, 180, 130, 255);
        SDL_RenderDrawRect(ren_, &r);
        SDL_Rect r2{x0 + 3, y + 3, boxW - 6, boxH - 6};
        SDL_SetRenderDrawColor(ren_, 120, 78, 62, 255);
        SDL_RenderDrawRect(ren_, &r2);
        if (i < (int)choiceTex_.size() && choiceTex_[i].t) {
            BodyLine &bl = choiceTex_[i];
            int tx = x0 + (boxW - bl.w) / 2;
            int ty = y + (boxH - bl.h) / 2;
            SDL_Rect sh{tx + 2, ty + 2, bl.w, bl.h};
            SDL_SetTextureColorMod(bl.t, 0, 0, 0);
            SDL_SetTextureAlphaMod(bl.t, 170);
            SDL_RenderCopy(ren_, bl.t, nullptr, &sh);
            SDL_SetTextureColorMod(bl.t, 255, 255, 255);
            SDL_SetTextureAlphaMod(bl.t, 255);
            SDL_Rect dst{tx, ty, bl.w, bl.h};
            SDL_RenderCopy(ren_, bl.t, nullptr, &dst);
        }
    }
}

void Host::renderTitle()
{
    loadTitle();
    double t = game_.clock();
    auto drawId = [&](int id) {
        auto it = titleTex_.find(id);
        if (it == titleTex_.end() || !it->second.t) return;
        SDL_Rect dst{it->second.x, it->second.y, it->second.w, it->second.h};
        SDL_RenderCopy(ren_, it->second.t, nullptr, &dst);
    };
    drawId(1);                                           // background CG
    drawId((fmod(t, 0.9) < 0.55) ? 62 : 61);              // logo (two shine frames)
    drawId(64);                                          // copyright
    // note: layer id 0 in SYS_Title.pna is an opaque white full-screen flash
    // overlay (fade-in) - not drawn in the idle title state
    {
        auto sv = titleTex_.find(4);
        bool hov = sv != titleTex_.end() && inRect(mouseX_, mouseY_, sv->second.x, sv->second.y, sv->second.w, sv->second.h);
        auto hv = titleTex_.find(3);
        if (hov && hv != titleTex_.end()) drawId(3);
        else drawId(4);
    }
    if (titleSub_ == 0) {
        struct Btn { int hover, normal, pressed; };
        static const Btn btns[] = {
            {57, 56, 55}, {52, 51, 50}, {47, 46, 45},
            {42, 41, 40}, {37, 36, 35}, {32, 31, 30},
        };
        for (auto &b : btns) {
            auto hv = titleTex_.find(b.hover);
            if (hv == titleTex_.end()) continue;
            bool over = inRect(mouseX_, mouseY_, hv->second.x, hv->second.y, hv->second.w, hv->second.h);
            if (over && mouseDown_) drawId(b.pressed);
            else if (over) drawId(b.hover);
            else drawId(b.normal);
        }
    } else {
        struct Btn { int hover, normal, pressed; };
        static const Btn btns[] = {
            {25, 24, 23}, {20, 19, 18}, {15, 14, 13}, {10, 9, 8},
        };
        for (auto &b : btns) {
            auto hv = titleTex_.find(b.hover);
            if (hv == titleTex_.end()) continue;
            bool over = inRect(mouseX_, mouseY_, hv->second.x, hv->second.y, hv->second.w, hv->second.h);
            if (over && mouseDown_) drawId(b.pressed);
            else if (over) drawId(b.hover);
            else drawId(b.normal);
        }
    }
}

void Host::renderToast()
{
    if (toast_.empty() || nowSec() > toastUntil_) return;
    SDL_Surface *s = TTF_RenderUTF8_Blended(fontUi_, toast_.c_str(), SDL_Color{255, 240, 200, 255});
    if (!s) return;
    SDL_Texture *t = SDL_CreateTextureFromSurface(ren_, s);
    int w = s->w, h = s->h;
    SDL_FreeSurface(s);
    if (!t) return;
    SDL_Rect bg{logicalW_ / 2 - w / 2 - 24, 14, w + 48, h + 20};
    SDL_SetRenderDrawColor(ren_, 0, 0, 0, 200);
    SDL_RenderFillRect(ren_, &bg);
    SDL_Rect dst{logicalW_ / 2 - w / 2, 24, w, h};
    SDL_RenderCopy(ren_, t, nullptr, &dst);
    SDL_DestroyTexture(t);
}

void Host::render()
{
    if (opts_.noRender) return;
    ++frameStamp_;
    if (useFrameTarget_) ensureFrameTarget();
    if (useFrameTarget_ && frameTex_) {
        SDL_SetRenderTarget(ren_, frameTex_);
        SDL_RenderSetScale(ren_, frameScaleX_, frameScaleY_);
    }
    if (movieActive_) {
        renderMovie();
        if (opts_.verbose) {
            std::string status = "MOVIE " + std::to_string((int)movie_.position()) + "s / " + std::to_string((int)movie_.duration()) + "s";
            drawTextShaded(status, fontUi_, 20, 16, SDL_Color{180, 200, 220, 200}, 1);
        }
        evictTextures();
        if (useFrameTarget_) presentFrame();
        return;
    }
    if (game_.state() == RunState::TitleMenu) {
        SDL_SetRenderDrawColor(ren_, 0, 0, 0, 255);
        SDL_RenderClear(ren_);
        if (luaReady_ && luaUi_.hasLayers()) luaUi_.render();
        else renderTitle();
    } else {
        renderScene();
        if (pendingLogThumb_) captureLogThumbnail();
        bool luaMsgDraw = luaReady_ && luaMsgOpen_ && luaUi_.hasMessageWindow();
        if (game_.textVisible() && !luaMsgDraw) renderMessage();
        if (game_.state() == RunState::WaitingChoice && !luaSelectHandled_) renderChoices();
        if (luaReady_ && !capturingShot_) luaUi_.render();
    }
    if (!luaReady_)
    switch (overlay_) {
    case Overlay::Config: renderConfig(); break;
    case Overlay::Load:
    case Overlay::Save: renderSlots(); break;
    case Overlay::GameMenu: renderGameMenu(); break;
    case Overlay::GalleryCg: renderGalleryCg(); break;
    case Overlay::CgView: renderCgView(); break;
    case Overlay::GalleryScene: renderGalleryScene(); break;
    case Overlay::GalleryMusic: renderGalleryMusic(); break;
    default: break;
    }
    renderToast();
    evictTextures();
    // small status line (helps to see the current script in autoplay / capture)
    if (opts_.verbose) {
        std::string status = game_.currentScript() + "  " + std::to_string((int)game_.instructionCount());
        drawTextShaded(status, fontUi_, 20, 16, SDL_Color{180, 200, 220, 200}, 1);
    }
    if (useFrameTarget_) presentFrame();
}

void Host::saveScreenshot(const std::string &path)
{
    SDL_SetRenderTarget(ren_, nullptr);
    int ow = 0, oh = 0;
    SDL_GetRendererOutputSize(ren_, &ow, &oh);
    if (ow <= 0 || oh <= 0) return;
    if (useFrameTarget_ && frameTex_) {
        // Compose the frame -> output-size scale on the GPU, then only read
        // back the final output-sized image for PNG encoding (the offscreen
        // frame is used instead of the window back buffer, whose content is
        // undefined after present on GLES/EGL).
        SDL_Texture *outTex = SDL_CreateTexture(ren_, SDL_PIXELFORMAT_ARGB8888,
                                                SDL_TEXTUREACCESS_TARGET, ow, oh);
        if (outTex && sdlGpuCopyTexture(ren_, frameTex_, outTex, nullptr, nullptr, true)) {
            std::vector<uint8_t> pix((size_t)ow * (size_t)oh * 4);
            int rc = sdlReadTexturePixels(ren_, outTex, SDL_PIXELFORMAT_ABGR8888,
                                          pix.data(), ow * 4);
            SDL_DestroyTexture(outTex);
            if (rc != 0) {
                logf("shot", "RenderReadPixels failed: %s", SDL_GetError());
                return;
            }
            SDL_Surface *surf = SDL_CreateRGBSurfaceWithFormatFrom(pix.data(), ow, oh, 32, ow * 4,
                                                                   SDL_PIXELFORMAT_ABGR8888);
            if (!surf) return;
            if (!IMG_SavePNG(surf, path.c_str())) logf("shot", "IMG_SavePNG failed: %s", SDL_GetError());
            SDL_FreeSurface(surf);
            return;
        }
        if (outTex) SDL_DestroyTexture(outTex);
        // fall through to the CPU readback fallback if GPU target copy failed
    }
    std::vector<uint8_t> pixels((size_t)ow * oh * 4);
    if (sdlReadRenderPixels(ren_, nullptr, SDL_PIXELFORMAT_ABGR8888, pixels.data(), ow * 4) != 0) {
        logf("shot", "RenderReadPixels failed: %s", SDL_GetError());
        return;
    }
    SDL_Surface *surf = SDL_CreateRGBSurfaceWithFormatFrom(pixels.data(), ow, oh, 32, ow * 4, SDL_PIXELFORMAT_ABGR8888);
    if (!surf) return;
    if (!IMG_SavePNG(surf, path.c_str())) logf("shot", "IMG_SavePNG failed: %s", SDL_GetError());
    SDL_FreeSurface(surf);
}

// ---------------------------------------------------------------------------
int Host::run()
{
    double last = nowSec();
    while (running_) {
#ifdef __SWITCH__
        pumpSwitchTouch();
        syncSwitchWindowSize();
        sw_pad_poll(win_);
#endif
        SDL_Event ev;
        while (SDL_PollEvent(&ev)) handleEvent(ev);

        double now = nowSec();
        double dt = now - last;
        last = now;
        if (dt > 0.1) dt = 0.1;
        if (dt < 0) dt = 0;

        // scripted mouse moves (hover tests): "<t>:<x>,<y>;..."
        for (auto &c : moves_) {
            if (c.done || now - startTime_ < c.t) continue;
            c.done = true;
            SDL_Event me;
            SDL_zero(me);
            me.type = SDL_EVENT_MOUSE_MOTION;
            me.motion.x = (Sint32)c.x;
            me.motion.y = (Sint32)c.y;
            ++scriptedEvents_;
            SDL_PushEvent(&me);
            logf("ui", "scripted move at %.2fs (%d,%d)", c.t, c.x, c.y);
        }
        // scripted clicks (headless UI tests): "<t>:<x>,<y>;..."
        auto injectClick = [&](ScriptedClick &c) {
            c.done = true;
            SDL_Event me;
            SDL_zero(me);
            me.type = SDL_EVENT_MOUSE_MOTION;
            me.motion.x = (Sint32)c.x;
            me.motion.y = (Sint32)c.y;
            ++scriptedEvents_;
            SDL_PushEvent(&me);
            SDL_zero(me);
            me.type = SDL_EVENT_MOUSE_BUTTON_DOWN;
            me.button.button = (Uint8)c.button;
            me.button.down = true;
            me.button.clicks = 1;
            me.button.x = (Sint32)c.x;
            me.button.y = (Sint32)c.y;
            ++scriptedEvents_;
            SDL_PushEvent(&me);
            SDL_zero(me);
            me.type = SDL_EVENT_MOUSE_BUTTON_UP;
            me.button.button = (Uint8)c.button;
            me.button.down = false;
            me.button.clicks = 1;
            me.button.x = (Sint32)c.x;
            me.button.y = (Sint32)c.y;
            ++scriptedEvents_;
            SDL_PushEvent(&me);
            logf("ui", "scripted %s click at %.2fs (%d,%d)",
                 c.button == SDL_BUTTON_RIGHT ? "right" : "left", c.t, c.x, c.y);
        };
        for (auto &c : clicks_) {
            if (c.done || now - startTime_ < c.t) continue;
            injectClick(c);
        }
        for (auto &c : rclicks_) {
            if (c.done || now - startTime_ < c.t) continue;
            injectClick(c);
        }
        // scripted drags (slider / gesture tests): "t:x1,y1>x2,y2;..."
        auto processDrags = [&](std::vector<ScriptedDrag> &list) {
            for (auto &d : list) {
                if (d.done) continue;
                double el = now - startTime_;
                if (el < d.t) continue;
                bool right = d.button == SDL_BUTTON_RIGHT;
                Uint32 mask = right ? SDL_BUTTON_RMASK : SDL_BUTTON_LMASK;
                auto pushMotion = [&](int x, int y, Uint32 state) {
                    SDL_Event me;
                    SDL_zero(me);
                    me.type = SDL_EVENT_MOUSE_MOTION;
                    me.motion.x = (Sint32)x;
                    me.motion.y = (Sint32)y;
                    me.motion.state = state;
                    ++scriptedEvents_;
                    SDL_PushEvent(&me);
                };
                if (d.stage == 0) {
                    pushMotion(d.x1, d.y1, 0);
                    SDL_Event me;
                    SDL_zero(me);
                    me.type = SDL_EVENT_MOUSE_BUTTON_DOWN;
                    me.button.button = (Uint8)d.button;
                    me.button.down = true;
                    me.button.clicks = 1;
                    me.button.x = (Sint32)d.x1;
                    me.button.y = (Sint32)d.y1;
                    ++scriptedEvents_;
                    SDL_PushEvent(&me);
                    d.stage = 1;
                    d.nextT = el + 0.06;
                    logf("ui", "scripted %s drag start at %.2fs (%d,%d)->(%d,%d)", right ? "right" : "left", d.t, d.x1, d.y1, d.x2, d.y2);
                } else if (d.stage == 1) {
                    if (el < d.nextT) continue;
                    double total = 0.25;
                    double frac = (el - d.t - 0.06) / total;
                    if (frac >= 1.0) {
                        pushMotion(d.x2, d.y2, mask);
                        SDL_Event me;
                        SDL_zero(me);
                        me.type = SDL_EVENT_MOUSE_BUTTON_UP;
                        me.button.button = (Uint8)d.button;
                        me.button.down = false;
                        me.button.clicks = 1;
                        me.button.x = (Sint32)d.x2;
                        me.button.y = (Sint32)d.y2;
                        ++scriptedEvents_;
                        SDL_PushEvent(&me);
                        d.done = true;
                        logf("ui", "scripted %s drag end at %.2fs (%d,%d)", right ? "right" : "left", el, d.x2, d.y2);
                    } else {
                        int x = d.x1 + (int)std::lround((d.x2 - d.x1) * frac);
                        int y = d.y1 + (int)std::lround((d.y2 - d.y1) * frac);
                        pushMotion(x, y, mask);
                        d.nextT = el + 0.016;
                    }
                }
            }
        };
        processDrags(drags_);
        processDrags(rdrags_);

        // resume VM after a Lua UI menu closed
        if (!luaPaused_ && !luaModalWait_ && game_.state() == RunState::WaitingLua) game_.resumeFromLua();
        // Auto / Skip toggled from the script toolbar map onto the VM autoplay
        if (luaReady_) {
            bool luaAuto = luaUi_.getGameState(8);   // LUA_STATE_MSGAUTO
            bool luaSkip = luaUi_.getGameState(12);  // LUA_STATE_MSGSKIP
            bool luaHide = luaUi_.getGameState(10);  // LUA_STATE_MSGHIDE
            static bool prevSkip = false, prevAuto = false, prevHide = false;
            if (opts_.verbose && (luaSkip != prevSkip || luaAuto != prevAuto || luaHide != prevHide)) {
                logf("ui", "lua state skip=%d auto=%d hide=%d", (int)luaSkip, (int)luaAuto, (int)luaHide);
                prevSkip = luaSkip; prevAuto = luaAuto; prevHide = luaHide;
            }
            // Skip / auto release rules configured in Config -> Text:
            //  - g_allskip: false = skip already-read text only (stop at the
            //    first unread message), true = skip all text
            //  - g_selectReleaseSkip: stop skip when a choice appears
            //  - g_selectReleaseAuto: stop auto mode when a choice appears
            if (luaSkip) {
                if (game_.state() == RunState::WaitingChoice) {
                    if (luaUi_.getGlobalBool("g_selectReleaseSkip")) {
                        luaUi_.callVoid("SetStopSkip");
                        luaSkip = false;
                    }
                } else if (game_.state() == RunState::WaitingMessage) {
                    if (!luaUi_.getGlobalBool("g_allskip") && !curMsgWasRead_) {
                        luaUi_.callVoid("SetStopSkip");
                        luaSkip = false;
                    }
                }
            }
            if (luaAuto && game_.state() == RunState::WaitingChoice &&
                luaUi_.getGlobalBool("g_selectReleaseAuto")) {
                luaUi_.setGameState(8, false); // LUA_STATE_MSGAUTO
                luaAuto = false;
            }
            game_.autoplay = opts_.autoplay || luaAuto || luaSkip;
            if (luaSkip) game_.autoplayMsgDelay = 0.01;
            else if (!opts_.autoplay) game_.autoplayMsgDelay = cfg_.autoDelayCs / 100.0;
        }
        // pause the VM while a system overlay is open
        if (overlay_ == Overlay::None && !luaPaused_) game_.update(dt);
        if (luaReady_) {
            // Entering a ShowChoice state: snapshot the VM into the select save
            // so the toolbar's "return to previous choice" (RtpC) button can
            // bring this choice back.
            if (game_.state() == RunState::WaitingChoice) {
                if (!choiceSnapSaved_) {
                    choiceSnapSaved_ = true;
                    // Show the game's own select window (SelWnd/SelTxt layers
                    // built by legacygame.lua initSelect) instead of the host's
                    // simple fallback boxes.
                    if (!game_.choices().empty()) {
                        std::vector<std::string> texts;
                        texts.reserve(game_.choices().size());
                        for (auto &c : game_.choices()) texts.push_back(c.text);
                        luaSelectHandled_ = luaUi_.startSelectMenu(texts);
                        if (!luaUi_.ok()) {
                            logf("lua", "initSelect error: %s", luaUi_.lastError().c_str());
                            luaSelectHandled_ = false;
                        }
                        if (opts_.verbose)
                            logf("ui", "choice menu: script=%d (%zu items)", (int)luaSelectHandled_, texts.size());
                        // per-choice autoplay pick (walkthrough test harness)
                        if (!texts.empty()) {
                            int pick = opts_.autoChoice;
                            if (choicePickIdx_ < opts_.choicePick.size()) pick = opts_.choicePick[choicePickIdx_];
                            ++choicePickIdx_;
                            if (pick < 0 || pick >= (int)texts.size()) pick = 0;
                            game_.autoplayChoice = pick;
                            if (opts_.verbose || !opts_.choicePick.empty()) {
                                std::string all;
                                for (auto &t : texts) { all += "["; all += t; all += "]"; }
                                logf("ui", "choice #%zu pick=%d of %zu: %s", choicePickIdx_, pick, texts.size(), all.c_str());
                            }
                        }
                    }
                    std::string snap;
                    if (!game_.choices().empty() && game_.saveState(snap)) {
                        ensureDir(dataDir_ + "/saves");
                        nativesave::ensureBaseFiles(dataDir_);
                        uint32_t off = game_.currentOff();
                        if (off == 0xFFFFFFFFu) off = 0;
                        if (nativesave::writeSave(selectSavePath(dataDir_), snap, game_.msgText(),
                                                  game_.currentScript(), off, nativesave::nowTick())) {
                            logf("save", "select save updated (%s)", game_.currentScript().c_str());
                            selectDataDirty_ = true;
                        }
                    }
                }
            } else {
                choiceSnapSaved_ = false;
                if (luaSelectHandled_) {
                    luaUi_.clearSelectMenu();
                    luaSelectHandled_ = false;
                }
            }
            if (selectDataDirty_) {
                selectDataDirty_ = false;
                bool avail = fileExists(selectSavePath(dataDir_));
                if (avail != luaSelectAvail_) {
                    luaSelectAvail_ = avail;
                    luaUi_.setGameState(5, avail); // LUA_STATE_ENABLESELECTLOAD
                    // refresh once the message window animation has settled
                    selectRefreshFrames_ = 120;
                }
            }
            if (rButtonTracking_ && rGestureEnabled_) {
                double el = (nowSec() - rDownTime_) * 1000.0;
                luaUi_.setGestureOverlay(rGestureDir_ >= 0 ? rGestureDir_ : 0, rGestureDir_ >= 0, (int)el);
            }
            bool cmdActive = luaUi_.commandLineActive();
            if (cmdActive != cmdTextInputOn_) {
                cmdTextInputOn_ = cmdActive;
                if (cmdActive) SDL_StartTextInput(win_);
                else SDL_StopTextInput(win_);
            }
            luaUi_.update(dt);
            if (pendingSavePageRefresh_ > 0) {
                // A save completed.  The save page rebuilds slot cards (summary text,
                // date, NEW badge, thumbnail) when the script's SaveJob turns 1 and its
                // next MenuAddFrame runs.  The empty-slot path sets that itself, but the
                // overwrite-confirm path ends with SaveJob=0 and g_SavedDataUpdateWeight
                // stuck true, so nothing refreshed and the page could lock up.  Poke
                // SaveJob once the config menu is active again (after the confirm dialog
                // closes) and stop trying after ~1s.
                --pendingSavePageRefresh_;
                if (luaUi_.pokeSavePageRebuild()) pendingSavePageRefresh_ = 0;
            }
            updateLuaMessageWindow();
            // The script disables save/load/config while skipping (its
            // checkOverlayFunction rule) and expects the native engine to
            // refresh button states on state changes (openMessageWindowWoEffect
            // calls setButtonState).  Without this the toolbar stays disabled
            // after skip stops because we never reopen the message window.
            {
                bool curSkip = luaUi_.getGameState(12);
                bool curAuto = luaUi_.getGameState(8);
                // The toolbar lock button (KEYOPEN/KEYCLOSE) only flips the
                // script's g_MswMenuHopup flag; the native engine refreshes
                // button states (enabling the other lock button / hit layer)
                // after the setting changes.  Without this the lock could only
                // ever be engaged, never released.
                bool curHopup = luaUi_.getGlobalBool("g_MswMenuHopup");
                bool hopupChanged = false;
                if (!luaPrevHopupInit_) { luaPrevHopupInit_ = true; luaPrevHopup_ = curHopup; }
                else if (curHopup != luaPrevHopup_) { luaPrevHopup_ = curHopup; hopupChanged = true; }
                if (curSkip != luaPrevSkip_ || curAuto != luaPrevAuto_ || hopupChanged) {
                    // When skip/auto ends the script hides its indicator layer
                    // and leaves buttonEffect.effect_skip/effect_auto set until
                    // the native engine calls these reset hooks; without them
                    // GetMenuMouseEnable stays false and the whole toolbar stops
                    // reacting to hover/clicks.
                    if (luaPrevSkip_ && !curSkip) {
                        luaUi_.callMenuWindowMethod("resetSkipIcon");
                        if (!luaUi_.ok()) logf("lua", "resetSkipIcon error: %s", luaUi_.lastError().c_str());
                    }
                    if (luaPrevAuto_ && !curAuto) {
                        luaUi_.callMenuWindowMethod("resetAutoIcon");
                        if (!luaUi_.ok()) logf("lua", "resetAutoIcon error: %s", luaUi_.lastError().c_str());
                    }
                    luaPrevSkip_ = curSkip;
                    luaPrevAuto_ = curAuto;
                    if (luaUi_.hasMessageWindow()) {
                        luaUi_.callVoid("setButtonState");
                        if (!luaUi_.ok()) logf("lua", "setButtonState error: %s", luaUi_.lastError().c_str());
                    }
                } else if (selectRefreshFrames_ > 0) {
                    --selectRefreshFrames_;
                    if (luaUi_.hasMessageWindow()) {
                        luaUi_.callVoid("setButtonState");
                        if (!luaUi_.ok()) logf("lua", "setButtonState error: %s", luaUi_.lastError().c_str());
                        selectRefreshFrames_ = 0;
                    }
                }
            }
            // NOTE: after a save we must NOT call onUpdateDataState() ourselves.
            // The save page script sets p.SaveJob=1 and g_SavedDataUpdateWeight=true
            // before requesting the save; its next per-frame MenuAddFrame sees the
            // flag, calls Request(UPDATEDATA) and only then rebuilds the slot cards
            // (initThumbnail -> fresh date/summary text + thumbnail).  Calling
            // onUpdateDataState here clears g_SavedDataUpdateWeight before the
            // script sees it, so the page text/timestamp stayed stale after
            // overwriting a slot while the texture cache still refreshed the PNG.
            // RQ_UPDATEDATA (script -> native) remains handled above.
            luaUi_.flushRegistryFile(registryPath());
        }
        processAudio();
        updateMovie(dt);

        // deferred CLI-driven actions (used for headless tests / direct access)
        if (!opts_.overlay.empty() && !overlayTriggered_) {
            bool titleOnly = (opts_.overlay == "gallery-cg" || opts_.overlay == "gallery-scene" ||
                              opts_.overlay == "gallery-music" || opts_.overlay == "cg-view");
            if (opts_.script.empty() &&
                (opts_.overlay == "config" || opts_.overlay == "load" ||
                 opts_.overlay == "save" || opts_.overlay == "game-menu"))
                titleOnly = true;
            bool ready = titleOnly
                             ? (game_.state() == RunState::TitleMenu && titleEnter_ > 0 && now - titleEnter_ >= 0.35)
                             : (now - startTime_ >= opts_.overlayDelay);
            if (ready) {
                overlayTriggered_ = true;
                openNamedOverlay(opts_.overlay);
            }
        }
        if (opts_.continueAtStart && !overlayTriggered_) {
            bool atTitle = game_.state() == RunState::TitleMenu || (luaReady_ && inTitle_ && luaUi_.hasLayerSet("titleMenu"));
            bool ready = opts_.script.empty()
                             ? (atTitle && titleEnter_ > 0 && now - titleEnter_ >= 0.35)
                             : (now - startTime_ >= opts_.overlayDelay);
            if (ready) {
                overlayTriggered_ = true;
                doContinue();
            }
        }
        if (opts_.autosaveAt >= 0 && !autoSaved_ && now - startTime_ >= opts_.autosaveAt) {
            autoSaved_ = true;
            if (game_.canSave() && overlay_ == Overlay::None) {
                capturePendingShot();
                if (doSaveSlot(opts_.autoSaveSlot)) logf("save", "autosaved to slot %d", opts_.autoSaveSlot);
            } else {
                logf("save", "autosave skipped (current state cannot be saved)");
            }
        }

        // title screen bookkeeping
        if (luaReady_) {
            // Lua UI mode: the title is the script's "titleMenu" layer set and the
            // VM is suspended in WaitingLua; no legacy host title actions here.
            bool luaTitle = luaUi_.hasLayerSet("titleMenu");
            if (luaTitle && !inTitle_) {
                inTitle_ = true;
                titleEnter_ = now;
                logf("host", "title menu ready (%.2fs)", now - startTime_);
            } else if (!luaTitle && inTitle_) {
                inTitle_ = false;
                titleMusicOn_ = false;
            }
        } else if (game_.state() == RunState::TitleMenu) {
            if (!inTitle_) {
                inTitle_ = true;
                if (returnToGallery_) {
                    // scene replay finished: restart the title flow from a clean
                    // state (the replay flag 127 would otherwise keep mainmenu
                    // in its gallery branch) and show the gallery sub-menu again
                    returnToGallery_ = false;
                    titleSub_ = 1;
                    titleEnter_ = now;
                    titleMusicOn_ = false;
                    logf("host", "title menu ready after replay (%.2fs)", now - startTime_);
                    game_.startScript("title");
                    if (!titleMusicOn_ && overlay_ == Overlay::None) {
                        audioPlayBgm("BGM01.OGG");
                        titleMusicOn_ = true;
                    }
                } else {
                    titleSub_ = 0;
                    titleEnter_ = now;
                    logf("host", "title menu ready (%.2fs)", now - startTime_);
                    if (luaReady_ && !luaUi_.hasLayerSet("titleMenu") && !luaUi_.hasLayerSet("GalleryTitle") &&
                        !luaUi_.hasLayerSet("GalleryMenu") && !luaUi_.hasLayerSet("configBase")) {
                        luaTitleOpened_ = true;
                        bool okOpen = luaUi_.callVoid("openTitle");
                        logf("lua", "openTitle=%d err=%s", (int)okOpen, luaUi_.lastError().c_str());
                        if (opts_.verbose) luaUi_.dumpState();
                    }
                    if (!titleMusicOn_ && overlay_ == Overlay::None && !luaReady_) {
                        audioPlayBgm("BGM01.OGG");
                        titleMusicOn_ = true;
                    }
                }
            }
            bool pendingCliAction = (!opts_.overlay.empty() || opts_.continueAtStart) && !overlayTriggered_;
            if (opts_.autoplay && now - titleEnter_ > 0.25 && overlay_ == Overlay::None && !pendingCliAction) {
                int act = opts_.titleAction;
                if (act == 4 && titleSub_ == 0) {
                    titleSub_ = 1;
                    titleEnter_ = now;
                } else if (act == 4 && titleSub_ == 1) {
                    titleSub_ = 0;
                    titleEnter_ = now;
                    opts_.titleAction = 0;
                } else if (act == 1) {
                    opts_.titleAction = -1;
                    openLoad(Overlay::None);
                } else if (act == 2) {
                    opts_.titleAction = -1;
                    doContinue();
                } else if (act == 3) {
                    opts_.titleAction = -1;
                    openConfig(Overlay::None);
                } else if (act == 6) {
                    opts_.titleAction = -1;
                    openGalleryCg();
                } else if (act == 7) {
                    opts_.titleAction = -1;
                    openGalleryScene();
                } else if (act == 8) {
                    opts_.titleAction = -1;
                    openGalleryMusic();
                } else if (act >= 0) {
                    opts_.titleAction = -1;
                    inTitle_ = false;
                    game_.titleAction(act);
                }
            }
        } else {
            if (inTitle_) inTitle_ = false;
            if (titleMusicOn_ && game_.state() != RunState::TitleMenu) {
                // script music events or scene start replaces the title track
                titleMusicOn_ = false;
            }
        }

        render();
#ifdef __SWITCH__
        sw_pad_draw(ren_);
#endif
        SDL_RenderPresent(ren_);

        if (!opts_.shotsDir.empty() && now - lastShot_ >= opts_.shotInterval) {
            lastShot_ = now;
            char name[64];
            snprintf(name, sizeof(name), "/shot_%03d.png", shotIndex_++);
            saveScreenshot(opts_.shotsDir + name);
        }
        if (opts_.duration > 0 && now - startTime_ > opts_.duration) {
            logf("host", "duration reached, exiting");
            running_ = false;
        }
        if (game_.state() == RunState::Ended) {
            // Gallery scene replay: the replayed scene script ends with
            // FileEnd while flag 127 (replay mode) is set.  The native main
            // loop returns to the gallery menu instead of quitting the game.
            if (luaReady_ && game_.getFlag(127)) {
                logf("gallery", "scene replay finished, returning to gallery");
                game_.setFlag(127, 0);
                game_.setVar(99, 0);
                game_.setVar(110, 0);
                game_.enterLuaWait();
                bool ok = luaUi_.callVoid("openGallery");
                if (ok && luaUi_.hasLayers()) {
                    luaPaused_ = true;
                    luaModalWait_ = true;
                    game_.requestLuaSuspend();
                    continue;
                }
                logf("gallery", "openGallery after replay failed: %s", luaUi_.lastError().c_str());
            }
            logf("host", "script ended, exiting");
            running_ = false;
        }
    }
    if (!opts_.shotsDir.empty()) {
        char name[64];
        snprintf(name, sizeof(name), "/shot_%03d.png", shotIndex_++);
        render();
        saveScreenshot(opts_.shotsDir + name);
    }
    return 0;
}

// ---------------------------------------------------------------------------
// dumping / CLI
// ---------------------------------------------------------------------------
int dumpScript(ResourceManager &res, const std::string &name)
{
    std::vector<uint8_t> data;
    std::string arcName;
    if (!res.readScript(name, data, &arcName)) {
        fprintf(stderr, "script not found: %s\n", name.c_str());
        return 1;
    }
    Script sc;
    sc.name = upperAscii(stripExtension(name));
    std::string err;
    bool ok = decodeWs2(data, sc, err, true);
    if (!ok) {
        fprintf(stderr, "decode failed: %s\n", err.c_str());
        return 1;
    }
    if (!err.empty()) fprintf(stderr, "warning: %s\n", err.c_str());
    {
        std::vector<uint8_t> lng;
        if (res.read(stripExtension(name) + ".lng", ResKind::Script, lng) && !lng.empty()) {
            std::string lerr;
            if (applyLngOverlay(lng, sc, lerr)) arcName += " + lng";
            else fprintf(stderr, "lng overlay rejected: %s\n", lerr.c_str());
        }
    }
    printf("; %s (%zu instructions, from %s)\n", name.c_str(), sc.code.size(), arcName.c_str());
    for (auto &in : sc.code) printf("%s\n", disasmInstr(in).c_str());
    return 0;
}

void printUsage(const char *argv0)
{
    printf("AdvHD emulator (SDL2) - runs AdvHD .arc visual novels\n"
           "usage: %s <gameDir> [options]      (also: --game <gameDir>)\n"
           "  --script <name>        start from this script instead of start.ws2\n"
           "  --autoplay             auto advance text / pick choices\n"
           "  --auto-choice <n>      choice index for autoplay (default 0)\n"
           "  --choice-pick a,b,c    per-choice autoplay picks (falls back to --auto-choice)\n"
           "  --auto-delay <sec>     delay between messages in autoplay (default 0.12)\n"
           "  --choice-delay <sec>   delay before auto-picking a choice (default 0.05)\n"
           "  --timer-scale <x>      speed up waits in autoplay (default 20)\n"
           "  --time-scale <x>       speed up all VM waits (test helper, default 1)\n"
           "  --title-action <n>     autoplay title action: 0=Start 1=Load 2=Continue 3=Config\n"
           "                         4=Gallery 6=Gallery/CG 7=Gallery/Scene 8=Gallery/Music 5=Quit\n"
           "  --data-dir <dir>       override data dir (settings + saves)\n"
           "  --patch <dir>          extra patch folder (overrides <game>/patch and <data>/patch)\n"
           "  --overlay <name>       open a system overlay at start: config load save game-menu\n"
           "                         gallery-cg gallery-scene gallery-music cg-view\n"
           "  --overlay-delay <sec>  delay before --overlay triggers (default 0.6)\n"
           "  --continue             auto-load the most recent save after start/title\n"
           "  --autosave-at <sec>    save the current scene to a slot at time T\n"
           "  --autosave-slot <n>    slot for --autosave-at (default 0)\n"
           "  --move <t>:<x>,<y>     synthetic mouse move (hover) at time t\n"
           "  --click <spec>         inject left clicks (headless UI test), e.g. \"1.5:607,956;2.1:440,270\"\n"
           "  --rclick <spec>        inject right clicks (same spec format as --click)\n"
           "  --drag <spec>          inject left-button drags: \"t:x1,y1>x2,y2;...\"\n"
           "  --rdrag <spec>         inject right-button drags (gesture tests, same format)\n"
           "  --movie-test <file>    play a movie file directly at startup (e.g. ED.DAT) and exit when done\n"
           "  --duration <sec>       quit after N seconds\n"
           "  --no-render            skip drawing (fast logic-only autoplay test)\n"
           "  --shots <dir>          save periodic PNG screenshots to dir\n"
           "  --shot-interval <sec>  screenshot interval (default 1.0)\n"
           "  --width <w> --height <h>  window size (default 1280x720)\n"
           "  --fullscreen          start in fullscreen (also toggled with F11 / Alt+Enter)\n"
           "  --renderer <name>     rendering backend: auto | vulkan | gles3 | gles2 | opengl | software\n"
           "                         (aliases: opengles3/opengles2/opengles; also ADVHD_RENDERER env or config.txt renderer=)\n"
           "                         auto priority: vulkan > gles3 > gles2 > opengl > software\n"
           "  --no-audio --no-typewriter --log --verbose\n"
           "  --dump-script <name>   disassemble a ws2 script and exit\n",
           argv0);
}

} // namespace

static int argv0_has_debug_tag(const char *a0)
{
    if (!a0) return 0;
    const char *b = a0;
    for (const char *p = a0; *p; ++p)
        if (*p == '/' || *p == '\\') b = p + 1;
    for (const char *p = b; *p; ++p) {
        const char *q = p, *d = "debug";
        while (*q && *d) {
            char c = *q;
            if (c >= 'A' && c <= 'Z') c = (char)(c - 'A' + 'a');
            if (c != *d) break;
            q++; d++;
        }
        if (!*d) return 1;
    }
    return 0;
}

int main(int argc, char **argv)
{
#ifdef __SWITCH__
    /* NRO 文件名带 debug 后缀（advhd-debug.nro）时开启全部诊断日志，
       普通 advhd.nro 保持安静（g_logLevel=0，仅错误）。 */
    {
        int dbg = argv0_has_debug_tag(argc > 0 ? argv[0] : NULL);
        const char *ev = getenv("VN_DEBUG");
        if (ev && *ev && atoi(ev)) dbg = 1;
        setenv("VN_DEBUG", dbg ? "1" : "0", 1);
    }
    // 挂载 NRO 内置 RomFS（DroidSansFallback.ttf），否则 main/luaui 里的
    // romfs:/ 字体候选全部失败，会报 no CJK font found 并黑屏退出。
    Result rRomfs = romfsInit();
    g_vn_romfs_ok = R_SUCCEEDED(rRomfs) ? 1 : 0;
    if (R_FAILED(rRomfs))
        fprintf(stderr, "[nx] romfsInit failed: 0x%08x\n", rRomfs);
#endif
    Options o;
    const char *envGame = getenv("ADVHD_GAME");
    if (envGame) o.gameDir = envGame;

    for (int i = 1; i < argc; ++i) {
        std::string a = argv[i];
        auto next = [&]() -> std::string { return i + 1 < argc ? argv[++i] : std::string(); };
        if (a == "--game") o.gameDir = next();
        // nxlink/HBL 会按空格拆分 --args，不识别引号；路径含空格时把后续裸 token
        // 用空格拼回 gameDir（选项参数已在各自分支里被 next() 消费，不会走到这里）。
        else if (!a.empty() && a[0] != '-') {
            if (o.gameDir.empty()) o.gameDir = a;
            else o.gameDir += " " + a;
        }
        else if (a == "--script") o.script = next();
        else if (a == "--dump-script") o.dumpScript = next();
        else if (a == "--shots") o.shotsDir = next();
        else if (a == "--data-dir") o.dataDir = next();
        else if (a == "--patch") o.patchDir = next();
        else if (a == "--overlay") o.overlay = next();
        else if (a == "--overlay-delay") o.overlayDelay = atof(next().c_str());
        else if (a == "--click") o.clicks = next();
        else if (a == "--rclick") o.rclicks = next();
        else if (a == "--move") { if (i + 1 < argc) o.moves = argv[++i]; }
        else if (a == "--drag") { if (i + 1 < argc) o.drags = argv[++i]; }
        else if (a == "--rdrag") { if (i + 1 < argc) o.rdrags = argv[++i]; }
        else if (a == "--movie-test") o.movieTest = next();
        else if (a == "--continue") o.continueAtStart = true;
        else if (a == "--autosave-at") o.autosaveAt = atof(next().c_str());
        else if (a == "--autosave-slot") o.autoSaveSlot = atoi(next().c_str());
        else if (a == "--auto-choice") o.autoChoice = atoi(next().c_str());
        else if (a == "--choice-pick") {
            std::string spec = next();
            size_t p = 0;
            while (p <= spec.size()) {
                size_t q = spec.find(',', p);
                std::string it = spec.substr(p, q == std::string::npos ? std::string::npos : q - p);
                if (!it.empty()) o.choicePick.push_back(atoi(it.c_str()));
                if (q == std::string::npos) break;
                p = q + 1;
            }
        }
        else if (a == "--auto-delay") { o.autoDelay = atof(next().c_str()); o.autoDelaySet = true; }
        else if (a == "--choice-delay") o.choiceDelay = atof(next().c_str());
        else if (a == "--timer-scale") o.timerScale = atof(next().c_str());
        else if (a == "--title-action") o.titleAction = atoi(next().c_str());
        else if (a == "--duration") o.duration = atof(next().c_str());
        else if (a == "--no-render") o.noRender = true;
        else if (a == "--shot-interval") o.shotInterval = atof(next().c_str());
        else if (a == "--width") o.width = atoi(next().c_str());
        else if (a == "--height") o.height = atoi(next().c_str());
        else if (a == "--time-scale") o.timeScale = atof(next().c_str());
        else if (a == "--autoplay") o.autoplay = true;
        else if (a == "--no-audio") o.noAudio = true;
        else if (a == "--legacy-ui") o.legacyUi = true;
        else if (a == "--fullscreen") o.fullscreen = true;
        else if (a == "--renderer") o.renderer = next();
        else if (a == "--no-typewriter") o.noTypewriter = true;
        else if (a == "--log") o.logMessages = true;
        else if (a == "--verbose") o.verbose = true;
        else if (a == "--help" || a == "-h") { printUsage(argv[0]); return 0; }
        else { fprintf(stderr, "unknown option: %s\n", a.c_str()); printUsage(argv[0]); return 1; }
    }

    /* VN_DEBUG exported by vnrun: 1 = all diagnostics (vnrun-debug), 0 = quiet
       (clean vnrun).  Standalone runs without it keep the previous default. */
    {
        const char *vnd = getenv("VN_DEBUG");
        if (vnd && *vnd) {
            if (atoi(vnd) != 0) o.verbose = true;
            else if (!o.verbose) { g_logLevel = 0; }
        }
    }
    g_logLevel = o.verbose ? 2 : g_logLevel;

    if (o.gameDir.empty()) {
        fprintf(stderr, "please specify <gameDir>\n");
        printUsage(argv[0]);
        return 1;
    }
    if (o.gameDir.back() == '/') o.gameDir.pop_back();

    // 也允许直接把单个 .arc 文件路径传进来（如 .../Rio.arc）：取其所在目录作为 gameDir。
    struct stat gst{};
    if (stat(o.gameDir.c_str(), &gst) == 0 && !S_ISDIR(gst.st_mode)) {
        const size_t slash = o.gameDir.find_last_of("/\\");
        if (slash == std::string::npos) o.gameDir = ".";
        else if (slash == 0) o.gameDir = "/";
        else o.gameDir = o.gameDir.substr(0, slash);
    }

    Game game;
    if (!game.init(o.gameDir)) {
        fprintf(stderr, "failed to init game from %s\n", o.gameDir.c_str());
        return 1;
    }
    if (!o.dumpScript.empty()) {
        if (!o.patchDir.empty()) game.resources().addPatchDir(o.patchDir);
        return dumpScript(game.resources(), o.dumpScript);
    }

    game.autoplay = o.autoplay;
    game.autoplayMsgDelay = o.autoDelay;
    game.autoplayTimerScale = o.timerScale;
    game.autoplayChoice = o.autoChoice;
    game.timeScale = o.timeScale;
    game.autoplayChoiceDelay = o.choiceDelay;
    game.logMessages = o.logMessages;

    if (!o.shotsDir.empty()) {
        ::mkdir(o.shotsDir.c_str(), 0755);
    }

    Host host(game, o);
    if (!host.init()) return 1;

    if (!o.script.empty()) {
        logf("host", "starting script %s", o.script.c_str());
        game.startScript(o.script);
    } else {
        logf("host", "booting (start.ws2)");
        game.boot();
    }
    int rc = host.run();
    logf("host", "done: %zu instructions executed", game.instructionCount());
#ifdef __SWITCH__
    /* Point the loader at vnrun, then let the normal Host destructor run the
       full SDL / audio / GL teardown before returning from main. */
    vn_switch_return_to_frontend(argc > 0 ? argv[0] : nullptr);
#endif
    return rc;
}
