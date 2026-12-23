// AdvHD legacy Lua UI runtime: executes the game's own Lua scripts on an
// embedded Lua 5.3 VM and renders the resulting layer tree with SDL3.
#include "luaui.h"
#include "config.h"
#include "core/pna.h"
#include "core/util.h"
#include "core/arc.h"

#include <iconv.h>

extern "C" {
#include "lua.h"
#include "lauxlib.h"
#include "lualib.h"
}

#include <algorithm>
#include <cmath>
#include <cstdarg>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <map>
#include <memory>
#include <set>
#include <string>
#include <unordered_map>
#include <sys/stat.h>
#include <vector>


// ---------------------------------------------------------------------------
// constants shared with the Lua scripts
// ---------------------------------------------------------------------------
enum LuaLayerType { LAYER_STD = 0, LAYER_PNA = 1, LAYER_EMOTE = 2, LAYER_LIVE2D = 3, LAYER_SPINE = 4, LAYER_EFFEKSEER = 5, LAYER_NULL = 6, LAYER_TEXT = 7, LAYER_REF = 8 };
enum LuaParam { PARAM_POS = 0, PARAM_SIZE = 1, PARAM_COLOR = 2, PARAM_SCALE = 3, PARAM_RECT = 4, PARAM_ROTATE = 5, PARAM_CENTERZ = 6 };
enum LuaEffect { EFFECT_POS = 0, EFFECT_COLOR = 1, EFFECT_SCALE = 2, EFFECT_ROTATE = 3 };
enum LuaTransition { TRANS_NORMAL = 0, TRANS_ERASE = 1 };
enum LuaRequest {
    REQ_CHANGELANGUAGE = 1, REQ_GAME_PAUSED, REQ_GAME_UNPAUSED, REQ_RESUMEGAME, REQ_RTSNAP,
    REQ_SAVEGAME, REQ_LOADGAME, REQ_QUICKSAVEGAME, REQ_QUICKLOADGAME, REQ_TITLE, REQ_QUIT,
    REQ_SCREENMODE, REQ_UPDATEDATA, REQ_MOUSEMOVE, REQ_ASPECTMODE, REQ_BACKGAME,
    REQ_AUTOLOADGAME, REQ_LOG_VOICEPLAY, REQ_MINIMIZED, REQ_NISMODE, REQ_SELECTLOADGAME,
    REQ_SELECTSAVEGAME, REQ_UPDATEBGMCUT, REQ_UPDATEBGV, REQ_UPDATEMSGSPEED,
    REQ_VOICEREPEAT, REQ_WINDOWDBYDSIZE, REQ_WINDOWMINIMUMSIZE
};
enum LuaState {
    ST_DISABLEDATA = 1, ST_ENABLELOAD, ST_ENABLELOG, ST_ENABLEQLOAD, ST_ENABLESELECTLOAD,
    ST_ENABLESKIP, ST_ENABLEVOICEREPEAT, ST_MSGAUTO, ST_MSGCTRLSKIP, ST_MSGHIDE,
    ST_MSGOPEN, ST_MSGSKIP, ST_TRANSITION
};
enum LuaKey {
    KEY_UP = 1000, KEY_DOWN, KEY_LEFT, KEY_RIGHT, KEY_ENTER, KEY_SPACE, KEY_PAGEUP,
    KEY_PAGEDOWN, KEY_HOME, KEY_END
};

struct ColorF { float r = 1, g = 1, b = 1, a = 1; };

struct Effect {
    std::string name;
    int type = 0;
    float d[4] = {0, 0, 0, 0};
    int mode = 0;
    double dur = 0, delay = 0;
    double t0 = 0;
    bool active = false;
    bool started = false;
    float base[4] = {0, 0, 0, 0};
    bool haveBase = false;
    bool consumed = false; // one-shot: after finishing it is not re-armed by startEffect
    int extra = 0;
};

struct SubLayer {
    int id = 0;
    const PnaLayer *pna = nullptr;      // borrowed from Layer::pna (stable)
    std::string pngFile;                // for standalone textures (archive member)
    std::string absPath;                // for textures loaded from disk (thumbnails)
    std::vector<uint8_t> pngBytes;      // for STD/ref copied images (rare)
    bool visible = true;
    float x = 0, y = 0;                 // POS (relative to layer origin)
    float w = 0, h = 0;                 // SIZE
    ColorF color;
    float sx = 1, sy = 1;               // SCALE
    float rot = 0;
    bool hasRect = false;
    float rect[4] = {0, 0, 0, 0};
    bool hitTest = false;
    float hitThresh = 0.01f;
    // defaults (from PNA record) for initSubLayer reset
    float defX = 0, defY = 0, defW = 0, defH = 0;
    std::vector<Effect> effects;
};

struct AnimKey { float frame = 0.f, time = 0.f; int flag = 0; };

struct Layer {
    std::string key;
    int type = LAYER_STD;
    bool visible = true;
    float x = 0, y = 0;                 // POS
    float w = 0, h = 0;                 // SIZE
    float sx = 1, sy = 1;               // SCALE
    float rot = 0;
    ColorF color;
    std::shared_ptr<PnaFile> pna;       // PNA backing
    std::string pnaFile;                // lowercase pna name
    std::string parent;
    std::vector<SubLayer> subs;
    std::unordered_map<int, int> subIdx;
    // text layer
    bool isText = false;
    std::string text;
    std::string fontName;
    int fontSize = 20; // engine default text size when the script sets none
    bool textStyled = false; // font/size/colours configured by the Lua suite
    float textColor[4] = {1, 1, 1, 1};
    float textEdge[4] = {0, 0, 0, 1};
    float textScale = 1.f;
    int textFrame = 0;
    float textMargin = 0.f; // line margin (fraction of font size, extra spacing between lines)
    float textMarginL = 0.f, textMarginT = 0.f, textMarginR = 0.f, textMarginB = 0.f;
    // Internal text colors use the script's RGBA packing (0xRRGGBBAA).
    uint32_t textARGB = 0xFFFFFFFF, edgeARGB = 0x000000FF;
    bool textHasColor = false;
    int blurCount = 0; // setBlurCount(): radius hint for blurred text drawing
    std::vector<Effect> effects;
    // LAYER PARAM_RECT: visible sub-rect (local coords) used as a viewport
    // (config preview crop / zoom)
    bool hasRect = false;
    float rect[4] = {0, 0, 0, 0};
    // log text layer state
    int logStart = 0;
    bool logInited = false;
    bool isLog = false;
    bool isThumbnail = false;
    bool thumbFitted = false; // size resolved from the slot frame PNA rect
    // insertPreviewLayer / RequestPreview: layer shows a snapshot of the live
    // screen (config preview panel); RECT (if set) selects a sub-view.
    bool isPreview = false;
    bool previewRequested = false;
    // insertLogPreviewLayer: backlog hover scene thumbnail bound to a log line.
    bool isLogPreview = false;
    int logPreviewLine = -1;
    // setCameraLayer / setClipLayer flags (backlog scrolling view/clip)
    bool cameraLayer = false;
    bool clipLayer = false;
    // movie placeholder
    std::string movieFile;
    // lightweight animation registration (setAnimation / startAnimation / stopAnimation)
    std::unordered_map<std::string, std::vector<AnimKey>> animDefs;
    std::unordered_map<std::string, double> animPlaying;
    std::unordered_map<std::string, float> animSpeed;
};

struct Transition {
    bool active = false;
    bool erase = false;
    int mode = 0, dir = 0, type = 0;
    double t0 = 0, dur = 0;
    int cbRef = -1;
    float alpha = 1.f;
};

struct LayerSet {
    std::string name;
    std::vector<std::unique_ptr<Layer>> layers;
    std::unordered_map<std::string, Layer *> byKey;
    Transition trans;
    bool hasSnap = false;
};

struct FontInfo {
    std::string name;
    int size = 32;
    int frame = 0;
    uint32_t color = 0xFFFFFFFF;
    uint32_t edge = 0xFF000000;
    float a = 1.f, b = 1.f;
};

static const int SCREEN_W = 1920;
static const int SCREEN_H = 1080;

struct LuaUIImpl;

// ---------------------------------------------------------------------------
struct LuaUIImpl {
    lua_State *L = nullptr;
    ResourceManager *res = nullptr;
    SDL_Renderer *ren = nullptr;
    std::string gameDir, dataDir, fontPath;
    float renderScale = 1.f;
    double engineVersion = 0.0;
    LuaUI::Callbacks cb;
    bool ok = true;
    bool logOn = false;
    bool initialized = false;
    std::string lastError;
    double t0 = 0, now = 0;

    int mouseX = 0, mouseY = 0;
    // gesture hint overlay state (native right-button drag -> updateOverlay)
    int gestureDir = 0;
    bool gestureActive = false;
    int gestureElapsedMs = 0;
    bool paused = false;
    bool menuExecute = false;
    // SetLoadProc(name): registers a VM load-proc script (e.g. CastOffCall /
    // LoadTipsCall) that RequestInterrupt(name) executes.)
    std::unordered_map<std::string, int> loadProcs;
    int currentInput = 0; // CURRENT_INPUT_MOUSE
    // Command-line text input (insertCommandLineLayer / focusCommandLine /
    // getIMStatus; LegacyGame openCmdLine -> onIMEnd).
    bool cmdLineActive = false;
    std::string cmdLineSet, cmdLineKey, cmdLineText;
    int cmdLineMax = 0;
    bool cmdLinePassword = false;
    std::vector<std::string> pendingMessageOutEnds;

    // layer sets (order = draw order)
    std::vector<std::unique_ptr<LayerSet>> sets;
    std::unordered_map<std::string, LayerSet *> setMap;
    std::string overlaySet;

    // snapshots (name -> exists). Rendering is simplified: we only track them.
    std::set<std::string> snaps;

    // caches
    std::unordered_map<std::string, std::shared_ptr<PnaFile>> pnaCache;
    std::unordered_map<std::string, PnaFile *> pnaFail; // dummy marker
    std::unordered_map<std::string, SDL_Texture *> texCache;
    // Disk-file texture cache metadata (save thumbnails): lets a page refresh
    // reuse the already decoded texture when the file is unchanged, and avoids
    // decoding the PNG just to learn its dimensions in insertThumbnailLayer.
    struct FileTexInfo {
        long long mtimeSec = 0, mtimeNsec = 0, size = 0;
        int w = 0, h = 0;
    };
    std::unordered_map<std::string, FileTexInfo> fileTexInfo;
    std::set<std::string> texFailed;
    std::unordered_map<std::string, SDL_Texture *> textTex;
    std::unordered_map<std::string, SDL_Texture *> blurTexCache; // setBlurCount image layers
    std::unordered_map<int, TTF_Font *> fonts;
    std::unordered_map<std::string, FontInfo> fontInfo;

    // persistency / engine state
    std::unordered_map<std::string, int> registry;
    bool registryDirty = false;
    int lastSavedSlot = -1; // most recent in-process save (NEW badge tie-break)
    std::string saveComment; // SetSaveComment value for the next save
    bool saveCommentSet = false;
    bool pendingPostMouseMove = false;
    double lastMouseMoveAt = -1e9;
    int cursorType = 0;
    bool scriptSelectActive = false; // Lua select window currently on screen
    std::vector<std::string> selectTexts; // current choice labels (select window)
    std::vector<std::string> logLines;
    std::vector<std::string> logVoices; // parallel to logLines: voice file for backlog replay
    // Backlog scene thumbnails (insertLogPreviewLayer): raw ABGR8888 pixels
    // parallel to logLines, plus a per-entry serial used as texture cache key.
    std::vector<std::vector<uint8_t>> logThumbs;
    std::vector<uint32_t> logThumbSerials;
    uint32_t logThumbSerialCounter = 0;
    int logThumbW = 0, logThumbH = 0;
    std::unordered_map<uint32_t, SDL_Texture *> logThumbTex;
    // RequestPreview snapshot of the base screen (title/scene before config UI)
    SDL_Texture *previewSnap = nullptr;
    int previewSnapW = 0, previewSnapH = 0;
    bool previewSnapValid = false;
    bool previewSnapGpu = false; // TARGET texture composed on GPU (not streaming upload)
    bool previewCapturePending = false;
    std::unordered_map<std::string, int> logHeightCache;
    int logPageLines = 4;
    int logHitLine = -1;
    std::unordered_map<int, bool> flags;
    std::unordered_map<int, double> vars;
    std::unordered_map<int, std::string> strs;
    std::unordered_map<int, bool> state;
    std::unordered_map<std::string, int> soundVolOverride;
    bool soundMute = false;
    std::map<std::string, std::string> soundSlots; // slot -> file
    std::string selectTextOverride[16];

    // helpers ---------------------------------------------------------------
    double elapsed() const { return now - t0; }

    LayerSet *getSet(const char *name)
    {
        if (!name) return nullptr;
        auto it = setMap.find(name);
        return it == setMap.end() ? nullptr : it->second;
    }
    LayerSet *ensureSet(const char *name)
    {
        LayerSet *s = getSet(name);
        if (s) return s;
        auto up = std::make_unique<LayerSet>();
        up->name = name;
        LayerSet *p = up.get();
        sets.push_back(std::move(up));
        setMap[p->name] = p;
        return p;
    }
    void eraseSet(const std::string &name)
    {
        auto it = setMap.find(name);
        if (it == setMap.end()) return;
        LayerSet *s = it->second;
        setMap.erase(it);
        for (auto sit = sets.begin(); sit != sets.end(); ++sit) {
            if (sit->get() == s) { sets.erase(sit); break; }
        }
        snaps.erase(name);
    }
    // Input focus: when a modal script menu (title, config, gallery, dialog,
    // messageLog, ...) is open, only the newest such layer set receives input;
    // otherwise events go to the "system" message window layer set.
    LayerSet *inputSet()
    {
        for (int i = (int)sets.size() - 1; i >= 0; --i) {
            LayerSet *s = sets[i].get();
            if (s->name == "system" || s->name == "overlay") continue;
            if (s->layers.empty()) continue;
            bool anyVis = false;
            for (auto &lp : s->layers) if (lp->visible) { anyVis = true; break; }
            if (anyVis) return s;
        }
        return getSet("system");
    }

    static Layer *findLayer(LayerSet *s, const char *key)
    {
        if (!s || !key) return nullptr;
        auto it = s->byKey.find(key);
        return it == s->byKey.end() ? nullptr : it->second;
    }
    Layer *findLayer(const char *setName, const char *key)
    {
        return findLayer(getSet(setName), key);
    }
    static SubLayer *findSub(Layer *l, int id)
    {
        if (!l) return nullptr;
        auto it = l->subIdx.find(id);
        if (it == l->subIdx.end()) return nullptr;
        return &l->subs[it->second];
    }
    void log(const char *fmt, ...)
    {
        char buf[1024];
        va_list ap;
        va_start(ap, fmt);
        vsnprintf(buf, sizeof(buf), fmt, ap);
        va_end(ap);
        logf("lua", "%s", buf);
    }

    // PNA / textures --------------------------------------------------------
    std::shared_ptr<PnaFile> loadPna(const std::string &fileName)
    {
        std::string key = lowerAscii(fileName);
        auto it = pnaCache.find(key);
        if (it != pnaCache.end()) return it->second;
        if (pnaFail.count(key)) return nullptr;
        std::vector<uint8_t> bytes;
        if (!res->read(key, ResKind::Graphic, bytes)) {
            // try as stored name
            if (!res->read(fileName, ResKind::Graphic, bytes)) {
                pnaFail[key] = nullptr;
                log("PNA not found: %s", fileName.c_str());
                return nullptr;
            }
        }
        auto pf = std::make_shared<PnaFile>();
        if (!parsePna(bytes, *pf)) {
            pnaFail[key] = nullptr;
            log("PNA parse failed: %s", fileName.c_str());
            return nullptr;
        }
        pnaCache[key] = pf;
        return pf;
    }

    SDL_Texture *getPnaTexture(const std::string &pnaFile, int subId)
    {
        std::string key = pnaFile + "#" + std::to_string(subId);
        auto it = texCache.find(key);
        if (it != texCache.end()) return it->second;
        if (texFailed.count(key)) return nullptr;
        auto pf = loadPna(pnaFile);
        const PnaLayer *pl = nullptr;
        if (pf && subId >= 0 && subId < (int)pf->layers.size() && !pf->layers[subId].png.empty())
            pl = &pf->layers[subId];
        if (!pl || pl->png.empty()) {
            texFailed.insert(key);
            return nullptr;
        }
        SDL_Texture *t = makeTexture(pl->png, true);
        if (!t) { texFailed.insert(key); return nullptr; }
        texCache[key] = t;
        return t;
    }

    // Archive/PNA PNGs are stored with premultiplied alpha (WillPlus GDI+
    // AlphaBlend convention); SDL expects straight alpha.  Un-premultiply so
    // anti-aliased edges don't get darkened twice.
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

    SDL_Texture *makeTexture(const std::vector<uint8_t> &bytes, bool unpremultiply = false)
    {
        if (bytes.empty()) return nullptr;
        SDL_RWops *rw = SDL_RWFromConstMem(bytes.data(), (int)bytes.size());
        if (!rw) return nullptr;
        SDL_Surface *surf = IMG_Load_RW(rw, 1);
        if (!surf) return nullptr;
        if (unpremultiply) {
            SDL_Surface *unp = unpremultipliedCopy(surf);
            if (unp) { SDL_FreeSurface(surf); surf = unp; }
        }
        SDL_Texture *t = SDL_CreateTextureFromSurface(ren, surf);
        SDL_FreeSurface(surf);
        if (t) {
            SDL_SetTextureBlendMode(t, SDL_BLENDMODE_BLEND);
            SDL_SetTextureScaleMode(t, SDL_SCALEMODE_LINEAR);
        }
        return t;
    }

    static bool statFileInfo(const std::string &path, long long &sec, long long &nsec, long long &size)
    {
        struct stat st;
        if (stat(path.c_str(), &st) != 0) return false;
        sec = (long long)st.st_mtim.tv_sec;
        nsec = (long long)st.st_mtim.tv_nsec;
        size = (long long)st.st_size;
        return true;
    }

    // Read image dimensions from the PNG IHDR without decoding the pixels.
    static bool parseImageDims(const char *data, size_t len, int &w, int &h)
    {
        w = h = 0;
        if (len >= 24 && (unsigned char)data[0] == 0x89 && data[1] == 'P' && data[2] == 'N' && data[3] == 'G') {
            const unsigned char *p = (const unsigned char *)data;
            uint32_t ww = ((uint32_t)p[16] << 24) | ((uint32_t)p[17] << 16) | ((uint32_t)p[18] << 8) | p[19];
            uint32_t hh = ((uint32_t)p[20] << 24) | ((uint32_t)p[21] << 16) | ((uint32_t)p[22] << 8) | p[23];
            if (ww > 0 && hh > 0 && ww < 100000 && hh < 100000) {
                w = (int)ww;
                h = (int)hh;
                return true;
            }
        }
        if (len >= 4 && (unsigned char)data[0] == 0xFF && (unsigned char)data[1] == 0xD8) {
            w = h = 1; // JPEG: dimensions are not needed by callers
            return true;
        }
        if (len >= 2 && data[0] == 'B' && data[1] == 'M') {
            w = h = 1;
            return true;
        }
        return false;
    }

    static bool fileImageDims(const std::string &path, int &w, int &h)
    {
        w = h = 0;
        FILE *f = fopen(path.c_str(), "rb");
        if (!f) return false;
        char head[64];
        size_t n = fread(head, 1, sizeof(head), f);
        fclose(f);
        if (parseImageDims(head, n, w, h)) return true;
        // Unknown container: fall back to a full decode.
        SDL_Surface *surf = IMG_Load(path.c_str());
        if (!surf) return false;
        w = surf->w;
        h = surf->h;
        SDL_FreeSurface(surf);
        return w > 0 && h > 0;
    }

    SDL_Texture *getFileTexture(const std::string &path)
    {
        std::string key = "file#" + path;
        long long sec = 0, nsec = 0, sz = 0;
        auto it = texCache.find(key);
        if (!statFileInfo(path, sec, nsec, sz)) {
            // File gone (slot erased / page switched): drop the cached texture.
            if (it != texCache.end()) {
                if (it->second) SDL_DestroyTexture(it->second);
                texCache.erase(it);
            }
            fileTexInfo.erase(path);
            return nullptr;
        }
        auto fi = fileTexInfo.find(path);
        if (it != texCache.end() && fi != fileTexInfo.end() && fi->second.mtimeSec == sec &&
            fi->second.mtimeNsec == nsec && fi->second.size == sz)
            return it->second;
        if (it != texCache.end()) {
            if (it->second) SDL_DestroyTexture(it->second);
            texCache.erase(it);
        }
        // Save thumbnails are written while the page is open; do not cache
        // misses for disk files (a later save recreates the same path).
        std::string tmp;
        if (!readWholeFile(path, tmp) || tmp.empty()) return nullptr;
        SDL_Texture *t = makeTexture(std::vector<uint8_t>(tmp.begin(), tmp.end()));
        if (!t) return nullptr;
        texCache[key] = t;
        int w = 0, h = 0;
        if (!parseImageDims(tmp.data(), tmp.size(), w, h)) { w = 1; h = 1; }
        fileTexInfo[path] = { sec, nsec, sz, w, h };
        return t;
    }

    SDL_Texture *getStdTexture(const std::string &key, const std::vector<uint8_t> *bytes, const std::string &file)
    {
        auto it = texCache.find(key);
        if (it != texCache.end()) return it->second;
        if (texFailed.count(key)) return nullptr;
        std::vector<uint8_t> tmp;
        if (bytes && !bytes->empty()) tmp = *bytes;
        else if (!file.empty()) {
            if (!res->read(file, ResKind::Graphic, tmp)) { texFailed.insert(key); return nullptr; }
        } else { texFailed.insert(key); return nullptr; }
        SDL_Texture *t = makeTexture(tmp, true);
        if (!t) { texFailed.insert(key); return nullptr; }
        texCache[key] = t;
        return t;
    }

    static void imgSize(const std::vector<uint8_t> &bytes, int &w, int &h)
    {
        w = h = 0;
        SDL_RWops *rw = SDL_RWFromConstMem(bytes.data(), (int)bytes.size());
        if (!rw) return;
        SDL_Surface *s = IMG_Load_RW(rw, 1);
        if (!s) return;
        w = s->w; h = s->h;
        SDL_FreeSurface(s);
    }

    // layer setup -----------------------------------------------------------
    Layer *addLayer(LayerSet *s, const char *key)
    {
        // replace existing layer with same key
        removeLayer(s, key);
        auto up = std::make_unique<Layer>();
        up->key = key;
        Layer *p = up.get();
        s->layers.push_back(std::move(up));
        s->byKey[p->key] = p;
        return p;
    }
    void removeLayer(LayerSet *s, const char *key)
    {
        if (!s || !key) return;
        // Removing a layer also removes all layers parented to it (the game
        // scripts treat null parent layers as containers for whole pages).
        std::vector<std::string> children;
        for (auto &lp : s->layers) {
            if (lp->parent == key) children.push_back(lp->key);
        }
        for (auto &ck : children) removeLayer(s, ck.c_str());
        auto it = s->byKey.find(key);
        if (it == s->byKey.end()) return;
        Layer *l = it->second;
        s->byKey.erase(it);
        for (auto lit = s->layers.begin(); lit != s->layers.end(); ++lit) {
            if (lit->get() == l) { s->layers.erase(lit); break; }
        }
    }
    bool buildPnaLayer(Layer *l, const std::string &file)
    {
        auto pf = loadPna(file);
        if (!pf) return false;
        l->type = LAYER_PNA;
        l->pna = pf;
        l->pnaFile = lowerAscii(file);
        l->w = (float)pf->canvasW;
        l->h = (float)pf->canvasH;
        l->subs.clear();
        l->subIdx.clear();
        for (int i = 0; i < (int)pf->layers.size(); ++i) {
            const PnaLayer &rec = pf->layers[i];
            if (rec.png.empty()) continue;
            SubLayer sub;
            sub.id = i; // sublayer identifier = PNA record index
            sub.pna = &rec;
            sub.defX = sub.x = (float)rec.x;
            sub.defY = sub.y = (float)rec.y;
            sub.defW = sub.w = (float)rec.w;
            sub.defH = sub.h = (float)rec.h;
            sub.visible = false; // sublayers are shown via initSubLayer / bt_init
            l->subIdx[sub.id] = (int)l->subs.size();
            l->subs.push_back(std::move(sub));
        }
        return true;
    }
    void resetSub(SubLayer &sub, bool visibleFlag)
    {
        sub.visible = visibleFlag;
        sub.x = sub.defX;
        sub.y = sub.defY;
        sub.w = sub.defW;
        sub.h = sub.defH;
        sub.color = ColorF();
        sub.sx = sub.sy = 1.f;
        sub.rot = 0.f;
        sub.hasRect = false;
        sub.rect[0] = sub.rect[1] = sub.rect[2] = sub.rect[3] = 0;
        sub.hitTest = false;
    }

    void worldOrigin(const LayerSet *s, Layer *l, float &ox, float &oy, bool &vis, float &alpha, float &scaleX, float &scaleY)
    {
        float px = 0, py = 0;
        bool pv = true;
        float pa = 1.f, psx = 1.f, psy = 1.f;
        if (!l->parent.empty()) {
            Layer *p = nullptr;
            auto it = s->byKey.find(l->parent);
            if (it != s->byKey.end()) p = it->second;
            if (p && p != l) worldOrigin(s, p, px, py, pv, pa, psx, psy);
        }
        ox = px + l->x;
        oy = py + l->y;
        vis = pv && l->visible;
        alpha = pa * l->color.a;
        scaleX = psx * l->sx;
        scaleY = psy * l->sy;
    }

    // hit testing -----------------------------------------------------------
    int hitTestSet(LayerSet *s, float mx, float my)
    {
        if (!s) return -1;
        for (int li = (int)s->layers.size() - 1; li >= 0; --li) {
            Layer *l = s->layers[li].get();
            if (!l->visible) continue;
            float ox, oy, a, scx, scy;
            bool vis;
            worldOrigin(s, l, ox, oy, vis, a, scx, scy);
            if (!vis || a <= 0.003f) continue;
            for (int si = 0; si < (int)l->subs.size(); ++si) {
                SubLayer &sub = l->subs[si];
                if (!sub.hitTest || !sub.visible) continue;
                float x = ox + sub.x * scx;
                float y = oy + sub.y * scy;
                float w = sub.w * sub.sx * scx;
                float h = sub.h * sub.sy * scy;
                if (mx >= x && my >= y && mx < x + w && my < y + h) return sub.id;
            }
        }
        return -1;
    }

    // Lua helpers -----------------------------------------------------------
    void setErr(const char *what)
    {
        const char *msg = lua_tostring(L, -1);
        lastError = std::string(what ? what : "lua") + ": " + (msg ? msg : "?");
        ok = false;
        log("ERROR %s", lastError.c_str());
        lua_pop(L, 1);
    }
    bool callGlobal(const char *fn, int nargs, int nres, const char *what)
    {
        if (!L) return false;
        lua_getglobal(L, fn);
        if (!lua_isfunction(L, -1)) { lua_pop(L, 1); return false; }
        lua_insert(L, -(nargs + 1));
        if (lua_pcall(L, nargs, nres, 0) != LUA_OK) {
            setErr(what ? what : fn);
            return false;
        }
        return true;
    }

    // rendering -------------------------------------------------------------
    void renderLayerSet(LayerSet *s);
    void renderLayer(LayerSet *s, Layer *l);
    void drawSub(LayerSet *s, Layer *l, SubLayer &sub, float ox, float oy, float alpha, float scx, float scy);
    void drawText(Layer *l, float ox, float oy, float alpha, float scx, float scy);
    TTF_Font *getFont(int px);
    SDL_Texture *renderTextTexture(const std::string &text, int px, uint32_t rgba, int wrapW = 1800);
    SDL_Texture *renderTextTextureOutlined(const std::string &text, int px, uint32_t rgba, int wrapW, int outline);
    SDL_Texture *renderTextTextureBlurred(const std::string &text, int px, uint32_t rgba, int wrapW, int outline, int blur);
    struct LogRow { int index; float x, y, w, h; };
    int logLineHeight(const std::string &text, int px, int wrapW);
    std::vector<LogRow> logRows(Layer *l);
    int logContentHeight(Layer *l);
    void drawLog(Layer *l, float ox, float oy, float alpha, float scx, float scy);
    void drawPreview(Layer *l, float ox, float oy, float alpha, float scx, float scy);
    void drawLogPreview(Layer *l, float ox, float oy, float alpha, float scx, float scy);
    bool setHasActivePreview(const LayerSet *s) const;
    bool capturePreviewSnapshot();
    void parseFontSetText(const std::vector<std::string> &args);
    void tickEffects(double dt);
    void tickAnimations();
    void tickTransitions(double dt);
    void applyEffect(Effect &e, float *vals, int nvals, bool toLayer, Layer *l, SubLayer *sub);
};

static LuaUIImpl *G = nullptr;

// ---------------------------------------------------------------------------
// small utility
// ---------------------------------------------------------------------------
static const char *optStr(lua_State *L, int i, const char *def = "")
{
    if (lua_isnoneornil(L, i)) return def;
    const char *s = lua_tostring(L, i);
    return s ? s : def;
}
static int optInt(lua_State *L, int i, int def = 0)
{
    if (lua_isnoneornil(L, i)) return def;
    return (int)lua_tointeger(L, i);
}
static double optNum(lua_State *L, int i, double def = 0.0)
{
    if (lua_isnoneornil(L, i)) return def;
    return lua_tonumber(L, i);
}
static bool optBool(lua_State *L, int i, bool def = false)
{
    if (lua_isnoneornil(L, i)) return def;
    if (lua_isboolean(L, i)) return lua_toboolean(L, i);
    if (lua_isnumber(L, i)) return lua_tonumber(L, i) != 0.0;
    return lua_toboolean(L, i) != 0;
}

// create an empty instance table with metatable class stored in registry
static int newInstance(lua_State *L, const char *classReg)
{
    lua_newtable(L);
    luaL_setmetatable(L, classReg);
    return 1;
}

// ---------------------------------------------------------------------------
// lua_Layers methods
// ---------------------------------------------------------------------------
static bool parseSetKey(lua_State *L, int idx, LayerSet *&s, Layer *&l)
{
    const char *setName = optStr(L, idx);
    const char *key = optStr(L, idx + 1);
    s = G->getSet(setName);
    l = G->findLayer(s, key);
    return s != nullptr;
}

