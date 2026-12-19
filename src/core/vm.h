#pragma once
#include "arc.h"
#include "ws2.h"

#include <cstdint>
#include <deque>
#include <functional>
#include <memory>
#include <string>
#include <unordered_map>
#include <vector>

enum class RunState {
    Idle,
    Running,
    WaitingMessage,   // DisplayMessage shown, waiting for click
    WaitingChoice,    // ShowChoice shown, waiting for pick
    WaitingTimer,     // C65 / StartTimer / shake wait
    WaitingMovie,     // PlayMovie: host plays the movie, then calls finishMovie()
    TitleMenu,        // OpenTitle / title menu loop, waiting for host action (legacy host UI)
    WaitingLua,       // suspended inside a Lua UI menu (openTitle / openGallery / ...)
    Ended
};

struct AudioEvent {
    enum Kind { PlayBgm, StopBgm, PlayVoice, PlaySe, StopChannel };
    Kind kind = PlaySe;
    std::string slot;
    std::string file;
    float fade = 0.f;
};

struct AnimChannel {
    int mode = 0;            // 0: p[4] (colour/alpha), 1: x/y, 2: sx/sy
    float delta[4] = {0, 0, 0, 0};
    double start = 0;
    double dur = 0;
    double lastT = 0;
};

struct EffectAnim {
    std::string name;
    std::vector<AnimChannel> channels;
};

struct EffectDraft {
    std::string name;
    double start = 0;
    std::vector<AnimChannel> channels;
};

struct LayerState {
    std::string name;
    std::string image;   // resource name as written in the script (upper case)
    std::string mask;
    std::vector<uint16_t> frames; // 0x39 CharacterImage: selected PNA record indices
    std::unordered_map<uint16_t, uint8_t> frameEnabled; // 0x5B outfit/body frame enable flags
    bool visible = false;
    float x = 0, y = 0, z = 0;   // offset from screen centre (pixels)
    float sx = 1, sy = 1;        // scale
    float rot = 0;               // degrees
    float alpha = 1;
    float p[4] = {1, 1, 1, 1};   // layer colour/alpha group (+0x3c..+0x48)
    std::vector<EffectAnim> anims;
    std::vector<EffectDraft> drafts;
};

struct ChoiceItem {
    std::string text;
    std::string target;   // NextFile target (op[3] == 7)
    uint32_t jump = 0;    // in-file jump (op[3] == 6)
    bool jumpInside = false;
};

class Game {
public:
    // --- lifecycle ---------------------------------------------------------
    bool init(const std::string &gameDir);
    void boot();
    struct StartOverrides {
        std::vector<std::pair<int, float>> vars;
        std::vector<std::pair<int, int>> flags;
    };
    void startScript(const std::string &name, const StartOverrides *ov = nullptr);
    void update(double dt);           // advance clock, timers and autoplay
    void advance();                   // click / space during message or wait
    void finishMovie();               // host -> VM: PlayMovie finished / skipped
    void choose(int index);
    // RequestInterrupt(name): run the VM script registered by SetLoadProc
    // (e.g. CastOffCall.ws2) as a one-shot subroutine without losing the
    // currently waiting script state (Ryu toolbar clothing switch).
    bool runInterruptScript(const std::string &name);
    void titleAction(int action);     // 0 Start, 1 Load, 2 Continue, 4 Gallery, 5 Quit
    void setVar(int id, float v);
    void setFlag(int id, int v) { flags_[(uint16_t)id] = v ? 1 : 0; }
    bool getFlag(int id) const { auto it = flags_.find((uint16_t)id); return it != flags_.end() && it->second != 0; }
    // persistent global flag bitmap (Save000[0:375], flags 1000..3999)
    void setGlobalFlagBitmap(const uint8_t *bitmap, size_t bytes);
    void exportGlobalFlags(uint8_t *bitmap, size_t bytes) const;
    float var(int id) const;
    // host hook: ExecuteFunction <name>(strArg, intArg) from scripts (Lua UI entry points)
    std::function<void(const std::string &, const std::string &, int)> onExecuteFunction;
    // host -> VM: leave the title menu loop after the title UI closed
    void resumeFromTitle();
    // Lua UI suspension: requested from the onRequest(GAME_PAUSED) callback
    void requestLuaSuspend() { luaSuspend_ = true; }
    void resumeFromLua();
    // Put the VM back into the modal Lua-UI wait state (used when a gallery
    // scene replay script ends and the gallery menu takes over again).
    void enterLuaWait() { state_ = RunState::WaitingLua; luaSuspend_ = false; }
    bool luaSuspend_ = false;

