#pragma once
#include <cstdint>
#include <functional>
#include <string>
#include <vector>

#include "sdlcompat.h"

class ResourceManager;
struct LuaUIImpl;

// ---------------------------------------------------------------------------
// LuaUI: runs the game's own Lua UI scripts (LegacyGame.lua, menu_*.lua, ...)
// on an embedded Lua 5.3 VM.  The emulator provides the engine native API
// (layer system, input, save/config callbacks) and draws the resulting layer
// tree on top of the game scene.  No game-specific UI is hardcoded here:
// any AdvHD/WillPlus title carrying the same script suite is driven by its
// own scripts.
// ---------------------------------------------------------------------------
class LuaUI {
public:
    struct Callbacks {
        std::function<void(int code, int arg)> onRequest;
        // Save slot query: fills date / comment / resume flag for slot index
        std::function<bool(int slot, std::string &date, std::string &text, bool &isResume)> onSaveQuery;
        std::function<void(int slot, bool save)> onSaveLoadSlot;
        // Sound playback: kind = "bgm" | "se" | "voice", slot = script slot name,
        // archive = archive returned by getSoundArcFileName (may be empty), file = member name
        std::function<void(const std::string &kind, const std::string &slot, const std::string &archive,
                           const std::string &file, int volume, bool loop)>
            onSoundPlay;
        std::function<void(const std::string &kind, const std::string &slot)> onSoundStop;
        // Master volume / mute changed by the script's Config -> Sound page
        // (cclass.lua_Mixer setMasterVolume / setMasterMute).
        std::function<void(int volume, bool mute)> onMasterVolume;
        // A per-channel volume changed (RequestVolumeUpdate(kind)).
        std::function<void(const std::string &kind)> onVolumeUpdate;
        std::function<std::string(int)> onSelectText;
        // Script-driven choice menu (select window): invoked with the 0-based
        // choice index when the player clicks a select button built by
        // legacygame.lua's initSelect() / SelWnd001... layers.
        std::function<void(int)> onSelectItem;
        std::function<void(const std::string &)> onOpenUrl;
        // Shared game variables / flags (VM bridge)
        std::function<double(int)> onGetVariable;
        std::function<void(int, double)> onSetVariable;
        std::function<bool(int)> onGetFlag;
        std::function<void(int, bool)> onSetFlag;
        std::function<void()> onRequestTitleResume;
        // RequestInterrupt(name): execute the VM script registered via SetLoadProc.
        std::function<void(const std::string &)> onInterruptScript;
    };

    LuaUI();
    ~LuaUI();

    bool init(ResourceManager &res, const std::string &gameDir, const std::string &dataDir,
              SDL_Renderer *ren, const Callbacks &cb);
    void shutdown();
    // Render scale of the frame target relative to the logical canvas (e.g.
    // 1.5 when a 1280x720 game is shown in a 1920x1080 window).  Text
    // textures are rasterised at px * scale so glyphs stay crisp.
    void setRenderScale(float scale);
    void setEngineVersion(double v);

    void update(double dt);
    void render();

    // Input; coordinates in 1920x1080 logical space. Returns true if consumed.
    bool onMouseMove(int x, int y);
    bool onMouseDown(int x, int y, int button);
    bool onMouseUp(int x, int y, int button);
    bool onMouseWheel(int delta);
    bool onKey(int keycode, bool down);
    // Command-line text input (focusCommandLine / insertCommandLineLayer).
    bool commandLineActive() const;
    void commandLineInput(const std::string &utf8);
    void commandLineBackspace();
    void commandLineCommit();

    // Script entry points
    bool hasFunction(const char *name) const;
    bool hasGlobal(const char *name) const;
    // Remember the slot written by the last save (FindNewData tie-break).
    void setLastSavedSlot(int slot);
    // Script-provided save comment (LegacyGame__lua_SetSaveComment).
    std::string saveComment() const;
    void clearSaveComment();
    // Install no-op stubs for native message-window hooks missing from a
    // script suite (currently g_MenuMsgWin:InitGesture); call after
    // initSystemScreen() has created the message-window object.
    void installMenuCompat();
    bool callVoid(const char *name);
    bool callMenuWindowMethod(const char *method);
    bool callInt(const char *name, int a);
    bool callIntInt(const char *name, int a, int b);
    bool callString(const char *name, const std::string &a);
    bool callStringInt(const char *name, const std::string &a, int b);
    // Call name(string, int) and capture its Lua return value (if boolean).
    bool callStringIntRet(const char *name, const std::string &a, int b, bool &isBool, bool &ret);
    bool callBool(const char *name, bool v);
    bool getGlobalBool(const char *name) const;
    double getGlobalNumber(const char *name, double def) const;
    // Call a script global function with no arguments and return its numeric
    // result (e.g. getGameEngineVersion()).
    double callNumber(const char *name, double def) const;
    // Right-button swipe gesture fired: calls the script's onGesture("system", 0, dir, ...)
    // dir: 0=up, 1=right, 2=down, 3=left.
    bool callOnGesture(int dir);
    // Script-driven choice UI: build the game's native-style select window
    // (initSelect + SelWnd/SelTxt layers from the Lua suite).  Returns false
    // when the loaded scripts don't provide initSelect (host falls back to its
    // own simple choice boxes).
    bool startSelectMenu(const std::vector<std::string> &texts);
    void clearSelectMenu();
    bool scriptSelectActive() const;
    // Index of the script-drawn select button under logical (x,y), or -1.
    int selectItemAt(int x, int y) const;
    // Per-frame gesture overlay hint state (pushed into updateOverlay()).
    void setGestureOverlay(int dir, bool active, int elapsedMs);