static int ll_add(lua_State *L)
{
    const char *name = optStr(L, 2);
    if (G->getSet(name)) { lua_pushboolean(L, 0); return 1; }
    G->ensureSet(name);
    lua_pushboolean(L, 1);
    return 1;
}
static int ll_remove(lua_State *L)
{
    G->eraseSet(optStr(L, 2));
    return 0;
}
static int ll_removeLayer(lua_State *L)
{
    LayerSet *s; Layer *l;
    parseSetKey(L, 2, s, l);
    if (s) G->removeLayer(s, optStr(L, 3));
    return 0;
}
static int ll_insertLayer(lua_State *L)
{
    // insertLayer(setName, key, type, arcName, fileName, flag)
    const char *setName = optStr(L, 2);
    const char *key = optStr(L, 3);
    int type = optInt(L, 4, LAYER_STD);
    const char *arcName = optStr(L, 5);
    const char *fileName = optStr(L, 6);
    (void)arcName;
    LayerSet *s = G->ensureSet(setName);
    if (type == LAYER_PNA || endsWithCI(fileName, ".pna")) {
        auto up = std::make_unique<Layer>();
        up->key = key;
        Layer *l = up.get();
        G->removeLayer(s, key);
        if (!G->buildPnaLayer(l, fileName)) {
            // try fallback: if fileName empty use arcName
            if (!arcName[0] || !G->buildPnaLayer(l, arcName)) {
                lua_pushboolean(L, 0);
                return 1;
            }
        }
        s->layers.push_back(std::move(up));
        s->byKey[l->key] = l;
        lua_pushboolean(L, 1);
        return 1;
    }
    // LAYER_STD: single image file
    Layer *l = G->addLayer(s, key);
    l->type = LAYER_STD;
    std::vector<uint8_t> bytes;
    if (!G->res->read(fileName, ResKind::Graphic, bytes)) {
        // try lowercase
        if (!G->res->read(lowerAscii(fileName), ResKind::Graphic, bytes)) {
            G->removeLayer(s, key);
            lua_pushboolean(L, 0);
            return 1;
        }
    }
    int iw = 0, ih = 0;
    G->imgSize(bytes, iw, ih);
    l->w = (float)iw;
    l->h = (float)ih;
    SubLayer sub;
    sub.id = 0;
    sub.pngFile = lowerAscii(fileName);
    sub.pngBytes = std::move(bytes);
    sub.defX = sub.x = 0;
    sub.defY = sub.y = 0;
    sub.defW = sub.w = (float)iw;
    sub.defH = sub.h = (float)ih;
    sub.visible = true;
    l->subs.push_back(std::move(sub));
    l->subIdx[0] = 0;
    lua_pushboolean(L, 1);
    return 1;
}
static int ll_insertPNARefLayer(lua_State *L)
{
    // insertPNARefLayer(setName, key, srcLayerKey, subId, visible)
    const char *setName = optStr(L, 2);
    const char *key = optStr(L, 3);
    const char *srcKey = optStr(L, 4);
    int subId = optInt(L, 5, -1);
    int visible = optInt(L, 6, 1);
    LayerSet *s = G->ensureSet(setName);
    Layer *src = G->findLayer(s, srcKey);
    if (!src) { lua_pushboolean(L, 0); return 1; }
    Layer *l = G->addLayer(s, key);
    l->type = LAYER_REF; // internal marker
    l->pna = src->pna;
    l->pnaFile = src->pnaFile;
    l->w = src->w;
    l->h = src->h;
    SubLayer *srcSub = G->findSub(src, subId);
    SubLayer sub;
    sub.id = subId;
    if (srcSub) {
        sub.pna = srcSub->pna;
        sub.pngFile = srcSub->pngFile;
        sub.defW = sub.w = srcSub->defW;
        sub.defH = sub.h = srcSub->defH;
    } else if (l->pna) {
        const PnaLayer *pl = (subId >= 0 && subId < (int)l->pna->layers.size() && !l->pna->layers[subId].png.empty())
                                 ? &l->pna->layers[subId]
                                 : nullptr;
        if (pl) {
            sub.pna = pl;
            sub.defW = sub.w = (float)pl->w;
            sub.defH = sub.h = (float)pl->h;
        }
    }
    sub.defX = sub.x = 0;
    sub.defY = sub.y = 0;
    sub.visible = visible != 0;
    l->subs.push_back(std::move(sub));
    l->subIdx[subId] = 0;
    lua_pushboolean(L, 1);
    return 1;
}
static int ll_insertNullLayer(lua_State *L)
{
    // insertNullLayer(setName, key, w, h, visible, ?)
    const char *setName = optStr(L, 2);
    const char *key = optStr(L, 3);
    float w = (float)optNum(L, 4, 0);
    float h = (float)optNum(L, 5, 0);
    LayerSet *s = G->ensureSet(setName);
    Layer *l = G->addLayer(s, key);
    l->type = LAYER_NULL;
    l->w = w;
    l->h = h;
    l->visible = optBool(L, 6, true);
    lua_pushboolean(L, 1);
    return 1;
}
static int ll_insertTextLayer(lua_State *L)
{
    // insertTextLayer(setName, key, w, h, marginL, marginT, marginR, marginB, lineMargin, flag)
    const char *setName = optStr(L, 2);
    const char *key = optStr(L, 3);
    LayerSet *s = G->ensureSet(setName);
    Layer *l = G->addLayer(s, key);
    l->type = LAYER_TEXT;
    l->isText = true;
    l->x = 0;
    l->y = 0;
    l->w = (float)optNum(L, 4, 0);
    l->h = (float)optNum(L, 5, 0);
    // insertTextLayer(setName, key, w, h, marginL, marginT, marginR, marginB, lineMargin, flag)
    l->textMarginL = (float)optNum(L, 6, 0);
    l->textMarginT = (float)optNum(L, 7, 0);
    l->textMarginR = (float)optNum(L, 8, 0);
    l->textMarginB = (float)optNum(L, 9, 0);
    l->textMargin = (float)optNum(L, 10, 0); // line margin
    auto fiIt = G->fontInfo.find(std::string(setName) + "/" + key);
    if (fiIt != G->fontInfo.end()) {
        const FontInfo &fi = fiIt->second;
        l->fontName = fi.name;
        if (fi.size > 0) l->fontSize = fi.size;
        l->textFrame = fi.frame;
        l->textARGB = fi.color;
        l->edgeARGB = fi.edge;
        l->textColor[0] = ((fi.color >> 24) & 0xFF) / 255.f;
        l->textColor[1] = ((fi.color >> 16) & 0xFF) / 255.f;
        l->textColor[2] = ((fi.color >> 8) & 0xFF) / 255.f;
        l->textColor[3] = (fi.color & 0xFF) / 255.f;
        l->textEdge[0] = ((fi.edge >> 24) & 0xFF) / 255.f;
        l->textEdge[1] = ((fi.edge >> 16) & 0xFF) / 255.f;
        l->textEdge[2] = ((fi.edge >> 8) & 0xFF) / 255.f;
        l->textEdge[3] = (fi.edge & 0xFF) / 255.f;
        l->textHasColor = true;
        l->textStyled = true;
    }
    l->visible = true;
    lua_pushboolean(L, 1);
    return 1;
}
static int ll_insertMovieLayer(lua_State *L)
{
    const char *setName = optStr(L, 2);
    const char *key = optStr(L, 3);
    LayerSet *s = G->ensureSet(setName);
    Layer *l = G->addLayer(s, key);
    l->type = LAYER_NULL;
    l->movieFile = optStr(L, 4);
    lua_pushboolean(L, 1);
    return 1;
}
static int ll_logIndexByIdx(lua_State *L)
{
    // getIndexLogLayerText(setName, key, line) -> log line index
    LayerSet *s; Layer *l;
    parseSetKey(L, 2, s, l);
    int line = optInt(L, 4, -1);
    if (l && l->isLog && line >= 0 && line < (int)G->logLines.size()) lua_pushinteger(L, line);
    else lua_pushinteger(L, -1);
    return 1;
}
static int ll_logRectByIdx(lua_State *L)
{
    // getLogTextRectIndex(setName, key, line, ...) -> x, y, w, h (logical screen space)
    LayerSet *s; Layer *l;
    parseSetKey(L, 2, s, l);
    int line = optInt(L, 4, -1);
    float rx = 0, ry = 0, rw = 0, rh = 0;
    if (l && l->isLog) {
        auto rows = G->logRows(l);
        for (auto &r : rows) {
            if (r.index == line) { rx = r.x; ry = r.y; rw = r.w; rh = r.h; break; }
        }
    }
    lua_pushnumber(L, rx);
    lua_pushnumber(L, ry);
    lua_pushnumber(L, rw);
    lua_pushnumber(L, rh);
    return 4;
}
static int ll_initSubLayer(lua_State *L)
{
    LayerSet *s; Layer *l;
    parseSetKey(L, 2, s, l);
    int subId = optInt(L, 4, -1);
    SubLayer *sub = G->findSub(l, subId);
    if (sub) {
        bool keepVis = sub->visible;
        ColorF keepCol = sub->color;
        bool vis = true;
        bool hasFlag = !lua_isnoneornil(L, 5);
        if (hasFlag) vis = optBool(L, 5, true);
        G->resetSub(*sub, vis);
        // Scripts use initSubLayer(sub, 0) to reset geometry of a sublayer
        // without changing visibility or colour (e.g. the ConfigBase logo loop
        // resets 19..26 with 0 after showing the shield 26 with 1; movable
        // sliders reset their hit-mask sublayer with 0 after bt_init set its
        // colour to alpha 0, so its solid hit-mask image must stay invisible).
        // Only an explicit flag=1 makes a sublayer visible; flag=0 keeps its
        // current visibility / colour.
        if (hasFlag && !vis) {
            sub->visible = keepVis;
            sub->color = keepCol;
        }
    }
    lua_pushboolean(L, sub != nullptr);
    return 1;
}
static int ll_setSubLayerVisible(lua_State *L)
{
    LayerSet *s; Layer *l;
    parseSetKey(L, 2, s, l);
    int subId = optInt(L, 4, -1);
    bool v = optBool(L, 5, true);
    SubLayer *sub = G->findSub(l, subId);
    if (sub) sub->visible = v;
    return 0;
}
static int ll_setSubLayerParam(lua_State *L)
{
    // setSubLayerParam(setName, key, subId, param, a,b,c,d)
    LayerSet *s; Layer *l;
    parseSetKey(L, 2, s, l);
    int subId = optInt(L, 4, -1);
    int param = optInt(L, 5, -1);
    float a = (float)optNum(L, 6, 0), b = (float)optNum(L, 7, 0);
    float c = (float)optNum(L, 8, 0), d = (float)optNum(L, 9, 0);
    SubLayer *sub = G->findSub(l, subId);
    if (!sub) return 0;
    switch (param) {
    case PARAM_POS: sub->x = a; sub->y = b; break;
    case PARAM_SIZE: sub->w = a; sub->h = b; break;
    case PARAM_COLOR: sub->color.r = a; sub->color.g = b; sub->color.b = c; sub->color.a = d; break;
    case PARAM_SCALE: sub->sx = a; sub->sy = b; break;
    case PARAM_RECT: sub->hasRect = true; sub->rect[0] = a; sub->rect[1] = b; sub->rect[2] = c; sub->rect[3] = d; break;
    case PARAM_ROTATE: sub->rot = a; break;
    default: break;
    }
    return 0;
}
static int ll_getSubLayerParam(lua_State *L)
{
    // getSubLayerParam(setName, key, subId, param, a,b,c,d) -> 4 values
    LayerSet *s; Layer *l;
    parseSetKey(L, 2, s, l);
    int subId = optInt(L, 4, -1);
    int param = optInt(L, 5, -1);
    float a = (float)optNum(L, 6, 0), b = (float)optNum(L, 7, 0);
    float c = (float)optNum(L, 8, 0), d = (float)optNum(L, 9, 0);
    SubLayer *sub = G->findSub(l, subId);
    if (sub) {
        switch (param) {
        case PARAM_POS: a = sub->x; b = sub->y; c = 0; d = 0; break;
        case PARAM_SIZE: a = sub->w; b = sub->h; c = 0; d = 0; break;
        case PARAM_COLOR: a = sub->color.r; b = sub->color.g; c = sub->color.b; d = sub->color.a; break;
        case PARAM_SCALE: a = sub->sx; b = sub->sy; c = 1; d = 0; break;
        case PARAM_RECT: if (sub->hasRect) { a = sub->rect[0]; b = sub->rect[1]; c = sub->rect[2]; d = sub->rect[3]; } break;
        case PARAM_ROTATE: a = sub->rot; break;
        default: break;
        }
    }
    lua_pushnumber(L, a);
    lua_pushnumber(L, b);
    lua_pushnumber(L, c);
    lua_pushnumber(L, d);
    return 4;
}
static int ll_setSubLayerHitTest(lua_State *L)
{
    LayerSet *s; Layer *l;
    parseSetKey(L, 2, s, l);
    int subId = optInt(L, 4, -1);
    int mode = optInt(L, 5, 0);
    float thr = (float)optNum(L, 6, 0.01);
    SubLayer *sub = G->findSub(l, subId);
    if (sub) { sub->hitTest = mode != 0; sub->hitThresh = thr; }
    return 0;
}
static int ll_insertLogLayer(lua_State *L)
{
    // insertLogLayer(setName, key, w, h, marginL, marginT, marginR, marginB, lineMargin, flag)
    const char *setName = optStr(L, 2);
    const char *key = optStr(L, 3);
    LayerSet *s = G->ensureSet(setName);
    Layer *l = G->addLayer(s, key);
    l->type = LAYER_TEXT;
    l->isText = true;
    l->isLog = true;
    l->x = 0;
    l->y = 0;
    l->w = (float)optNum(L, 4, 0);
    l->h = (float)optNum(L, 5, 0);
    l->textMarginL = (float)optNum(L, 6, 0);
    l->textMarginT = (float)optNum(L, 7, 0);
    l->textMarginR = (float)optNum(L, 8, 0);
    l->textMarginB = (float)optNum(L, 9, 0);
    l->fontSize = 28;
    l->textARGB = 0xFFFFFFFF;
    l->textHasColor = true;
    l->textColor[0] = l->textColor[1] = l->textColor[2] = l->textColor[3] = 1.f;
    l->textScale = 1.f;
    l->textMargin = (float)optNum(L, 10, 0.f); // fLineMargin
    l->logStart = 0;
    l->logInited = false;
    lua_pushboolean(L, 1);
    return 1;
}
static Layer *findLogLayer(lua_State *L)
{
    LayerSet *s; Layer *l;
    parseSetKey(L, 2, s, l);
    if (l && l->isLog) return l;
    return l;
}
static int ll_getLogTextInfo(lua_State *L)
{
    // returns (totalContentHeight, currentScrollOffset, pageHeight, maxScrollOffset)
    // currentScrollOffset is <= 0 (0 = top), maxScrollOffset is negative.
    Layer *l = findLogLayer(L);
    if (!l) {
        lua_pushinteger(L, 0); lua_pushinteger(L, 0); lua_pushinteger(L, 0); lua_pushinteger(L, 0);
        return 4;
    }
    int total = G->logContentHeight(l);
    int page = (int)l->h;
    if (page < 1) page = 1;
    int maxScroll = total > page ? page - total : 0;
    if (!l->logInited) {
        // open the backlog at the newest line (bottom), like the original engine
        l->logInited = true;
        l->logStart = maxScroll;
    }
    int cur = l->logStart;
    if (cur > 0) cur = 0;
    if (cur < maxScroll) cur = maxScroll;
    l->logStart = cur;
    lua_pushinteger(L, total);
    lua_pushinteger(L, cur);
    lua_pushinteger(L, page);
    lua_pushinteger(L, maxScroll);
    return 4;
}
static int ll_setLogTextStart(lua_State *L)
{
    Layer *l = findLogLayer(L);
    int start = optInt(L, 4, 0);
    if (l) {
        int total = G->logContentHeight(l);
        int page = (int)l->h;
        if (page < 1) page = 1;
        int maxScroll = total > page ? page - total : 0;
        if (start > 0) start = 0;
        if (start < maxScroll) start = maxScroll;
        l->logStart = start;
    }
    return 0;
}
static int ll_logHitText(lua_State *L)
{
    // hitTestLogLayerText(setName, key, x, y) -> log line index or -1
    LayerSet *s; Layer *l;
    parseSetKey(L, 2, s, l);
    float x = (float)optNum(L, 4, 0), y = (float)optNum(L, 5, 0);
    int hit = -1;
    if (l && l->isLog && x >= l->x && x < l->x + l->w && y >= l->y && y < l->y + l->h) {
        auto rows = G->logRows(l);
        for (auto &r : rows) {
            if (y >= r.y && y < r.y + r.h) { hit = r.index; break; }
        }
    }
    G->logHitLine = hit;
    lua_pushinteger(L, hit);
    return 1;
}
static void ensureLogAtBottom(Layer *l)
{
    if (l->logInited) return;
    l->logInited = true;
    int total = G->logContentHeight(l);
    int page = (int)l->h;
    if (page < 1) page = 1;
    l->logStart = total > page ? page - total : 0;
}

// Newer AdvHD scripts (e.g. Great Deceiver) drive the backlog with a
// line-index based API instead of the older pixel-offset one.
static int ll_getLogTextDrawCount(lua_State *L)
{
    // getLogTextDrawCount(setName, key, startLine) -> number of rows on page
    Layer *l = findLogLayer(L);
    int count = 0;
    if (l && l->isLog) {
        ensureLogAtBottom(l);
        auto rows = G->logRows(l);
        float top = l->y, bottom = l->y + l->h;
        for (auto &r : rows) {
            if (r.y + r.h > top + 0.5f && r.y < bottom - 0.5f) ++count;
        }
    }
    lua_pushinteger(L, count);
    return 1;
}
static int ll_getLogTextLine(lua_State *L)
{
    // getLogTextLine(setName, key, a, b) -> totalLines, topVisibleLine
    Layer *l = findLogLayer(L);
    int total = 0, topIdx = 0;
    if (l && l->isLog) {
        ensureLogAtBottom(l);
        auto rows = G->logRows(l);
        total = (int)rows.size();
        float top = l->y;
        for (int i = 0; i < total; ++i) {
            topIdx = i;
            if (rows[i].y + rows[i].h > top + 0.5f) break;
        }
    }
    lua_pushinteger(L, total);
    lua_pushinteger(L, topIdx);
    return 2;
}
static int ll_getLogTextRect(lua_State *L)
{
    // getLogTextRect(setName, key, line, a, b, c) -> x, y, w, h
    Layer *l = findLogLayer(L);
    int want = optInt(L, 4, -1);
    float rx = 0, ry = 0, rw = 0, rh = 0;
    if (l && l->isLog) {
        ensureLogAtBottom(l);
        auto rows = G->logRows(l);
        if (want < 0) want = G->logHitLine;
        for (auto &r : rows) {
            if (r.index == want || (want < 0 && r.index == (rows.empty() ? -1 : rows[0].index))) {
                rx = r.x; ry = r.y; rw = r.w; rh = r.h;
                break;
            }
        }
    }
    lua_pushnumber(L, rx);
    lua_pushnumber(L, ry);
    lua_pushnumber(L, rw);
    lua_pushnumber(L, rh);
    return 4;
}
static int ll_getLogLineToIndex(lua_State *L)
{
    // getLogLineToIndex(setName, key, line) -> log line index
    Layer *l = findLogLayer(L);
    int line = optInt(L, 4, -1);
    if (l && l->isLog) {
        auto rows = G->logRows(l);
        if (line >= 0 && line < (int)rows.size()) line = rows[line].index;
        else line = -1;
    }
    lua_pushinteger(L, line);
    return 1;
}
static int ll_getLastTextPos(lua_State *L)
{
    // getLastTextPos(setName, key, a, b) -> x, y of the end of the text block
    LayerSet *s; Layer *l;
    parseSetKey(L, 2, s, l);
    float x = l ? l->x : 0, y = l ? l->y : 0;
    if (l && l->isText && !l->text.empty()) {
        int px = l->fontSize > 0 ? l->fontSize : 20;
        int wrapW = l->w >= 32.f ? (int)l->w : 1800;
        std::string last = l->text;
        size_t nl = last.find_last_of('\n');
        if (nl != std::string::npos) last = last.substr(nl + 1);
        TTF_Font *f = G->getFont(px);
        int tw = 0, th = 0;
        if (f) TTF_SizeUTF8(f, last.c_str(), &tw, &th);
        int lines = 1;
        for (char c : l->text) if (c == '\n') ++lines;
        x = l->x + (float)tw;
        y = l->y + (float)(lines * (px + 8));
    }
    lua_pushnumber(L, x);
    lua_pushnumber(L, y);
    return 2;
}
static int ll_pageUpLogText(lua_State *L)
{
    Layer *l = findLogLayer(L);
    if (l && l->isLog) {
        ensureLogAtBottom(l);
        auto rows = G->logRows(l);
        int count = 0;
        float top = l->y, bottom = l->y + l->h;
        for (auto &r : rows)
            if (r.y + r.h > top + 0.5f && r.y < bottom - 0.5f) ++count;
        if (count > 0) { lua_pushinteger(L, count); return 1; }
    }
    lua_pushinteger(L, G->logPageLines);
    return 1;
}
static int ll_onWheelMouseLogLayer(lua_State *L)
{
    Layer *l = findLogLayer(L);
    int delta = optInt(L, 4, 0);
    bool atEnd = false;
    if (l) {
        int total = G->logContentHeight(l);
        int page = (int)l->h;
        if (page < 1) page = 1;
        int maxScroll = total > page ? page - total : 0;
        int step = page / 3;
        if (step < 40) step = 40;
        int ns = l->logStart + delta * step;
        if (ns > 0) ns = 0;
        if (ns < maxScroll) ns = maxScroll;
        if (ns == l->logStart) atEnd = true;
        l->logStart = ns;
        if (maxScroll == 0) atEnd = true;
    }
    lua_pushboolean(L, atEnd);
    return 1;
}
static int ll_insertThumbnailLayer(lua_State *L)
{
    // insertThumbnailLayer(setName, key, filePath, flag)
    const char *setName = optStr(L, 2);
    const char *key = optStr(L, 3);
    const char *path = optStr(L, 4);
    LayerSet *s = G->ensureSet(setName);
    Layer *l = G->addLayer(s, key);
    l->type = LAYER_STD;
    // Save thumbnails are overwritten in place (<dataDir>/savedata/SaveNNN.png);
    // getFileTexture validates mtime+size instead of decoding again, so a
    // refreshed page reuses textures of unchanged slots and only reloads the
    // slot whose thumbnail was actually rewritten.
    int iw = 0, ih = 0;
    bool haveImg = false;
    if (path && path[0]) {
        long long sec = 0, nsec = 0, sz = 0;
        if (LuaUIImpl::statFileInfo(path, sec, nsec, sz)) {
            auto fi = G->fileTexInfo.find(path);
            if (fi != G->fileTexInfo.end() && fi->second.mtimeSec == sec && fi->second.mtimeNsec == nsec &&
                fi->second.size == sz && fi->second.w > 0 && fi->second.h > 0) {
                iw = fi->second.w;
                ih = fi->second.h;
                haveImg = true;
            } else {
                haveImg = LuaUIImpl::fileImageDims(path, iw, ih);
            }
        }
    }
    if (!haveImg || iw <= 0 || ih <= 0) {
        // no thumbnail file yet (empty slot): do not create a layer
        G->removeLayer(s, key);
        lua_pushboolean(L, 0);
        return 1;
    }
    // The native engine sizes save thumbnails according to the script suite's
    // slot layout (the placeholder PNA card art defines the frame; the script
    // only sets the layer position):
    //  - newer two-row toolbar suite (g_MenuMsgUseMenu2, e.g. Yukan / newer
    //    AdvHD2 titles): thumbnail fills the slot frame at 15% of the canvas
    //    (1920x1080 -> 288x162; 1280x720 -> 192x108).
    //  - older single-row suite (SLEEPLESS / Great Deceiver): 1/8 of the
    //    canvas (1920x1080 -> 240x135), with the date text right below it.
    float lw = 1920.f;
    lua_getglobal(L, "APP_INTERNAL_WIDTH");
    if (lua_isnumber(L, -1)) {
        float v = (float)lua_tonumber(L, -1);
        if (v >= 320.f) lw = v;
    }
    lua_pop(L, 1);
    float scale = 1.f / 8.f;
    lua_getglobal(L, "g_useNISFilter"); // present only in the newer suite
    bool twoMenu = !lua_isnil(L, -1);
    lua_pop(L, 1);
    if (twoMenu) scale = 0.15f;
    float thumbW = lw * scale, thumbH = thumbW * 9.f / 16.f;
    l->w = thumbW;
    l->h = thumbH;
    l->isThumbnail = true;
    SubLayer sub;
    sub.id = 0;
    sub.absPath = path;
    sub.defX = sub.x = 0;
    sub.defY = sub.y = 0;
    sub.defW = sub.w = thumbW;
    sub.defH = sub.h = thumbH;
    sub.visible = true;
    l->subs.push_back(std::move(sub));
    l->subIdx[0] = 0;
    lua_pushboolean(L, iw > 0);
    return 1;
}
static int ll_deleteThumbnail(lua_State *L)
{
    LayerSet *s; Layer *l;
    parseSetKey(L, 2, s, l);
    if (s) G->removeLayer(s, optStr(L, 3));
    return 0;
}
static int ll_insertPreviewLayer(lua_State *L)
{
    // insertPreviewLayer(setName, key, w, h, visible): a layer showing a
    // snapshot of the live screen, filled by RequestPreview(setName, key).
    const char *setName = optStr(L, 2);
    const char *key = optStr(L, 3);
    LayerSet *s = G->ensureSet(setName);
    Layer *l = G->addLayer(s, key);
    l->type = LAYER_STD;
    l->isPreview = true;
    l->w = (float)optNum(L, 4, 0);
    l->h = (float)optNum(L, 5, 0);
    l->visible = optBool(L, 6, true);
    // Native insertPreviewLayer captures the live base frame as soon as the
    // layer exists; scripts only call RequestPreview again to refresh (e.g.
    // after "Default").  Without this the config preview stays blank.
    l->previewRequested = true;
    G->previewCapturePending = true;
    if (G->logOn) G->log("insertPreviewLayer %s/%s %gx%g visible=%d", setName, key, l->w, l->h, (int)l->visible);
    lua_pushboolean(L, 1);
    return 1;
}
static int ll_insertLogPreviewLayer(lua_State *L)
{
    // insertLogPreviewLayer(setName, key, lineIndex, w, h, visible): backlog
    // hover scene thumbnail displaying the scene captured for log line index.
    const char *setName = optStr(L, 2);
    const char *key = optStr(L, 3);
    int line = optInt(L, 4, -1);
    LayerSet *s = G->ensureSet(setName);
    Layer *l = G->addLayer(s, key);
    l->type = LAYER_STD;
    l->isLogPreview = true;
    l->logPreviewLine = line;
    l->w = (float)optNum(L, 5, 0);
    l->h = (float)optNum(L, 6, 0);
    l->visible = optBool(L, 7, true);
    lua_pushboolean(L, 1);
    return 1;
}
static int ll_setCameraLayer(lua_State *L)
{
    // setCameraLayer(setName, key, flag): backlog text layer scrolls as a
    // camera-panned surface (our drawLog already offsets rows by logStart).
    LayerSet *s; Layer *l;
    parseSetKey(L, 2, s, l);
    if (l) l->cameraLayer = optBool(L, 4, true);
    return 0;
}
static int ll_setClipLayer(lua_State *L)
{
    // setClipLayer(setName, key, flag): clip the layer to its rect.
    LayerSet *s; Layer *l;
    parseSetKey(L, 2, s, l);
    if (l) l->clipLayer = optBool(L, 4, true);
    return 0;
}
static int ll_insertNullGeneric(lua_State *L)
{
    const char *setName = optStr(L, 2);
    const char *key = optStr(L, 3);
    LayerSet *s = G->ensureSet(setName);
    Layer *l = G->addLayer(s, key);
    l->type = LAYER_NULL;
    l->w = (float)optNum(L, 4, 0);
    l->h = (float)optNum(L, 5, 0);
    lua_pushboolean(L, 1);
    return 1;
}
static int ll_clearHitTestAll(lua_State *L)
{
    // clearHitTestAll(setName, key): drop hit-test flags of the given layer
    // (the scripts use it when hiding/removing a page without deleting it).
    LayerSet *s = nullptr;
    Layer *l = nullptr;
    if (!lua_isnoneornil(L, 2)) parseSetKey(L, 2, s, l);
    if (l) {
        for (auto &sub : l->subs) sub.hitTest = false;
    } else if (s) {
        for (auto &lp : s->layers)
            for (auto &sub : lp->subs) sub.hitTest = false;
    } else {
        for (auto &sp : G->sets) {
            for (auto &lp : sp->layers)
                for (auto &sub : lp->subs) sub.hitTest = false;
        }
    }
    return 0;
}
// Save thumbnails: scripts call insertThumbnailLayer(...) with only a file
// path and then position the layer; the native engine sizes the picture to
// match the slot art's image frame.  Find that frame from the sibling PNA
// layers in the same set (the placeholder/card model contains a sublayer whose
// positioned rect starts at the thumbnail's position), so no per-game size
// constant is needed.
static bool findThumbnailFrame(Layer *l, float &fw, float &fh)
{
    if (!G || !l) return false;
    LayerSet *home = nullptr;
    for (auto &sp : G->sets)
        for (auto &lp : sp->layers) if (lp.get() == l) { home = sp.get(); break; }
    if (!home) return false;
    bool found = false;
    float bestScore = 1e30f;
    for (auto &lp : home->layers) {
        Layer *c = lp.get();
        if (!c || c == l || (c->type != LAYER_PNA && c->type != LAYER_REF)) continue;
        for (auto &sb : c->subs) {
            if (sb.w < 32.f || sb.h < 16.f) continue;
            float sx = c->x + sb.x * c->sx;
            float sy = c->y + sb.y * c->sy;
            float dx = std::fabs(sx - l->x), dy = std::fabs(sy - l->y);
            if (dx > 2.f || dy > 2.f) continue;
            float ar = sb.w / sb.h;
            float arPenalty = std::fabs(ar - 16.f / 9.f);
            if (arPenalty > 0.25f) continue; // thumbnail frames are 16:9
            float score = dx + dy + arPenalty * 10.f;
            if (!found || score < bestScore) {
                found = true; bestScore = score;
                fw = sb.w; fh = sb.h;
            }
        }
    }
    return found;
}