    // --- save state --------------------------------------------------------
    bool saveState(std::string &out) const;
    bool loadState(const std::string &data, std::string &err);
    bool canSave() const;
    const std::string &currentBgm() const { return bgmFile_; }
    const std::string &movieName() const { return movieName_; }
    const std::string &movieFile() const { return movieFile_; }

    // --- options -----------------------------------------------------------
    bool autoplay = false;
    bool logMessages = false;
    bool logMissing = true;
    double autoplayMsgDelay = 0.12;
    double autoplayTimerScale = 20.0;
    double timeScale = 1.0;          // test-only: compress all VM waits (1 = real time)
    double autoplayChoiceDelay = 0.05;
    int autoplayChoice = 0;

    // --- state accessors ---------------------------------------------------
    RunState state() const { return state_; }
    double clock() const { return clock_; }
    const std::string &msgText() const { return msgText_; }
    const std::string &msgName() const { return msgName_; }
    uint32_t msgId() const { return msgId_; }
    double msgStart() const { return msgStart_; }
    uint64_t msgSerial() const { return msgSerial_; }
    bool textVisible() const { return textVisible_; }
    const std::vector<ChoiceItem> &choices() const { return choices_; }
    const std::string &overlayImage() const { return overlayImage_; }
    float overlayAlpha() const;
    const std::vector<LayerState> &layers() const { return layers_; }
    std::vector<const LayerState *> orderedLayers() const;
    std::string currentScript() const;
    // ws2 byte offset of the next instruction to execute in the top frame
    // (0xFFFFFFFF when the script has ended); mirrors the cursor stored in
    // native AdvHD save snapshots.
    uint32_t currentOff() const;
    const ResourceManager &resources() const { return res_; }
    ResourceManager &resources() { return res_; }
    std::vector<AudioEvent> takeAudio();
    size_t instructionCount() const { return instrCount_; }

private:
    struct Frame {
        std::shared_ptr<Script> script;
        size_t pc = 0;
    };

    bool readScriptCached(const std::string &name, std::shared_ptr<Script> &out);

    // execution
    void run();
    void dispatch(const Instr &in);
    void jumpTo(uint32_t off);
    void nextFile(const std::string &name);
    void startWait(double seconds);
    void pushAudio(AudioEvent ev) { audio_.push_back(std::move(ev)); }

    // helpers
    LayerState &layer(const std::string &name);
    std::string resolveToken(const std::string &s) const;
    bool isLayerInOrder(const std::string &name) const;
    void updateLayerAnims();

    ResourceManager res_;
    std::unordered_map<std::string, std::shared_ptr<Script>> scriptCache_;

    std::vector<Frame> stack_;
    std::vector<LayerState> layers_;
    std::unordered_map<std::string, size_t> layerIndex_;
    std::vector<std::string> layerOrder_;

    std::unordered_map<uint16_t, uint8_t> flags_;
    static constexpr uint16_t kGlobalFlagBase = 1000;   // Save000 bitmap starts here
    static constexpr size_t kGlobalFlagBytes = 375;     // 3000 flags (1000..3999)
    uint8_t globalFlags_[kGlobalFlagBytes] = {};
    bool hasGlobalFlags_ = false;
    std::unordered_map<int, float> vars_;
    std::unordered_map<std::string, std::string> tokens_; // @STKEYNAME/@STNAME script tokens

    RunState state_ = RunState::Idle;
    double clock_ = 0;
    uint64_t instrCount_ = 0;

    // message
    std::string msgText_, msgName_, curName_;
    uint32_t msgId_ = 0;
    double msgStart_ = 0;
    uint64_t msgSerial_ = 0;
    bool textVisible_ = false;

    // choices
    std::vector<ChoiceItem> choices_;
    double choiceStart_ = 0;

    // timer wait
    double waitUntil_ = 0;
    double waitTotal_ = 0;
    std::unordered_map<std::string, double> timers_;
    double pendingEffectDur_ = 0;

    // overlay (ShowGraphic transition mask)
    std::string overlayImage_;
    bool overlayVisible_ = false;
    bool overlayPending_ = false;
    bool overlayTrans_ = false;
    double overlayStart_ = 0;
    double overlayDur_ = 0;

    bool titleActive_ = false;
    std::string bgmFile_;
    std::string movieName_, movieFile_;

    std::vector<AudioEvent> audio_;
};