    // VM bridge for the script message window
    void setGameState(int id, bool v);
    bool getGameState(int id) const;
    // Feed the current speaker / dialogue text into the script's Txt01/Name01 layers.
    void setMessageText(const std::string &name, const std::string &body);
    // True if the script created the "system" message window layers.
    bool hasMessageWindow() const;
    // True while a layer/sub-layer effect with the given name is running.
    bool hasActiveEffect(const char *setName, const char *key, const char *name) const;
    // Current layer position (for tracking message-window slide/hopup).
    bool layerPos(const char *setName, const char *key, float &x, float &y) const;
    // Mirror VM message visibility into LUA_STATE_MSGOPEN / MSGHIDE.
    void setMessageOpen(bool open);
    void setMessageHidden(bool hidden);
    // Append a displayed message to the backlog (messageLog / LogText01).
    // voice = voice file belonging to this line (used by backlog voice replay).
    void appendLog(const std::string &name, const std::string &text, const std::string &voice = std::string());
    // Attach a voice file to the most recently appended backlog line.
    void setLastLogVoice(const std::string &voice);
    // Attach a scene thumbnail (ABGR8888 pixels, w x h) to backlog line idx;
    // shown by insertLogPreviewLayer layers while hovering the backlog.
    void setLogThumbnail(int idx, int w, int h, const void *pixels);
    // Attach an already-composed GPU thumbnail texture (ownership transfers to
    // LuaUI) to backlog line idx; avoids CPU readback for hover previews.
    void setLogThumbnailTexture(int idx, SDL_Texture *tex, int w, int h);
    // Voice file recorded for backlog line idx ("" when the line has no voice).
    std::string logVoiceAt(int idx) const;
    int logCount() const;
    // Current volume (0..1000) of a g_volume entry ("bgm", "se", "char", ...),
    // or -1 when not found.  Reflects the Lua Config -> Sound sliders.
    int soundVolume(const std::string &kind) const;

    const std::string &lastError() const;
    bool ok() const;
    void setLog(bool v);

    void setFlag(int id, bool v);
    bool getFlag(int id) const;
    void setVariable(int id, double v);
    double getVariable(int id) const;
    void setStringVar(int id, const std::string &s);
    std::string getStringVar(int id) const;
    // Lua lua_Registry backing map (engine settings such as screenMode)
    void setRegistryDword(const char *key, int value);
    int getRegistryDword(const char *key, int def = 0) const;
    void setRegistryDefault(const char *key, int value);
    bool hasRegistryKey(const char *key) const;
    // Persist the script's registry DWORD map (config settings / confirm flags)
    bool loadRegistryFile(const std::string &path);
    bool saveRegistryFile(const std::string &path);
    bool flushRegistryFile(const std::string &path);
    // Drop open config/confirm menus in the script state (used when the game
    // returns to the title screen while a modal menu is still open).
    void dropModalMenus();
    void clearPaused();

    // True while any script layer set exists (title / gallery / menus ...).
    bool hasLayers() const;
    bool hasLayerSet(const char *name) const;
    // Print a summary of all layer sets to the log (debugging aid).
    void dumpState();
    // Re-apply the config screen's active tab highlight for the page that is
    // currently displayed (works around the script's stale-beforePage call,
    // mirroring the original engine's post-save updateNewIconC callback).
    void syncConfigTabs();
    // Ask the save/load page to rebuild its slot cards after a save (sets the
    // script's SaveJob=1 when the config menu is active).  Returns true when done.
    bool pokeSavePageRebuild();

private:
    LuaUIImpl *d_ = nullptr;
};