static int ll_setParam(lua_State *L)
{
    // setParam(setName, key, param, a,b,c,d)
    LayerSet *s; Layer *l;
    parseSetKey(L, 2, s, l);
    int param = optInt(L, 4, -1);
    float a = (float)optNum(L, 5, 0), b = (float)optNum(L, 6, 0);
    float c = (float)optNum(L, 7, 0), d = (float)optNum(L, 8, 0);
    if (!l) return 0;
    switch (param) {
    case PARAM_POS:
        if (l->isThumbnail && (std::fabs(l->x - a) > 0.1f || std::fabs(l->y - b) > 0.1f))
            l->thumbFitted = false;
        l->x = a; l->y = b; break;
    case PARAM_SIZE: l->w = a; l->h = b; break;
    case PARAM_COLOR: l->color.r = a; l->color.g = b; l->color.b = c; l->color.a = d; break;
    case PARAM_SCALE: l->sx = a; l->sy = b; break;
    case PARAM_RECT: l->hasRect = (c > 0.5f && d > 0.5f); l->rect[0] = a; l->rect[1] = b; l->rect[2] = c; l->rect[3] = d; break;
    case PARAM_ROTATE: l->rot = a; break;
    default: break;
    }
    return 0;
}
static int ll_getParam(lua_State *L)
{
    LayerSet *s; Layer *l;
    parseSetKey(L, 2, s, l);
    int param = optInt(L, 4, -1);
    float a = (float)optNum(L, 5, 0), b = (float)optNum(L, 6, 0);
    float c = (float)optNum(L, 7, 0), d = (float)optNum(L, 8, 0);
    if (l) {
        switch (param) {
        case PARAM_POS: a = l->x; b = l->y; c = 0; d = 0; break;
        case PARAM_SIZE: a = l->w; b = l->h; c = 0; d = 0; break;
        case PARAM_COLOR: a = l->color.r; b = l->color.g; c = l->color.b; d = l->color.a; break;
        case PARAM_SCALE: a = l->sx; b = l->sy; c = 1; d = 0; break;
        case PARAM_RECT: if (l->hasRect) { a = l->rect[0]; b = l->rect[1]; c = l->rect[2]; d = l->rect[3]; } else { a = b = c = d = 0; } break;
        case PARAM_ROTATE: a = l->rot; break;
        default: break;
        }
    }
    lua_pushnumber(L, a);
    lua_pushnumber(L, b);
    lua_pushnumber(L, c);
    lua_pushnumber(L, d);
    return 4;
}
static int ll_setVisible(lua_State *L)
{
    LayerSet *s; Layer *l;
    parseSetKey(L, 2, s, l);
    if (l) l->visible = optBool(L, 4, true);
    return 0;
}
static int ll_isVisible(lua_State *L)
{
    LayerSet *s; Layer *l;
    parseSetKey(L, 2, s, l);
    lua_pushboolean(L, l && l->visible);
    return 1;
}
static int ll_setParent(lua_State *L)
{
    LayerSet *s; Layer *l;
    parseSetKey(L, 2, s, l);
    if (l) l->parent = optStr(L, 4);
    return 0;
}
static int ll_forwardLayerOrder(lua_State *L)
{
    LayerSet *s; Layer *l;
    parseSetKey(L, 2, s, l);
    const char *refKey = optStr(L, 4);
    if (!l || !s) return 0;
    Layer *ref = G->findLayer(s, refKey);
    auto findIdx = [&](Layer *x) -> int {
        for (int i = 0; i < (int)s->layers.size(); ++i) if (s->layers[i].get() == x) return i;
        return -1;
    };
    int li = findIdx(l);
    if (li < 0) return 0;
    auto up = std::move(s->layers[li]);
    s->layers.erase(s->layers.begin() + li);
    int ri = ref ? findIdx(ref) : -1;
    if (ri < 0) {
        s->layers.push_back(std::move(up));
    } else {
        s->layers.insert(s->layers.begin() + ri + 1, std::move(up));
    }
    return 0;
}
static int ll_swapLayerOrder(lua_State *L)
{
    LayerSet *s; Layer *l1;
    parseSetKey(L, 2, s, l1);
    Layer *l2 = G->findLayer(s, optStr(L, 4));
    if (!s || !l1 || !l2) return 0;
    for (int i = 0; i < (int)s->layers.size(); ++i) {
        if (s->layers[i].get() == l1) {
            for (int j = 0; j < (int)s->layers.size(); ++j) {
                if (s->layers[j].get() == l2) {
                    std::swap(s->layers[i], s->layers[j]);
                    return 0;
                }
            }
        }
    }
    return 0;
}
static int ll_getCursorPos(lua_State *L)
{
    // getCursorPos(setName, x, y, flag) -> subId+1 or 0
    const char *setName = optStr(L, 2);
    float x = (float)optNum(L, 3, 0);
    float y = (float)optNum(L, 4, 0);
    LayerSet *s = G->getSet(setName);
    int hit = G->hitTestSet(s, x, y);
    lua_pushinteger(L, hit + 1);
    return 1;
}
static int ll_setOverlaySet(lua_State *L)
{
    G->overlaySet = optStr(L, 2);
    return 0;
}
static int ll_setForceBG(lua_State *L)
{
    return 0;
}
static int ll_setSnap(lua_State *L)
{
    const char *name = optStr(L, 2);
    bool on = optBool(L, 3, true);
    if (on) G->snaps.insert(name);
    else G->snaps.erase(name);
    return 0;
}
static int ll_copySnap(lua_State *L)
{
    const char *dst = optStr(L, 2);
    const char *src = optStr(L, 3);
    if (G->snaps.count(src)) G->snaps.insert(dst);
    return 0;
}
static int ll_rtSnap(lua_State *L)
{
    return 0;
}
static int ll_removeSnap(lua_State *L)
{
    G->snaps.erase(optStr(L, 2));
    return 0;
}
static int ll_startTransition(lua_State *L)
{
    // startTransition(setName, mode, dir, durMs, rate, type, cb)
    const char *setName = optStr(L, 2);
    LayerSet *s = G->getSet(setName);
    if (!s) return 0;
    int mode = optInt(L, 3, 0);
    int dir = optInt(L, 4, 0);
    double dur = optNum(L, 5, 0);
    int type = optInt(L, 7, TRANS_NORMAL);
    Transition &t = s->trans;
    t.active = true;
    t.mode = mode;
    t.dir = dir;
    t.type = type;
    t.erase = (type == TRANS_ERASE);
    t.dur = std::max(0.0, dur / 1000.0);
    t.t0 = G->now;
    t.alpha = t.erase ? 1.f : 0.f;
    if (t.dur <= 0.0) {
        t.active = false;
        t.alpha = t.erase ? 0.f : 1.f;
    }
    return 0;
}
static int ll_isTransition(lua_State *L)
{
    const char *setName = optStr(L, 2);
    LayerSet *s = G->getSet(setName);
    lua_pushboolean(L, s && s->trans.active);
    return 1;
}
static int ll_isEffect(lua_State *L)
{
    // isEffect(setName, effectName?) -> bool
    const char *setName = optStr(L, 2);
    const char *key = lua_isnoneornil(L, 3) ? nullptr : optStr(L, 3);
    LayerSet *s = G->getSet(setName);
    bool any = false;
    if (s) {
        for (auto &lp : s->layers) {
            Layer *l = lp.get();
            for (auto &e : l->effects) {
                if (!e.active) continue;
                if (!key || e.name == key || l->key == key || l->key.rfind(key, 0) == 0) any = true;
            }
            for (auto &sub : l->subs)
                for (auto &e : sub.effects) {
                    if (!e.active) continue;
                    if (!key || e.name == key || l->key == key || l->key.rfind(key, 0) == 0) any = true;
                }
        }
    }
    lua_pushboolean(L, any);
    return 1;
}
static void addEffect(std::vector<Effect> &list, lua_State *L, int base)
{
    // args at base.. : name, type, dx, dy, dz, dw, mode, dur, delay, extra
    Effect e;
    e.name = optStr(L, base);
    e.type = optInt(L, base + 1, 0);
    e.d[0] = (float)optNum(L, base + 2, 0);
    e.d[1] = (float)optNum(L, base + 3, 0);
    e.d[2] = (float)optNum(L, base + 4, 0);
    e.d[3] = (float)optNum(L, base + 5, 0);
    e.mode = optInt(L, base + 6, 0);
    e.dur = optNum(L, base + 7, 0) / 1000.0;   // script durations are milliseconds
    e.delay = optNum(L, base + 8, 0) / 1000.0;
    e.extra = optInt(L, base + 9, 0);
    // Same-name *same-type* effects can be either:
    //  - a redefinition of a previously used effect (consumed/started/active or
    //    identical parameters) -> replace it, or
    //  - a follow-up keyframe of a multi-stage animation defined back-to-back
    //    before startEffect (e.g. DialogDisp: +0.15 scale for 200ms then
    //    -0.15 for 50ms) -> keep as a queued stage so it plays after the
    //    previous stage instead of being overwritten.
    for (auto &old : list) {
        if (old.name == e.name && old.type == e.type) {
            bool same = old.mode == e.mode && old.dur == e.dur && old.delay == e.delay &&
                        old.d[0] == e.d[0] && old.d[1] == e.d[1] && old.d[2] == e.d[2] && old.d[3] == e.d[3];
            if (same || old.started || old.active) { old = e; return; }
        }
    }
    list.push_back(e);
}
static int ll_setEffect(lua_State *L)
{
    // setEffect(setName, key, name, type, dx..dw, mode, dur, delay, extra)
    LayerSet *s; Layer *l;
    parseSetKey(L, 2, s, l);
    if (l) addEffect(l->effects, L, 4);
    return 0;
}
static void addSubLayerEffect(std::vector<Effect> &list, lua_State *L)
{
    // setSubLayerEffect(setName, key, name, subId, type, dx..dw, mode, dur, delay, extra)
    Effect e;
    e.name = optStr(L, 4);
    e.type = optInt(L, 6, 0);
    e.d[0] = (float)optNum(L, 7, 0);
    e.d[1] = (float)optNum(L, 8, 0);
    e.d[2] = (float)optNum(L, 9, 0);
    e.d[3] = (float)optNum(L, 10, 0);
    e.mode = optInt(L, 11, 0);
    e.dur = optNum(L, 12, 0) / 1000.0;
    e.delay = optNum(L, 13, 0) / 1000.0;
    e.extra = optInt(L, 14, 0);
    for (auto &old : list) {
        if (old.name == e.name && old.type == e.type) {
            bool same = old.mode == e.mode && old.dur == e.dur && old.delay == e.delay &&
                        old.d[0] == e.d[0] && old.d[1] == e.d[1] && old.d[2] == e.d[2] && old.d[3] == e.d[3];
            if (same || old.started || old.active) { old = e; return; }
        }
    }
    list.push_back(e);
}
static int ll_setSubLayerEffect(lua_State *L)
{
    // setSubLayerEffect(setName, key, name, subId, type, dx..dw, mode, dur, delay, extra)
    LayerSet *s; Layer *l;
    parseSetKey(L, 2, s, l);
    int subId = optInt(L, 5, -1);
    SubLayer *sub = G->findSub(l, subId);
    if (sub) addSubLayerEffect(sub->effects, L);
    return 0;
}
static void startEffects(std::vector<Effect> &list, const char *name)
{
    for (auto &e : list) {
        if (name && name[0] && e.name != name) continue;
        if (e.active || e.consumed) continue;
        // Multi-stage tracks of the same name+type play in definition order:
        // only start the first pending stage, later ones are chained when it
        // finishes (see tickEffects).
        bool earlierPending = false;
        for (auto &p : list) {
            if (&p == &e) break;
            if (p.name == e.name && p.type == e.type && !p.consumed) { earlierPending = true; break; }
        }
        if (earlierPending) continue;
        e.active = true;
        e.started = true;
        e.haveBase = false;
        e.t0 = G->now;
    }
}
static void cancelEffects(std::vector<Effect> &list, const char *name)
{
    for (auto &e : list) {
        if (name && name[0] && e.name != name) continue;
        e.active = false;
        e.started = false;
        e.haveBase = false;
    }
}
static int ll_startEffect(lua_State *L)
{
    LayerSet *s; Layer *l;
    parseSetKey(L, 2, s, l);
    const char *name = optStr(L, 4);
    if (l) startEffects(l->effects, name);
    return 0;
}
static int ll_cancelEffect(lua_State *L)
{
    LayerSet *s; Layer *l;
    parseSetKey(L, 2, s, l);
    const char *name = optStr(L, 4);
    if (l) cancelEffects(l->effects, name);
    return 0;
}
static int ll_startSubLayerEffect(lua_State *L)
{
    LayerSet *s; Layer *l;
    parseSetKey(L, 2, s, l);
    const char *name = optStr(L, 4);
    int subId = optInt(L, 5, -1);
    SubLayer *sub = G->findSub(l, subId);
    if (sub) startEffects(sub->effects, name);
    return 0;
}
static int ll_cancelSubLayerEffect(lua_State *L)
{
    LayerSet *s; Layer *l;
    parseSetKey(L, 2, s, l);
    const char *name = optStr(L, 4);
    int subId = optInt(L, 5, -1);
    SubLayer *sub = G->findSub(l, subId);
    if (sub) cancelEffects(sub->effects, name);
    return 0;
}
static bool isUtf8Cont(unsigned char c) { return (c & 0xC0) == 0x80; }
static int utf8CodepointCount(const std::string &s)
{
    int n = 0;
    for (size_t i = 0; i < s.size(); ++i)
        if (!isUtf8Cont((unsigned char)s[i])) ++n;
    return n;
}
// messageLength(setName, text): number of drawable characters (the native
// engine returns the rendered text length; used by the config auto-mode
// preview timer together with getAutoWaitTime()).
static int ll_messageLength(lua_State *L)
{
    std::string raw = optStr(L, 3, "");
    // strip AdvHD markup tokens (%XSnn, %XE ...) just like the text renderer
    std::string clean;
    for (size_t i = 0; i < raw.size();) {
        if (raw[i] == '%' && i + 1 < raw.size()) {
            char c = raw[i + 1];
            if (c == 'X' && i + 2 < raw.size()) {
                char t = raw[i + 2];
                if (t == 'S') {
                    size_t j = i + 3;
                    while (j < raw.size() && raw[j] >= '0' && raw[j] <= '9') ++j;
                    i = j;
                    continue;
                } else if (t == 'E' || t == 'C' || t == 'L' || t == 'R' || t == 'G' || t == 'K') {
                    i += 3;
                    continue;
                }
            }
            if (c == 'C' || c == 'L' || c == 'R') { i += 2; continue; }
        }
        clean.push_back(raw[i++]);
    }
    lua_pushinteger(L, utf8CodepointCount(clean));
    return 1;
}
// insertCommandLineLayer(setName, key, fontName, x, y, mL,mT,mR,mB, lineMargin, flag, maxLen, password)
static int ll_insertCommandLineLayer(lua_State *L)
{
    const char *setName = optStr(L, 2);
    const char *key = optStr(L, 3);
    LayerSet *s = G->ensureSet(setName);
    Layer *l = G->addLayer(s, key);
    l->type = LAYER_TEXT;
    l->isText = true;
    l->fontName = optStr(L, 4);
    l->x = (float)optNum(L, 5, 0);
    l->y = (float)optNum(L, 6, 0);
    l->fontSize = 32;
    l->textScale = 1.f;
    l->textMargin = (float)optNum(L, 11, 0.f);
    l->w = 0.f;
    l->h = 0.f;
    l->visible = true;
    G->cmdLinePassword = optBool(L, 13, false);
    lua_pushboolean(L, 1);
    return 1;
}
// focusCommandLine(setName, key, maxLength, showCaret)
static int ll_focusCommandLine(lua_State *L)
{
    LayerSet *s; Layer *l;
    parseSetKey(L, 2, s, l);
    G->cmdLineSet = optStr(L, 2);
    G->cmdLineKey = optStr(L, 3);
    G->cmdLineMax = optInt(L, 4, 0);
    if (l) {
        if (l->text.empty()) G->cmdLineText.clear();
        else G->cmdLineText = l->text;
    }
    G->cmdLineActive = true;
    return 0;
}
// getIMStatus(setName, key, ...) -> (imeEnabled, inputMode, caps, kana)
static int ll_getIMStatus(lua_State *L)
{
    lua_pushboolean(L, 0);
    lua_pushinteger(L, 0);
    lua_pushboolean(L, 0);
    lua_pushboolean(L, 0);
    return 4;
}
// getCenterPos(setName, key, flag, dx, dy) -> (hasCenter, cx, cy)
static int ll_getCenterPos(lua_State *L)
{
    LayerSet *s; Layer *l;
    parseSetKey(L, 2, s, l);
    if (l && l->type == LAYER_EMOTE && l->w > 0 && l->h > 0) {
        lua_pushboolean(L, 1);
        lua_pushnumber(L, l->w * 0.5f + (float)optNum(L, 6, 0));
        lua_pushnumber(L, l->h * 0.5f + (float)optNum(L, 7, 0));
        return 3;
    }
    lua_pushboolean(L, 0);
    lua_pushnumber(L, 0);
    lua_pushnumber(L, 0);
    return 3;
}
// hitTestTextLayerTips(setName, key, x, y) -> tip index or -1
static int ll_hitTestTextLayerTips(lua_State *L)
{
    // Tips are optional script content that isn't populated in the supported
    // suites; native returns -1 when no tip glyph is under the cursor.
    lua_pushinteger(L, -1);
    return 1;
}
static int ll_isMosaic(lua_State *L)
{
    lua_pushboolean(L, 0);
    return 1;
}
static int ll_setText(lua_State *L);
static int ll_effectText(lua_State *L)
{
    // Same text setup as setText; native animates the reveal and invokes the
    // script's onMessageOutEnd(setName) when the text is fully shown.
    ll_setText(L);
    const char *setName = optStr(L, 2);
    if (setName && setName[0]) G->pendingMessageOutEnds.push_back(setName);
    return 0;
}
static int ll_setText(lua_State *L)
{
    // setText(setName, key, text, fontName, size, frame, a7, a8, color, edgeColor, scale, a12, a13)
    // Many scripts call setText(set, key, text) on already styled layers (save
    // page summaries, dates, toolbar labels) omitting font/size/colour.  Those
    // optional arguments must keep the existing style (from fi_add() or an
    // earlier setText) instead of resetting to a hard-coded 32 px / white.
    LayerSet *s; Layer *l;
    parseSetKey(L, 2, s, l);
    if (!l) return 0;
    l->text = optStr(L, 4);
    if (!lua_isnoneornil(L, 5)) {
        l->fontName = optStr(L, 5);
        l->textStyled = true;
    }
    if (!lua_isnoneornil(L, 6)) {
        int sz = optInt(L, 6, 0);
        if (sz > 0) { l->fontSize = sz; l->textStyled = true; }
    }
    if (!lua_isnoneornil(L, 7)) l->textFrame = optInt(L, 7, l->textFrame);
    if (l->fontSize <= 0) l->fontSize = 20;
    auto packColor = [](const float c[4]) -> uint32_t {
        auto b = [](float v) -> uint32_t {
            int x = (int)std::lround(std::max(0.f, std::min(1.f, v)) * 255.f);
            return (uint32_t)x;
        };
        return (b(c[0]) << 24) | (b(c[1]) << 16) | (b(c[2]) << 8) | b(c[3]);
    };
    // script signature: (setName, key, text, fontName, size, frame, a7, a8, color, edgeColor, scale, a12, a13)
    auto getColor = [&](int idx, float out[4]) {
        if (lua_istable(L, idx)) {
            // possibly color table {normal=.., normalEdge=..} or {r,g,b,a}
            lua_getfield(L, idx, "normal");
            if (lua_isnumber(L, -1)) {
                uint32_t c = (uint32_t)lua_tointeger(L, -1);
                lua_pop(L, 1);
                out[0] = ((c >> 24) & 0xFF) / 255.f;
                out[1] = ((c >> 16) & 0xFF) / 255.f;
                out[2] = ((c >> 8) & 0xFF) / 255.f;
                out[3] = (c & 0xFF) / 255.f;
                return;
            }
            lua_pop(L, 1);
            lua_rawgeti(L, idx, 1);
            if (lua_isnumber(L, -1)) {
                out[0] = (float)lua_tonumber(L, -1); lua_pop(L, 1);
                lua_rawgeti(L, idx, 2); out[1] = (float)lua_tonumber(L, -1); lua_pop(L, 1);
                lua_rawgeti(L, idx, 3); out[2] = (float)lua_tonumber(L, -1); lua_pop(L, 1);
                lua_rawgeti(L, idx, 4); out[3] = (float)lua_tonumber(L, -1); lua_pop(L, 1);
            } else lua_pop(L, 1);
            return;
        }
        if (!lua_isnumber(L, idx)) return;
        double v = lua_tonumber(L, idx);
        if (v > 1.5) {
            uint32_t c = (uint32_t)(long long)v;
            out[0] = ((c >> 24) & 0xFF) / 255.f;
            out[1] = ((c >> 16) & 0xFF) / 255.f;
            out[2] = ((c >> 8) & 0xFF) / 255.f;
            out[3] = (c & 0xFF) / 255.f;
        } else {
            out[0] = out[1] = out[2] = (float)v;
            out[3] = 1.f;
        }
    };
    if (!lua_isnoneornil(L, 9)) {
        getColor(9, l->textColor);
        l->textARGB = packColor(l->textColor);
        l->textHasColor = true;
        l->textStyled = true;
    }
    if (!lua_isnoneornil(L, 10)) {
        if (lua_isnumber(L, 10) && lua_tointeger(L, 10) > 1) {
            l->edgeARGB = (uint32_t)lua_tointeger(L, 10);
            l->textEdge[0] = ((l->edgeARGB >> 24) & 0xFF) / 255.f;
            l->textEdge[1] = ((l->edgeARGB >> 16) & 0xFF) / 255.f;
            l->textEdge[2] = ((l->edgeARGB >> 8) & 0xFF) / 255.f;
            l->textEdge[3] = (l->edgeARGB & 0xFF) / 255.f;
        } else {
            l->edgeARGB = 0x000000FF;
            l->textEdge[0] = l->textEdge[1] = l->textEdge[2] = 0.f;
            l->textEdge[3] = 1.f;
        }
        l->textStyled = true;
    }
    if (!lua_isnoneornil(L, 11)) {
        double sc = lua_tonumber(L, 11);
        if (sc > 0) l->textScale = (float)sc;
    }
    return 0;
}
static int ll_clearText(lua_State *L)
{
    LayerSet *s; Layer *l;
    parseSetKey(L, 2, s, l);
    if (l) l->text.clear();
    return 0;
}
static int ll_updateTextColor(lua_State *L)
{
    // Invalidate cached text textures for this layer (changeColor updates the
    // layer colour directly; this makes the next draw pick it up).
    LayerSet *s; Layer *l;
    parseSetKey(L, 2, s, l);
    if (!l) return 0;
    std::string prefix = l->key + "|";
    for (auto it = G->textTex.begin(); it != G->textTex.end();) {
        if (it->first.rfind(prefix, 0) == 0) {
            if (it->second) SDL_DestroyTexture(it->second);
            it = G->textTex.erase(it);
        } else ++it;
    }
    return 0;
}
static int ll_setBlurCount(lua_State *L)
{
    // setBlurCount(setName, key, count): blur the layer's text (choice highlight)
    LayerSet *s; Layer *l;
    parseSetKey(L, 2, s, l);
    if (!l) return 0;
    int n = optInt(L, 4, 0);
    l->blurCount = n > 0 ? n : 0;
    return 0;
}
static int ll_noop(lua_State *L)
{
    if (G && G->logOn) {
        lua_Debug ar;
        const char *nm = "?";
        if (lua_getstack(L, 0, &ar) && lua_getinfo(L, "n", &ar) && ar.name) nm = ar.name;
        G->log("NOOP %s", nm);
    }
    return 0;
}
// Keyframe animation recovered from the native engine (AdvHD_CN.exe
// Layer::setAnimation / startAnimation):
//   setAnimation(set, key, name, frame, time, flag):
//     appends {frame, time, flag} to the named track; keys are sorted by time.
//   startAnimation(set, key, name, speed, a, b):
//     starts playback at the current time; speed is a percentage (100 normal).
//     While playing, the layer shows the sublayer/frame of the last key whose
//     time <= elapsed, i.e. PNA record index == frame.
//   getAnimationState()/isAnimation(): true while playing, false once the last
//   key is reached (or the animation was never started).
static int ll_setAnimation(lua_State *L)
{
    LayerSet *s; Layer *l;
    parseSetKey(L, 2, s, l);
    if (!l) return 0;
    const char *name = optStr(L, 4);
    AnimKey k;
    k.frame = (float)optInt(L, 5, 0);
    k.time = (float)optNum(L, 6, 0);
    k.flag = optInt(L, 7, 0);
    auto &keys = l->animDefs[name];
    keys.push_back(k);
    std::sort(keys.begin(), keys.end(), [](const AnimKey &a, const AnimKey &b) { return a.time < b.time; });
    return 0;
}
static int ll_startAnimation(lua_State *L)
{
    LayerSet *s; Layer *l;
    parseSetKey(L, 2, s, l);
    if (!l) return 0;
    const char *name = optStr(L, 4);
    if (!l->animDefs.count(name)) return 0;
    l->animPlaying[name] = G->now;
    float speed = (float)optNum(L, 5, 100);
    l->animSpeed[name] = speed > 0.f ? speed / 100.f : 1.f;
    // apply the first frame immediately (t = 0)
    auto &keys = l->animDefs[name];
    if (!keys.empty()) {
        int f = (int)keys.front().frame;
        if (l->pna && l->subs.size() > 1 && l->subIdx.count(f)) {
            for (auto &sub : l->subs) sub.visible = (sub.id == f);
        }
    }
    return 0;
}
static int ll_stopAnimation(lua_State *L)
{
    LayerSet *s; Layer *l;
    parseSetKey(L, 2, s, l);
    if (!l) return 0;
    const char *name = optStr(L, 4);
    l->animPlaying.erase(name);
    l->animSpeed.erase(name);
    return 0;
}
static int ll_isAnimation(lua_State *L)
{
    LayerSet *s; Layer *l;
    parseSetKey(L, 2, s, l);
    bool playing = l && l->animPlaying.find(optStr(L, 4)) != l->animPlaying.end();
    lua_pushboolean(L, playing);
    return 1;
}
static int ll_getAnimationState(lua_State *L)
{
    LayerSet *s; Layer *l;
    parseSetKey(L, 2, s, l);
    const char *name = optStr(L, 4);
    if (!l) { lua_pushboolean(L, 0); return 1; }
    auto it = l->animPlaying.find(name);
    if (it == l->animPlaying.end()) { lua_pushboolean(L, 0); return 1; }
    auto dit = l->animDefs.find(name);
    if (dit != l->animDefs.end() && !dit->second.empty()) {
        float sp = 1.f;
        auto sit = l->animSpeed.find(name);
        if (sit != l->animSpeed.end()) sp = sit->second;
        double elapsed = (G->now - it->second) * sp;
        const auto &keys = dit->second;
        if (keys.back().flag == 0 && elapsed >= keys.back().time + 1e-4) {
            l->animPlaying.erase(it);
            l->animSpeed.erase(name);
            lua_pushboolean(L, 0);
            return 1;
        }
    }
    lua_pushboolean(L, 1);
    return 1;
}
static int ll_getLayerSize(lua_State *L)
{
    LayerSet *s; Layer *l;
    parseSetKey(L, 2, s, l);
    lua_pushnumber(L, l ? l->w : 0.f);
    lua_pushnumber(L, l ? l->h : 0.f);
    return 2;
}
static int ll_stopLogVoice(lua_State *L)
{
    if (G->cb.onSoundStop) G->cb.onSoundStop("voice", "voice");
    return 0;
}
static int ll_getScreenAspect(lua_State *L)
{
    // returns (aspectW, aspectH, screenW, screenH) for the current window
    // (borderless fullscreen: desktop resolution).  The config System page
    // uses this to draw the wide-screen preview for each zoom mode.
    int w = 1920, h = 1080;
    if (G && G->ren) {
        bool got = false;
        if (SDL_Window *win = SDL_RenderGetWindow(G->ren)) {
            SDL_GetWindowSize(win, &w, &h);
            got = (w > 0 && h > 0);
        }
        if (!got) SDL_GetRendererOutputSize(G->ren, &w, &h);
    }
    if (w < 1) w = 1;
    if (h < 1) h = 1;
    int aw = w, ah = h;
    int a = w, b = h;
    while (b) { int t = a % b; a = b; b = t; }
    if (a > 0) { aw = w / a; ah = h / a; }
    if (std::fabs((double)w / (double)h - 16.0 / 9.0) < 0.012) { aw = 16; ah = 9; }
    lua_pushnumber(L, aw);
    lua_pushnumber(L, ah);
    lua_pushnumber(L, w);
    lua_pushnumber(L, h);
    return 4;
}
static int ll_noopTrue(lua_State *L)
{
    lua_pushboolean(L, 1);
    return 1;
}
static int ll_noop0(lua_State *L)
{
    if (G && G->logOn) {
        lua_Debug ar;
        const char *nm = "?";
        if (lua_getstack(L, 0, &ar) && lua_getinfo(L, "n", &ar) && ar.name) nm = ar.name;
        G->log("NOOP %s", nm);
    }
    lua_pushnumber(L, 0);
    return 1;
}

// ---------------------------------------------------------------------------
// rendering helpers
// ---------------------------------------------------------------------------
TTF_Font *LuaUIImpl::getFont(int px)
{
    if (px < 6) px = 6;
    auto it = fonts.find(px);
    if (it != fonts.end()) return it->second;
    TTF_Font *f = TTF_OpenFont(fontPath.c_str(), px);
    fonts[px] = f;
    return f;
}

// strip AdvHD markup tokens like %XS64, %XE, %LC (kept as one helper so the
// fill and outline passes always render identical glyph runs)
static std::string cleanTextForRender(const std::string &raw)
{
    std::string clean;
    for (size_t i = 0; i < raw.size();) {
        if (raw[i] == '%' && i + 1 < raw.size()) {
            char c = raw[i + 1];
            if (c == 'X' && i + 2 < raw.size()) {
                char t = raw[i + 2];
                if (t == 'S') {
                    size_t j = i + 3;
                    while (j < raw.size() && raw[j] >= '0' && raw[j] <= '9') ++j;
                    i = j;
                    continue;
                } else if (t == 'E' || t == 'C' || t == 'L' || t == 'R' || t == 'G' || t == 'K') {
                    i += 3;
                    continue;
                }
            }
            if (c == 'C' || c == 'L' || c == 'R') { i += 2; continue; }
        }
        clean.push_back(raw[i++]);
    }
    return clean;
}

SDL_Texture *LuaUIImpl::renderTextTexture(const std::string &raw, int px, uint32_t rgba, int wrapW)
{
    std::string clean = cleanTextForRender(res ? res->applyCharSub(raw) : raw);
    if (clean.empty()) return nullptr;
    int pxR = std::max(6, (int)std::lround(px * renderScale));
    TTF_Font *f = getFont(pxR);
    if (!f) return nullptr;
    SDL_Color col;
    col.r = (rgba >> 24) & 0xFF;
    col.g = (rgba >> 16) & 0xFF;
    col.b = (rgba >> 8) & 0xFF;
    col.a = rgba & 0xFF;
    if (col.a == 0) col.a = 255;
    if (wrapW < 32) wrapW = 1800;
    int wrapR = std::max(32, (int)std::lround(wrapW * renderScale));
    SDL_Surface *surf = TTF_RenderUTF8_Blended_Wrapped(f, clean.c_str(), col, wrapR);
    if (!surf) return nullptr;
    SDL_Texture *t = SDL_CreateTextureFromSurface(ren, surf);
    SDL_FreeSurface(surf);
    if (t) {
        SDL_SetTextureBlendMode(t, SDL_BLENDMODE_BLEND);
        SDL_SetTextureScaleMode(t, SDL_SCALEMODE_LINEAR);
    }
    return t;
}

// Glyph outline surface built from a mask rendered with the *same* layout as
// the fill pass.  TTF_SetFontOutline() changes glyph advances / wrapping, so
// rendering the edge pass with SDL_ttf's own outline produced different line
// breaks from the fill pass and the outline drifted across wrapped lines (the
// "shadow rectangles" artifact).  Instead render the text normally (white),
// dilate its alpha into the edge colour and pad by `outline` pixels; callers
// draw it at (dst - outline, dst - outline) exactly like before.
static SDL_Surface *renderOutlineSurface(TTF_Font *f, const std::string &clean, int wrapW,
                                         uint32_t rgba, int outline)
{
    if (!f || clean.empty()) return nullptr;
    int er = (rgba >> 24) & 0xFF, eg = (rgba >> 16) & 0xFF, eb = (rgba >> 8) & 0xFF, ea = rgba & 0xFF;
    if (ea == 0) ea = 255;
    if (wrapW < 32) wrapW = 1800;
    SDL_Color white{255, 255, 255, 255};
    SDL_Surface *maskRaw = TTF_RenderUTF8_Blended_Wrapped(f, clean.c_str(), white, wrapW);
    if (!maskRaw) return nullptr;
    SDL_Surface *mask = SDL_ConvertSurfaceFormat(maskRaw, SDL_PIXELFORMAT_ABGR8888, 0);
    SDL_FreeSurface(maskRaw);
    if (!mask) return nullptr;
    int o = outline;
    int W = mask->w, H = mask->h;
    SDL_Surface *edge = SDL_CreateRGBSurfaceWithFormat(0, W + 2 * o, H + 2 * o, 32, SDL_PIXELFORMAT_ABGR8888);
    if (!edge) { SDL_FreeSurface(mask); return nullptr; }
    SDL_LockSurface(edge);
    SDL_LockSurface(mask);
    memset(edge->pixels, 0, (size_t)edge->pitch * (size_t)edge->h);
    const Uint8 *mp = (const Uint8 *)mask->pixels;
    Uint8 *ep = (Uint8 *)edge->pixels;
    int r2max = o * o + o;
    for (int y = 0; y < H; ++y) {
        const Uint8 *mrow = mp + (size_t)y * mask->pitch;
        for (int x = 0; x < W; ++x) {
            Uint8 a = mrow[(size_t)x * 4 + 3];
            if (!a) continue;
            int a2 = (int)a * ea / 255;
            for (int dy = -o; dy <= o; ++dy) {
                int ty = y + o + dy;
                if (ty < 0 || ty >= edge->h) continue;
                Uint8 *erow = ep + (size_t)ty * edge->pitch;
                for (int dx = -o; dx <= o; ++dx) {
                    if (dx * dx + dy * dy > r2max) continue;
                    int tx = x + o + dx;
                    if (tx < 0 || tx >= edge->w) continue;
                    Uint8 *tp = erow + (size_t)tx * 4;
                    tp[0] = (Uint8)er; tp[1] = (Uint8)eg; tp[2] = (Uint8)eb;
                    if (a2 > tp[3]) tp[3] = (Uint8)a2;
                }
            }
        }
    }
    SDL_UnlockSurface(mask);
    SDL_UnlockSurface(edge);
    SDL_FreeSurface(mask);
    return edge;
}

SDL_Texture *LuaUIImpl::renderTextTextureOutlined(const std::string &raw, int px, uint32_t rgba, int wrapW, int outline)
{
    std::string clean = cleanTextForRender(res ? res->applyCharSub(raw) : raw);
    if (clean.empty()) return nullptr;
    int pxR = std::max(6, (int)std::lround(px * renderScale));
    TTF_Font *f = getFont(pxR);
    if (!f) return nullptr;
    int wrapR = std::max(32, (int)std::lround((wrapW < 32 ? 1800 : wrapW) * renderScale));
    int outR = std::max(1, (int)std::lround(outline * renderScale));
    SDL_Surface *surf = renderOutlineSurface(f, clean, wrapR, rgba, outR);
    if (!surf) return nullptr;
    SDL_Texture *t = SDL_CreateTextureFromSurface(ren, surf);
    SDL_FreeSurface(surf);
    if (t) {
        SDL_SetTextureBlendMode(t, SDL_BLENDMODE_BLEND);
        SDL_SetTextureScaleMode(t, SDL_SCALEMODE_LINEAR);
    }
    return t;
}

// Separable box blur on an RGBA32 surface (premultiplied alpha so glyph
// edges do not darken).
static void blurSurfaceRGBA32(SDL_Surface *s, int radius)
{
    if (!s || radius <= 0) return;
    int w = s->w, h = s->h;
    if (w <= 0 || h <= 0) return;
    std::vector<float> tmp((size_t)w * h * 4), out((size_t)w * h * 4);
    const uint8_t *src = (const uint8_t *)s->pixels;
    for (int y = 0; y < h; ++y) {
        const uint8_t *row = src + (size_t)y * s->pitch;
        for (int x = 0; x < w; ++x) {
            const uint8_t *px = row + x * 4;
            float a = px[3] / 255.f;
            float *o = &tmp[((size_t)y * w + x) * 4];
            o[0] = px[0] * a; o[1] = px[1] * a; o[2] = px[2] * a; o[3] = px[3];
        }
    }
    // horizontal
    for (int y = 0; y < h; ++y) {
        std::vector<float> pre(4, 0.f);
        int half = radius;
        for (int x = -half; x <= half; ++x) {
            if (x >= 0 && x < w) for (int c = 0; c < 4; ++c) pre[c] += tmp[((size_t)y * w + x) * 4 + c];
        }
        for (int x = 0; x < w; ++x) {
            float *o = &out[((size_t)y * w + x) * 4];
            float inv = 1.f / (float)(2 * half + 1);
            for (int c = 0; c < 4; ++c) o[c] = pre[c] * inv;
            int xo = x - half, xn = x + half + 1;
            if (xo >= 0) for (int c = 0; c < 4; ++c) pre[c] -= tmp[((size_t)y * w + xo) * 4 + c];
            if (xn < w) for (int c = 0; c < 4; ++c) pre[c] += tmp[((size_t)y * w + xn) * 4 + c];
        }
    }
    // vertical
    for (int x = 0; x < w; ++x) {
        std::vector<float> pre(4, 0.f);
        int half = radius;
        for (int y = -half; y <= half; ++y) {
            if (y >= 0 && y < h) for (int c = 0; c < 4; ++c) pre[c] += out[((size_t)y * w + x) * 4 + c];
        }
        for (int y = 0; y < h; ++y) {
            uint8_t *px = (uint8_t *)s->pixels + (size_t)y * s->pitch + x * 4;
            float inv = 1.f / (float)(2 * half + 1);
            float a = pre[3] * inv;
            if (a <= 0.5f) {
                px[0] = px[1] = px[2] = px[3] = 0;
            } else {
                float af = a / 255.f;
                for (int c = 0; c < 3; ++c) {
                    float v = pre[c] * inv / af;
                    px[c] = (uint8_t)std::max(0.f, std::min(255.f, v + 0.5f));
                }
                px[3] = (uint8_t)std::max(0.f, std::min(255.f, a + 0.5f));
            }
            int yo = y - half, yn = y + half + 1;
            if (yo >= 0) for (int c = 0; c < 4; ++c) pre[c] -= out[((size_t)yo * w + x) * 4 + c];
            if (yn < h) for (int c = 0; c < 4; ++c) pre[c] += out[((size_t)yn * w + x) * 4 + c];
        }
    }
}

SDL_Texture *LuaUIImpl::renderTextTextureBlurred(const std::string &raw, int px, uint32_t rgba, int wrapW, int outline, int blur)
{
    std::string clean = cleanTextForRender(res ? res->applyCharSub(raw) : raw);
    if (clean.empty()) return nullptr;
    int pxR = std::max(6, (int)std::lround(px * renderScale));
    TTF_Font *f = getFont(pxR);
    if (!f) return nullptr;
    SDL_Color col;
    col.r = (rgba >> 24) & 0xFF;
    col.g = (rgba >> 16) & 0xFF;
    col.b = (rgba >> 8) & 0xFF;
    col.a = rgba & 0xFF;
    if (col.a == 0) col.a = 255;
    if (wrapW < 32) wrapW = 1800;
    int wrapR = std::max(32, (int)std::lround(wrapW * renderScale));
    SDL_Surface *surf = nullptr;
    if (outline > 0) {
        int outR2 = std::max(1, (int)std::lround(outline * renderScale));
        surf = renderOutlineSurface(f, clean, wrapR, rgba, outR2);
    } else {
        surf = TTF_RenderUTF8_Blended_Wrapped(f, clean.c_str(), col, wrapR);
    }
    if (!surf) return nullptr;
    if (blur > 0) {
        SDL_Surface *conv = SDL_ConvertSurfaceFormat(surf, SDL_PIXELFORMAT_RGBA32, 0);
        SDL_FreeSurface(surf);
        surf = conv;
        if (surf) blurSurfaceRGBA32(surf, std::max(1, (int)std::lround(blur * renderScale)));
    }
    if (!surf) return nullptr;
    SDL_Texture *t = SDL_CreateTextureFromSurface(ren, surf);
    SDL_FreeSurface(surf);
    if (t) {
        SDL_SetTextureBlendMode(t, SDL_BLENDMODE_BLEND);
        SDL_SetTextureScaleMode(t, SDL_SCALEMODE_LINEAR);
    }
    return t;
}

int LuaUIImpl::logLineHeight(const std::string &text, int px, int wrapW)
{
    std::string key = std::to_string(px) + "|" + std::to_string(wrapW) + "|" + text;
    auto it = logHeightCache.find(key);
    if (it != logHeightCache.end()) return it->second;
    int h = px + 8;
    SDL_Texture *t = renderTextTexture(text, px, 0xFFFFFFFF, wrapW);
    if (t) {
        int tw = 0, th = 0;
        SDL_QueryTexture(t, nullptr, nullptr, &tw, &th);
        if (th > 0) h = (int)std::lround(th / renderScale);
        SDL_DestroyTexture(t);
    }
    logHeightCache[key] = h;
    return h;
}

std::vector<LuaUIImpl::LogRow> LuaUIImpl::logRows(Layer *l)
{
    std::vector<LogRow> rows;
    if (!l) return rows;
    int px = l->fontSize > 0 ? l->fontSize : 20;
    int wrapW = l->w >= 32.f ? (int)std::max(1.f, l->w - l->textMarginL - l->textMarginR) : 1800;
    int gap = (int)(l->textMargin * px);
    float y = l->y + l->textMarginT + (float)l->logStart;
    for (size_t i = 0; i < logLines.size(); ++i) {
        if (logLines[i].empty()) continue;
        int h = logLineHeight(logLines[i], px, wrapW);
        rows.push_back(LogRow{(int)i, l->x + l->textMarginL, y, l->w - l->textMarginL - l->textMarginR, (float)h});
        y += (float)h + (float)gap;
    }
    return rows;
}

int LuaUIImpl::logContentHeight(Layer *l)
{
    if (!l) return 0;
    auto rows = logRows(l);
    if (rows.empty()) return 0;
    float top = l->y + l->textMarginT + (float)l->logStart;
    return (int)(rows.back().y + rows.back().h - top);
}

void LuaUIImpl::drawLog(Layer *l, float ox, float oy, float alpha, float scx, float scy)
{
    if (!l || logLines.empty()) return;
    int px = l->fontSize > 0 ? l->fontSize : 20;
    int wrapW = l->w >= 32.f ? (int)std::max(1.f, l->w - l->textMarginL - l->textMarginR) : 1800;
    int gap = (int)(l->textMargin * px);
    uint32_t argb = l->textARGB;
    int out = std::max(1, std::min(3, px / 16));
    SDL_Rect oldClip;
    SDL_bool hadClip = SDL_RenderIsClipEnabled(ren);
    SDL_RenderGetClipRect(ren, &oldClip);
    SDL_Rect clip{(int)ox, (int)oy, (int)(l->w * scx), (int)(l->h * scy)};
    SDL_RenderSetClipRect(ren, &clip);
    float y = oy + l->textMarginT * scy + (float)l->logStart;
    float textX = ox + l->textMarginL * scx;
    Uint8 a = (Uint8)std::max(0.f, std::min(255.f, l->color.a * alpha * 255.f));
    float bottom = oy + l->h;
    for (size_t i = 0; i < logLines.size(); ++i) {
        int h = logLineHeight(logLines[i], px, wrapW);
        if (y + h > oy && y < bottom) {
            std::string key = "log|" + std::to_string(px) + "|" + std::to_string(wrapW) + "|" + std::to_string(argb) + "|" + std::to_string(l->edgeARGB) + "|" + logLines[i];
            SDL_Texture *t = nullptr;
            auto it = textTex.find(key);
            if (it != textTex.end()) t = it->second;
            else {
                t = renderTextTexture(logLines[i], px, argb, wrapW);
                if (t) textTex[key] = t;
            }
            if (t) {
                int tw = 0, th = 0;
                SDL_QueryTexture(t, nullptr, nullptr, &tw, &th);
                SDL_Rect dst;
                dst.x = (int)textX;
                dst.y = (int)y;
                dst.w = (int)std::lround(tw * l->textScale * scx / renderScale);
                dst.h = (int)std::lround(th * l->textScale * scy / renderScale);
                if ((l->edgeARGB & 0xFF) > 0) {
                    std::string ekey = key + "|E" + std::to_string(out);
                    SDL_Texture *et = nullptr;
                    auto eit = textTex.find(ekey);
                    if (eit != textTex.end()) et = eit->second;
                    else {
                        et = renderTextTextureOutlined(logLines[i], px, l->edgeARGB, wrapW, out);
                        if (et) textTex[ekey] = et;
                    }
                    if (et) {
                        int ew = 0, eh = 0;
                        SDL_QueryTexture(et, nullptr, nullptr, &ew, &eh);
                        SDL_Rect edst;
                        edst.x = (int)(dst.x - out * l->textScale * scx);
                        edst.y = (int)(dst.y - out * l->textScale * scy);
                        edst.w = (int)std::lround(ew * l->textScale * scx / renderScale);
                        edst.h = (int)std::lround(eh * l->textScale * scy / renderScale);
                        SDL_SetTextureAlphaMod(et, a);
                        SDL_RenderCopy(ren, et, nullptr, &edst);
                    }
                }
                SDL_SetTextureAlphaMod(t, a);
                SDL_RenderCopy(ren, t, nullptr, &dst);
            }
        }
        y += (float)h + (float)gap;
        if (y > bottom) break;
    }
    if (hadClip) SDL_RenderSetClipRect(ren, &oldClip);
    else SDL_RenderSetClipRect(ren, nullptr);
}

void LuaUIImpl::drawText(Layer *l, float ox, float oy, float alpha, float scx, float scy)
{
    if (l->isLog) {
        drawLog(l, ox, oy, alpha, scx, scy);
        return;
    }
    if (l->text.empty()) return;
    uint32_t argb = l->textARGB;
    int px = l->fontSize > 0 ? l->fontSize : 20;
    // Lua text layers carry inner margins (marginL/T/R/B): text is laid out in
    // the box inset by those margins, and wraps at the reduced width.
    int wrapW = l->w >= 32.f ? (int)std::max(1.f, l->w - l->textMarginL - l->textMarginR) : 1800;
    int blur = l->blurCount > 0 ? l->blurCount : 0;
    std::string key = l->key + "|" + l->text + "|" + std::to_string(l->fontSize) + "|" + std::to_string(argb) + "|" + std::to_string(l->edgeARGB) + "|" + l->fontName + "|" + std::to_string(wrapW) + "|B" + std::to_string(blur);
    SDL_Texture *t = nullptr;
    auto it = textTex.find(key);
    if (it != textTex.end()) t = it->second;
    if (!t) {
        t = blur > 0 ? renderTextTextureBlurred(l->text, px, argb, wrapW, 0, blur)
                     : renderTextTexture(l->text, px, argb, wrapW);
        if (t) textTex[key] = t;
        else return;
    }
    int tw = 0, th = 0;
    SDL_QueryTexture(t, nullptr, nullptr, &tw, &th);
    SDL_Rect dst;
    dst.x = (int)(ox + l->textMarginL * scx);
    dst.y = (int)(oy + l->textMarginT * scy);
    dst.w = (int)std::lround(tw * l->textScale * scx / renderScale);
    dst.h = (int)std::lround(th * l->textScale * scy / renderScale);
    // Select-window labels (SelTxtNNN, created via insertTextLayer by
    // legacygame.lua) are full-width rows: the native text layer centers the
    // string horizontally in the row box and vertically in the layer height.
    // (The script's y already accounts for the bar offset, so do not add any
    // extra fixed shift: older builds subtracted 32px, which pushed the label
    // onto the top edge for games whose select bar has a different height.)
    if (lowerAscii(l->key).rfind("seltxt", 0) == 0 && l->w > 0.f && l->h > 0.f) {
        // Only the oldest UI layout (AdvHD 1.x, e.g. Yukan 110.0) positions
        // the select label layer at (barY + 32) with the full bar height; the
        // native text is centred on the bar, so that 32px extra top offset
        // must be removed.  Later engine builds (Great Deceiver 1.96,
        // Aphrodisiac 1.99, SLEEPLESS 2.00, Ryu 2.10) already place the text
        // box on the bar (e.g. GD SelTxt y=barY, h=77 == SelWnd h), so centre
        // directly in the layer box.
        double verNorm = engineVersion <= 10.0 ? engineVersion * 100.0 : engineVersion;
        float offY = (verNorm > 0.0 && verNorm < 150.0) ? -32.f * scy : 0.f;
        dst.x = (int)(ox + (l->w * scx - dst.w) * 0.5f);
        dst.y = (int)(oy + offY + (l->h * scy - dst.h) * 0.5f);
    }
    // Clip text to its layout box (inset by the Lua margins) like the native
    // layer: save-page summaries etc. must not spill into the rows below when
    // the wrapped text is taller than the box.
    bool addedClip = false;
    SDL_Rect oldClip{0, 0, 0, 0};
    SDL_bool hadClip = SDL_RenderIsClipEnabled(ren);
    if (l->w > 0.f && l->h > 0.f) {
        SDL_RenderGetClipRect(ren, &oldClip);
        float bx = ox + l->textMarginL * scx;
        float by = oy + l->textMarginT * scy;
        float bw = std::max(0.f, l->w - l->textMarginL - l->textMarginR) * scx;
        float bh = std::max(0.f, l->h - l->textMarginT - l->textMarginB) * scy;
        SDL_Rect clip{(int)std::floor(bx), (int)std::floor(by),
                      (int)std::ceil(bw) + 1, (int)std::ceil(bh) + 1};
        if (hadClip) {
            int x1 = std::max(clip.x, oldClip.x), y1 = std::max(clip.y, oldClip.y);
            int x2 = std::min(clip.x + clip.w, oldClip.x + oldClip.w);
            int y2 = std::min(clip.y + clip.h, oldClip.y + oldClip.h);
            clip = SDL_Rect{x1, y1, std::max(0, x2 - x1), std::max(0, y2 - y1)};
        }
        SDL_RenderSetClipRect(ren, &clip);
        addedClip = true;
    }
    Uint8 a = (Uint8)std::max(0.f, std::min(255.f, l->color.a * alpha * 255.f));
    // Edge colour outline (script edgeColor): 1..3 px depending on font size.
    int out = std::max(1, std::min(3, px / 16));
    if ((l->edgeARGB & 0xFF) > 0) {
        std::string ekey = key + "|E" + std::to_string(out);
        SDL_Texture *et = nullptr;
        auto eit = textTex.find(ekey);
        if (eit != textTex.end()) et = eit->second;
        if (!et) {
            et = blur > 0 ? renderTextTextureBlurred(l->text, px, l->edgeARGB, wrapW, out, blur)
                          : renderTextTextureOutlined(l->text, px, l->edgeARGB, wrapW, out);
            if (et) textTex[ekey] = et;
        }
        if (et) {
            int ew = 0, eh = 0;
            SDL_QueryTexture(et, nullptr, nullptr, &ew, &eh);
            SDL_Rect edst;
            edst.x = (int)(dst.x - out * l->textScale * scx);
            edst.y = (int)(dst.y - out * l->textScale * scy);
            edst.w = (int)std::lround(ew * l->textScale * scx / renderScale);
            edst.h = (int)std::lround(eh * l->textScale * scy / renderScale);
            SDL_SetTextureAlphaMod(et, a);
            SDL_RenderCopy(ren, et, nullptr, &edst);
        }
    }
    SDL_SetTextureAlphaMod(t, a);
    SDL_RenderCopy(ren, t, nullptr, &dst);
    if (addedClip) {
        if (hadClip) SDL_RenderSetClipRect(ren, &oldClip);
        else SDL_RenderSetClipRect(ren, nullptr);
    }
}

void LuaUIImpl::drawSub(LayerSet *s, Layer *l, SubLayer &sub, float ox, float oy, float alpha, float scx, float scy)
{
    if (!sub.visible) return;
    if (l->isThumbnail && !l->thumbFitted) {
        float fw = 0.f, fh = 0.f;
        if (findThumbnailFrame(l, fw, fh)) {
            l->w = fw; l->h = fh;
            sub.w = sub.defW = fw;
            sub.h = sub.defH = fh;
            l->thumbFitted = true;
        }
    }
    // hitTest is a pure input flag; visibility is controlled by color alpha.
    // Older AdvHD scripts (e.g. SLEEPLESS) reuse the visible button image as
    // the hit sublayer, so skipping hitTest sublayers would hide the buttons.
    float sa = sub.color.a * alpha;
    if (sa <= 0.003f) return;
    SDL_Texture *tex = nullptr;
    int tw = 0, th = 0;
    if (sub.pna && l->pna) {
        tex = getPnaTexture(l->pnaFile, sub.id);
        if (!tex && l->pna) {
            // try find record by pointer if multiple PNA layers share ids? unique ids so ok
        }
    } else if (!sub.absPath.empty()) {
        tex = getFileTexture(sub.absPath);
    } else if (!sub.pngFile.empty()) {
        tex = getStdTexture(sub.pngFile + "#" + std::to_string(sub.id), &sub.pngBytes, sub.pngFile);
    }
    if (!tex) return;
    // setBlurCount(): blur the layer's image sublayers (e.g. the highlighted
    // choice bar, SelWndNNN) via a cached blurred copy of the PNA record.
    if (l->blurCount > 0 && sub.pna && sub.pna->png.size() > 8) {
        int r = std::max(1, l->blurCount);
        std::string bk = l->pnaFile + "#" + std::to_string(sub.id) + "@" + std::to_string(r);
        auto bit = blurTexCache.find(bk);
        if (bit != blurTexCache.end()) {
            tex = bit->second;
        } else {
            SDL_RWops *rw = SDL_RWFromConstMem(sub.pna->png.data(), (int)sub.pna->png.size());
            SDL_Surface *surf = rw ? IMG_Load_RW(rw, 1) : nullptr;
            if (surf) {
                SDL_Surface *conv = SDL_ConvertSurfaceFormat(surf, SDL_PIXELFORMAT_RGBA32, 0);
                SDL_FreeSurface(surf);
                if (conv) {
                    blurSurfaceRGBA32(conv, r);
                    SDL_Texture *bt = SDL_CreateTextureFromSurface(ren, conv);
                    SDL_FreeSurface(conv);
                    if (bt) {
                        SDL_SetTextureBlendMode(bt, SDL_BLENDMODE_BLEND);
                        blurTexCache[bk] = bt;
                        tex = bt;
                    }
                }
            }
        }
    }
    SDL_QueryTexture(tex, nullptr, nullptr, &tw, &th);
    float baseX = ox + sub.x * scx;
    float baseY = oy + sub.y * scy;
    float dispW = (sub.w > 0 ? sub.w : (float)tw) * sub.sx * scx;
    float dispH = (sub.h > 0 ? sub.h : (float)th) * sub.sy * scy;
    SDL_Rect src;
    SDL_Rect dst;
    if (sub.hasRect && sub.rect[2] > 0.5f && sub.rect[3] > 0.5f) {
        float scaleSrcX = tw > 0 ? (float)tw / std::max(1.f, sub.w) : 1.f;
        float scaleSrcY = th > 0 ? (float)th / std::max(1.f, sub.h) : 1.f;
        src.x = (int)(sub.rect[0] * scaleSrcX);
        src.y = (int)(sub.rect[1] * scaleSrcY);
        src.w = (int)(sub.rect[2] * scaleSrcX);
        src.h = (int)(sub.rect[3] * scaleSrcY);
        if (src.x < 0) src.x = 0;
        if (src.y < 0) src.y = 0;
        if (src.x + src.w > tw) src.w = tw - src.x;
        if (src.y + src.h > th) src.h = th - src.y;
        if (src.w <= 0 || src.h <= 0) return;
        dst.x = (int)(baseX + sub.rect[0] * sub.sx * scx);
        dst.y = (int)(baseY + sub.rect[1] * sub.sy * scy);
        dst.w = (int)(sub.rect[2] * sub.sx * scx);
        dst.h = (int)(sub.rect[3] * sub.sy * scy);
    } else {
        dst.x = (int)baseX;
        dst.y = (int)baseY;
        dst.w = (int)dispW;
        dst.h = (int)dispH;
    }
    float op = (sub.pna ? (float)sub.pna->opacity : 1.f);
    Uint8 cr = (Uint8)std::max(0.f, std::min(255.f, sub.color.r * l->color.r * 255.f));
    Uint8 cg = (Uint8)std::max(0.f, std::min(255.f, sub.color.g * l->color.g * 255.f));
    Uint8 cb = (Uint8)std::max(0.f, std::min(255.f, sub.color.b * l->color.b * 255.f));
    Uint8 ca = (Uint8)std::max(0.f, std::min(255.f, sa * op * 255.f));
    SDL_SetTextureColorMod(tex, cr, cg, cb);
    SDL_SetTextureAlphaMod(tex, ca);
    SDL_RenderCopy(ren, tex, (sub.hasRect && sub.rect[2] > 0.5f) ? &src : nullptr, &dst);
}

bool LuaUIImpl::setHasActivePreview(const LayerSet *s) const
{
    if (!s) return false;
    for (auto &lp : s->layers) {
        Layer *l = lp.get();
        if (l->visible && l->isPreview && l->previewRequested) return true;
    }
    return false;
}

bool LuaUIImpl::capturePreviewSnapshot()
{
    // Snapshot the frame rendered so far (title screen or game scene, before
    // the config UI set is drawn).  With a render-target frame (normal GPU
    // path) the snapshot is a GPU-only target-to-target copy; the CPU readback
    // fallback is only used when the renderer draws straight to the window.
    if (!ren) return false;
    SDL_Texture *curTarget = SDL_GetRenderTarget(ren);
    if (curTarget) {
        float fw = 0.f, fh = 0.f;
        SDL_GetTextureSize(curTarget, &fw, &fh);
        int sw = (int)fw, sh = (int)fh; // active target size in pixels
        if (sw <= 0 || sh <= 0) return false;
        if (!previewSnap || previewSnapW != sw || previewSnapH != sh || !previewSnapGpu) {
            if (previewSnap) SDL_DestroyTexture(previewSnap);
            previewSnap = SDL_CreateTexture(ren, SDL_PIXELFORMAT_ARGB8888,
                                            SDL_TEXTUREACCESS_TARGET, sw, sh);
            previewSnapW = sw;
            previewSnapH = sh;
            previewSnapGpu = previewSnap != nullptr;
            if (!previewSnap) { previewSnapW = previewSnapH = 0; return false; }
        }
        if (sdlGpuCopyTexture(ren, curTarget, previewSnap, nullptr, nullptr, true)) {
            SDL_SetTextureBlendMode(previewSnap, SDL_BLENDMODE_BLEND);
            previewSnapValid = true;
            return true;
        }
        log("preview snapshot GPU copy failed: %s", SDL_GetError());
    }
    int sw = 0, sh = 0;
    SDL_GetRendererOutputSize(ren, &sw, &sh); // active target size when a target is set
    if (sw <= 0 || sh <= 0) return false;
    std::vector<uint8_t> px((size_t)sw * (size_t)sh * 4);
    if (sdlReadRenderPixels(ren, nullptr, SDL_PIXELFORMAT_ABGR8888, px.data(), sw * 4) != 0) {
        log("preview snapshot read failed: %s", SDL_GetError());
        return false;
    }
    if (!previewSnap || previewSnapW != sw || previewSnapH != sh || previewSnapGpu) {
        if (previewSnap) SDL_DestroyTexture(previewSnap);
        previewSnap = SDL_CreateTexture(ren, SDL_PIXELFORMAT_ABGR8888, SDL_TEXTUREACCESS_STREAMING, sw, sh);
        previewSnapW = sw;
        previewSnapH = sh;
        previewSnapGpu = false;
        if (!previewSnap) { previewSnapW = previewSnapH = 0; return false; }
        SDL_SetTextureBlendMode(previewSnap, SDL_BLENDMODE_BLEND);
    }
    SDL_UpdateTexture(previewSnap, nullptr, px.data(), sw * 4);
    previewSnapValid = true;
    return true;
}

void LuaUIImpl::drawPreview(Layer *l, float ox, float oy, float alpha, float scx, float scy)
{
    // The renderLayer RECT viewport (offset + clip) has already been applied:
    // the snapshot fills the layer box (w,h) scaled by (scx,scy), exactly like
    // a PNA image layer.  updatePreviewSize() changes PreviewBase SCALE and the
    // layer RECT to letterbox / stretch / cover / native-pixel the preview.
    if (!previewSnapValid || !previewSnap) return;
    float bw = l->w > 0.5f ? l->w : (float)previewSnapW;
    float bh = l->h > 0.5f ? l->h : (float)previewSnapH;
    SDL_Rect dst;
    dst.x = (int)std::lround(ox);
    dst.y = (int)std::lround(oy);
    dst.w = (int)std::lround(bw * scx);
    dst.h = (int)std::lround(bh * scy);
    if (dst.w <= 0 || dst.h <= 0) return;
    Uint8 a = (Uint8)std::max(0.f, std::min(255.f, l->color.a * alpha * 255.f));
    SDL_SetTextureAlphaMod(previewSnap, a);
    SDL_SetTextureColorMod(previewSnap,
                           (Uint8)std::max(0.f, std::min(255.f, l->color.r * 255.f)),
                           (Uint8)std::max(0.f, std::min(255.f, l->color.g * 255.f)),
                           (Uint8)std::max(0.f, std::min(255.f, l->color.b * 255.f)));
    SDL_RenderCopy(ren, previewSnap, nullptr, &dst);
}

void LuaUIImpl::drawLogPreview(Layer *l, float ox, float oy, float alpha, float scx, float scy)
{
    int idx = l->logPreviewLine;
    if (idx < 0 || idx >= (int)logThumbSerials.size()) return;
    uint32_t serial = logThumbSerials[idx];
    if (!serial) return;
    SDL_Texture *t = nullptr;
    auto it = logThumbTex.find(serial);
    if (it != logThumbTex.end()) t = it->second;
    if (!t) {
        if (idx >= (int)logThumbs.size() || logThumbs[idx].empty() || logThumbW <= 0 || logThumbH <= 0) return;
        const std::vector<uint8_t> &px = logThumbs[idx];
        t = SDL_CreateTexture(ren, SDL_PIXELFORMAT_ABGR8888, SDL_TEXTUREACCESS_STATIC, logThumbW, logThumbH);
        if (!t) return;
        SDL_UpdateTexture(t, nullptr, px.data(), logThumbW * 4);
        SDL_SetTextureBlendMode(t, SDL_BLENDMODE_BLEND);
        logThumbTex[serial] = t;
        if (logThumbTex.size() > 64) {
            for (auto tit = logThumbTex.begin(); tit != logThumbTex.end();) {
                if (tit->first == serial) { ++tit; continue; }
                bool used = false;
                for (uint32_t s2 : logThumbSerials) if (s2 == tit->first) { used = true; break; }
                if (!used) {
                    if (tit->second) SDL_DestroyTexture(tit->second);
                    tit = logThumbTex.erase(tit);
                } else ++tit;
            }
        }
    }
    float w = l->w > 0.5f ? l->w : (float)logThumbW;
    float h = l->h > 0.5f ? l->h : (float)logThumbH;
    SDL_Rect dst;
    dst.x = (int)std::lround(ox);
    dst.y = (int)std::lround(oy);
    dst.w = (int)std::lround(w * l->sx * scx);
    dst.h = (int)std::lround(h * l->sy * scy);
    if (dst.w <= 0 || dst.h <= 0) return;
    Uint8 a = (Uint8)std::max(0.f, std::min(255.f, l->color.a * alpha * 255.f));
    SDL_SetTextureAlphaMod(t, a);
    SDL_RenderCopy(ren, t, nullptr, &dst);
}

void LuaUIImpl::renderLayer(LayerSet *s, Layer *l)
{
    if (!l->visible) return;
    float ox, oy, alpha, scx, scy;
    bool vis;
    worldOrigin(s, l, ox, oy, vis, alpha, scx, scy);
    if (!vis || alpha <= 0.003f) return;
    if (l->isLogPreview) {
        drawLogPreview(l, ox, oy, alpha, scx, scy);
        return;
    }
    SDL_bool hadClip = SDL_RenderIsClipEnabled(ren);
    SDL_Rect oldClip{};
    SDL_RenderGetClipRect(ren, &oldClip);
    bool rectClip = false;
    bool wantClip = false;
    SDL_Rect clip{};
    if (l->hasRect && l->rect[2] > 0.5f && l->rect[3] > 0.5f) {
        // RECT is a viewport: the visible window sits at the layer origin and
        // its size is rect.w x rect.h (scaled); the layer content is shifted so
        // that local (rect.x, rect.y) maps to the viewport top-left.
        clip.x = (int)std::lround(ox);
        clip.y = (int)std::lround(oy);
        clip.w = (int)std::lround(l->rect[2] * scx);
        clip.h = (int)std::lround(l->rect[3] * scy);
        if (clip.w > 0 && clip.h > 0) {
            wantClip = true;
            rectClip = true;
        }
    }
    // Children of the config preview container (PreviewBase, a sized null
    // layer) are clipped to the fixed preview panel box: scaling the preview
    // content (PreviewBase SCALE) must not spill over the panel frame.
    if (!l->parent.empty()) {
        Layer *p = findLayer(s, l->parent.c_str());
        if (p && p != l && p->type == LAYER_NULL && p->w > 0.5f && p->h > 0.5f &&
            lowerAscii(p->key).find("preview") != std::string::npos) {
            float px, py, pa, psx, psy;
            bool pv;
            worldOrigin(s, p, px, py, pv, pa, psx, psy);
            SDL_Rect pb{(int)std::lround(px), (int)std::lround(py),
                        (int)std::lround(p->w), (int)std::lround(p->h)};
            if (pb.w > 0 && pb.h > 0) {
                if (!wantClip) { clip = pb; wantClip = true; }
                else {
                    int x1 = std::max(clip.x, pb.x), y1 = std::max(clip.y, pb.y);
                    int x2 = std::min(clip.x + clip.w, pb.x + pb.w);
                    int y2 = std::min(clip.y + clip.h, pb.y + pb.h);
                    clip = SDL_Rect{x1, y1, std::max(0, x2 - x1), std::max(0, y2 - y1)};
                }
            }
        }
    }
    if (wantClip) {
        if (hadClip) {
            int x1 = std::max(clip.x, oldClip.x), y1 = std::max(clip.y, oldClip.y);
            int x2 = std::min(clip.x + clip.w, oldClip.x + oldClip.w);
            int y2 = std::min(clip.y + clip.h, oldClip.y + oldClip.h);
            clip = SDL_Rect{x1, y1, std::max(0, x2 - x1), std::max(0, y2 - y1)};
        }
        SDL_RenderSetClipRect(ren, &clip);
        if (rectClip) {
            // RECT is a viewport onto the scaled layer: its top-left lands on
            // the layer position and the rest of the content shifts out.
            ox -= l->rect[0] * scx;
            oy -= l->rect[1] * scy;
        }
    }
    if (l->isPreview && l->previewRequested) {
        // Snapshot content goes through the same RECT viewport semantics as a
        // PNA image layer (offset by rect.x/y, clipped to rect.w x rect.h).
        drawPreview(l, ox, oy, alpha, scx, scy);
    } else if (l->isText) {
        drawText(l, ox, oy, alpha, scx, scy);
    } else {
        // PNA record order is front-to-back: draw from the last record upwards
        for (int i = (int)l->subs.size() - 1; i >= 0; --i) drawSub(s, l, l->subs[i], ox, oy, alpha, scx, scy);
    }
    if (rectClip) {
        if (hadClip) SDL_RenderSetClipRect(ren, &oldClip);
        else SDL_RenderSetClipRect(ren, nullptr);
    }
}

void LuaUIImpl::renderLayerSet(LayerSet *s)
{
    float setAlpha = 1.f;
    if (s->trans.active || s->trans.dur >= 0) {
        if (s->trans.active) {
            float t = (float)std::max(0.f, std::min(1.f, (float)((now - s->trans.t0) / std::max(0.0001, s->trans.dur))));
            setAlpha = s->trans.erase ? (1.f - t) : t;
        }
    }
    if (setAlpha <= 0.003f) return;
    auto drawOne = [&](Layer *l) {
        if (setAlpha >= 0.999f) {
            renderLayer(s, l);
        } else {
            float saved = l->color.a;
            if (l->parent.empty()) l->color.a = saved * setAlpha;
            renderLayer(s, l);
            if (l->parent.empty()) l->color.a = saved;
        }
    };
    // Draw in layer order (later layers on top); the save/load scripts order
    // thumbnails, slot card PNA and overlay PNA (NEW badge / delete buttons)
    // explicitly via insertThumbnailLayer / forwardLayerOrder, so no special
    // casing by layer type.
    for (auto &lp : s->layers) drawOne(lp.get());
}

static bool effectProgress(const Effect &e, double now, float &t)
{
    double el = now - e.t0 - e.delay;
    if (el < 0.0) { t = 0.f; return false; }
    if (e.dur <= 0.0) { t = 1.f; return true; } // zero duration = immediate
    double tt = el / e.dur;
    if (tt >= 1.0) { t = 1.f; return true; }
    float f = (float)tt;
    if (e.mode == 2) f = f * f * (3 - 2 * f); // smoothstep
    t = f;
    return false;
}

void LuaUIImpl::applyEffect(Effect &e, float *vals, int nvals, bool toLayer, Layer *l, SubLayer *sub)
{
    float t = 1.f;
    effectProgress(e, now, t);
    for (int i = 0; i < nvals && i < 4; ++i) vals[i] = e.base[i] + e.d[i] * t;
    (void)toLayer; (void)l; (void)sub;
}

void LuaUIImpl::tickAnimations()
{
    for (auto &sp : sets) {
        for (auto &lp : sp->layers) {
            Layer *l = lp.get();
            for (auto &ap : l->animPlaying) {
                auto dit = l->animDefs.find(ap.first);
                if (dit == l->animDefs.end() || dit->second.empty()) continue;
                float spd = 1.f;
                auto sit = l->animSpeed.find(ap.first);
                if (sit != l->animSpeed.end()) spd = sit->second;
                double elapsed = (now - ap.second) * spd;
                const auto &keys = dit->second;
                int frame = (int)keys.front().frame;
                for (auto &k : keys) {
                    if ((double)k.time <= elapsed + 1e-4) frame = (int)k.frame;
                    else break;
                }
                if (l->pna && l->subs.size() > 1 && l->subIdx.count(frame)) {
                    for (auto &sub : l->subs) sub.visible = (sub.id == frame);
                } else if (l->isText) {
                    l->textFrame = frame;
                }
            }
        }
    }
}

void LuaUIImpl::tickEffects(double dt)
{
    (void)dt;
    auto tickList = [&](std::vector<Effect> &list, float *vals, int nvals) {
        for (auto &e : list) {
            if (!e.active) continue;
            if (!e.haveBase) {
                // capture current values into base
                for (int i = 0; i < nvals && i < 4; ++i) e.base[i] = vals[i];
                e.haveBase = true;
            }
            float t = 0.f; bool done = effectProgress(e, now, t);
            for (int i = 0; i < nvals && i < 4; ++i) vals[i] = e.base[i] + e.d[i] * t;
            if (done) {
                e.active = false;
                e.haveBase = false;
                e.consumed = true;
                startEffects(list, e.name.c_str());
            }
        }
    };
    for (auto &sp : sets) {
        for (auto &lp : sp->layers) {
            Layer *l = lp.get();
            // layer effects map onto POS / COLOR / SCALE
            for (auto &e : l->effects) {
                if (!e.active) continue;
                if (e.type == EFFECT_POS) {
                    float v[4] = {l->x, l->y, 0, 0};
                    if (!e.haveBase) { for (int i = 0; i < 4; ++i) e.base[i] = v[i]; e.haveBase = true; }
                    float t = 0.f; bool done = effectProgress(e, now, t);
                    l->x = e.base[0] + e.d[0] * t;
                    l->y = e.base[1] + e.d[1] * t;
                    if (done) { e.active = false; e.haveBase = false; e.consumed = true; startEffects(l->effects, e.name.c_str()); }
                } else if (e.type == EFFECT_COLOR) {
                    float v[4] = {l->color.r, l->color.g, l->color.b, l->color.a};
                    if (!e.haveBase) { for (int i = 0; i < 4; ++i) e.base[i] = v[i]; e.haveBase = true; }
                    float t = 0.f; bool done = effectProgress(e, now, t);
                    l->color.r = std::max(0.f, std::min(1.f, e.base[0] + e.d[0] * t));
                    l->color.g = std::max(0.f, std::min(1.f, e.base[1] + e.d[1] * t));
                    l->color.b = std::max(0.f, std::min(1.f, e.base[2] + e.d[2] * t));
                    l->color.a = std::max(0.f, std::min(1.f, e.base[3] + e.d[3] * t));
                    if (done) { e.active = false; e.haveBase = false; e.consumed = true; startEffects(l->effects, e.name.c_str()); }
                } else if (e.type == EFFECT_SCALE) {
                    if (!e.haveBase) { e.base[0] = l->sx; e.base[1] = l->sy; e.haveBase = true; }
                    float t = 0.f; bool done = effectProgress(e, now, t);
                    l->sx = e.base[0] + e.d[0] * t;
                    l->sy = e.base[1] + e.d[1] * t;
                    if (done) { e.active = false; e.haveBase = false; e.consumed = true; startEffects(l->effects, e.name.c_str()); }
                }
            }
            for (auto &sub : l->subs) {
                for (auto &e : sub.effects) {
                    if (!e.active) continue;
                    if (e.type == EFFECT_POS) {
                        if (!e.haveBase) { e.base[0] = sub.x; e.base[1] = sub.y; e.haveBase = true; }
                        float t = 0.f; bool done = effectProgress(e, now, t);
                        sub.x = e.base[0] + e.d[0] * t;
                        sub.y = e.base[1] + e.d[1] * t;
                        if (done) { e.active = false; e.haveBase = false; e.consumed = true; startEffects(sub.effects, e.name.c_str()); }
                    } else if (e.type == EFFECT_COLOR) {
                        if (!e.haveBase) { e.base[0] = sub.color.r; e.base[1] = sub.color.g; e.base[2] = sub.color.b; e.base[3] = sub.color.a; e.haveBase = true; }
                        float t = 0.f; bool done = effectProgress(e, now, t);
                        sub.color.r = std::max(0.f, std::min(1.f, e.base[0] + e.d[0] * t));
                        sub.color.g = std::max(0.f, std::min(1.f, e.base[1] + e.d[1] * t));
                        sub.color.b = std::max(0.f, std::min(1.f, e.base[2] + e.d[2] * t));
                        sub.color.a = std::max(0.f, std::min(1.f, e.base[3] + e.d[3] * t));
                        if (done) { e.active = false; e.haveBase = false; e.consumed = true; startEffects(sub.effects, e.name.c_str()); }
                    } else if (e.type == EFFECT_SCALE) {
                        if (!e.haveBase) { e.base[0] = sub.sx; e.base[1] = sub.sy; e.haveBase = true; }
                        float t = 0.f; bool done = effectProgress(e, now, t);
                        sub.sx = e.base[0] + e.d[0] * t;
                        sub.sy = e.base[1] + e.d[1] * t;
                        if (done) { e.active = false; e.haveBase = false; e.consumed = true; startEffects(sub.effects, e.name.c_str()); }
                    } else if (e.type == EFFECT_ROTATE) {
                        if (!e.haveBase) { e.base[0] = sub.rot; e.haveBase = true; }
                        float t = 0.f; bool done = effectProgress(e, now, t);
                        sub.rot = e.base[0] + e.d[0] * t;
                        if (done) { e.active = false; e.haveBase = false; e.consumed = true; startEffects(sub.effects, e.name.c_str()); }
                    }
                }
            }
        }
    }
}

void LuaUIImpl::tickTransitions(double dt)
{
    (void)dt;
    for (auto &sp : sets) {
        Transition &t = sp->trans;
        if (!t.active) continue;
        if (now - t.t0 >= t.dur) {
            t.active = false;
            t.alpha = t.erase ? 0.f : 1.f;
        }
    }
}

// ---------------------------------------------------------------------------
// helper classes: AutoCursor / MeasureTime / Sounds / Registry / FontInfo ...
// ---------------------------------------------------------------------------
static int ac_GetCursorPos(lua_State *L)
{
    lua_pushnumber(L, G->mouseX);
    lua_pushnumber(L, G->mouseY);
    return 2;
}
static int ac_SetCursor(lua_State *L)
{
    G->cursorType = optInt(L, 2, 0);
    return 0;
}
static int ac_IsMove(lua_State *L)
{
    // Native AutoCursor:IsMove() reports whether the built-in automatic
    // cursor-move animation is currently moving the pointer.  This emulator
    // never auto-moves the cursor, so it is always false.  (Returning "recent
    // physical mouse motion" here made isGesture() return false whenever the
    // user moved the pointer right before starting a swipe, which broke every
    // follow-up right-drag gesture after fast-forward.)
    lua_pushboolean(L, 0);
    return 1;
}
static int ac_AutoCursor(lua_State *L) { return 0; }
static int ac_new(lua_State *L)
{
    lua_newtable(L);
    luaL_setmetatable(L, "LuaAutoCursorMeta");
    return 1;
}
static int ac_delete(lua_State *L) { return 0; }

static int mt_new(lua_State *L)
{
    lua_newtable(L);
    luaL_setmetatable(L, "LuaMeasureTimeMeta");
    lua_pushnumber(L, G->now);
    lua_setfield(L, -2, "t0");
    return 1;
}
static int mt_diff(lua_State *L)
{
    lua_getfield(L, 1, "t0");
    double t0 = lua_tonumber(L, -1);
    lua_pop(L, 1);
    lua_pushnumber(L, G->now - t0);
    return 1;
}
static int mt_delete(lua_State *L) { return 0; }

// Registry --------------------------------------------------------------
static int reg_new(lua_State *L)
{
    lua_newtable(L);
    luaL_setmetatable(L, "LuaRegistryMeta");
    if (!lua_isnoneornil(L, 1)) {
        const char *f = lua_tostring(L, 1);
        lua_pushstring(L, f ? f : "");
        lua_setfield(L, -2, "file");
    }
    return 1;
}
static int reg_GetDWORD(lua_State *L)
{
    const char *k = optStr(L, 2);
    auto it = G->registry.find(k);
    lua_pushinteger(L, it == G->registry.end() ? 0 : it->second);
    return 1;
}
static int reg_IsKeyDWORD(lua_State *L)
{
    const char *k = optStr(L, 2);
    lua_pushboolean(L, G->registry.find(k) != G->registry.end());
    return 1;
}
static int reg_SetDWORD(lua_State *L)
{
    const char *k = optStr(L, 2);
    int v = optInt(L, 3, 0);
    if (!k) k = "";
    auto it = G->registry.find(k);
    if (it == G->registry.end() || it->second != v) {
        G->registry[k] = v;
        G->registryDirty = true;
    }
    return 0;
}
static int reg_delete(lua_State *L) { return 0; }

// Sounds ----------------------------------------------------------------
static int snd_new(lua_State *L)
{
    lua_newtable(L);
    luaL_setmetatable(L, "LuaSoundsMeta");
    return 1;
}
static std::string soundBaseName(const std::string &file)
{
    std::string s = file;
    // strip trailing "|xx" lines? just basename
    size_t slash = s.find_last_of("\\/");
    if (slash != std::string::npos) s = s.substr(slash + 1);
    return s;
}
static bool validSoundName(const std::string &f)
{
    return !f.empty() && f != "-1";
}
static int snd_SndPlay(lua_State *L)
{
    // SndPlay(slot, arcFileName, fileName, vol, mute)
    const char *slot = optStr(L, 2);
    const char *arc = optStr(L, 3);
    const char *name = optStr(L, 4);
    int vol = optInt(L, 5, 80);
    bool mute = optBool(L, 6, false);
    std::string file = soundBaseName(name && name[0] ? name : arc);
    if (!validSoundName(file)) return 0; // scripts use -1 / nil as "no sound"
    if (G->cb.onSoundPlay && !mute) {
        G->cb.onSoundPlay("se", slot, arc, file, vol, false);
    }
    return 0;
}
static int snd_SndStop(lua_State *L)
{
    const char *slot = optStr(L, 2);
    if (G->cb.onSoundStop) G->cb.onSoundStop("se", slot);
    return 0;
}
static int snd_BgmPlay(lua_State *L)
{
    // BgmPlay(slot, arcFileName, fileName, vol, mute)
    const char *slot = optStr(L, 2);
    const char *arc = optStr(L, 3);
    const char *name = optStr(L, 4);
    int vol = optInt(L, 5, 80);
    bool mute = optBool(L, 6, false);
    std::string file = soundBaseName(name && name[0] ? name : arc);
    if (!validSoundName(file)) return 0;
    if (G->cb.onSoundPlay && !mute) {
        G->cb.onSoundPlay("bgm", slot, arc, file, vol, true);
    }
    return 0;
}
static int snd_BgmStop(lua_State *L)
{
    const char *slot = optStr(L, 2);
    if (G->cb.onSoundStop) G->cb.onSoundStop("bgm", slot);
    return 0;
}
static int snd_delete(lua_State *L) { return 0; }
static int snd_IsPlaying(lua_State *L)
{
    lua_pushboolean(L, 0);
    return 1;
}

// CLegacyFontInfo -------------------------------------------------------
static int fi_create(lua_State *L)
{
    lua_newtable(L);
    luaL_setmetatable(L, "LuaFontInfoMeta");
    return 1;
}
static int fi_add(lua_State *L)
{
    // add(setName, key, fontName, size, frame, ?, color, edge, a, b)
    const char *setName = optStr(L, 2);
    const char *key = optStr(L, 3);
    const char *name = optStr(L, 4);
    int size = optInt(L, 5, 32);
    int frame = optInt(L, 6, 0);
    FontInfo fi;
    fi.name = name;
    fi.size = size;
    fi.frame = frame;
    // script colours are RGBA packed (0xRRGGBBAA)
    uint32_t col = 0xFFFFFFFF, edge = 0x000000FF;
    if (lua_isnumber(L, 8) && lua_tointeger(L, 8) > 1) col = (uint32_t)lua_tointeger(L, 8);
    if (lua_isnumber(L, 9) && lua_tointeger(L, 9) > 1) edge = (uint32_t)lua_tointeger(L, 9);
    fi.color = col;
    fi.edge = edge;
    fi.a = (float)optNum(L, 10, 1.0);
    fi.b = (float)optNum(L, 11, 1.0);
    G->fontInfo[std::string(setName) + "/" + key] = fi;
    // Apply the style to the text layer too: the native button font descriptor
    // owns font, size, frame, colour and edge for the label.
    LayerSet *s = G->getSet(setName);
    Layer *l = G->findLayer(s, key);
    if (l) {
        l->fontName = fi.name;
        if (fi.size > 0) l->fontSize = fi.size;
        l->textStyled = true;
        l->textFrame = fi.frame;
        l->textARGB = fi.color;
        l->edgeARGB = fi.edge;
        l->textColor[0] = ((fi.color >> 24) & 0xFF) / 255.f;
        l->textColor[1] = ((fi.color >> 16) & 0xFF) / 255.f;
        l->textColor[2] = ((fi.color >> 8) & 0xFF) / 255.f;
        l->textColor[3] = (fi.color & 0xFF) / 255.f;
        l->textEdge[0] = ((fi.edge >> 24) & 0xFF) / 255.f;
        l->textEdge[1] = ((fi.edge >> 16) & 0xFF) / 255.f;
        l->textEdge[2] = ((fi.edge >> 8) & 0xFF) / 255.f;
        l->textEdge[3] = (fi.edge & 0xFF) / 255.f;
        l->textHasColor = true;
    }
    return 0;
}
static int fi_remove(lua_State *L)
{
    const char *setName = optStr(L, 2);
    const char *key = optStr(L, 3);
    G->fontInfo.erase(std::string(setName) + "/" + key);
    return 0;
}
static int fi_changeColor(lua_State *L)
{
    // changeColor(setName, key, color, edgeColor)
    const char *setName = optStr(L, 2);
    const char *key = optStr(L, 3);
    LayerSet *s = G->getSet(setName);
    Layer *l = G->findLayer(s, key);
    if (l) {
        if (lua_isnumber(L, 4)) {
            uint32_t c = (uint32_t)lua_tointeger(L, 4);
            l->textARGB = c;
            l->textHasColor = true;
            l->textColor[0] = ((c >> 24) & 0xFF) / 255.f;
            l->textColor[1] = ((c >> 16) & 0xFF) / 255.f;
            l->textColor[2] = ((c >> 8) & 0xFF) / 255.f;
            l->textColor[3] = (c & 0xFF) / 255.f;
        }
        if (lua_isnumber(L, 5)) {
            uint32_t e = (uint32_t)lua_tointeger(L, 5);
            l->edgeARGB = e;
            l->textEdge[0] = ((e >> 24) & 0xFF) / 255.f;
            l->textEdge[1] = ((e >> 16) & 0xFF) / 255.f;
            l->textEdge[2] = ((e >> 8) & 0xFF) / 255.f;
            l->textEdge[3] = (e & 0xFF) / 255.f;
        }
    }
    auto it = G->fontInfo.find(std::string(setName) + "/" + key);
    if (it != G->fontInfo.end() && lua_isnumber(L, 4)) it->second.color = (uint32_t)lua_tointeger(L, 4);
    return 0;
}
static int fi_extention(lua_State *L) { return 0; }

// lua_SplitPath ---------------------------------------------------------
static int sp_new_local(lua_State *L)
{
    lua_newtable(L);
    luaL_setmetatable(L, "LuaSplitPathMeta");
    lua_pushvalue(L, 1);
    lua_setfield(L, -2, "path");
    return 1;
}
static int sp_getExt(lua_State *L)
{
    lua_getfield(L, 1, "path");
    std::string p = lua_tostring(L, -1) ? lua_tostring(L, -1) : "";
    lua_pop(L, 1);
    size_t dot = p.find_last_of('.');
    size_t slash = p.find_last_of("\\/");
    if (dot != std::string::npos && (slash == std::string::npos || dot > slash))
        lua_pushstring(L, p.substr(dot).c_str());
    else lua_pushstring(L, "");
    return 1;
}
static int sp_getFname(lua_State *L)
{
    lua_getfield(L, 1, "path");
    std::string p = lua_tostring(L, -1) ? lua_tostring(L, -1) : "";
    lua_pop(L, 1);
    size_t slash = p.find_last_of("\\/");
    size_t dot = p.find_last_of('.');
    std::string base = slash == std::string::npos ? p : p.substr(slash + 1);
    if (dot != std::string::npos && (slash == std::string::npos || dot > slash)) {
        size_t rel = dot - (slash == std::string::npos ? 0 : slash + 1);
        base = base.substr(0, rel);
    }
    lua_pushstring(L, base.c_str());
    return 1;
}
static int sp_getDir(lua_State *L)
{
    lua_getfield(L, 1, "path");
    std::string p = lua_tostring(L, -1) ? lua_tostring(L, -1) : "";
    lua_pop(L, 1);
    size_t slash = p.find_last_of("\\/");
    lua_pushstring(L, (slash == std::string::npos ? std::string() : p.substr(0, slash + 1)).c_str());
    return 1;
}
static int sp_getDrive(lua_State *L)
{
    lua_getfield(L, 1, "path");
    std::string p = lua_tostring(L, -1) ? lua_tostring(L, -1) : "";
    lua_pop(L, 1);
    if (p.size() >= 2 && p[1] == ':') lua_pushstring(L, p.substr(0, 2).c_str());
    else lua_pushstring(L, "");
    return 1;
}

// lua_formatFloat
static int ff_call(lua_State *L)
{
    double v = optNum(L, 1, 0);
    int n = optInt(L, 2, 2);
    char buf[64];
    snprintf(buf, sizeof(buf), "%.*f", n, v);
    lua_pushstring(L, buf);
    return 1;
}

// lua_LogScreeInfo / lua_DataSort placeholders
static int generic_new(lua_State *L)
{
    const char *meta = lua_tostring(L, lua_upvalueindex(1));
    lua_newtable(L);
    luaL_setmetatable(L, meta ? meta : "LuaNoopMeta");
    return 1;
}
static int noop_ret0(lua_State *L) { lua_pushnumber(L, 0); return 1; }
static int noop_retnil(lua_State *L) { return 0; }
static int noop_retfalse(lua_State *L) { lua_pushboolean(L, 0); return 1; }

// ---------------------------------------------------------------------------
// cfunc implementations
// ---------------------------------------------------------------------------
static int cf_GetFlag(lua_State *L)
{
    int id = optInt(L, 1, 0);
    if (G->cb.onGetFlag) { lua_pushboolean(L, G->cb.onGetFlag(id)); return 1; }
    auto it = G->flags.find(id);
    lua_pushboolean(L, it != G->flags.end() && it->second);
    return 1;
}
static int cf_SetFlag(lua_State *L)
{
    int id = optInt(L, 1, 0);
    bool v = lua_isnone(L, 2) ? true : lua_toboolean(L, 2);
    G->flags[id] = v;
    if (G->cb.onSetFlag) G->cb.onSetFlag(id, v);
    return 0;
}
static int cf_GetVariable(lua_State *L)
{
    int id = optInt(L, 1, 0);
    if (G->cb.onGetVariable) { lua_pushnumber(L, G->cb.onGetVariable(id)); return 1; }
    auto it = G->vars.find(id);
    lua_pushnumber(L, it == G->vars.end() ? 0.0 : it->second);
    return 1;
}
static int cf_SetVariable(lua_State *L)
{
    int id = optInt(L, 1, 0);
    double v = optNum(L, 2, 0);
    G->vars[id] = v;
    if (G->cb.onSetVariable) G->cb.onSetVariable(id, v);
    return 0;
}
static int cf_GetString(lua_State *L)
{
    int id = optInt(L, 1, 0);
    auto it = G->strs.find(id);
    lua_pushstring(L, it == G->strs.end() ? "" : it->second.c_str());
    return 1;
}
static int cf_SetString(lua_State *L)
{
    int id = optInt(L, 1, 0);
    G->strs[id] = optStr(L, 2);
    return 0;
}
static bool defaultState(int id)
{
    switch (id) {
    case ST_ENABLELOAD: case ST_ENABLEQLOAD: case ST_ENABLESELECTLOAD:
    case ST_ENABLELOG: case ST_ENABLESKIP: case ST_ENABLEVOICEREPEAT:
        return true;
    default: return false;
    }
}
static int cf_GetGameState(lua_State *L)
{
    int id = optInt(L, 1, 0);
    auto it = G->state.find(id);
    bool v = it == G->state.end() ? defaultState(id) : it->second;
    lua_pushboolean(L, v);
    return 1;
}
static int cf_SetGameState(lua_State *L)
{
    int id = optInt(L, 1, 0);
    bool cur = defaultState(id);
    auto it = G->state.find(id);
    if (it != G->state.end()) cur = it->second;
    if (lua_isnoneornil(L, 2)) cur = !cur;
    else cur = lua_toboolean(L, 2);
    G->state[id] = cur;
    return 0;
}
static int cf_GetGameSpeed(lua_State *L)
{
    lua_pushnumber(L, 1.0);
    return 1;
}
static bool convIconv(const std::string &in, const char *from, const char *to, std::string &out)
{
    iconv_t cd = iconv_open(to, from);
    if (cd == (iconv_t)-1) return false;
    out.clear();
    std::vector<char> buf(4096);
    char *ip = const_cast<char *>(in.data());
    size_t il = in.size();
    bool ok = true;
    while (il > 0) {
        char *op = buf.data();
        size_t ol = buf.size();
        size_t r = iconv(cd, &ip, &il, &op, &ol);
        out.append(buf.data(), buf.size() - ol);
        if (r == (size_t)-1) {
            if (errno == E2BIG) continue;
            ok = false;
            break;
        }
    }
    iconv_close(cd);
    return ok;
}
static int cf_MyConvSjisToUtf8(lua_State *L)
{
    size_t n = 0;
    const char *s = luaL_checklstring(L, 1, &n);
    std::string out;
    if (!convIconv(std::string(s, n), "CP932", "UTF-8", out))
        out.assign(s, n);
    lua_pushlstring(L, out.data(), out.size());
    return 1;
}
static int cf_MyConvUtf8ToSjis(lua_State *L)
{
    size_t n = 0;
    const char *s = luaL_checklstring(L, 1, &n);
    std::string out;
    if (!convIconv(std::string(s, n), "UTF-8", "CP932", out))
        out.assign(s, n);
    lua_pushlstring(L, out.data(), out.size());
    return 1;
}
static int cf_MyConvPassthrough(lua_State *L)
{
    // The script strings are already Unicode; keep the input unchanged.
    size_t n = 0;
    const char *s = luaL_tolstring(L, 1, &n);
    if (s) lua_pushlstring(L, s, n);
    else lua_pushliteral(L, "");
    return 1;
}
static int cf_Request(lua_State *L)
{
    int code = optInt(L, 1, 0);
    int arg = optInt(L, 2, 0);
    if (G->logOn) G->log("Request(%d, %d)", code, arg);
    if (code == REQ_GAME_PAUSED) G->paused = true;
    else if (code == REQ_GAME_UNPAUSED) {
        G->paused = false;
        if (G->cb.onRequestTitleResume) G->cb.onRequestTitleResume();
    }
    if (G->cb.onRequest) G->cb.onRequest(code, arg);
    return 0;
}
static int cf_RequestInterrupt(lua_State *L)
{
    const char *name = optStr(L, 1, "");
    if (!G || !name || !name[0]) return 0;
    auto it = G->loadProcs.find(name);
    if (it == G->loadProcs.end()) {
        if (G->logOn) G->log("RequestInterrupt(%s) (no load proc)", name);
        return 0;
    }
    if (G->logOn) G->log("RequestInterrupt(%s)", name);
    if (it->second != LUA_NOREF) {
        lua_rawgeti(L, LUA_REGISTRYINDEX, it->second);
        if (lua_isfunction(L, -1)) {
            if (lua_pcall(L, 0, 0, 0) != LUA_OK) {
                const char *m = lua_tostring(L, -1);
                G->log("RequestInterrupt(%s) error: %s", name, m ? m : "?");
                lua_pop(L, 1);
            }
            return 0;
        }
        lua_pop(L, 1);
    }
    if (G->cb.onInterruptScript) G->cb.onInterruptScript(name);
    return 0;
}
static int cf_RequestPreview(lua_State *L)
{
    // RequestPreview(setName, key): ask the engine to refresh the preview
    // layer with the current base screen (captured on the next render pass).
    const char *setName = optStr(L, 1);
    const char *key = optStr(L, 2);
    if (!G || !setName || !key) return 0;
    Layer *l = G->findLayer(setName, key);
    if (l) {
        if (!l->previewRequested && G->logOn) G->log("RequestPreview %s/%s", setName, key);
        l->previewRequested = true;
        if (l->isPreview) G->previewCapturePending = true;
    }
    return 0;
}
static int cf_RequestShell(lua_State *L)
{
    const char *url = optStr(L, 1);
    if (G->cb.onOpenUrl && url[0]) G->cb.onOpenUrl(url);
    return 0;
}
static int cf_RequestVolumeUpdate(lua_State *L)
{
    const char *kind = optStr(L, 2);
    if (G->cb.onVolumeUpdate && kind && kind[0]) {
        std::string k = lowerAscii(kind);
        G->cb.onVolumeUpdate(k);
    }
    return 0;
}
static int cf_SelectItem(lua_State *L)
{
    // LegacyGame__lua_SelectItem(index): the script's select window button was
    // clicked; index is 0-based (button event 101 + index).
    int idx = optInt(L, 1, -1);
    if (G && G->logOn) G->log("SelectItem(%d)", idx);
    if (G && G->scriptSelectActive && idx >= 0) {
        G->scriptSelectActive = false;
        if (G->cb.onSelectItem) G->cb.onSelectItem(idx);
    }
    return 0;
}
static int cf_SetLoadProc(lua_State *L)
{
    // Native signature: SetLoadProc(name, callback).  Be tolerant of the
    // reverse order if a suite passes (callback, name).
    std::string name;
    int fnIdx = -1;
    if (lua_isstring(L, 1) && lua_isfunction(L, 2)) {
        name = lua_tostring(L, 1);
        fnIdx = 2;
    } else if (lua_isfunction(L, 1) && lua_isstring(L, 2)) {
        fnIdx = 1;
        name = lua_tostring(L, 2);
    } else if (lua_isstring(L, 1)) {
        // Native signature: SetLoadProc("CastOffCall") names the VM script
        // to run when RequestInterrupt("CastOffCall") arrives.
        name = lua_tostring(L, 1);
    }
    if (name.empty() || !G) return 0;
    int ref = LUA_NOREF;
    if (fnIdx >= 0) {
        lua_pushvalue(L, fnIdx);
        ref = luaL_ref(L, LUA_REGISTRYINDEX);
    }
    auto it = G->loadProcs.find(name);
    if (it != G->loadProcs.end() && it->second != LUA_NOREF)
        luaL_unref(L, LUA_REGISTRYINDEX, it->second);
    G->loadProcs[name] = ref;
    if (G->logOn) G->log("SetLoadProc(%s)", name.c_str());
    return 0;
}
static int cf_SetSaveComment(lua_State *L)
{
    const char *c = optStr(L, 1);
    G->saveComment = c ? c : "";
    G->saveCommentSet = true;
    return 0;
}
static int cf_PostMouseMove(lua_State *L)
{
    // g_refreshCursor path: re-dispatch a mouse-move to the script on the next
    // update tick so hover state follows the current cursor position.
    G->pendingPostMouseMove = true;
    return 0;
}
static int cf_getCurrentInput(lua_State *L)
{
    lua_pushinteger(L, G->currentInput);
    return 1;
}
static int cf_IsDlcInstalled(lua_State *L)
{
    int id = optInt(L, 1, 0);
    bool installed = id <= 0;
    if (!installed && G && G->res) {
        std::string tag = "_dlc" + std::to_string(id);
        for (auto &n : G->res->archiveNames()) {
            if (n.find(tag) != std::string::npos) { installed = true; break; }
        }
    }
    lua_pushboolean(L, installed);
    return 1;
}
static int cf_SetDLCScene(lua_State *L)
{
    (void)L;
    return 0;
}

static int saveModeToSlot(int mode, int idx)
{
    // mode: 1 = quick (1..5), 2 = auto (1..5), 4 = normal (1..100)
    if (idx < 1) return -1;
    if (mode == 1) return idx <= kQuickSlotCount ? kQuickSlotBase + (idx - 1) : -1;
    if (mode == 2) return idx <= kAutoSlotCount ? kAutoSlotBase + (idx - 1) : -1;
    if (mode == 4) return idx <= kNormalSlotCount ? idx - 1 : -1;
    return -1;
}
static bool saveSlotExists(int slot)
{
    if (slot < 0) return false;
    // Existence is a plain stat: the scripts poll IsData/GetEnabled for the
    // quick/auto slots every frame, and parsing the save header (plus sidecar)
    // just to answer "does the file exist" was doing thousands of file reads
    // per second.
    return fileExists(slotSavePath(G->dataDir, slot));
}
static int cf_SavePath(lua_State *L)
{
    int slot = saveModeToSlot(optInt(L, 1, 0), optInt(L, 2, 0));
    lua_pushstring(L, slot >= 0 ? slotSavePath(G->dataDir, slot).c_str() : "");
    return 1;
}
static int cf_ThumbnailPath(lua_State *L)
{
    int slot = saveModeToSlot(optInt(L, 1, 0), optInt(L, 2, 0));
    lua_pushstring(L, slot >= 0 ? slotShotPath(G->dataDir, slot).c_str() : "");
    return 1;
}
static int cf_IsData(lua_State *L)
{
    int slot = saveModeToSlot(optInt(L, 1, 0), optInt(L, 2, 0));
    lua_pushboolean(L, saveSlotExists(slot));
    return 1;
}
static int cf_IsResume(lua_State *L)
{
    lua_pushboolean(L, fileExists(resumeSavePath(G->dataDir)));
    return 1;
}
static int cf_GetEnabled(lua_State *L)
{
    int slot = saveModeToSlot(optInt(L, 1, 0), optInt(L, 2, 0));
    lua_pushboolean(L, slot >= 0 && saveSlotExists(slot));
    return 1;
}
static int cf_GetSaveDataDate(lua_State *L)
{
    int slot = saveModeToSlot(optInt(L, 1, 0), optInt(L, 2, 0));
    std::string d, t; bool r = false;
    if (slot >= 0 && G->cb.onSaveQuery) G->cb.onSaveQuery(slot, d, t, r);
    if (d.empty() && slot >= 0) {
        SaveSlotMeta m = readSlotMeta(G->dataDir, slot);
        if (m.exists) d = formatSlotTime(m.mtime);
    }
    lua_pushstring(L, d.c_str());
    return 1;
}
static int cf_GetSaveDataText(lua_State *L)
{
    int slot = saveModeToSlot(optInt(L, 1, 0), optInt(L, 2, 0));
    std::string d, t; bool r = false;
    if (slot >= 0 && G->cb.onSaveQuery) G->cb.onSaveQuery(slot, d, t, r);
    if (t.empty() && slot >= 0) {
        SaveSlotMeta m = readSlotMeta(G->dataDir, slot);
        t = m.summary;
    }
    lua_pushstring(L, t.c_str());
    return 1;
}
static int cf_FindNewData(lua_State *L)
{
    int mode = optInt(L, 1, 4);
    int prevMode = optInt(L, 2, 0);
    int prevIdx = optInt(L, 3, 0);
    if (mode == 0) {
        // Newer scripts query mode 0 for the newest save of any kind.
        // Return (type, index): 0 = normal, 1 = quick, 2 = auto; no data = -1.
        int bestType = -1, bestIdx = 0;
        long long bestMtime = -1;
        const int modes[3] = {4, 1, 2};
        const int limits[3] = {kNormalSlotCount, kQuickSlotCount, kAutoSlotCount};
        const int types[3] = {0, 1, 2};
        for (int m = 0; m < 3; ++m) {
            for (int i = 1; i <= limits[m]; ++i) {
                int slot = saveModeToSlot(modes[m], i);
                if (slot < 0 || !saveSlotExists(slot)) continue;
                SaveSlotMeta meta = readSlotMeta(G->dataDir, slot);
                bool newer = meta.mtime > bestMtime ||
                             (meta.mtime == bestMtime && slot == G->lastSavedSlot);
                if (newer || (bestType < 0)) {
                    bestMtime = meta.mtime;
                    bestType = types[m];
                    bestIdx = i;
                }
            }
        }
        lua_pushinteger(L, bestType);
        lua_pushinteger(L, bestIdx);
        return 2;
    }
    (void)prevMode; (void)prevIdx;
    int limit = mode == 4 ? kNormalSlotCount : (mode == 2 ? kAutoSlotCount : (mode == 1 ? kQuickSlotCount : 0));
    // "Newest" is the most recently written save (mtime), not the highest
    // slot number: the NEW badge must follow the slot that was just saved /
    // overwritten, even if it is an earlier slot.  In-process saves win ties
    // (filesystems with coarse timestamps).
    int bestIdx = 0;
    long long bestMtime = -1;
    for (int i = 1; i <= limit; ++i) {
        int slot = saveModeToSlot(mode, i);
        if (slot < 0 || !saveSlotExists(slot)) continue;
        SaveSlotMeta meta = readSlotMeta(G->dataDir, slot);
        bool newer = meta.mtime > bestMtime ||
                     (meta.mtime == bestMtime && slot == G->lastSavedSlot);
        if (newer || bestIdx == 0) {
            bestMtime = meta.mtime;
            bestIdx = i;
        }
    }
    if (bestIdx > 0) {
        // Return value convention expected by the script:
        //   0 = normal data, 1 = quick data, 2 = auto data
        lua_pushinteger(L, mode == 4 ? 0 : mode);
        lua_pushinteger(L, bestIdx);
        return 2;
    }
    // No data: return an invalid type (-1) so newer scripts that draw a NEW
    // badge when type >= 0 don't mark slot 1 on an empty save page.  Page
    // selection falls back to the script's default page.
    lua_pushinteger(L, -1);
    lua_pushinteger(L, 0);
    return 2;
}

// ---------------------------------------------------------------------------
// global helper functions
// ---------------------------------------------------------------------------
static int gf_getLangPatchFlag(lua_State *L) { lua_pushinteger(L, 0); return 1; }
static int gf_getGraphicsType(lua_State *L)
{
    const char *name = optStr(L, 1);
    lua_pushinteger(L, endsWithCI(name, ".pna") ? LAYER_PNA : LAYER_STD);
    return 1;
}
static int gf_getSoundVolume(lua_State *L)
{
    // returns (volume 0..100, mute)
    const char *key = optStr(L, 1);
    int v = 80;
    std::string k = lowerAscii(key);
    if (k == "bgm") v = 40;
    auto it = G->registry.find(std::string(key) + "Volume");
    if (it != G->registry.end()) v = it->second / 10;
    bool mute = false;
    auto itm = G->registry.find(std::string(key) + "Mute");
    if (itm != G->registry.end()) mute = itm->second != 0;
    lua_pushinteger(L, v);
    lua_pushboolean(L, mute);
    return 2;
}
static int gf_getLocalSelectText(lua_State *L)
{
    int n = optInt(L, 1, 1);
    if (G->cb.onSelectText) {
        std::string s = G->cb.onSelectText(n);
        if (!s.empty()) { lua_pushstring(L, s.c_str()); return 1; }
    }
    lua_pushfstring(L, "SELECT%d", n);
    return 1;
}
static int gf_getLocalSelectKey(lua_State *L)
{
    int n = optInt(L, 1, 1);
    lua_pushfstring(L, "SEL%d", n);
    return 1;
}
static int gf_getSystemvoiceNo(lua_State *L)
{
    lua_pushinteger(L, optInt(L, 1, 0));
    return 1;
}
static int gf_playSystemVoice(lua_State *L)
{
    int id = optInt(L, 1, 0);
    if (G->cb.onSoundPlay) {
        // system voices are played from SysVoice.arc; let the host resolve
        char name[64];
        snprintf(name, sizeof(name), "systemvoice%02d", id);
        G->cb.onSoundPlay("se", "systemVoice", "SysVoice.arc", name, 80, false);
    }
    return 0;
}
static int gf_playSystemVoiceNo(lua_State *L) { return 0; }
static int gf_getEffectRate(lua_State *L)
{
    auto it = G->registry.find("effectSpeed");
    if (it != G->registry.end()) {
        // 0 = normal
        double r = 1.0 - it->second * 0.1;
        if (r < 0.2) r = 0.2;
        lua_pushnumber(L, r);
        return 1;
    }
    lua_pushnumber(L, 1.0);
    return 1;
}
static int gf_ArcGraphicOpenTest(lua_State *L)
{
    const char *name = optStr(L, 1);
    bool ok = G->res->exists(name, ResKind::Graphic);
    lua_pushboolean(L, ok);
    return 1;
}
static int gf_OpenFileTest(lua_State *L)
{
    const char *name = optStr(L, 1);
    bool ok = G->res->exists(name, ResKind::Any) || fileExists(G->gameDir + "/" + name);
    lua_pushboolean(L, ok);
    return 1;
}
static int gf_openConfig(lua_State *L) { return 0; }
static int gf_openConfirm(lua_State *L) { return 0; }

// fallback used for unknown cfunc entries
static int cf_unknown_noop(lua_State *L) { return 0; }


// ---------------------------------------------------------------------------
// LuaUIImpl declaration used by LuaUI methods (must be in same namespace-less scope)
// ---------------------------------------------------------------------------
// (LuaUIImpl is defined in anonymous namespace above; LuaUI methods below use it.)
#include <chrono>


static double monotonicNow()
{
    using namespace std::chrono;
    static const auto start = steady_clock::now();
    return duration<double>(steady_clock::now() - start).count();
}

// ---------------------------------------------------------------------------
// Lua class / constant registration
// ---------------------------------------------------------------------------
static void regFn(lua_State *L, const char *name, lua_CFunction fn)
{
    lua_pushcfunction(L, fn);
    lua_setfield(L, -2, name);
}
static void setConst(lua_State *L, const char *name, long long v)
{
    lua_pushinteger(L, v);
    lua_setglobal(L, name);
}

static void pushClass(lua_State *L, const char *metaName, lua_CFunction ctor, const luaL_Reg *methods)
{
    lua_newtable(L); // class table (methods)
    regFn(L, "create", ctor);
    regFn(L, "new", ctor);
    for (const luaL_Reg *m = methods; m && m->name; ++m) regFn(L, m->name, m->func);
    // metatable for instances
    lua_newtable(L);
    lua_pushvalue(L, -2);
    lua_setfield(L, -2, "__index");
    lua_setfield(L, LUA_REGISTRYINDEX, metaName);
}

static void regClass(lua_State *L, const char *className, const char *metaName, lua_CFunction ctor, const luaL_Reg *methods)
{
    pushClass(L, metaName, ctor, methods);
    lua_getglobal(L, "cclass");
    lua_pushvalue(L, -2);
    lua_setfield(L, -2, className);
    lua_pop(L, 2);
}

static int layers_ctor(lua_State *L) { return newInstance(L, "LuaLayersMeta"); }
static int autocursor_ctor(lua_State *L)
{
    lua_newtable(L);
    luaL_setmetatable(L, "LuaAutoCursorMeta");
    return 1;
}
static int fontinfo_ctor(lua_State *L)
{
    lua_newtable(L);
    luaL_setmetatable(L, "LuaFontInfoMeta");
    return 1;
}
static int sounds_ctor(lua_State *L)
{
    lua_newtable(L);
    luaL_setmetatable(L, "LuaSoundsMeta");
    return 1;
}
static int registry_ctor(lua_State *L)
{
    lua_newtable(L);
    luaL_setmetatable(L, "LuaRegistryMeta");
    if (!lua_isnoneornil(L, 1)) {
        const char *f = lua_tostring(L, 1);
        lua_pushstring(L, f ? f : "");
        lua_setfield(L, -2, "file");
    }
    return 1;
}
static int measuretime_ctor(lua_State *L)
{
    lua_newtable(L);
    luaL_setmetatable(L, "LuaMeasureTimeMeta");
    lua_pushnumber(L, G->now);
    lua_setfield(L, -2, "t0");
    return 1;
}
static int splitpath_ctor(lua_State *L)
{
    lua_newtable(L);
    luaL_setmetatable(L, "LuaSplitPathMeta");
    lua_pushvalue(L, 1);
    lua_setfield(L, -2, "path");
    return 1;
}
static int datasort_ctor(lua_State *L)
{
    lua_newtable(L);
    luaL_setmetatable(L, "LuaDataSortMeta");
    return 1;
}
static int logscreeninfo_ctor(lua_State *L)
{
    lua_newtable(L);
    luaL_setmetatable(L, "LuaLogScreenInfoMeta");
    return 1;
}
static int mixer_ctor(lua_State *L)
{
    lua_newtable(L);
    luaL_setmetatable(L, "LuaMixerMeta");
    return 1;
}

static void dsEnsureTable(lua_State *L, const char *name)
{
    lua_getfield(L, 1, name);
    if (!lua_istable(L, -1)) {
        lua_pop(L, 1);
        lua_newtable(L);
        lua_pushvalue(L, -1);
        lua_setfield(L, 1, name);
    }
}
static int ds_ResetMark(lua_State *L)
{
    lua_newtable(L);
    lua_setfield(L, 1, "__marks");
    lua_newtable(L);
    lua_setfield(L, 1, "__seq");
    return 0;
}
static int ds_Insert(lua_State *L)
{
    dsEnsureTable(L, "__seq");
    int n = (int)lua_rawlen(L, -1);
    lua_pushinteger(L, optInt(L, 2, 0));
    lua_rawseti(L, -2, n + 1);
    lua_pop(L, 1);
    return 0;
}
static int ds_size(lua_State *L)
{
    dsEnsureTable(L, "__seq");
    int n = (int)lua_rawlen(L, -1);
    lua_pop(L, 1);
    lua_pushinteger(L, n);
    return 1;
}
static int ds_getPersonalIndex(lua_State *L) { lua_pushinteger(L, -1); return 1; }
static int ds_GetProtect(lua_State *L)
{
    int idx = optInt(L, 2, 0);
    std::string k = "ProtectData_" + std::to_string(idx);
    auto it = G->registry.find(k);
    bool on = it != G->registry.end() && it->second != 0;
    lua_pushboolean(L, on);
    return 1;
}
static int ds_ProtectData(lua_State *L)
{
    // ProtectData(slotIndex, comment, protect)
    int idx = optInt(L, 2, 0);
    bool on = optBool(L, 4, true);
    std::string k = "ProtectData_" + std::to_string(idx);
    int nv = on ? 1 : 0;
    auto it = G->registry.find(k);
    if (it == G->registry.end() || it->second != nv) {
        G->registry[k] = nv;
        G->registryDirty = true;
    }
    return 0;
}
static int ds_Toggle(lua_State *L)
{
    dsEnsureTable(L, "__marks");
    int idx = optInt(L, 2, 0);
    lua_rawgeti(L, -1, idx);
    bool cur = lua_toboolean(L, -1);
    lua_pop(L, 1);
    lua_pushboolean(L, !cur);
    lua_rawseti(L, -2, idx);
    lua_pop(L, 1);
    return 0;
}
static int ds_DeleteData(lua_State *L)
{
    lua_newtable(L);
    lua_setfield(L, 1, "__marks");
    return 0;
}
static int ds_delete(lua_State *L) { return 0; }
static int lsi_size(lua_State *L) { lua_pushinteger(L, 0); return 1; }
static int mx_noop(lua_State *L) { return 0; }
static int mx_getMasterVolume(lua_State *L)
{
    int v = 100;
    auto it = G->registry.find("MasterVolume");
    if (it != G->registry.end()) v = it->second;
    if (v < 0) v = 0;
    if (v > 100) v = 100;
    lua_pushinteger(L, v);
    return 1;
}
static int mx_setMasterVolume(lua_State *L)
{
    int v = (int)std::lround(optNum(L, 2, 100));
    if (v < 0) v = 0;
    if (v > 100) v = 100;
    if (G->registry["MasterVolume"] != v) {
        G->registry["MasterVolume"] = v;
        G->registryDirty = true;
    }
    bool mute = false;
    auto it = G->registry.find("MasterMute");
    if (it != G->registry.end()) mute = it->second != 0;
    if (G->cb.onMasterVolume) G->cb.onMasterVolume(v, mute);
    return 0;
}
static int mx_getMasterMute(lua_State *L)
{
    bool mute = false;
    auto it = G->registry.find("MasterMute");
    if (it != G->registry.end()) mute = it->second != 0;
    lua_pushboolean(L, mute);
    return 1;
}
static int mx_setMasterMute(lua_State *L)
{
    bool mute = optBool(L, 2, false);
    int mv = mute ? 1 : 0;
    if (G->registry["MasterMute"] != mv) {
        G->registry["MasterMute"] = mv;
        G->registryDirty = true;
    }
    int vol = 100;
    auto it = G->registry.find("MasterVolume");
    if (it != G->registry.end()) vol = it->second;
    if (G->cb.onMasterVolume) G->cb.onMasterVolume(vol, mute);
    return 0;
}

static int ll_onGameSpeedChanged(lua_State *L)
{
    // returns an object with setCallback(cb) - invoke cb immediately
    lua_newtable(L);
    luaL_setmetatable(L, "LuaSpeedObjMeta");
    // stored callback is the argument
    if (!lua_isnoneornil(L, 2)) {
        lua_pushvalue(L, 2);
        lua_setfield(L, -2, "cb");
    }
    return 1;
}
static int speed_setCallback(lua_State *L)
{
    if (lua_isfunction(L, 2)) {
        lua_pushvalue(L, 2);
        lua_call(L, 0, 0);
    }
    return 0;
}

static const luaL_Reg kLayersMethods[] = {
    {"add", ll_add},
    {"Insert", ll_add},
    {"Delete", ll_remove},
    {"remove", ll_remove},
    {"removeLayer", ll_removeLayer},
    {"insertLayer", ll_insertLayer},
    {"insertPNARefLayer", ll_insertPNARefLayer},
    {"insertNullLayer", ll_insertNullLayer},
    {"insertTextLayer", ll_insertTextLayer},
    {"insertMovieLayer", ll_insertMovieLayer},
    {"insertThumbnailLayer", ll_insertThumbnailLayer},
    {"deleteThumbnail", ll_deleteThumbnail},
    {"insertPreviewLayer", ll_insertPreviewLayer},
    {"insertLogPreviewLayer", ll_insertLogPreviewLayer},
    {"insertLogLayer", ll_insertLogLayer},
    {"messageLength", ll_messageLength},
    {"getIMStatus", ll_getIMStatus},
    {"getCenterPos", ll_getCenterPos},
    {"hitTestTextLayerTips", ll_hitTestTextLayerTips},
    {"isMosaic", ll_isMosaic},
    {"insertCommandLineLayer", ll_insertCommandLineLayer},
    {"focusCommandLine", ll_focusCommandLine},
    {"setCameraLayer", ll_setCameraLayer},
    {"setClipLayer", ll_setClipLayer},
    {"getLogTextInfo", ll_getLogTextInfo},
    {"getLogTextDrawCount", ll_getLogTextDrawCount},
    {"getLogTextLine", ll_getLogTextLine},
    {"getLogTextRect", ll_getLogTextRect},
    {"getLogLineToIndex", ll_getLogLineToIndex},
    {"getLastTextPos", ll_getLastTextPos},
    {"setLogTextStart", ll_setLogTextStart},
    {"pageUpLogText", ll_pageUpLogText},
    {"onWheelMouseLogLayer", ll_onWheelMouseLogLayer},
    {"setLogTextEnd", ll_noop0},
    {"setSnap2", ll_setSnap},
    {"hitTestLogLayerText", ll_logHitText},
    {"startLogVoice", ll_noop},
    {"getIndexLogLayerText", ll_logIndexByIdx},
    {"getLogTextRectIndex", ll_logRectByIdx},
    {"initSubLayer", ll_initSubLayer},
    {"setSubLayerVisible", ll_setSubLayerVisible},
    {"setSubLayerParam", ll_setSubLayerParam},
    {"getSubLayerParam", ll_getSubLayerParam},
    {"setSubLayerHitTest", ll_setSubLayerHitTest},
    {"clearHitTestAll", ll_clearHitTestAll},
    {"setParam", ll_setParam},
    {"getParam", ll_getParam},
    {"setVisible", ll_setVisible},
    {"isVisible", ll_isVisible},
    {"setParent", ll_setParent},
    {"forwardLayerOrder", ll_forwardLayerOrder},
    {"swapLayerOrder", ll_swapLayerOrder},
    {"getCursorPos", ll_getCursorPos},
    {"setOverlaySet", ll_setOverlaySet},
    {"setForceBG", ll_setForceBG},
    {"setSnap", ll_setSnap},
    {"copySnap", ll_copySnap},
    {"rtSnap", ll_rtSnap},
    {"removeSnap", ll_removeSnap},
    {"startTransition", ll_startTransition},
    {"isTransition", ll_isTransition},
    {"isEffect", ll_isEffect},
    {"setEffect", ll_setEffect},
    {"startEffect", ll_startEffect},
    {"cancelEffect", ll_cancelEffect},
    {"setSubLayerEffect", ll_setSubLayerEffect},
    {"startSubLayerEffect", ll_startSubLayerEffect},
    {"cancelSubLayerEffect", ll_cancelSubLayerEffect},
    {"setText", ll_setText},
    // effectText has the same parameter layout as setText; the typewriter
    // effect itself is driven by the script preview timer.
    {"effectText", ll_effectText},
    {"clearText", ll_clearText},
    {"updateTextColor", ll_updateTextColor},
    {"setAnimation", ll_setAnimation},
    {"startAnimation", ll_startAnimation},
    {"stopAnimation", ll_stopAnimation},
    {"isAnimation", ll_isAnimation},
    {"getAnimationState", ll_getAnimationState},
    {"getLayerSize", ll_getLayerSize},
    {"stopLogVoice", ll_stopLogVoice},
    {"onGameSpeedChanged", ll_onGameSpeedChanged},
    {"getScreenAspect", ll_getScreenAspect},
    // no-ops that scripts call for animation / misc features
    {"setCallback", ll_noop},
    {"setBlurCount", ll_setBlurCount},
    {"l2d_setRandomAnim", ll_noop},
    {"getSubLayerEffect", ll_noop0},
    {nullptr, nullptr}};

static const luaL_Reg kAutoCursorMethods[] = {
    {"GetCursorPos", ac_GetCursorPos},
    {"IsMove", ac_IsMove},
    {"SetCursor", ac_SetCursor},
    {"AutoCursor", ac_AutoCursor},
    {"delete", ac_delete},
    {nullptr, nullptr}};

static const luaL_Reg kFontInfoMethods[] = {
    {"add", fi_add},
    {"remove", fi_remove},
    {"changeColor", fi_changeColor},
    {"extention", fi_extention},
    {"setText", ll_noop},
    {"clearText", ll_noop},
    {nullptr, nullptr}};

static const luaL_Reg kSoundsMethods[] = {
    {"SndPlay", snd_SndPlay},
    {"SndStop", snd_SndStop},
    {"BgmPlay", snd_BgmPlay},
    {"BgmStop", snd_BgmStop},
    {"IsPlaying", snd_IsPlaying},
    {"delete", snd_delete},
    {nullptr, nullptr}};

static const luaL_Reg kRegistryMethods[] = {
    {"GetDWORD", reg_GetDWORD},
    {"IsKeyDWORD", reg_IsKeyDWORD},
    {"SetDWORD", reg_SetDWORD},
    {"delete", reg_delete},
    {nullptr, nullptr}};

static const luaL_Reg kMeasureMethods[] = {
    {"diff", mt_diff},
    {"delete", mt_delete},
    {nullptr, nullptr}};

static const luaL_Reg kSplitPathMethods[] = {
    {"getExt", sp_getExt},
    {"getFname", sp_getFname},
    {"getDir", sp_getDir},
    {"getDrive", sp_getDrive},
    {nullptr, nullptr}};

static const luaL_Reg kDataSortMethods[] = {
    {"ResetMark", ds_ResetMark},
    {"Insert", ds_Insert},
    {"size", ds_size},
    {"getPersonalIndex", ds_getPersonalIndex},
    {"GetProtect", ds_GetProtect},
    {"ProtectData", ds_ProtectData},
    {"Toggle", ds_Toggle},
    {"DeleteData", ds_DeleteData},
    {"delete", ds_delete},
    {nullptr, nullptr}};

static const luaL_Reg kLogInfoMethods[] = {
    {"size", lsi_size},
    {nullptr, nullptr}};

static const luaL_Reg kMixerMethods[] = {
    {"delete", mx_noop},
    {"getMasterVolume", mx_getMasterVolume},
    {"setMasterVolume", mx_setMasterVolume},
    {"getMasterMute", mx_getMasterMute},
    {"setMasterMute", mx_setMasterMute},
    {nullptr, nullptr}};

static const luaL_Reg kSpeedObjMethods[] = {
    {"setCallback", speed_setCallback},
    {nullptr, nullptr}};

static void registerAPI(lua_State *L)
{
    // ---- constants -------------------------------------------------------
    setConst(L, "ANSI_CHARSET", 0);
    setConst(L, "SHIFTJIS_CHARSET", 128);
    setConst(L, "GB2312_CHARSET", 134);
    setConst(L, "CHINESEBIG5_CHARSET", 136);
    setConst(L, "DATA_ORDER_DESC", 1);
    setConst(L, "DATA_ORDER_ASC", 0);
    setConst(L, "DATA_SORT_UPDATEDATE", 2);
    setConst(L, "DATA_SORT_NAME", 0);
    setConst(L, "DATA_MODE_QUICK", 1);
    setConst(L, "DATA_MODE_AUTO", 2);
    setConst(L, "DATA_MODE_NORMAL", 4);
    setConst(L, "CURRENT_INPUT_MOUSE", 0);
    setConst(L, "CURRENT_INPUT_KEY", 1);
    setConst(L, "LUA_LAYER_STD", LAYER_STD);
    setConst(L, "LUA_LAYER_PNA", LAYER_PNA);
    setConst(L, "LUA_LAYER_EMOTE", LAYER_EMOTE);
    setConst(L, "LUA_LAYER_LIVE2D", LAYER_LIVE2D);
    setConst(L, "LUA_LAYER_SPINE", LAYER_SPINE);
    setConst(L, "LUA_LAYER_EFFEKSEER", LAYER_EFFEKSEER);
    setConst(L, "LUA_PARAM_POS", PARAM_POS);
    setConst(L, "LUA_PARAM_SIZE", PARAM_SIZE);
    setConst(L, "LUA_PARAM_COLOR", PARAM_COLOR);
    setConst(L, "LUA_PARAM_SCALE", PARAM_SCALE);
    setConst(L, "LUA_PARAM_RECT", PARAM_RECT);
    setConst(L, "LUA_PARAM_ROTATE", PARAM_ROTATE);
    setConst(L, "LUA_PARAM_CENTERZ", PARAM_CENTERZ);
    setConst(L, "LUA_EFFECT_POS", EFFECT_POS);
    setConst(L, "LUA_EFFECT_COLOR", EFFECT_COLOR);
    setConst(L, "LUA_EFFECT_OPACITY", EFFECT_COLOR); // newer SDK name for the alpha/colour fade effect
    setConst(L, "LUA_EFFECT_SCALE", EFFECT_SCALE);
    setConst(L, "LUA_EFFECT_ROTATE", EFFECT_ROTATE);
    setConst(L, "LUA_TRANSITION_NORMAL", TRANS_NORMAL);
    setConst(L, "LUA_TRANSITION_ERASE", TRANS_ERASE);
    setConst(L, "LUA_SKIPSPEED_NONE", 0);
    setConst(L, "LUA_SKIPSPEED_OMIT", 1);
    setConst(L, "LUA_REQUEST_CHANGELANGUAGE", REQ_CHANGELANGUAGE);
    setConst(L, "LUA_REQUEST_GAME_PAUSED", REQ_GAME_PAUSED);
    setConst(L, "LUA_REQUEST_GAME_UNPAUSED", REQ_GAME_UNPAUSED);
    setConst(L, "LUA_REQUEST_RESUMEGAME", REQ_RESUMEGAME);
    setConst(L, "LUA_REQUEST_RTSNAP", REQ_RTSNAP);
    setConst(L, "LUA_REQUEST_SAVEGAME", REQ_SAVEGAME);
    setConst(L, "LUA_REQUEST_LOADGAME", REQ_LOADGAME);
    setConst(L, "LUA_REQUEST_QUICKSAVEGAME", REQ_QUICKSAVEGAME);
    setConst(L, "LUA_REQUEST_QUICKLOADGAME", REQ_QUICKLOADGAME);
    setConst(L, "LUA_REQUEST_TITLE", REQ_TITLE);
    setConst(L, "LUA_REQUEST_QUIT", REQ_QUIT);
    setConst(L, "LUA_REQUEST_SCREENMODE", REQ_SCREENMODE);
    setConst(L, "LUA_REQUEST_UPDATEDATA", REQ_UPDATEDATA);
    setConst(L, "LUA_REQUEST_MOUSEMOVE", REQ_MOUSEMOVE);
    setConst(L, "LUA_REQUEST_ASPECTMODE", REQ_ASPECTMODE);
    setConst(L, "LUA_REQUEST_BACKGAME", REQ_BACKGAME);
    setConst(L, "LUA_REQUEST_AUTOLOADGAME", REQ_AUTOLOADGAME);
    setConst(L, "LUA_REQUEST_LOG_VOICEPLAY", REQ_LOG_VOICEPLAY);
    setConst(L, "LUA_REQUEST_MINIMIZED", REQ_MINIMIZED);
    setConst(L, "LUA_REQUEST_NISMODE", REQ_NISMODE);
    setConst(L, "LUA_REQUEST_SELECTLOADGAME", REQ_SELECTLOADGAME);
    setConst(L, "LUA_REQUEST_SELECTSAVEGAME", REQ_SELECTSAVEGAME);
    setConst(L, "LUA_REQUEST_UPDATEBGMCUT", REQ_UPDATEBGMCUT);
    setConst(L, "LUA_REQUEST_UPDATEBGV", REQ_UPDATEBGV);
    setConst(L, "LUA_REQUEST_UPDATEMSGSPEED", REQ_UPDATEMSGSPEED);
    setConst(L, "LUA_REQUEST_VOICEREPEAT", REQ_VOICEREPEAT);
    setConst(L, "LUA_REQUEST_WINDOWDBYDSIZE", REQ_WINDOWDBYDSIZE);
    setConst(L, "LUA_REQUEST_WINDOWMINIMUMSIZE", REQ_WINDOWMINIMUMSIZE);
    // Newer AdvHD SDK (e.g. SLEEPLESS Nocturne) calls these LUA_PROCESS_*
    // and reaches the engine through LegacyGame__lua_NeedProcess instead of
    // LegacyGame__lua_Request; numeric values are unchanged.
    struct ReqAlias { const char *name; int value; };
    static const ReqAlias kProcessAliases[] = {
        {"LUA_PROCESS_CHANGELANGUAGE", REQ_CHANGELANGUAGE},
        {"LUA_PROCESS_GAME_PAUSED", REQ_GAME_PAUSED},
        {"LUA_PROCESS_GAME_UNPAUSED", REQ_GAME_UNPAUSED},
        {"LUA_PROCESS_RESUMEGAME", REQ_RESUMEGAME},
        {"LUA_PROCESS_RTSNAP", REQ_RTSNAP},
        {"LUA_PROCESS_SAVEGAME", REQ_SAVEGAME},
        {"LUA_PROCESS_LOADGAME", REQ_LOADGAME},
        {"LUA_PROCESS_QUICKSAVEGAME", REQ_QUICKSAVEGAME},
        {"LUA_PROCESS_QUICKLOADGAME", REQ_QUICKLOADGAME},
        {"LUA_PROCESS_TITLE", REQ_TITLE},
        {"LUA_PROCESS_QUIT", REQ_QUIT},
        {"LUA_PROCESS_SCREENMODE", REQ_SCREENMODE},
        {"LUA_PROCESS_UPDATEDATA", REQ_UPDATEDATA},
        {"LUA_PROCESS_MOUSEMOVE", REQ_MOUSEMOVE},
        {"LUA_PROCESS_ASPECTMODE", REQ_ASPECTMODE},
        {"LUA_PROCESS_BACKGAME", REQ_BACKGAME},
        {"LUA_PROCESS_AUTOLOADGAME", REQ_AUTOLOADGAME},
        {"LUA_PROCESS_LOG_VOICEPLAY", REQ_LOG_VOICEPLAY},
        {"LUA_PROCESS_MINIMIZED", REQ_MINIMIZED},
        {"LUA_PROCESS_SELECTLOADGAME", REQ_SELECTLOADGAME},
        {"LUA_PROCESS_SELECTSAVEGAME", REQ_SELECTSAVEGAME},
        {"LUA_PROCESS_UPDATEBGMCUT", REQ_UPDATEBGMCUT},
        {"LUA_PROCESS_UPDATEBGV", REQ_UPDATEBGV},
        {"LUA_PROCESS_UPDATEMSGSPEED", REQ_UPDATEMSGSPEED},
        {"LUA_PROCESS_VOICEREPEAT", REQ_VOICEREPEAT},
        {"LUA_PROCESS_WINDOWDBYDSIZE", REQ_WINDOWDBYDSIZE},
        {"LUA_PROCESS_WINDOWMINIMUMSIZE", REQ_WINDOWMINIMUMSIZE},
    };
    for (auto &a : kProcessAliases) setConst(L, a.name, a.value);
    setConst(L, "LUA_STATE_DISABLEDATA", ST_DISABLEDATA);
    setConst(L, "LUA_STATE_ENABLELOAD", ST_ENABLELOAD);
    setConst(L, "LUA_STATE_ENABLELOG", ST_ENABLELOG);
    setConst(L, "LUA_STATE_ENABLEQLOAD", ST_ENABLEQLOAD);
    setConst(L, "LUA_STATE_ENABLESELECTLOAD", ST_ENABLESELECTLOAD);
    setConst(L, "LUA_STATE_ENABLESKIP", ST_ENABLESKIP);
    setConst(L, "LUA_STATE_ENABLEVOICEREPEAT", ST_ENABLEVOICEREPEAT);
    setConst(L, "LUA_STATE_MSGAUTO", ST_MSGAUTO);
    setConst(L, "LUA_STATE_MSGCTRLSKIP", ST_MSGCTRLSKIP);
    setConst(L, "LUA_STATE_MSGHIDE", ST_MSGHIDE);
    setConst(L, "LUA_STATE_MSGOPEN", ST_MSGOPEN);
    setConst(L, "LUA_STATE_MSGSKIP", ST_MSGSKIP);
    setConst(L, "LUA_STATE_TRANSITION", ST_TRANSITION);
    setConst(L, "LUA_KEYCODE_UP", KEY_UP);
    setConst(L, "LUA_KEYCODE_DOWN", KEY_DOWN);
    setConst(L, "LUA_KEYCODE_LEFT", KEY_LEFT);
    setConst(L, "LUA_KEYCODE_RIGHT", KEY_RIGHT);
    setConst(L, "LUA_KEYCODE_ENTER", KEY_ENTER);
    setConst(L, "LUA_KEYCODE_SPACE", KEY_SPACE);
    setConst(L, "LUA_KEYCODE_PAGEUP", KEY_PAGEUP);
    setConst(L, "LUA_KEYCODE_PAGEDOWN", KEY_PAGEDOWN);
    setConst(L, "LUA_KEYCODE_HOME", KEY_HOME);
    setConst(L, "LUA_KEYCODE_END", KEY_END);
    // confirm dialog ids
    setConst(L, "LUA_CONFIRM_ALBUM", 1);
    setConst(L, "LUA_CONFIRM_LOAD", 2);
    setConst(L, "LUA_CONFIRM_MEMLOAD", 3);
    setConst(L, "LUA_CONFIRM_OVERWRITE", 4);
    setConst(L, "LUA_CONFIRM_QUICKLOAD", 5);
    setConst(L, "LUA_CONFIRM_QUIT", 6);
    setConst(L, "LUA_CONFIRM_SELECTLOAD", 7);
    setConst(L, "LUA_CONFIRM_TITLE", 8);
    setConst(L, "LUA_CONFIRM_DEFAULT", 9);
    setConst(L, "LUA_CONFIRM_CHANGESCN", 20);
    setConst(L, "LUA_CONFIRM_NMSSAVE", 21);
    setConst(L, "LUA_CONFIRM_SCNTOP", 22);
    setConst(L, "LUA_CONFIRM_DELETEGAME", 23);
    setConst(L, "LUA_CONFIRM_OK", 24);
    setConst(L, "LUA_CONFIRM_NMSLOAD", 25);
    setConst(L, "LUA_CONFIRM_RENMS", 26);
    setConst(L, "g_EnableGalleryAfter", 0);
    lua_pushboolean(L, 0);
    lua_setglobal(L, "g_EnableGalleryAfter");
    lua_pushboolean(L, 0);
    lua_setglobal(L, "g_EnableNMS");
    lua_pushboolean(L, 0);
    lua_setglobal(L, "g_EnableTips");
    lua_pushboolean(L, 0);
    lua_setglobal(L, "_buttonrepeat");
    lua_pushboolean(L, 0);
    lua_setglobal(L, "g_UseTips");
    lua_pushboolean(L, 0);
    lua_setglobal(L, "g_UseArrowViewBase");

    // ---- cclass / cfunc tables ------------------------------------------
    lua_newtable(L);
    lua_setglobal(L, "cclass");
    lua_newtable(L);
    lua_setglobal(L, "cfunc");

    regClass(L, "lua_Layers", "LuaLayersMeta", layers_ctor, kLayersMethods);
    regClass(L, "lua_AutoCursor", "LuaAutoCursorMeta", autocursor_ctor, kAutoCursorMethods);
    regClass(L, "CLegacyFontInfo", "LuaFontInfoMeta", fontinfo_ctor, kFontInfoMethods);
    regClass(L, "lua_Sounds", "LuaSoundsMeta", sounds_ctor, kSoundsMethods);
    regClass(L, "lua_Registry", "LuaRegistryMeta", registry_ctor, kRegistryMethods);
    regClass(L, "lua_MeasureTime", "LuaMeasureTimeMeta", measuretime_ctor, kMeasureMethods);
    regClass(L, "lua_SplitPath", "LuaSplitPathMeta", splitpath_ctor, kSplitPathMethods);
    regClass(L, "lua_DataSort", "LuaDataSortMeta", datasort_ctor, kDataSortMethods);
    regClass(L, "lua_LogScreeInfo", "LuaLogScreenInfoMeta", logscreeninfo_ctor, kLogInfoMethods);
    regClass(L, "lua_Mixer", "LuaMixerMeta", mixer_ctor, kMixerMethods);

    // metatables for non-class helpers
    lua_newtable(L); // methods table
    regFn(L, "setCallback", speed_setCallback);
    lua_newtable(L); // metatable
    lua_pushvalue(L, -2);
    lua_setfield(L, -2, "__index");
    lua_setfield(L, LUA_REGISTRYINDEX, "LuaSpeedObjMeta");
    lua_pop(L, 1);

    // cclass.lua_formatFloat
    lua_getglobal(L, "cclass");
    regFn(L, "lua_formatFloat", ff_call);
    lua_pop(L, 1);

    // new_local alias for lua_SplitPath (scripts call cclass.lua_SplitPath.new_local)
    lua_getglobal(L, "cclass");
    lua_getfield(L, -1, "lua_SplitPath");
    lua_pushcfunction(L, splitpath_ctor);
    lua_setfield(L, -2, "new_local");
    lua_pop(L, 2);

    // lua_LogScreeInfo.new_local
    lua_getglobal(L, "cclass");
    lua_getfield(L, -1, "lua_LogScreeInfo");
    lua_pushcfunction(L, logscreeninfo_ctor);
    lua_setfield(L, -2, "new_local");
    lua_pop(L, 2);

    // lua_SplitPath.getFname etc also available on class table (scripts call method on instance)

    // ---- cfunc ------------------------------------------------------------
    lua_getglobal(L, "cfunc");
    regFn(L, "LegacyGame__lua_GetFlag", cf_GetFlag);
    regFn(L, "LegacyGame__lua_SetFlag", cf_SetFlag);
    regFn(L, "LegacyGame__lua_GetVariable", cf_GetVariable);
    regFn(L, "LegacyGame__lua_SetVariable", cf_SetVariable);
    regFn(L, "LegacyGame__lua_GetString", cf_GetString);
    regFn(L, "LegacyGame__lua_SetString", cf_SetString);
    regFn(L, "LegacyGame__lua_GetGameState", cf_GetGameState);
    regFn(L, "LegacyGame__lua_SetGameState", cf_SetGameState);
    regFn(L, "LegacyGame__lua_GetGameSpeed", cf_GetGameSpeed);
    regFn(L, "LegacyGame__lua_Request", cf_Request);
    regFn(L, "LegacyGame__lua_RequestInterrupt", cf_RequestInterrupt);
    regFn(L, "LegacyGame__lua_RequestPreview", cf_RequestPreview);
    regFn(L, "LegacyGame__lua_RequestShell", cf_RequestShell);
    regFn(L, "LegacyGame__lua_RequestVolumeUpdate", cf_RequestVolumeUpdate);
    // Newer SDK aliases (same semantics, renamed entry points)
    regFn(L, "LegacyGame__lua_NeedProcess", cf_Request);
    regFn(L, "LegacyGame__lua_NeedInterrupt", cf_RequestInterrupt);
    regFn(L, "LegacyGame__lua_NeedPreview", cf_RequestPreview);
    regFn(L, "LegacyGame__lua_NeedShell", cf_RequestShell);
    regFn(L, "LegacyGame__lua_NeedVolumeUpdate", cf_RequestVolumeUpdate);
    regFn(L, "MyConv__lua_sjistoutf8", cf_MyConvSjisToUtf8);
    regFn(L, "MyConv__lua_utf8tosjis", cf_MyConvUtf8ToSjis);
    regFn(L, "LegacyGame__lua_SelectItem", cf_SelectItem);
    regFn(L, "LegacyGame__lua_SetLoadProc", cf_SetLoadProc);
    regFn(L, "LegacyGame__lua_SetSaveComment", cf_SetSaveComment);
    regFn(L, "D3DApp__lua_PostMouseMove", cf_PostMouseMove);
    regFn(L, "D3DApp__lua_getCurrentInput", cf_getCurrentInput);
    regFn(L, "D3DApp__lua_IsDlcInstalled", cf_IsDlcInstalled);
    regFn(L, "LegacyGame__lua_setDLCScene", cf_SetDLCScene);
    regFn(L, "CSaveDataManager__lua_FindNewData", cf_FindNewData);
    regFn(L, "CSaveDataManager__lua_GetEnabled", cf_GetEnabled);
    regFn(L, "CSaveDataManager__lua_GetSaveDataDate", cf_GetSaveDataDate);
    regFn(L, "CSaveDataManager__lua_GetSaveDataText", cf_GetSaveDataText);
    regFn(L, "CSaveDataManager__lua_GetSavePath", cf_SavePath);
    regFn(L, "CSaveDataManager__lua_GetThumbnailPath", cf_ThumbnailPath);
    regFn(L, "CSaveDataManager__lua_IsData", cf_IsData);
    regFn(L, "CSaveDataManager__lua_IsResume", cf_IsResume);
    lua_pop(L, 1);

    // ---- global helper functions -----------------------------------------
    lua_pushcfunction(L, gf_getLangPatchFlag);
    lua_setglobal(L, "getLangPatchFlag");
    lua_pushcfunction(L, gf_getGraphicsType);
    lua_setglobal(L, "getGraphicsType");
    lua_pushcfunction(L, gf_getSoundVolume);
    lua_setglobal(L, "getSoundVolume");
    lua_pushcfunction(L, gf_getLocalSelectText);
    lua_setglobal(L, "getLocalSelectText");
    lua_pushcfunction(L, gf_getLocalSelectKey);
    lua_setglobal(L, "getLocalSelectKey");
    lua_pushcfunction(L, gf_getSystemvoiceNo);
    lua_setglobal(L, "getSystemvoiceNo");
    lua_pushcfunction(L, gf_playSystemVoice);
    lua_setglobal(L, "playSystemVoice");
    lua_pushcfunction(L, gf_playSystemVoiceNo);
    lua_setglobal(L, "playSystemVoiceNo");
    lua_pushcfunction(L, gf_getEffectRate);
    lua_setglobal(L, "getEffectRate");
    lua_pushcfunction(L, gf_ArcGraphicOpenTest);
    lua_setglobal(L, "ArcGraphicOpenTest");
    lua_pushcfunction(L, gf_OpenFileTest);
    lua_setglobal(L, "OpenFileTest");
}

// ---------------------------------------------------------------------------
// 32-bit Lua 5.3 bytecode -> 64-bit Lua 5.3 bytecode converter.
// Some AdvHD games ship Lua 5.3 chunks compiled on a 32-bit build where
// sizeof(size_t) == 4.  The only difference in the 5.3 binary format is the
// header size_t byte and the size_t lengths of long strings (>= 0xFF); all
// other types (int/Instruction/lua_Integer/lua_Number) are identical.
// ---------------------------------------------------------------------------
namespace {
struct Lua53Chunk32Reader {
    const std::vector<uint8_t> &in;
    std::vector<uint8_t> out;
    size_t p = 0;
    bool ok = true;
    explicit Lua53Chunk32Reader(const std::vector<uint8_t> &src) : in(src) {}
    bool need(size_t n) { if (p + n > in.size()) { ok = false; return false; } return true; }
    uint8_t u8() { if (!need(1)) return 0; return in[p++]; }
    uint32_t u32() { if (!need(4)) return 0; uint32_t v = 0; memcpy(&v, &in[p], 4); p += 4; return v; }
    void emit(const void *d, size_t n) {
        if (n == 0) return;
        const uint8_t *b = (const uint8_t *)d;
        out.insert(out.end(), b, b + n);
    }
    void emitU32(uint32_t v) { uint8_t b[4]; memcpy(b, &v, 4); emit(b, 4); }
    void copy(size_t n) { if (!need(n)) return; emit(&in[p], n); p += n; }
    void string() {
        uint8_t sz = u8();
        if (!ok) return;
        emit(&sz, 1);
        if (sz == 0) return; // NULL string
        size_t len;
        if (sz == 0xFF) {
            uint32_t n = u32(); // 32-bit size_t length (includes trailing NUL)
            if (!ok) return;
            uint64_t w = (uint64_t)n;
            emit(&w, 8); // 64-bit size_t length
            if (n == 0) return;
            len = (size_t)n - 1;
        } else {
            len = (size_t)sz - 1;
        }
        copy(len);
    }
    void function() {
        string();            // source
        copy(8);             // linedefined, lastlinedefined (int)
        copy(3);             // numparams, is_vararg, maxstacksize
        uint32_t n = u32();  // code
        emitU32(n);
        copy((size_t)n * 4);
        n = u32();           // constants
        emitU32(n);
        for (uint32_t i = 0; i < n && ok; ++i) {
            uint8_t t = u8();
            emit(&t, 1);
            switch (t) {
            case 0: break;                       // LUA_TNIL
            case 1: { uint8_t b = u8(); emit(&b, 1); break; } // LUA_TBOOLEAN
            case 3: copy(8); break;              // LUA_TNUMFLT
            case 19: copy(8); break;             // LUA_TNUMINT
            case 4: case 20: string(); break;    // LUA_TSHRSTR / LUA_TLNGSTR
            default: ok = false; break;
            }
        }
        n = u32();           // upvalues (instack, idx bytes)
        emitU32(n);
        copy((size_t)n * 2);
        n = u32();           // protos
        emitU32(n);
        for (uint32_t i = 0; i < n && ok; ++i) function();
        n = u32();           // debug: lineinfo ints
        emitU32(n);
        copy((size_t)n * 4);
        n = u32();           // debug: locvars
        emitU32(n);
        for (uint32_t i = 0; i < n && ok; ++i) {
            string();
            copy(8);         // startpc, endpc
        }
        n = u32();           // debug: upvalue names
        emitU32(n);
        for (uint32_t i = 0; i < n && ok; ++i) string();
    }
};
}

static bool convertLua53Chunk32to64(const std::vector<uint8_t> &in, std::vector<uint8_t> &out)
{
    static const uint8_t kHead[] = {0x1b, 'L', 'u', 'a', 0x53, 0x00, 0x19, 0x93, 0x0d, 0x0a, 0x1a, 0x0a};
    if (in.size() < 34 || memcmp(in.data(), kHead, sizeof(kHead)) != 0) return false;
    // sizeof(int)=4, sizeof(size_t)=4 (32-bit build), sizeof(Instruction)=4,
    // sizeof(lua_Integer)=8, sizeof(lua_Number)=8
    if (in[12] != 4 || in[13] != 4 || in[14] != 4 || in[15] != 8 || in[16] != 8) return false;
    Lua53Chunk32Reader r(in);
    r.copy(13); // signature..size of int (indices 0..12)
    uint8_t sz8 = 8; // sizeof(size_t) on the 64-bit host Lua (index 13)
    r.emit(&sz8, 1);
    r.emit(&in[14], 3); // Instruction, lua_Integer, lua_Number sizes
    r.p = 17;           // skip past header fields to LUAC_INT
    r.copy(16);         // LUAC_INT, LUAC_NUM
    uint8_t nup = r.u8();
    if (!r.ok) return false;
    r.emit(&nup, 1);
    r.function();
    if (!r.ok || r.p != in.size()) return false;
    out = std::move(r.out);
    return true;
}

static bool runChunk(lua_State *L, const std::string &name, const std::vector<uint8_t> &bytes, std::string &err)
{
    std::vector<uint8_t> converted;
    const std::vector<uint8_t> *chunk = &bytes;
    if (bytes.size() > 4 && bytes[0] == 0x1b) {
        if (convertLua53Chunk32to64(bytes, converted)) {
            if (G && G->logOn) G->log("converted 32-bit Lua 5.3 chunk %s (%zu -> %zu bytes)", name.c_str(), bytes.size(), converted.size());
            chunk = &converted;
        }
    }
    if (luaL_loadbuffer(L, (const char *)chunk->data(), chunk->size(), name.c_str()) != LUA_OK) {
        const char *m = lua_tostring(L, -1);
        err = name + ": load: " + (m ? m : "?");
        lua_pop(L, 1);
        return false;
    }
    if (lua_pcall(L, 0, 0, 0) != LUA_OK) {
        const char *m = lua_tostring(L, -1);
        err = name + ": " + (m ? m : "?");
        lua_pop(L, 1);
        return false;
    }
    return true;
}


// ---------------------------------------------------------------------------
// LuaUI public interface
// ---------------------------------------------------------------------------
LuaUI::LuaUI() {}
LuaUI::~LuaUI() { shutdown(); }

bool LuaUI::init(ResourceManager &res, const std::string &gameDir, const std::string &dataDir,
                 SDL_Renderer *ren, const Callbacks &cb)
{
    if (d_) shutdown();
    d_ = new LuaUIImpl();
    G = d_;
    d_->res = &res;
    d_->ren = ren;
    d_->gameDir = gameDir;
    d_->dataDir = dataDir;
    d_->cb = cb;
    d_->t0 = d_->now = monotonicNow();

    // pick CJK font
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
    for (auto p : fontCandidates)
        if (fileExists(p)) { d_->fontPath = p; break; }

    lua_State *L = luaL_newstate();
    if (!L) {
        d_->lastError = "luaL_newstate failed";
        d_->ok = false;
        return false;
    }
    d_->L = L;
    luaL_openlibs(L);
    registerAPI(L);

    // Load the script suite.  LegacyGame.lua defines the shared globals
    // (g_EnableNMS, g_Menu, ...) that the menu scripts depend on at load time,
    // so it must run before the menus; the remaining files follow the game's
    // own LegacyGame.inc include order (newer titles add UI_TitleMenu,
    // NextScene, DLC overrides, ...).
    auto loadLua = [&](const std::string &s) {
        std::vector<uint8_t> bytes;
        std::string file = s + ".lua";
        if (!res.read(file, ResKind::Script, bytes)) {
            if (!res.read(s + "_utf8.lua", ResKind::Script, bytes)) {
                d_->log("script not found: %s", file.c_str());
                return;
            }
        }
        std::string err;
        if (!runChunk(L, s.c_str(), bytes, err)) {
            d_->lastError = err;
            d_->ok = false;
            d_->log("LOAD FAIL %s", err.c_str());
        } else if (d_->logOn) {
            d_->log("loaded script %s (%zu bytes)", s.c_str(), bytes.size());
        }
    };
    std::vector<std::string> chain;
    const char *meta[] = {"ArcFileName", "GameInfo", "LegacyGame_utf8", "LocalizeInfo",
                          "VariableSize", "VersionInfo"};
    for (auto m : meta) chain.push_back(m);
    chain.push_back("LegacyGame");
    std::vector<uint8_t> inc;
    bool haveInc = res.read("LegacyGame.inc", ResKind::Script, inc);
    if (haveInc) {
        std::string text((const char *)inc.data(), inc.size());
        size_t p = 0;
        while (p < text.size()) {
            size_t e = text.find('\n', p);
            if (e == std::string::npos) e = text.size();
            std::string line = text.substr(p, e - p);
            p = e + 1;
            while (!line.empty() && (line.back() == '\r' || line.back() == ' ' || line.back() == '\t')) line.pop_back();
            size_t c = line.find("--");
            if (c != std::string::npos) line.resize(c);
            size_t q1 = line.find('"');
            size_t q2 = q1 == std::string::npos ? std::string::npos : line.find('"', q1 + 1);
            if (q1 != std::string::npos && q2 != std::string::npos) chain.push_back(line.substr(q1 + 1, q2 - q1 - 1));
        }
    }
    if (!haveInc) {
        const char *fallback[] = {"menu_base", "ui_button", "ui_GaugeBar", "ui_language", "ui_scrollbar",
                                  "menu_config", "menu_gallery"};
        for (auto s : fallback) chain.push_back(s);
        chain.push_back("UI_TitleMenu");
        chain.push_back("NextScene");
    }
    {
        std::vector<std::string> uniq;
        for (auto &s : chain) {
            if (s == "LegacyGame" || s == "LegacyGame_utf8") continue;
            if (std::find(uniq.begin(), uniq.end(), s) == uniq.end()) uniq.push_back(s);
        }
        // load meta + LegacyGame first, then includes in order
        std::vector<std::string> order;
        for (auto m : meta) if (std::find(order.begin(), order.end(), m) == order.end()) order.push_back(m);
        order.push_back("LegacyGame");
        for (auto &s : uniq) if (std::find(order.begin(), order.end(), s) == order.end()) order.push_back(s);
        for (auto &s : order) loadLua(s);
    }
    if (!d_->ok) return false;
    // Some LegacyGame builds route right-button-down through the native engine
    // directly (the scripts only define onRButtonDownMessageWindow /
    // onRButtonDownDialog and the per-menu MenuRButtonDown handlers, but no
    // global onRButtonDown). Mirror onRButtonUp's routing when the global is
    // missing so right-click reaches the script's RD handling (hide message
    // window / open context menu / stop skip).
    static const char *kRButtonFallback =
        "if onRButtonDown == nil then "
        "  onRButtonDown = function(setName, a1, a2, a3, a4, a5)\n"
        "    if setName == 'system' then\n"
        "      if onRButtonDownMessageWindow then onRButtonDownMessageWindow(setName, a1, a2, a3, a4, a5) end\n"
        "    elseif setName == 'dialog' then\n"
        "      if onRButtonDownDialog then onRButtonDownDialog(setName, a1, a2, a3, a4, a5) end\n"
        "    else\n"
        "      local info = g_cmdLineInfo and g_cmdLineInfo.ptr\n"
        "      if info and info.MenuInf and setName == info.MenuInf.SetName then\n"
        "        if info.MenuRButtonDown then info:MenuRButtonDown(setName, a1, a2, a3, a4, a5) end\n"
        "        return\n"
        "      end\n"
        "      if g_Menu then\n"
        "        for _, m in pairs(g_Menu) do\n"
        "          if m.ptr and m.ptr.MenuInf and setName == m.ptr.MenuInf.SetName then\n"
        "            if m.ptr.MenuRButtonDown then m.ptr:MenuRButtonDown(setName, a1, a2, a3, a4, a5) end\n"
        "            break\n"
        "          end\n"
        "        end\n"
        "      end\n"
        "    end\n"
        "  end\n"
        "end";
    if (luaL_dostring(L, kRButtonFallback) != LUA_OK) {
        const char *m = lua_tostring(L, -1);
        d_->log("rbutton fallback: %s", m ? m : "?");
        lua_pop(L, 1);
    }
    d_->initialized = true;
    return true;
}

void LuaUI::installMenuCompat()
{
    if (!d_ || !d_->L) return;
    // Some newer script suites (e.g. KISAKUTACHI, engine 1.96 2019 build) call
    // g_MenuMsgWin:InitGesture() from changeLanguage() / initSelect(), but no
    // longer define the Lua method themselves: the native engine's message
    // window class provides it (older suites such as Great Deceiver still ship
    // the Lua implementation, which builds the click-wait arrow overlay).  This
    // emulator's Arrow/ArrowView layers are already built by the script's
    // message-window init, so provide a no-op native-hook fallback when the
    // script lacks it; otherwise changeLanguage aborts with "attempt to call a
    // nil value (method 'InitGesture')" and the choice window falls back to the
    // host's plain boxes.  Must run after initSystemScreen() creates g_MenuMsgWin.
    static const char *kInitGestureFallback =
        "if type(g_MenuMsgWin) == 'table' and g_MenuMsgWin.InitGesture == nil then\n"
        "  function g_MenuMsgWin:InitGesture(...) return true end\n"
        "end";
    if (luaL_dostring(d_->L, kInitGestureFallback) != LUA_OK) {
        const char *m = lua_tostring(d_->L, -1);
        d_->log("InitGesture fallback: %s", m ? m : "?");
        lua_pop(d_->L, 1);
    }
}

void LuaUI::shutdown()
{
    if (!d_) return;
    if (d_->L) {
        for (auto &kv : d_->loadProcs)
            if (kv.second != LUA_NOREF) luaL_unref(d_->L, LUA_REGISTRYINDEX, kv.second);
        d_->loadProcs.clear();
        lua_close(d_->L);
        d_->L = nullptr;
    }
    if (d_->ren) {
        for (auto &kv : d_->texCache) if (kv.second) SDL_DestroyTexture(kv.second);
        for (auto &kv : d_->textTex) if (kv.second) SDL_DestroyTexture(kv.second);
        for (auto &kv : d_->blurTexCache) if (kv.second) SDL_DestroyTexture(kv.second);
        for (auto &kv : d_->logThumbTex) if (kv.second) SDL_DestroyTexture(kv.second);
        if (d_->previewSnap) SDL_DestroyTexture(d_->previewSnap);
    }
    for (auto &kv : d_->fonts) if (kv.second) TTF_CloseFont(kv.second);
    d_->fonts.clear();
    d_->texCache.clear();
    d_->fileTexInfo.clear();
    d_->textTex.clear();
    delete d_;
    d_ = nullptr;
    if (G == nullptr || G == d_) G = nullptr;
}
void LuaUI::setEngineVersion(double v)
{
    if (d_) d_->engineVersion = v;
}

void LuaUI::setRenderScale(float scale)
{
    if (!d_) return;
    if (scale < 1.f) scale = 1.f;
    if (scale > 3.f) scale = 3.f;
    if (std::fabs(scale - d_->renderScale) < 0.001f) return;
    d_->renderScale = scale;
    for (auto &kv : d_->textTex)
        if (kv.second) SDL_DestroyTexture(kv.second);
    d_->textTex.clear();
    d_->logHeightCache.clear();
}


void LuaUI::update(double dt)
{
    if (!d_ || !d_->L) return;
    d_->now += dt;
    if (d_->pendingPostMouseMove) {
        d_->pendingPostMouseMove = false;
        onMouseMove(d_->mouseX, d_->mouseY);
    }
    d_->tickAnimations();
    d_->tickEffects(dt);
    d_->tickTransitions(dt);
    if (!d_->pendingMessageOutEnds.empty()) {
        std::vector<std::string> names;
        names.swap(d_->pendingMessageOutEnds);
        for (auto &nm : names) {
            if (!hasFunction("onMessageOutEnd")) break;
            lua_getglobal(d_->L, "onMessageOutEnd");
            if (lua_isfunction(d_->L, -1)) {
                lua_pushstring(d_->L, nm.c_str());
                if (lua_pcall(d_->L, 1, 0, 0) != LUA_OK) d_->setErr("onMessageOutEnd");
            } else lua_pop(d_->L, 1);
        }
    }
    // Per-frame script update: the native engine calls addFrame(setName, deltaMs)
    // for each active layer set (drives SaveJob refresh, auto-mode preview timer,
    // tip/log fades, sliders, etc.).
    if (d_->initialized) {
        for (auto &sp : d_->sets) {
            bool anyVis = false;
            for (auto &lp : sp->layers) if (lp->visible) { anyVis = true; break; }
            if (!anyVis) continue;
            lua_getglobal(d_->L, "addFrame");
            if (lua_isfunction(d_->L, -1)) {
                lua_pushstring(d_->L, sp->name.c_str());
                lua_pushnumber(d_->L, dt * 1000.0);
                if (lua_pcall(d_->L, 2, 0, 0) != LUA_OK) d_->setErr("addFrame");
            } else {
                lua_pop(d_->L, 1);
            }
        }
    }
    // Native "log draw" hook: the backlog script positions its scene-jump
    // icons and the per-line voice button (hover -> textCursor) inside
    // onLogDraw -> drawSceneJumpIcon -> FocusAfterCall -> TextFocus.
    if (d_->initialized && hasFunction("onLogDraw")) {
        LayerSet *logSet = d_->getSet("messageLog");
        bool logVisible = false;
        if (logSet) {
            for (auto &lp : logSet->layers) if (lp->visible) { logVisible = true; break; }
        }
        if (logVisible) d_->callGlobal("onLogDraw", 0, 0, "onLogDraw");
    }
    if (d_->initialized && hasFunction("isSystemEffect")) {
        if (lua_getglobal(d_->L, "isSystemEffect") == LUA_TFUNCTION) {
            if (lua_pcall(d_->L, 0, 0, 0) != LUA_OK) {
                const char *m = lua_tostring(d_->L, -1);
                std::string em = std::string("isSystemEffect: ") + (m ? m : "?");
                if (em != d_->lastError) {
                    d_->lastError = em;
                    d_->log("ERROR %s", d_->lastError.c_str());
                }
                lua_pop(d_->L, 1);
            }
        } else {
            lua_pop(d_->L, 1);
        }
    }
    // Per-frame message-window menu update (native engine drives the script's
    // MessageWindow MenuEffect / button focus / hover toolbar).
    if (d_->initialized && hasFunction("isSystemEffect")) {
        static const char *kMsgUpdate =
            "if g_MenuMsgWin and g_MenuMsgWin.MenuEffect then g_MenuMsgWin:MenuEffect() end\n"
            // The native engine refreshes the toolbar button states (active
            // check marks, enable/disable, lock/skip icons) through the
            // script's global setButtonState() whenever state changes; the
            // script only calls it from openMessageWindowWoEffect itself, so
            // without this poll the clothing check mark only updates after the
            // toolbar is rebuilt (e.g. on hover refresh).
            "if setButtonState then setButtonState() end";
        if (luaL_dostring(d_->L, kMsgUpdate) != LUA_OK) d_->setErr("msgUpdate");
    }
    // Native per-frame select-window poll: the native engine calls the script's
    // global isSelectEffect(), which runs g_MenuMsgWin:SelectEffect().  That
    // detects when the SelDisp effect finished, runs SelectEffectEndJob
    // (removes the select layers) and clears MenuInf.select_effect.  Without
    // this poll select_effect stays true after closeSelect and
    // GetMenuMouseEnable() keeps rejecting message-window toolbar clicks.
    if (d_->initialized && hasFunction("isSelectEffect")) {
        if (lua_getglobal(d_->L, "isSelectEffect") == LUA_TFUNCTION) {
            if (lua_pcall(d_->L, 0, 0, 0) != LUA_OK) {
                const char *m = lua_tostring(d_->L, -1);
                std::string em = std::string("isSelectEffect: ") + (m ? m : "?");
                if (em != d_->lastError) {
                    d_->lastError = em;
                    d_->log("ERROR %s", d_->lastError.c_str());
                }
                lua_pop(d_->L, 1);
            }
        } else {
            lua_pop(d_->L, 1);
        }
    }
    // Per-frame overlay/gesture-hint update (called by the native engine every frame).
    // updateOverlay(gestureIndex, mouseActive, elapsedMs): with mouseActive=false and
    // elapsedMs below the 300ms long-press threshold the script hides the hint layers.
    if (d_->initialized && hasFunction("updateOverlay")) {
        lua_getglobal(d_->L, "updateOverlay");
        if (lua_isfunction(d_->L, -1)) {
            lua_pushinteger(d_->L, d_->gestureDir);
            lua_pushboolean(d_->L, d_->gestureActive ? 1 : 0);
            lua_pushinteger(d_->L, d_->gestureElapsedMs);
            if (lua_pcall(d_->L, 3, 0, 0) != LUA_OK) {
                const char *m = lua_tostring(d_->L, -1);
                if (d_->ok) {
                    d_->lastError = std::string("updateOverlay: ") + (m ? m : "?");
                    d_->log("ERROR %s", d_->lastError.c_str());
                }
                lua_pop(d_->L, 1);
            }
        } else {
            lua_pop(d_->L, 1);
        }
    }
}

void LuaUI::render()
{
    if (!d_ || !d_->ren) return;
    bool capturedThisFrame = false;
    for (auto &sp : d_->sets) {
        // A pending RequestPreview captures the frame rendered so far (title /
        // scene, before the config set itself) on first encountering a preview
        // layer, then keeps serving that snapshot to every preview layer.
        if (!capturedThisFrame && d_->previewCapturePending && d_->setHasActivePreview(sp.get())) {
            capturedThisFrame = true;
            if (d_->capturePreviewSnapshot()) d_->previewCapturePending = false;
        }
        d_->renderLayerSet(sp.get());
    }
}

bool LuaUI::onMouseMove(int x, int y)
{
    if (!d_ || !d_->L) return false;
    d_->mouseX = x;
    d_->mouseY = y;
    d_->lastMouseMoveAt = d_->now;
    if (!d_->initialized) return false;
    LayerSet *ts = d_->inputSet();
    if (!ts) return d_->paused;
    int hit = d_->hitTestSet(ts, (float)x, (float)y);
    lua_getglobal(d_->L, "onMouseMove");
    if (lua_isfunction(d_->L, -1)) {
        lua_pushstring(d_->L, ts->name.c_str());
        lua_pushinteger(d_->L, -1);
        lua_pushinteger(d_->L, hit);
        lua_pushinteger(d_->L, x);
        lua_pushinteger(d_->L, y);
        lua_pushboolean(d_->L, 0);
        if (lua_pcall(d_->L, 6, 0, 0) != LUA_OK) d_->setErr("onMouseMove");
    } else {
        lua_pop(d_->L, 1);
    }
    return hit >= 0 || d_->paused;
}

static void dispatchButton(LuaUIImpl *d, const char *fn, int x, int y)
{
    if (!d->initialized) return;
    LayerSet *ts = d->inputSet();
    if (!ts) return;
    int hit = d->hitTestSet(ts, (float)x, (float)y);
    if (d->logOn && hit >= 0)
        d->log("%s %s hit=%d at (%d,%d)", fn, ts->name.c_str(), hit, x, y);
    lua_getglobal(d->L, fn);
    if (lua_isfunction(d->L, -1)) {
        lua_pushstring(d->L, ts->name.c_str());
        lua_pushinteger(d->L, -1);
        lua_pushinteger(d->L, hit);
        lua_pushinteger(d->L, x);
        lua_pushinteger(d->L, y);
        lua_pushboolean(d->L, 0);
        if (lua_pcall(d->L, 6, 0, 0) != LUA_OK) d->setErr(fn);
    } else {
        lua_pop(d->L, 1);
    }
}

bool LuaUI::onMouseDown(int x, int y, int button)
{
    if (!d_ || !d_->L) return false;
    d_->mouseX = x;
    d_->mouseY = y;
    int hitAny = 0;
    if (d_->initialized) {
        LayerSet *ts = d_->inputSet();
        if (ts) {
            int h = d_->hitTestSet(ts, (float)x, (float)y);
            if (h >= 0) {
                hitAny = 1;
                if (d_->logOn) d_->log("onMouseDown (%d,%d,btn%d) %s hit=%d", x, y, button, ts->name.c_str(), h);
            }
        }
    }
    // Native AdvHD has no onRButtonDown Lua callback: right clicks are
    // delivered only on release through onRButtonUp (which the script routes
    // to onRButtonDownMessageWindow -> g_MenuMsgWin:MenuRButtonDown where the
    // hide toggling lives).  Dispatching both down and up toggled hide twice.
    const char *fn = button == SDL_BUTTON_LEFT ? "onLButtonDown"
                     : button == SDL_BUTTON_MIDDLE ? "onMButtonDown" : nullptr;
    if (fn) dispatchButton(d_, fn, x, y);
    return hitAny || d_->paused;
}

bool LuaUI::onMouseUp(int x, int y, int button)
{
    if (!d_ || !d_->L) return false;
    d_->mouseX = x;
    d_->mouseY = y;
    const char *fn = button == SDL_BUTTON_LEFT ? "onLButtonUp"
                     : button == SDL_BUTTON_RIGHT ? "onRButtonUp"
                     : button == SDL_BUTTON_MIDDLE ? "onMButtonUp" : nullptr;
    if (fn) dispatchButton(d_, fn, x, y);
    return d_->paused;
}

bool LuaUI::onMouseWheel(int delta)
{
    if (!d_ || !d_->L || !d_->initialized) return false;
    LayerSet *ts = d_->inputSet();
    if (!ts) return d_->paused;
    lua_getglobal(d_->L, "onMouseWheel");
    if (lua_isfunction(d_->L, -1)) {
        lua_pushstring(d_->L, ts->name.c_str());
        lua_pushinteger(d_->L, delta);
        if (lua_pcall(d_->L, 2, 0, 0) != LUA_OK) d_->setErr("onMouseWheel");
    } else {
        lua_pop(d_->L, 1);
    }
    return d_->paused;
}

bool LuaUI::commandLineActive() const
{
    return d_ && d_->cmdLineActive;
}

void LuaUI::commandLineInput(const std::string &utf8)
{
    if (!d_ || !d_->cmdLineActive || utf8.empty()) return;
    int n = utf8CodepointCount(d_->cmdLineText);
    if (d_->cmdLineMax > 0 && n >= d_->cmdLineMax) return;
    d_->cmdLineText += utf8;
    Layer *l = d_->findLayer(d_->cmdLineSet.c_str(), d_->cmdLineKey.c_str());
    if (l) {
        if (d_->cmdLinePassword) l->text.assign((size_t)utf8CodepointCount(d_->cmdLineText), '*');
        else l->text = d_->cmdLineText;
    }
}

void LuaUI::commandLineBackspace()
{
    if (!d_ || !d_->cmdLineActive || d_->cmdLineText.empty()) return;
    // remove last UTF-8 codepoint
    size_t i = d_->cmdLineText.size();
    while (i > 0 && isUtf8Cont((unsigned char)d_->cmdLineText[i - 1])) --i;
    if (i > 0) --i;
    d_->cmdLineText.erase(i);
    Layer *l = d_->findLayer(d_->cmdLineSet.c_str(), d_->cmdLineKey.c_str());
    if (l) {
        if (d_->cmdLinePassword) l->text.assign((size_t)utf8CodepointCount(d_->cmdLineText), '*');
        else l->text = d_->cmdLineText;
    }
}

void LuaUI::commandLineCommit()
{
    if (!d_ || !d_->cmdLineActive) return;
    d_->cmdLineActive = false;
    const std::string set = d_->cmdLineSet;
    const std::string text = d_->cmdLineText;
    if (d_->L && hasFunction("onIMEnd")) {
        lua_getglobal(d_->L, "onIMEnd");
        if (lua_isfunction(d_->L, -1)) {
            lua_pushstring(d_->L, set.c_str());
            lua_pushstring(d_->L, text.c_str());
            lua_pushinteger(d_->L, 1);
            if (lua_pcall(d_->L, 3, 0, 0) != LUA_OK) d_->setErr("onIMEnd");
        } else lua_pop(d_->L, 1);
    }
}

bool LuaUI::onKey(int keycode, bool down)
{
    if (!d_ || !d_->L || !d_->initialized) return false;
    if (!down) return false;
    int code = keycode;
    switch (keycode) {
    case SDLK_UP: code = KEY_UP; break;
    case SDLK_DOWN: code = KEY_DOWN; break;
    case SDLK_LEFT: code = KEY_LEFT; break;
    case SDLK_RIGHT: code = KEY_RIGHT; break;
    case SDLK_RETURN: case SDLK_KP_ENTER: code = KEY_ENTER; break;
    case SDLK_SPACE: code = KEY_SPACE; break;
    case SDLK_PAGEUP: code = KEY_PAGEUP; break;
    case SDLK_PAGEDOWN: code = KEY_PAGEDOWN; break;
    case SDLK_HOME: code = KEY_HOME; break;
    case SDLK_END: code = KEY_END; break;
    default: break;
    }
    LayerSet *ts = d_->inputSet();
    if (!ts) return d_->paused;
    lua_getglobal(d_->L, "onKeyDown");
    if (lua_isfunction(d_->L, -1)) {
        lua_pushstring(d_->L, ts->name.c_str());
        lua_pushinteger(d_->L, code);
        lua_pushinteger(d_->L, 0);
        lua_pushinteger(d_->L, 0);
        if (lua_pcall(d_->L, 4, 0, 0) != LUA_OK) d_->setErr("onKeyDown");
    } else {
        lua_pop(d_->L, 1);
    }
    return d_->paused;
}

bool LuaUI::hasGlobal(const char *name) const
{
    if (!d_ || !d_->L || !name) return false;
    lua_getglobal(d_->L, name);
    bool e = !lua_isnil(d_->L, -1);
    lua_pop(d_->L, 1);
    return e;
}

void LuaUI::setLastSavedSlot(int slot)
{
    if (d_) d_->lastSavedSlot = slot;
}

bool LuaUI::scriptSelectActive() const
{
    return d_ && d_->scriptSelectActive;
}

std::string LuaUI::saveComment() const
{
    return (d_ && d_->saveCommentSet) ? d_->saveComment : std::string();
}

void LuaUI::clearSaveComment()
{
    if (d_) { d_->saveComment.clear(); d_->saveCommentSet = false; }
}

bool LuaUI::startSelectMenu(const std::vector<std::string> &texts)
{
    if (!d_ || !d_->L || texts.empty()) return false;
    if (!hasFunction("initSelect")) return false;
    d_->selectTexts = texts;
    lua_State *L = d_->L;
    int top = lua_gettop(L);
    lua_getglobal(L, "initSelect");
    lua_pushinteger(L, (lua_Integer)texts.size());
    if (lua_pcall(L, 1, 0, 0) != LUA_OK) {
        d_->setErr("initSelect");
        lua_settop(L, top);
        return false;
    }
    lua_settop(L, top);
    d_->scriptSelectActive = true;
    // The script creates text layers keyed by getLocalSelectText(1..n) =
    // SelTxt001... with the localized key scheme; they only carry the key as
    // layer id, so fill in the actual choice strings here (the native engine
    // supplies the ShowChoice texts).
    for (size_t i = 0; i < texts.size(); ++i) {
        std::string key;
        lua_getglobal(L, "getLocalSelectText");
        if (lua_isfunction(L, -1)) {
            lua_pushinteger(L, (lua_Integer)(i + 1));
            if (lua_pcall(L, 1, 1, 0) == LUA_OK && lua_isstring(L, -1))
                key = lua_tostring(L, -1);
            else
                d_->setErr("getLocalSelectText");
            lua_pop(L, 1);
        } else {
            lua_pop(L, 1);
        }
        if (key.empty()) continue;
        LayerSet *s = d_->getSet("system");
        Layer *l = s ? d_->findLayer(s, key.c_str()) : nullptr;
        if (l && l->isText) {
            // Keep the style configured by the script's CLegacyFontInfo.add
            // (font/size/colour/edge); only the label text comes from ShowChoice.
            l->text = texts[i];
            if (l->fontSize <= 0) l->fontSize = 20;
            l->visible = true;
        }
    }
    return true;
}

int LuaUI::selectItemAt(int x, int y) const
{
    if (!d_ || !d_->scriptSelectActive) return -1;
    // Only pick a choice when the select window's "system" layer set is the
    // active input target.  If another modal Lua menu (save/load page, config,
    // confirm dialog, ...) is open on top, clicks belong to that menu and must
    // not fall through to the choice bars underneath.
    LayerSet *s = d_->getSet("system");
    if (!s) return -1;
    if (d_->inputSet() != s) return -1;
    for (size_t i = 0; i < d_->selectTexts.size(); ++i) {
        char key[32];
        snprintf(key, sizeof(key), "SelWnd%03zu", i + 1);
        Layer *l = d_->findLayer(s, key);
        if (!l || !l->visible) continue;
        float ox, oy, a, scx, scy;
        bool vis = false;
        d_->worldOrigin(s, l, ox, oy, vis, a, scx, scy);
        if (!vis || a <= 0.2f) continue;
        for (auto &sub : l->subs) {
            if (!sub.visible || sub.sx <= 0.f || sub.sy <= 0.f) continue;
            if (sub.w <= 1.f || sub.h <= 1.f) continue;
            float sx = ox + sub.x * scx;
            float sy = oy + sub.y * scy;
            float sw = sub.w * sub.sx * scx;
            float sh = sub.h * sub.sy * scy;
            if (x >= sx && x < sx + sw && y >= sy && y < sy + sh) return (int)i;
        }
    }
    return -1;
}

void LuaUI::clearSelectMenu()
{
    if (!d_ || !d_->L || !d_->scriptSelectActive) return;
    d_->scriptSelectActive = false;
    lua_State *L = d_->L;
    int top = lua_gettop(L);
    lua_getglobal(L, "g_MenuMsgWin");
    if (lua_istable(L, -1)) {
        lua_getfield(L, -1, "closeSelect");
        if (lua_isfunction(L, -1)) {
            lua_pushvalue(L, -2);
            lua_pushinteger(L, 1);
            if (lua_pcall(L, 2, 0, 0) != LUA_OK) d_->setErr("closeSelect");
        }
    }
    lua_settop(L, top);
}

bool LuaUI::hasFunction(const char *name) const
{
    if (!d_ || !d_->L) return false;
    lua_getglobal(d_->L, name);
    bool f = lua_isfunction(d_->L, -1);
    lua_pop(d_->L, 1);
    return f;
}

bool LuaUI::callVoid(const char *name)
{
    if (!d_ || !d_->L) return false;
    lua_getglobal(d_->L, name);
    if (!lua_isfunction(d_->L, -1)) { lua_pop(d_->L, 1); return false; }
    if (lua_pcall(d_->L, 0, 0, 0) != LUA_OK) { d_->setErr(name); return false; }
    return true;
}
bool LuaUI::callMenuWindowMethod(const char *method)
{
    // g_MenuMsgWin:<method>() — native-hook style calls on the script's
    // message-window object (e.g. resetSkipIcon / resetAutoIcon).
    if (!d_ || !d_->L || !method) return false;
    int top = lua_gettop(d_->L);
    lua_getglobal(d_->L, "g_MenuMsgWin");
    if (!lua_istable(d_->L, -1)) { lua_settop(d_->L, top); return false; }
    lua_getfield(d_->L, -1, method);
    if (!lua_isfunction(d_->L, -1)) { lua_settop(d_->L, top); return false; }
    lua_pushvalue(d_->L, -2);
    if (lua_pcall(d_->L, 1, 0, 0) != LUA_OK) { d_->setErr(method); lua_settop(d_->L, top); return false; }
    lua_settop(d_->L, top);
    return true;
}
bool LuaUI::callInt(const char *name, int a)
{
    if (!d_ || !d_->L) return false;
    lua_getglobal(d_->L, name);
    if (!lua_isfunction(d_->L, -1)) { lua_pop(d_->L, 1); return false; }
    lua_pushinteger(d_->L, a);
    if (lua_pcall(d_->L, 1, 0, 0) != LUA_OK) { d_->setErr(name); return false; }
    return true;
}
bool LuaUI::callIntInt(const char *name, int a, int b)
{
    if (!d_ || !d_->L) return false;
    lua_getglobal(d_->L, name);
    if (!lua_isfunction(d_->L, -1)) { lua_pop(d_->L, 1); return false; }
    lua_pushinteger(d_->L, a);
    lua_pushinteger(d_->L, b);
    if (lua_pcall(d_->L, 2, 0, 0) != LUA_OK) { d_->setErr(name); return false; }
    return true;
}
bool LuaUI::callString(const char *name, const std::string &a)
{
    if (!d_ || !d_->L) return false;
    lua_getglobal(d_->L, name);
    if (!lua_isfunction(d_->L, -1)) { lua_pop(d_->L, 1); return false; }
    lua_pushlstring(d_->L, a.data(), a.size());
    if (lua_pcall(d_->L, 1, 0, 0) != LUA_OK) { d_->setErr(name); return false; }
    return true;
}
bool LuaUI::callStringInt(const char *name, const std::string &a, int b)
{
    if (!d_ || !d_->L) return false;
    lua_getglobal(d_->L, name);
    if (!lua_isfunction(d_->L, -1)) { lua_pop(d_->L, 1); return false; }
    lua_pushlstring(d_->L, a.data(), a.size());
    lua_pushinteger(d_->L, b);
    if (lua_pcall(d_->L, 2, 0, 0) != LUA_OK) { d_->setErr(name); return false; }
    return true;
}
bool LuaUI::callOnGesture(int dir)
{
    if (!d_ || !d_->L) return false;
    lua_getglobal(d_->L, "onGesture");
    if (!lua_isfunction(d_->L, -1)) { lua_pop(d_->L, 1); return false; }
    lua_pushstring(d_->L, "system");
    lua_pushinteger(d_->L, 0);
    lua_pushinteger(d_->L, dir);
    lua_pushinteger(d_->L, 0);
    lua_pushinteger(d_->L, 0);
    lua_pushinteger(d_->L, 0);
    if (lua_pcall(d_->L, 6, 0, 0) != LUA_OK) { d_->setErr("onGesture"); return false; }
    return true;
}

void LuaUI::setGestureOverlay(int dir, bool active, int elapsedMs)
{
    if (!d_) return;
    d_->gestureDir = dir;
    d_->gestureActive = active;
    d_->gestureElapsedMs = elapsedMs;
}

bool LuaUI::callStringIntRet(const char *name, const std::string &a, int b, bool &isBool, bool &ret)
{
    isBool = false;
    ret = false;
    if (!d_ || !d_->L) return false;
    lua_getglobal(d_->L, name);
    if (!lua_isfunction(d_->L, -1)) { lua_pop(d_->L, 1); return false; }
    lua_pushlstring(d_->L, a.data(), a.size());
    lua_pushinteger(d_->L, b);
    if (lua_pcall(d_->L, 2, 1, 0) != LUA_OK) { d_->setErr(name); return false; }
    isBool = lua_isboolean(d_->L, -1) != 0;
    ret = lua_toboolean(d_->L, -1) != 0;
    lua_pop(d_->L, 1);
    return true;
}
bool LuaUI::getGlobalBool(const char *name) const
{
    if (!d_ || !d_->L) return false;
    lua_getglobal(d_->L, name);
    bool v = lua_toboolean(d_->L, -1) != 0;
    lua_pop(d_->L, 1);
    return v;
}

double LuaUI::getGlobalNumber(const char *name, double def) const
{
    if (!d_ || !d_->L) return def;
    lua_getglobal(d_->L, name);
    double v = lua_isnumber(d_->L, -1) ? lua_tonumber(d_->L, -1) : def;
    lua_pop(d_->L, 1);
    return v;
}

double LuaUI::callNumber(const char *name, double def) const
{
    if (!d_ || !d_->L || !name) return def;
    lua_State *L = d_->L;
    int top = lua_gettop(L);
    lua_getglobal(L, name);
    if (!lua_isfunction(L, -1)) { lua_settop(L, top); return def; }
    double v = def;
    if (lua_pcall(L, 0, 1, 0) == LUA_OK && lua_isnumber(L, -1)) v = lua_tonumber(L, -1);
    lua_settop(L, top);
    return v;
}

bool LuaUI::callBool(const char *name, bool v)
{
    if (!d_ || !d_->L) return false;
    lua_getglobal(d_->L, name);
    if (!lua_isfunction(d_->L, -1)) { lua_pop(d_->L, 1); return false; }
    lua_pushboolean(d_->L, v ? 1 : 0);
    if (lua_pcall(d_->L, 1, 0, 0) != LUA_OK) { d_->setErr(name); return false; }
    return true;
}

void LuaUI::setGameState(int id, bool v)
{
    if (d_) d_->state[id] = v;
}

bool LuaUI::getGameState(int id) const
{
    if (!d_) return false;
    auto it = d_->state.find(id);
    if (it != d_->state.end()) return it->second;
    switch (id) {
    case ST_ENABLELOAD: case ST_ENABLEQLOAD: case ST_ENABLESELECTLOAD:
    case ST_ENABLELOG: case ST_ENABLESKIP: case ST_ENABLEVOICEREPEAT:
        return true;
    default: return false;
    }
}

void LuaUI::appendLog(const std::string &name, const std::string &text, const std::string &voice)
{
    if (!d_) return;
    std::string line;
    if (!name.empty()) { line = name; if (!text.empty()) line += "　"; }
    line += text;
    if (d_->logVoices.size() < d_->logLines.size()) d_->logVoices.resize(d_->logLines.size());
    d_->logLines.push_back(line);
    d_->logVoices.push_back(voice);
    if (d_->logThumbs.size() < d_->logLines.size()) d_->logThumbs.emplace_back();
    if (d_->logThumbSerials.size() < d_->logLines.size()) d_->logThumbSerials.push_back(0);
    if (d_->logLines.size() > 200) {
        d_->logLines.erase(d_->logLines.begin());
        d_->logVoices.erase(d_->logVoices.begin());
        if (!d_->logThumbs.empty()) d_->logThumbs.erase(d_->logThumbs.begin());
        if (!d_->logThumbSerials.empty()) d_->logThumbSerials.erase(d_->logThumbSerials.begin());
    }
}

void LuaUI::setLogThumbnail(int idx, int w, int h, const void *pixels)
{
    if (!d_ || idx < 0 || !pixels || w <= 0 || h <= 0) return;
    if (idx >= (int)d_->logThumbs.size()) d_->logThumbs.resize(idx + 1);
    if ((int)d_->logThumbSerials.size() < (int)d_->logThumbs.size()) d_->logThumbSerials.resize(d_->logThumbs.size(), 0);
    // drop any previous GPU texture bound to this log line
    uint32_t old = d_->logThumbSerials[idx];
    if (old) {
        auto it = d_->logThumbTex.find(old);
        if (it != d_->logThumbTex.end()) {
            if (it->second) SDL_DestroyTexture(it->second);
            d_->logThumbTex.erase(it);
        }
    }
    const uint8_t *p = (const uint8_t *)pixels;
    d_->logThumbs[idx].assign(p, p + (size_t)w * (size_t)h * 4);
    d_->logThumbW = w;
    d_->logThumbH = h;
    d_->logThumbSerials[idx] = ++d_->logThumbSerialCounter;
    if (d_->logOn) d_->log("log thumbnail #%d (%dx%d)", idx, w, h);
}

void LuaUI::setLogThumbnailTexture(int idx, SDL_Texture *tex, int w, int h)
{
    if (!d_) { if (tex) SDL_DestroyTexture(tex); return; }
    if (idx < 0 || !tex || w <= 0 || h <= 0) {
        if (tex) SDL_DestroyTexture(tex);
        return;
    }
    if (idx >= (int)d_->logThumbs.size()) d_->logThumbs.resize(idx + 1);
    if ((int)d_->logThumbSerials.size() < (int)d_->logThumbs.size())
        d_->logThumbSerials.resize(d_->logThumbs.size(), 0);
    uint32_t old = d_->logThumbSerials[idx];
    if (old) {
        auto it = d_->logThumbTex.find(old);
        if (it != d_->logThumbTex.end()) {
            if (it->second) SDL_DestroyTexture(it->second);
            d_->logThumbTex.erase(it);
        }
    }
    d_->logThumbs[idx].clear();
    uint32_t serial = ++d_->logThumbSerialCounter;
    d_->logThumbSerials[idx] = serial;
    d_->logThumbTex[serial] = tex;
    d_->logThumbW = w;
    d_->logThumbH = h;
    // prune textures for log lines that are no longer present
    if (d_->logThumbTex.size() > 64) {
        for (auto tit = d_->logThumbTex.begin(); tit != d_->logThumbTex.end();) {
            if (tit->first == serial) { ++tit; continue; }
            bool used = false;
            for (uint32_t s2 : d_->logThumbSerials) if (s2 == tit->first) { used = true; break; }
            if (!used) {
                if (tit->second) SDL_DestroyTexture(tit->second);
                tit = d_->logThumbTex.erase(tit);
            } else ++tit;
        }
    }
    if (d_->logOn) d_->log("log thumbnail #%d (%dx%d, GPU)", idx, w, h);
}

void LuaUI::setLastLogVoice(const std::string &voice)
{
    if (!d_ || d_->logLines.empty()) return;
    if (d_->logVoices.size() < d_->logLines.size()) d_->logVoices.resize(d_->logLines.size());
    d_->logVoices.back() = voice;
}

int LuaUI::logCount() const
{
    return d_ ? (int)d_->logLines.size() : 0;
}

int LuaUI::soundVolume(const std::string &kind) const
{
    if (!d_ || !d_->L) return -1;
    lua_State *L = d_->L;
    int ret = -1;
    lua_getglobal(L, "g_volume");
    if (lua_istable(L, -1)) {
        int n = (int)lua_rawlen(L, -1);
        for (int i = 1; i <= n; ++i) {
            lua_rawgeti(L, -1, i);
            if (lua_istable(L, -1)) {
                lua_getfield(L, -1, "name");
                const char *nm = lua_tostring(L, -1);
                bool match = nm && kind == nm;
                lua_pop(L, 1);
                if (match) {
                    lua_getfield(L, -1, "vol");
                    if (lua_isnumber(L, -1)) ret = (int)std::lround(lua_tonumber(L, -1));
                    lua_pop(L, 1);
                    lua_pop(L, 1);
                    break;
                }
            }
            lua_pop(L, 1);
        }
    }
    lua_pop(L, 1);
    return ret;
}

std::string LuaUI::logVoiceAt(int idx) const
{
    if (!d_ || idx < 0 || idx >= (int)d_->logLines.size()) return std::string();
    if (idx >= (int)d_->logVoices.size()) return std::string();
    return d_->logVoices[idx];
}

void LuaUI::setMessageOpen(bool open)
{
    if (!d_) return;
    d_->state[ST_MSGOPEN] = open;
    // LUA_STATE_MSGHIDE is the script/user hide state (right-click / Close
    // button), not "no text on screen"; only the script toggles it.
}

void LuaUI::setMessageHidden(bool hidden)
{
    if (d_) d_->state[ST_MSGHIDE] = hidden;
}

bool LuaUI::hasMessageWindow() const
{
    if (!d_) return false;
    LayerSet *s = d_->getSet("system");
    return s && (d_->findLayer(s, "Txt01") || d_->findLayer(s, "Msg01"));
}

bool LuaUI::layerPos(const char *setName, const char *key, float &x, float &y) const
{
    if (!d_) return false;
    LayerSet *s = d_->getSet(setName);
    Layer *l = d_->findLayer(s, key);
    if (!l) return false;
    x = l->x; y = l->y;
    return true;
}

bool LuaUI::hasActiveEffect(const char *setName, const char *key, const char *name) const
{
    if (!d_) return false;
    LayerSet *s = d_->getSet(setName);
    Layer *l = d_->findLayer(s, key);
    if (!l) return false;
    for (auto &e : l->effects)
        if (e.active && (!name || e.name == name)) return true;
    for (auto &sub : l->subs)
        for (auto &e : sub.effects)
            if (e.active && (!name || e.name == name)) return true;
    return false;
}

void LuaUI::setMessageText(const std::string &name, const std::string &body)
{
    if (!d_) return;
    LayerSet *s = d_->getSet("system");
    if (!s) return;
    Layer *txt = d_->findLayer(s, "Txt01");
    if (txt && txt->isText) {
        // Keep the font, size and fill/edge colours the script configured
        // through fi_add()/setText()/changeColor().  Overwriting the size with
        // a fixed 32 px made the text far larger than the Lua layout (usually
        // 18-24 px), which also broke the script's line wrapping (extra lines).
        // Only fall back to defaults when the layer was never styled.
        txt->text = body;
        // Scripts that never call fi_add()/setText() for the message layers
        // (e.g. Torano) rely on the engine's default text format: 20 px.
        if (!txt->textStyled || txt->fontSize <= 0) txt->fontSize = 20;
        if (!txt->textHasColor) {
            txt->textARGB = 0xFFFFFFFF;
            txt->textColor[0] = txt->textColor[1] = txt->textColor[2] = txt->textColor[3] = 1.f;
        }
        if (txt->textScale <= 0.f || txt->textScale > 4.f) txt->textScale = 1.f;
        if (txt->w < 32.f) txt->w = 1600.f;
    }
    Layer *nm = d_->findLayer(s, "Name01");
    if (nm && nm->isText) {
        // Scripts that create the name layer hidden rely on the native engine
        // to toggle it with the presence of a speaker name.
        nm->visible = !name.empty();
        nm->text = name;
        if (!nm->textStyled || nm->fontSize <= 0) nm->fontSize = 20;
        if (!nm->textHasColor) {
            nm->textARGB = 0xFFE4AAFF;
            nm->textColor[0] = 1.f; nm->textColor[1] = 228.f / 255.f; nm->textColor[2] = 170.f / 255.f; nm->textColor[3] = 1.f;
        }
        if (nm->textScale <= 0.f || nm->textScale > 4.f) nm->textScale = 1.f;
    }
}

void LuaUI::setRegistryDword(const char *key, int value)
{
    if (d_ && key) {
        d_->registry[key] = value;
        d_->registryDirty = true;
    }
}

int LuaUI::getRegistryDword(const char *key, int def) const
{
    if (!d_ || !key) return def;
    auto it = d_->registry.find(key);
    return it == d_->registry.end() ? def : it->second;
}

void LuaUI::setRegistryDefault(const char *key, int value)
{
    if (d_ && key && d_->registry.find(key) == d_->registry.end()) {
        d_->registry[key] = value;
        d_->registryDirty = true;
    }
}

bool LuaUI::hasRegistryKey(const char *key) const
{
    return d_ && key && d_->registry.find(key) != d_->registry.end();
}

bool LuaUI::loadRegistryFile(const std::string &path)
{
    if (!d_) return false;
    std::string text;
    if (!readWholeFile(path, text)) return false;
    size_t pos = 0;
    int n = 0;
    while (pos < text.size()) {
        size_t end = text.find('\n', pos);
        std::string line = text.substr(pos, end == std::string::npos ? std::string::npos : end - pos);
        pos = (end == std::string::npos) ? text.size() : end + 1;
        if (!line.empty() && line.back() == '\r') line.pop_back();
        if (line.empty() || line[0] == '#') continue;
        size_t eq = line.find('=');
        if (eq == std::string::npos || eq == 0) continue;
        std::string k = line.substr(0, eq);
        const char *vs = line.c_str() + eq + 1;
        char *ve = nullptr;
        long v = strtol(vs, &ve, 10);
        if (ve == vs) continue;
        d_->registry[k] = (int)v;
        ++n;
    }
    d_->registryDirty = false;
    return n > 0;
}

bool LuaUI::saveRegistryFile(const std::string &path)
{
    if (!d_) return false;
    std::vector<std::string> keys;
    keys.reserve(d_->registry.size());
    for (auto &kv : d_->registry) keys.push_back(kv.first);
    std::sort(keys.begin(), keys.end());
    std::string out;
    for (auto &k : keys) {
        out += k;
        out += '=';
        out += std::to_string(d_->registry[k]);
        out += '\n';
    }
    bool ok = writeWholeFile(path, out);
    return ok;
}

bool LuaUI::flushRegistryFile(const std::string &path)
{
    if (!d_ || !d_->registryDirty) return true;
    bool ok = saveRegistryFile(path);
    if (ok) d_->registryDirty = false;
    return ok;
}

bool LuaUI::pokeSavePageRebuild()
{
    if (!d_ || !d_->L || !d_->initialized) return false;
    static const char *kPoke =
        "local p = g_Menu and g_Menu.Config and g_Menu.Config.ptr\n"
        "if p and p.SaveJob ~= nil then\n"
        "  if p.GetMenuActive and not p:GetMenuActive() then return 0 end\n"
        "  p.SaveJob = 1\n"
        "  return 1\n"
        "end\n"
        "return 0";
    if (luaL_dostring(d_->L, kPoke) != LUA_OK) {
        const char *m = lua_tostring(d_->L, -1);
        d_->log("pokeSavePageRebuild: %s", m ? m : "?");
        lua_pop(d_->L, 1);
        return false;
    }
    bool done = lua_tointeger(d_->L, -1) != 0;
    lua_pop(d_->L, 1);
    return done;
}

void LuaUI::syncConfigTabs()
{
    if (!d_ || !d_->L) return;
    static const char *kSync =
        "if g_Menu and g_Menu.Config and g_Menu.Config.ptr and g_configPage and g_configPage > 0 then\n"
        "  local p = g_Menu.Config.ptr\n"
        "  if p.SetConfigButtonActive and p.MenuInf and p.MenuInf.enabled then\n"
        "    p:SetConfigButtonActive(g_configPage)\n"
        "  end\n"
        "end";
    if (luaL_dostring(d_->L, kSync) != LUA_OK) {
        const char *m = lua_tostring(d_->L, -1);
        d_->log("syncConfigTabs: %s", m ? m : "?");
        lua_pop(d_->L, 1);
    }
}

void LuaUI::clearPaused()
{
    if (d_) d_->paused = false;
}

void LuaUI::dropModalMenus()
{
    if (!d_ || !d_->L) return;
    static const char *chunk =
        "if g_Menu and g_Menu.Config then g_Menu.Config.ptr = nil end; "
        "g_MenuDialog = nil; g_confirmDialog = 0; g_SavedDataUpdateWeight = nil; "
        "if cclass and cclass.lua_Layers then "
        "  local L = cclass.lua_Layers.create(cclass.lua_Layers); "
        "  L:remove('configBase'); L:remove('dialog'); L:remove('titleMenu'); "
        "end";
    if (luaL_dostring(d_->L, chunk) != LUA_OK) {
        const char *m = lua_tostring(d_->L, -1);
        d_->log("dropModalMenus: %s", m ? m : "?");
        lua_pop(d_->L, 1);
    }
}

const std::string &LuaUI::lastError() const
{
    static const std::string empty;
    return d_ ? d_->lastError : empty;
}
bool LuaUI::ok() const { return d_ && d_->ok; }
void LuaUI::setLog(bool v)
{
    if (d_) d_->logOn = v;
}
void LuaUI::setFlag(int id, bool v)
{
    if (d_) d_->flags[id] = v;
}
bool LuaUI::getFlag(int id) const
{
    if (!d_) return false;
    auto it = d_->flags.find(id);
    return it != d_->flags.end() && it->second;
}
void LuaUI::setVariable(int id, double v)
{
    if (d_) d_->vars[id] = v;
}
double LuaUI::getVariable(int id) const
{
    if (!d_) return 0.0;
    auto it = d_->vars.find(id);
    return it == d_->vars.end() ? 0.0 : it->second;
}
void LuaUI::setStringVar(int id, const std::string &s)
{
    if (d_) d_->strs[id] = s;
}
std::string LuaUI::getStringVar(int id) const
{
    if (!d_) return "";
    auto it = d_->strs.find(id);
    return it == d_->strs.end() ? "" : it->second;
}

bool LuaUI::hasLayers() const
{
    if (!d_) return false;
    for (auto &sp : d_->sets) {
        if (!sp->layers.empty()) return true;
    }
    return false;
}

bool LuaUI::hasLayerSet(const char *name) const
{
    if (!d_ || !name) return false;
    LuaUIImpl *d = d_;
    LayerSet *s = d->getSet(name);
    return s && !s->layers.empty();
}

void LuaUI::dumpState()
{
    if (!d_) return;
    d_->log("--- layer sets: %zu ---", d_->sets.size());
    for (auto &sp : d_->sets) {
        d_->log("SET %s layers=%zu trans=%d", sp->name.c_str(), sp->layers.size(), (int)sp->trans.active);
        for (auto &lp : sp->layers) {
            Layer *l = lp.get();
            d_->log("  layer %s type=%d vis=%d pos=(%.0f,%.0f) size=(%.0f,%.0f) alpha=%.2f subs=%zu parent=%s",
                    l->key.c_str(), l->type, (int)l->visible, l->x, l->y, l->w, l->h, l->color.a, l->subs.size(),
                    l->parent.c_str());
            if (l->type == LAYER_PNA || l->type == LAYER_REF) {
                std::string list;
                for (auto &sb : l->subs) {
                    if (sb.visible) {
                        char b[96];
                        snprintf(b, sizeof(b), "%d(x%.0f,y%.0f c%.2f,%.2f,%.2f,%.2f%s)", sb.id, sb.x, sb.y,
                                 sb.color.r, sb.color.g, sb.color.b, sb.color.a, sb.hitTest ? ",hit" : "");
                        list += b;
                    }
                }
                d_->log("    visible subs: %s", list.c_str());
            }
        }
    }
}
