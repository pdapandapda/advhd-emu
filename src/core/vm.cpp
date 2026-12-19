#include "vm.h"
#include "util.h"

#include <algorithm>
#include <cmath>
#include <cctype>
#include <cstdlib>
#include <cstring>

namespace {

std::string cleanMessageText(const std::string &in)
{
    std::string out;
    out.reserve(in.size());
    for (size_t i = 0; i < in.size();) {
        if (in[i] == '%' && i + 1 < in.size()) {
            char c = in[i + 1];
            if (c == 'K' || c == 'P' || c == 'N') { i += 2; continue; }
            if (c == '%') { out.push_back('%'); i += 2; continue; }
        }
        if (in[i] == '\\' && i + 1 < in.size()) {
            char c = in[i + 1];
            if (c == 'n') { out.push_back('\n'); i += 2; continue; }
            if (c == 'r') { i += 2; continue; }
            // \d ... \d wraps styled spans (inner monologue in newer titles);
            // render the enclosed text without leaking the markup into the body.
            if (c == 'd') { i += 2; continue; }
            if (c == '\\') { out.push_back('\\'); i += 2; continue; }
        }
        out.push_back(in[i++]);
    }
    while (!out.empty() && (out.back() == ' ' || out.back() == '\t' || out.back() == '\r')) out.pop_back();
    return out;
}

std::string cleanName(const std::string &in)
{
    std::string s = in;
    while (s.size() >= 3 && s[0] == '%' && std::isupper((unsigned char)s[1]) && std::isupper((unsigned char)s[2]))
        s = s.substr(3);
    size_t a = 0;
    while (a < s.size() && (s[a] == ' ' || s[a] == '\t')) ++a;
    size_t b = s.size();
    while (b > a && (s[b - 1] == ' ' || s[b - 1] == '\t' || s[b - 1] == '\r')) --b;
    return s.substr(a, b - a);
}

} // namespace

// ---------------------------------------------------------------------------
// setup
// ---------------------------------------------------------------------------
bool Game::init(const std::string &gameDir)
{
    if (!res_.init(gameDir)) return false;
    layers_.clear();
    layerIndex_.clear();
    layerOrder_.clear();
    // default slot order (matches LAYER_ORDER of this game)
    static const char *defaults[] = {"dds", "ev01", "ev02", "bg01", "bg02", "bg03"};
    for (auto d : defaults) {
        layerOrder_.push_back(d);
        layer(d);
    }
    for (int i = 1; i <= 30; ++i) {
        char n[16];
        snprintf(n, sizeof(n), "st%02d", i);
        layerOrder_.push_back(n);
        layer(n);
    }
    return true;
}

void Game::boot()
{
    startScript("start");
}

void Game::startScript(const std::string &name, const StartOverrides *ov)
{
    stack_.clear();
    // flags_ are global persistent progress flags (Save000) and survive
    // starting a new script / returning to the title screen.
    vars_.clear();
    choices_.clear();
    audio_.clear();
    for (auto &L : layers_) {
        L.visible = false;
        L.image.clear();
        L.mask.clear();
        L.x = L.y = L.z = 0;
        L.sx = L.sy = 1;
        L.rot = 0;
        L.alpha = 1;
        for (int i = 0; i < 4; ++i) L.p[i] = 1.f;
        L.anims.clear();
        L.drafts.clear();
    }
    textVisible_ = false;
    msgText_.clear();
    msgName_.clear();
    curName_.clear();
    msgSerial_ = 0;
    timers_.clear();
    overlayImage_.clear();
    overlayVisible_ = overlayPending_ = overlayTrans_ = false;
    overlayDur_ = 0;
    pendingEffectDur_ = 0;
    titleActive_ = false;
    bgmFile_.clear();
    movieName_.clear();
    movieFile_.clear();
    waitUntil_ = 0;

    if (ov) {
        for (auto &kv : ov->vars) vars_[kv.first] = kv.second;
        for (auto &kv : ov->flags) flags_[(uint16_t)kv.first] = kv.second ? 1 : 0;
    }

    std::shared_ptr<Script> sc;
    if (!readScriptCached(name, sc)) {
        state_ = RunState::Ended;
        return;
    }
    stack_.push_back({sc, 0});
    state_ = RunState::Running;
    run();
}

bool Game::readScriptCached(const std::string &rawName, std::shared_ptr<Script> &out)
{
    std::string key = lowerAscii(rawName);
    if (endsWithCI(key, ".ws2")) key = key.substr(0, key.size() - 4);
    auto it = scriptCache_.find(key);
    if (it != scriptCache_.end()) {
        out = it->second;
        return out != nullptr;
    }
    std::vector<uint8_t> data;
    std::string srcArc;
    std::shared_ptr<Script> sc;
    if (res_.readScript(key, data, &srcArc)) {
        sc = std::make_shared<Script>();
        sc->name = upperAscii(key);
        std::string err;
        bool ok = decodeWs2(data, *sc, err, true);
        if (!ok) {
            logf("vm", "decode failed: %s (%s)", key.c_str(), err.c_str());
            sc.reset();
        } else {
            if (!err.empty()) logf("vm", "decode warning: %s: %s", key.c_str(), err.c_str());
            std::vector<uint8_t> lng;
            if (res_.read(key + ".lng", ResKind::Script, lng) && !lng.empty()) {
                std::string lerr;
                if (applyLngOverlay(lng, *sc, lerr)) {
                    logf("vm", "applied language overlay %s.lng", key.c_str());
                } else {
                    logf("vm", "language overlay %s.lng rejected: %s", key.c_str(), lerr.c_str());
                }
            }
            logf("vm", "loaded %s (%zu instr, %s)", key.c_str(), sc->code.size(), srcArc.c_str());
        }
    } else {
        logf("vm", "script not found: %s", key.c_str());
    }
    scriptCache_[key] = sc;
    out = sc;
    return sc != nullptr;
}

// ---------------------------------------------------------------------------
// layers
// ---------------------------------------------------------------------------
LayerState &Game::layer(const std::string &name)
{
    auto it = layerIndex_.find(name);
    if (it != layerIndex_.end()) return layers_[it->second];
    LayerState L;
    L.name = name;
    size_t idx = layers_.size();
    layers_.push_back(std::move(L));
    layerIndex_[name] = idx;
    return layers_[idx];
}

bool Game::isLayerInOrder(const std::string &name) const
{
    return std::find(layerOrder_.begin(), layerOrder_.end(), name) != layerOrder_.end();
}

std::vector<const LayerState *> Game::orderedLayers() const
{
    std::vector<const LayerState *> out;
    out.reserve(layers_.size());
    for (auto &n : layerOrder_) {
        auto it = layerIndex_.find(n);
        if (it != layerIndex_.end()) out.push_back(&layers_[it->second]);
    }
    for (auto &L : layers_)
        if (!isLayerInOrder(L.name)) out.push_back(&L);
    return out;
}

float Game::overlayAlpha() const
{
    if (!overlayVisible_ || overlayImage_.empty()) return 0.f;
    if (!overlayTrans_ || overlayDur_ <= 0) return 1.f;
    double t = (clock_ - overlayStart_) / overlayDur_;
    if (t >= 1.0) return 0.f;
    if (t < 0) t = 0;
    return (float)(1.0 - t);
}

std::string Game::currentScript() const
{
    return stack_.empty() ? std::string() : stack_.back().script->name;
}

uint32_t Game::currentOff() const
{
    if (stack_.empty()) return 0xFFFFFFFFu;
    const Frame &fr = stack_.back();
    return fr.pc < fr.script->code.size() ? fr.script->code[fr.pc].off : 0xFFFFFFFFu;
}

std::vector<AudioEvent> Game::takeAudio()
{
    std::vector<AudioEvent> out;
    out.swap(audio_);
    return out;
}

void Game::setVar(int id, float v) { vars_[id] = v; }

void Game::setGlobalFlagBitmap(const uint8_t *bitmap, size_t bytes)
{
    if (!bitmap) return;
    size_t n = bytes < sizeof(globalFlags_) ? bytes : sizeof(globalFlags_);
    memcpy(globalFlags_, bitmap, n);
    if (n < sizeof(globalFlags_)) memset(globalFlags_ + n, 0, sizeof(globalFlags_) - n);
    hasGlobalFlags_ = true;
    for (size_t i = 0; i < sizeof(globalFlags_) * 8; ++i) {
        if (globalFlags_[i >> 3] & (1u << (i & 7))) flags_[(uint16_t)(kGlobalFlagBase + i)] = 1;
    }
}

void Game::exportGlobalFlags(uint8_t *bitmap, size_t bytes) const
{
    if (!bitmap) return;
    memset(bitmap, 0, bytes);
    for (auto &kv : flags_) {
        if (!kv.second) continue;
        if (kv.first < kGlobalFlagBase) continue;
        size_t i = kv.first - kGlobalFlagBase;
        if (i < bytes * 8) bitmap[i >> 3] |= (uint8_t)(1u << (i & 7));
    }
}

float Game::var(int id) const
{
    auto it = vars_.find(id);
    if (it != vars_.end()) return it->second;
    auto f = flags_.find((uint16_t)id);
    if (f != flags_.end()) return f->second ? 1.f : 0.f;
    return 0.f;
}

// ---------------------------------------------------------------------------
// input / timing
// ---------------------------------------------------------------------------
void Game::updateLayerAnims()
{
    for (auto &L : layers_) {
        for (auto it = L.anims.begin(); it != L.anims.end();) {
            bool allDone = true;
            for (auto &ch : it->channels) {
                double t = ch.dur <= 1e-9 ? 1.0 : (clock_ - ch.start) / ch.dur;
                if (t < 0) t = 0;
                if (t > 1) t = 1;
                if (t > ch.lastT) {
                    float k = (float)(t - ch.lastT);
                    ch.lastT = t;
                    switch (ch.mode) {
                    case 0:
                        for (int i = 0; i < 4; ++i) L.p[i] += ch.delta[i] * k;
                        if (L.p[3] < 0.f) L.p[3] = 0.f;
                        else if (L.p[3] > 1.f) L.p[3] = 1.f;
                        L.alpha = L.p[3];
                        break;
                    case 1:
                        L.x += ch.delta[0] * k;
                        L.y += ch.delta[1] * k;
                        break;
                    case 2:
                        L.sx += ch.delta[0] * k;
                        L.sy += ch.delta[1] * k;
                        break;
                    default:
                        break;
                    }
                }
                if (ch.lastT < 1.0) allDone = false;
            }
            if (allDone) it = L.anims.erase(it);
            else ++it;
        }
    }
}

void Game::update(double dt)
{
    if (dt < 0) dt = 0;
    clock_ += dt;
    updateLayerAnims();
    if (state_ == RunState::WaitingTimer && clock_ >= waitUntil_) {
        state_ = RunState::Running;
        run();
    }
    if (autoplay) {
        if (state_ == RunState::WaitingMessage && clock_ >= msgStart_ + autoplayMsgDelay) {
            advance();
        } else if (state_ == RunState::WaitingChoice && clock_ >= choiceStart_ + autoplayChoiceDelay) {
            choose(autoplayChoice);
        }
    }
}

void Game::advance()
{
    if (state_ == RunState::WaitingMessage || state_ == RunState::WaitingTimer) {
        state_ = RunState::Running;
        run();
    }
}

void Game::finishMovie()
{
    if (state_ != RunState::WaitingMovie) return;
    state_ = RunState::Running;
    run();
}

void Game::choose(int idx)
{
    if (state_ != RunState::WaitingChoice) return;
    if (idx < 0 || idx >= (int)choices_.size()) idx = 0;
    ChoiceItem ch = choices_[idx];
    choices_.clear();
    state_ = RunState::Running;
    if (ch.jumpInside) {
        jumpTo(ch.jump);
    } else if (!ch.target.empty()) {
        nextFile(ch.target);
        if (state_ == RunState::Ended) return;
    }
    run();
}

void Game::resumeFromTitle()
{
    if (state_ == RunState::TitleMenu) {
        state_ = RunState::Running;
        run();
    }
}

void Game::resumeFromLua()
{
    if (state_ == RunState::WaitingLua) {
        state_ = RunState::Running;
        run();
    }
}

void Game::titleAction(int action)
{
    if (state_ != RunState::TitleMenu) return;
    float v;
    switch (action) {
    case 0: v = 100.f; break;   // Start
    case 1: v = 101.f; break;   // Load
    case 2: v = 102.f; break;   // Continue
    case 4: v = 103.f; break;   // Gallery
    case 5: v = 104.f; break;   // Quit
    default: return;
    }
    vars_[99] = v;
    state_ = RunState::Running;
    run();
}

// ---------------------------------------------------------------------------
// interpreter
// ---------------------------------------------------------------------------
void Game::jumpTo(uint32_t off)
{
    if (stack_.empty()) return;
    Frame &fr = stack_.back();
    fr.pc = fr.script->indexOf(off);
}

void Game::nextFile(const std::string &name)
{
    titleActive_ = false;
    std::shared_ptr<Script> sc;
    if (!readScriptCached(name, sc)) {
        logf("vm", "NextFile to missing script '%s' (from %s)", name.c_str(), currentScript().c_str());
        stack_.clear();
        state_ = RunState::Ended;
        return;
    }
    Frame f;
    f.script = sc;
    f.pc = 0;
    if (stack_.empty()) stack_.push_back(f);
    else stack_.back() = f;
}

void Game::startWait(double seconds)
{
    if (seconds <= 0.005) return;
    if (autoplay && autoplayTimerScale > 1.0) seconds /= autoplayTimerScale;
    if (timeScale > 1.0) seconds /= timeScale;
    waitTotal_ = seconds;
    waitUntil_ = clock_ + seconds;
    state_ = RunState::WaitingTimer;
}

void Game::run()
{
    int guard = 0;
    while (state_ == RunState::Running && !stack_.empty()) {
        if (++guard > 4000000) {
            logf("vm", "runaway loop in %s", currentScript().c_str());
            state_ = RunState::Ended;
            break;
        }
        Frame &fr = stack_.back();
        if (fr.pc >= fr.script->code.size()) {
            stack_.pop_back();
            continue;
        }
        const Instr in = fr.script->code[fr.pc++];
        ++instrCount_;
        dispatch(in);
    }
    if (stack_.empty() && state_ == RunState::Running) state_ = RunState::Ended;
}

std::string Game::resolveToken(const std::string &s) const
{
    if (!s.empty() && s[0] == '@') {
        auto it = tokens_.find(s);
        if (it != tokens_.end()) return it->second;
    }
    return s;
}

bool Game::runInterruptScript(const std::string &name)
{
    std::shared_ptr<Script> sc;
    if (!readScriptCached(name, sc) || !sc) return false;
    if (stack_.size() >= 30) return false;
    RunState savedState = state_;
    size_t baseDepth = stack_.size();
    stack_.push_back({sc, 0});
    state_ = RunState::Running;
    int guard = 0;
    while (state_ == RunState::Running && stack_.size() > baseDepth) {
        if (++guard > 2000000) {
            logf("vm", "runaway interrupt loop in %s", name.c_str());
            stack_.resize(baseDepth);
            break;
        }
        Frame &fr = stack_.back();
        if (fr.pc >= fr.script->code.size()) {
            stack_.pop_back();
            continue;
        }
        const Instr in = fr.script->code[fr.pc++];
        ++instrCount_;
        dispatch(in);
    }
    if (stack_.size() > baseDepth) stack_.resize(baseDepth);
    state_ = savedState;
    return true;
}

void Game::dispatch(const Instr &in)
{
    switch (in.op) {
    // ---- control flow -----------------------------------------------------
    case 0x01: {   // Condition
        bool cond = true;
        int m = in.mode;
        if (m == 0 || m == 1) {
            cond = true;
        } else if (m == 2) {
            auto it = flags_.find((uint16_t)in.gid);
            bool fl = it != flags_.end() && it->second != 0;
            cond = (fl == (in.fval != 0.f));
        } else {
            float l = var((int)in.gid);
            float r = in.fval;
            if (m & 0x40) r = var((int)in.fval);
            switch (m & 0x3F) {
            case 0: cond = l >= r; break;
            case 1: cond = l <= r; break;
            case 2: cond = l == r; break;
            case 3: cond = l != r; break;
            case 4: cond = l > r; break;
            case 5: cond = l < r; break;
            default: cond = true; break;
            }
        }
        if (!cond) {
            if (in.ptrA) jumpTo(in.ptrA);
            else if (in.ptrB) jumpTo(in.ptrB);
        }
        break;
    }
    case 0x02:     // Jump2
    case 0x06: {   // Jump
        uint32_t tgt = in.ptrA;
        jumpTo(tgt);
        // Legacy host (C++ title UI) yields to TitleMenu on the title idle jump.
        // In Lua UI mode the title is a modal Lua menu (OpenTitle suspends via
        // GAME_PAUSED), and backward jumps are just the mainmenu loop that
        // re-opens the title after Config / Gallery closes.
        if (titleActive_ && !onExecuteFunction && tgt <= in.off) {
            // title menu idle loop -> yield to host title UI
            state_ = RunState::TitleMenu;
            return;
        }
        break;
    }
    case 0x04: {   // RunFile (sub call)
        std::shared_ptr<Script> sc;
        if (!readScriptCached(in.s1, sc)) break;
        if (stack_.size() >= 32) break;
        stack_.push_back({sc, 0});
        break;
    }
    case 0x05:
        break;
    case 0x07:     // NextFile
        nextFile(in.s1);
        break;
    case 0x08:     // Unk08: exit (menu / quit)
        if (in.b[0] == 0) {
            state_ = RunState::Ended;
            return;
        }
        break;
    case 0xE6:
        break;
    case 0xFF:     // FileEnd
        if (!stack_.empty()) stack_.pop_back();
        break;

    // ---- variables --------------------------------------------------------
    case 0x09: {   // LayerConfig == float variable operation
        int mode = in.mode & 0x7F;
        int id = (int)in.gid;
        float v = in.fval;
        if (in.mode & 0x80) v = var((int)v);   // indirect operand: variable index
        float &dst = vars_[id];
        switch (mode) {
        case 0: dst = v; break;
        case 1: dst += v; break;
        case 2: dst -= v; break;
        case 3: dst *= v; break;
        case 4: if (v != 0.f) dst /= v; break;
        default: dst = v; break;
        }
        break;
    }
    case 0x0B:     // SetFlag
        flags_[in.gid] = in.b[0] ? 1 : 0;
        break;
    case 0x32:
    case 0x6B:
    case 0x6F:
        break;
    case 0x6E: {   // token assignment: @STKEYNAME <- "st01"
        tokens_[in.s1] = resolveToken(in.s2);
        break;
    }
    case 0x75: {   // token copy/resolve: @STNAME <- @STKEYNAME
        tokens_[in.s1] = resolveToken(in.s2);
        break;
    }
    case 0x73: {   // flag[b0] = (layer s1 currently shows graphic s2)
        std::string key = resolveToken(in.s1);
        std::string want = upperAscii(in.s2);
        bool match = false;
        auto it = layerIndex_.find(key);
        if (it == layerIndex_.end()) match = want.empty();
        else match = (upperAscii(layers_[it->second].image) == want);
        int fid = in.b[0] ? in.b[0] : 5;
        flags_[(uint16_t)fid] = match ? 1 : 0;
        break;
    }
    case 0x5B: {   // outfit/body frame enable flag (CASTOFF script)
        std::string key = resolveToken(in.s1);
        auto it = layerIndex_.find(key);
        if (it != layerIndex_.end()) {
            layers_[it->second].frameEnabled[(uint16_t)in.u1] = in.b[0] ? 1 : 0;
        }
        break;
    }

    // ---- text -------------------------------------------------------------
    case 0x14: {   // DisplayMessage
        msgId_ = in.u1;
        msgText_ = cleanMessageText(in.s1);
        msgName_ = cleanName(curName_);
        msgStart_ = clock_;
        ++msgSerial_;
        if (logMessages) {
            const char *txt = msgText_.empty() ? "(empty)" : msgText_.c_str();
            if (msgName_.empty())
                logf("msg", "%s #%u %s", currentScript().c_str(), msgId_, txt);
            else
                logf("msg", "%s #%u %s：%s", currentScript().c_str(), msgId_, msgName_.c_str(), txt);
        }
        if (msgText_.empty()) {
            textVisible_ = false;
            break;
        }
        textVisible_ = true;
        state_ = RunState::WaitingMessage;
        return;
    }
    case 0x15:     // SetDisplayName
        curName_ = res_.applyNameTable(in.s1);
        break;
    case 0x16:     // block start / close text layer
        if (in.b[0] == 0) textVisible_ = false;
        break;
    case 0x2E:     // CharMessageStart
        break;
    case 0x18:
        break;
    case 0x64:     // Unk64: hide text window
        textVisible_ = false;
        break;

    // ---- choices ----------------------------------------------------------
    case 0x0F: {
        choices_.clear();
        for (auto &c : in.choices) {
            ChoiceItem ci;
            ci.text = cleanMessageText(c.text);
            ci.target = c.target;
            ci.jump = c.jumpPtr;
            ci.jumpInside = c.target.empty();
            choices_.push_back(ci);
        }
        if (logMessages) logf("msg", "%s <choice x%zu>", currentScript().c_str(), choices_.size());
        choiceStart_ = clock_;
        if (choices_.empty()) break;
        state_ = RunState::WaitingChoice;
        return;
    }

    // ---- layers / graphics ------------------------------------------------
    case 0x33:     // SetBackground
    case 0x34: {   // SetGraphic (character/event PNA or image on a layer)
        LayerState &L = layer(in.s1);
        L.image = upperAscii(in.s2);
        L.visible = true;
        L.x = L.y = L.z = 0;
        L.sx = L.sy = 1;
        L.rot = 0;
        L.alpha = 1;
        L.frames.clear();
        L.frameEnabled.clear();
        for (int i = 0; i < 4; ++i) L.p[i] = 1.f;
        L.mask.clear();
        L.anims.clear();
        L.drafts.clear();
        if (in.op == 0x33 && overlayVisible_ && (!overlayTrans_ || overlayDur_ <= 0 || clock_ >= overlayStart_ + overlayDur_)) {
            overlayVisible_ = false;
            overlayPending_ = false;
        }
        break;
    }
    case 0x37: {   // ClearLayer
        if (in.s1 == "*") {
            for (auto &L : layers_) {
                L.visible = false;
                L.anims.clear();
                L.drafts.clear();
            }
            overlayVisible_ = false;
            overlayPending_ = false;
            overlayTrans_ = false;
        } else {
            auto it = layerIndex_.find(in.s1);
            if (it != layerIndex_.end()) {
                layers_[it->second].visible = false;
                layers_[it->second].anims.clear();
                layers_[it->second].drafts.clear();
            }
        }
        break;
    }
    case 0x3F: {   // LayersList
        layerOrder_ = in.names;
        for (auto &n : in.names) layer(n);
        break;
    }
    case 0x46: {   // MoveBackground: write layer transform properties
        LayerState &L = layer(in.s1);
        int mode = in.mode | (in.b[1] << 8);
        int mask = in.b[2];
        float fv[4] = {in.f1, in.f2, in.f3, in.f4};
        for (int i = 0; i < 4; ++i)
            if (mask & (0x80 >> i)) fv[i] = var((int)fv[i]);
        switch (mode) {
        case 0:
            L.x = fv[0];
            L.y = fv[1];
            L.z = fv[2];
            break;
        case 1:
            L.rot = fv[2];
            break;
        case 2:
            L.sx = fv[0];
            L.sy = fv[1];
            break;
        case 6:
            for (int i = 0; i < 4; ++i) {
                float v = fv[i];
                L.p[i] = v < 0.f ? 0.f : (v > 1.f ? 1.f : v);
            }
            L.alpha = L.p[3];
            break;
        default:
            break;
        }
        break;
    }
    case 0x39: {   // DisplayCharacterImage: select PNA sublayers for a layer
        auto it = layerIndex_.find(in.s1);
        if (it != layerIndex_.end() && in.b[0] != 0) {
            // b[0]==2 carries the complete visible part set (body + face parts)
            // and replaces the previous selection; expression changes reuse the
            // same layer without a new SetGraphic.  b[0]==0 is the secondary
            // eye/blink pair emitted right after it and must not be composited
            // on top of the face.
            LayerState &L = layers_[it->second];
            L.frames.clear();
            for (uint16_t id : in.frames) {
                if (std::find(L.frames.begin(), L.frames.end(), id) == L.frames.end())
                    L.frames.push_back(id);
            }
        }
        break;
    }
    case 0x40: {   // SetMask
        auto it = layerIndex_.find(in.s1);
        if (it != layerIndex_.end()) layers_[it->second].mask = upperAscii(in.s2);
        break;
    }
    case 0x66: {   // ShowGraphic (transition mask)
        overlayImage_ = upperAscii(in.s1);
        overlayVisible_ = true;
        overlayPending_ = true;
        overlayTrans_ = false;
        break;
    }

    // ---- effects ----------------------------------------------------------
    case 0x45: {   // read layer properties into float variables
        LayerState &L = layer(in.s1);
        int mode = in.b[0] | (in.b[1] << 8);
        int i1 = (int)in.f1, i2 = (int)in.f2, i3 = (int)in.f3, i4 = (int)in.f4;
        switch (mode) {
        case 0:
            vars_[i1] = L.x;
            vars_[i2] = L.y;
            vars_[i3] = L.z;
            break;
        case 1:
            vars_[i1] = 0.f;
            vars_[i2] = 0.f;
            vars_[i3] = L.rot;
            break;
        case 2:
            vars_[i1] = L.sx;
            vars_[i2] = L.sy;
            vars_[i3] = 0.f;
            break;
        case 6:
            vars_[i1] = L.p[0];
            vars_[i2] = L.p[1];
            vars_[i3] = L.p[2];
            vars_[i4] = L.p[3];
            break;
        default:
            break;
        }
        break;
    }
    case 0x47: {   // Effect1: accumulate an effect channel for the layer/effect name
        LayerState &L = layer(in.s1);
        int mode = in.b[0] | (in.b[1] << 8);
        int mask = in.b[3];
        float fv[5] = {in.f1, in.f2, in.f3, in.f4, in.f5};
        for (int i = 0; i < 5; ++i)
            if (mask & (0x80 >> i)) fv[i] = var((int)fv[i]);
        if (mode < 0 || mode > 2) break;
        EffectDraft *draft = nullptr;
        for (auto &d : L.drafts)
            if (d.name == in.s2) { draft = &d; break; }
        if (!draft) {
            L.drafts.push_back(EffectDraft());
            draft = &L.drafts.back();
            draft->name = in.s2;
            draft->start = clock_;
        }
        AnimChannel ch;
        ch.mode = mode;
        ch.start = clock_;
        ch.dur = fv[4] > 0.f ? (double)fv[4] : 0.0;
        ch.lastT = 0.0;
        switch (mode) {
        case 0:
            for (int i = 0; i < 4; ++i) ch.delta[i] = fv[i];
            break;
        case 1:
        case 2:
            ch.delta[0] = fv[0];
            ch.delta[1] = fv[1];
            break;
        default:
            break;
        }
        // Multiple 0x47 calls for the same effect name/mode form a sequence of
        // keyframes (e.g. delta +30 then delta -30 = bounce back to origin).
        draft->channels.push_back(ch);
        pendingEffectDur_ = ch.dur;
        break;
    }
    case 0x48: {   // Effect2: commit drafted effect channels; action 2 waits for it
        LayerState &L = layer(in.s1);
        int action = in.b[2];
        bool found = false;
        for (size_t di = 0; di < L.drafts.size(); ++di) {
            if (L.drafts[di].name != in.s2) continue;
            EffectDraft d = L.drafts[di];
            L.drafts.erase(L.drafts.begin() + (long)di);
            // a new definition with the same name replaces the running effect
            for (auto it = L.anims.begin(); it != L.anims.end();) {
                if (it->name == d.name) it = L.anims.erase(it);
                else ++it;
            }
            EffectAnim anim;
            anim.name = d.name;
            anim.channels = d.channels;
            // Keyframes of the same channel group run back to back.
            for (int m = 0; m <= 2; ++m) {
                double t = clock_;
                for (auto &c : anim.channels) {
                    if (c.mode != m) continue;
                    c.start = t;
                    c.lastT = 0.0;
                    t += c.dur;
                }
            }
            double remaining = 0.0;
            for (auto &c : anim.channels) {
                double r = c.start + c.dur - clock_;
                if (r > remaining) remaining = r;
            }
            L.anims.push_back(anim);
            if (action == 2 && remaining > 0.0) startWait(remaining);
            found = true;
            break;
        }
        if (!found && action == 2 && pendingEffectDur_ > 0.0) {
            double d = pendingEffectDur_;
            pendingEffectDur_ = 0;
            startWait(d);
        }
        break;
    }
    case 0x44:
    case 0x41:
    case 0x42:
    case 0x43:
    case 0x4A:
    case 0x57:
    case 0x58:
    case 0x56:
    case 0x5C:
    case 0x65: {
        if (in.op == 0x65) {   // C65: wait + transition finish
            double t = in.f1;
            if (overlayPending_) {
                overlayPending_ = false;
                if (t > 0.01) {
                    overlayTrans_ = true;
                    overlayStart_ = clock_;
                    overlayDur_ = t;
                    if (autoplay && autoplayTimerScale > 1.0) overlayDur_ /= autoplayTimerScale;
                    if (timeScale > 1.0) overlayDur_ /= timeScale;
                } else {
                    overlayTrans_ = false;
                }
            }
            startWait(t);
        }
        break;
    }
    case 0x67:     // Unk67: screen shake -> short wait
        startWait(in.f1);
        break;

    // ---- movie ------------------------------------------------------------
    case 0x35: {   // PlayMovie: hand over to the host, resume via finishMovie()
        movieName_ = in.s1;
        movieFile_ = upperAscii(in.s2);
        state_ = RunState::WaitingMovie;
        if (g_logLevel >= 1) logf("vm", "PlayMovie %s [%s] at %s:%u", in.s1.c_str(), in.s2.c_str(), currentScript().c_str(), in.off);
        return;
    }
    case 0x3A:     // UnkBackground2 / movie stop: no-op once playback finished
        if (g_logLevel >= 2) logf("vm", "movie stop [%s] %u %u", in.s1.c_str(), (unsigned)in.b[0], (unsigned)in.b[1]);
        break;

    // ---- audio ------------------------------------------------------------
    case 0x1E: {   // PlayMusic
        AudioEvent e;
        e.kind = AudioEvent::PlayBgm;
        e.slot = in.s1;
        e.file = upperAscii(in.s2);
        pushAudio(e);
        bgmFile_ = e.file;
        break;
    }
    case 0x1F: {   // StopMusic (only stops a BGM that the VM itself started)
        if (!bgmFile_.empty()) {
            AudioEvent e;
            e.kind = AudioEvent::StopBgm;
            e.slot = in.s1;
            e.fade = in.f1;
            pushAudio(e);
            if (in.s1 == "*" || startsWith(lowerAscii(in.s1), "bgm")) bgmFile_.clear();
        }
        break;
    }
    case 0x28: {   // SoundEffect (voice when slot is char* / bgv*)
        AudioEvent e;
        std::string sl = lowerAscii(in.s1);
        e.slot = sl;
        e.file = upperAscii(in.s2);
        e.kind = (startsWith(sl, "char") || startsWith(sl, "bgv")) ? AudioEvent::PlayVoice : AudioEvent::PlaySe;
        pushAudio(e);
        break;
    }
    case 0x29: {   // SoundUnk1: stop slot
        AudioEvent e;
        e.kind = AudioEvent::StopChannel;
        e.slot = in.s1;
        e.fade = in.f1;
        pushAudio(e);
        break;
    }
    case 0x20:
    case 0x2A:
    case 0x30:
        break;

    // ---- timers -----------------------------------------------------------
    case 0x11:     // SetTimer
        timers_[in.s1] = in.fval;
        break;
    case 0x12: {   // StartTimer: wait the stored duration
        auto it = timers_.find(in.s1);
        double t = it == timers_.end() ? 0.0 : it->second;
        startWait(t);
        break;
    }

    // ---- system / functions ----------------------------------------------
    case 0x1A:     // OpenTitle
        titleActive_ = true;
        luaSuspend_ = false;
        if (onExecuteFunction) onExecuteFunction("openTitle", "", 0);
        if (luaSuspend_) {
            state_ = RunState::WaitingLua;
            return;
        }
        state_ = RunState::TitleMenu;
        return;
    case 0x1C: {   // ExecuteFunction
        if (g_logLevel >= 2) logf("vm", "ExecuteFunction %s(%s)", in.s1.c_str(), in.s2.c_str());
        luaSuspend_ = false;
        if (onExecuteFunction) onExecuteFunction(in.s1, in.s2, (int)(in.b[0] | (in.b[1] << 8)));
        if (luaSuspend_) {
            state_ = RunState::WaitingLua;
            return;
        }
        break;
    }
    case 0x3B:
    case 0x3D:
    case 0x3E:
    case 0x51:
    case 0x52:
    case 0x53:
    case 0x78:
    case 0x7A:
    case 0x7B:
    case 0x84:
    case 0x97:
    case 0x98:
    case 0x99:
    case 0xAF:
    case 0xB0:
    case 0xF0:
    case 0xFB:
    case 0xFC:
    case 0xFD:
    case 0x0D:
    case 0x0E:
    case 0x13:
    case 0x17:
    case 0x19:
        break;
    case 0x1B: {   // System menu (config / load) selected from title
        luaSuspend_ = false;
        if (onExecuteFunction) onExecuteFunction("openConfig", std::to_string((int)var(99)), 0);
        if (luaSuspend_) {
            state_ = RunState::WaitingLua;
            return;
        }
        break;
    }
    case 0x1D:
    case 0x38:
    case 0x68:
        break;
    default:
        if (g_logLevel >= 2) logf("vm", "unhandled opcode %02x at %s:%u", in.op, currentScript().c_str(), in.off);
        break;
    }
}

// ---------------------------------------------------------------------------
// save state (text key=value snapshot of the VM)
// ---------------------------------------------------------------------------
namespace {

std::string escField(const std::string &s)
{
    std::string o;
    o.reserve(s.size() + 8);
    for (char c : s) {
        switch (c) {
        case '\\': o += "\\\\"; break;
        case '\n': o += "\\n"; break;
        case '\r': o += "\\r"; break;
        case '\t': o += "\\t"; break;
        default: o.push_back(c); break;
        }
    }
    return o;
}

std::string unescField(const std::string &s)
{
    std::string o;
    o.reserve(s.size());
    for (size_t i = 0; i < s.size(); ++i) {
        if (s[i] == '\\' && i + 1 < s.size()) {
            char c = s[++i];
            if (c == 'n') o.push_back('\n');
            else if (c == 'r') o.push_back('\r');
            else if (c == 't') o.push_back('\t');
            else o.push_back(c);
        } else {
            o.push_back(s[i]);
        }
    }
    return o;
}

std::vector<std::string> splitChar(const std::string &s, char sep)
{
    std::vector<std::string> out;
    size_t p = 0;
    while (true) {
        size_t q = s.find(sep, p);
        if (q == std::string::npos) {
            out.push_back(s.substr(p));
            break;
        }
        out.push_back(s.substr(p, q - p));
        p = q + 1;
    }
    return out;
}

} // namespace

bool Game::canSave() const
{
    if (stack_.empty()) return false;
    return state_ == RunState::WaitingMessage || state_ == RunState::WaitingTimer ||
           state_ == RunState::WaitingChoice || state_ == RunState::Running;
}

bool Game::saveState(std::string &out) const
{
    if (!canSave()) return false;
    out.clear();
    out += "ADVHD-EMU-SAVE 1\n";
    out += "script=" + escField(currentScript()) + "\n";
    out += "frames=" + std::to_string(stack_.size()) + "\n";
    // A save taken while a ShowChoice menu is waiting must resume *at* that
    // instruction, otherwise loading skips straight past the choice.  Store
    // the ShowChoice instruction's offset and mark the file as a choice
    // checkpoint; loadState re-runs it so the choice menu shows up again.
    bool atChoice = (state_ == RunState::WaitingChoice);
    for (size_t i = 0; i < stack_.size(); ++i) {
        auto &fr = stack_[i];
        size_t idx = fr.pc;
        if (atChoice && i + 1 == stack_.size() && idx > 0 && idx - 1 < fr.script->code.size() &&
            fr.script->code[idx - 1].op == 0x0F)
            idx = idx - 1;
        uint32_t off = idx < fr.script->code.size() ? fr.script->code[idx].off : 0xFFFFFFFFu;
        out += "frame=" + escField(fr.script->name) + "|" + std::to_string(off) + "\n";
    }
    if (atChoice) {
        out += "choice=1\n";
        out += "textVisible=" + std::to_string(textVisible_ ? 1 : 0) + "\n";
    }
    out += "order=";
    for (size_t i = 0; i < layerOrder_.size(); ++i) {
        if (i) out.push_back(',');
        out += layerOrder_[i];
    }
    out += "\n";
    for (auto &L : layers_) {
        char buf[160];
        snprintf(buf, sizeof(buf), "|%d|%.4f|%.4f|%.5f|%.5f|%.3f|%.5f",
                 L.visible ? 1 : 0, L.x, L.y, L.sx, L.sy, L.rot, L.alpha);
        out += "layer=" + escField(L.name) + "|" + escField(L.image) + "|" + escField(L.mask) + buf;
        if (!L.frames.empty()) {
            out += "|";
            for (size_t i = 0; i < L.frames.size(); ++i) { if (i) out += ","; out += std::to_string(L.frames[i]); }
        }
        out += "\n";
    }
    for (auto &kv : flags_)
        out += "flag=" + std::to_string(kv.first) + ":" + std::to_string(kv.second ? 1 : 0) + "\n";
    for (auto &kv : vars_) {
        char b[48];
        snprintf(b, sizeof(b), "%.9g", kv.second);
        out += "var=" + std::to_string(kv.first) + ":" + b + "\n";
    }
    out += "curName=" + escField(curName_) + "\n";
    out += "msgName=" + escField(msgName_) + "\n";
    out += "msgText=" + escField(msgText_) + "\n";
    out += "msgId=" + std::to_string(msgId_) + "\n";
    out += "bgm=" + escField(bgmFile_) + "\n";
    return true;
}

bool Game::loadState(const std::string &data, std::string &err)
{
    err.clear();
    std::vector<std::string> lines;
    {
        size_t p = 0;
        while (p < data.size()) {
            size_t e = data.find('\n', p);
            if (e == std::string::npos) e = data.size();
            std::string l = data.substr(p, e - p);
            if (!l.empty() && l.back() == '\r') l.pop_back();
            if (!l.empty()) lines.push_back(l);
            p = e + 1;
        }
    }
    if (lines.empty() || lines[0] != "ADVHD-EMU-SAVE 1") {
        err = "not an advhd-emu save";
        return false;
    }

    std::vector<std::pair<std::string, uint32_t>> frames;
    std::vector<std::string> order;
    std::vector<LayerState> nlayers;
    std::unordered_map<uint16_t, uint8_t> nflags;
    std::unordered_map<int, float> nvars;
    std::string ncurName, nmsgName, nmsgText, nbgm;
    uint32_t nmsgId = 0;
    int nChoice = 0, nTextVisible = -1;

    for (size_t i = 1; i < lines.size(); ++i) {
        const std::string &line = lines[i];
        size_t eq = line.find('=');
        if (eq == std::string::npos) continue;
        std::string k = line.substr(0, eq);
        std::string v = line.substr(eq + 1);
        if (k == "frame") {
            size_t bar = v.find('|');
            if (bar == std::string::npos) continue;
            std::string nm = unescField(v.substr(0, bar));
            uint32_t off = (uint32_t)strtoul(v.substr(bar + 1).c_str(), nullptr, 10);
            frames.push_back({nm, off});
        } else if (k == "order") {
            if (!v.empty()) order = splitChar(v, ',');
        } else if (k == "layer") {
            auto f = splitChar(v, '|');
            if (f.size() < 10) continue;
            LayerState L;
            L.name = unescField(f[0]);
            L.image = unescField(f[1]);
            L.mask = unescField(f[2]);
            L.visible = atoi(f[3].c_str()) != 0;
            L.x = (float)atof(f[4].c_str());
            L.y = (float)atof(f[5].c_str());
            L.sx = (float)atof(f[6].c_str());
            L.sy = (float)atof(f[7].c_str());
            L.rot = (float)atof(f[8].c_str());
            L.alpha = (float)atof(f[9].c_str());
            L.p[0] = L.p[1] = L.p[2] = 1.f;
            L.p[3] = L.alpha;
            if (f.size() > 10 && !f[10].empty()) {
                for (auto &tok : splitChar(f[10], ',')) {
                    if (!tok.empty()) L.frames.push_back((uint16_t)atoi(tok.c_str()));
                }
            }
            nlayers.push_back(L);
        } else if (k == "flag") {
            size_t c = v.find(':');
            if (c == std::string::npos) continue;
            nflags[(uint16_t)atoi(v.substr(0, c).c_str())] = atoi(v.substr(c + 1).c_str()) ? 1 : 0;
        } else if (k == "var") {
            size_t c = v.find(':');
            if (c == std::string::npos) continue;
            nvars[atoi(v.substr(0, c).c_str())] = (float)atof(v.substr(c + 1).c_str());
        } else if (k == "curName") {
            ncurName = unescField(v);
        } else if (k == "msgName") {
            nmsgName = unescField(v);
        } else if (k == "msgText") {
            nmsgText = unescField(v);
        } else if (k == "msgId") {
            nmsgId = (uint32_t)strtoul(v.c_str(), nullptr, 10);
        } else if (k == "bgm") {
            nbgm = unescField(v);
        } else if (k == "choice") {
            nChoice = atoi(v.c_str());
        } else if (k == "textVisible") {
            nTextVisible = atoi(v.c_str());
        }
    }
    if (frames.empty()) {
        err = "save has no script frame";
        return false;
    }

    std::vector<Frame> nstack;
    for (auto &f : frames) {
        std::shared_ptr<Script> sc;
        if (!readScriptCached(f.first, sc)) {
            err = "script missing: " + f.first;
            return false;
        }
        Frame fr;
        fr.script = sc;
        if (f.second == 0xFFFFFFFFu) {
            fr.pc = sc->code.size();
        } else {
            size_t idx = sc->indexOf(f.second);
            if (idx >= sc->code.size()) {
                err = "bad pc in save";
                return false;
            }
            fr.pc = idx;
        }
        nstack.push_back(fr);
    }

    stack_ = std::move(nstack);
    flags_ = std::move(nflags);
    if (hasGlobalFlags_) {
        for (size_t i = 0; i < sizeof(globalFlags_) * 8; ++i) {
            if (globalFlags_[i >> 3] & (1u << (i & 7))) flags_[(uint16_t)(kGlobalFlagBase + i)] = 1;
        }
    }
    vars_ = std::move(nvars);
    layerIndex_.clear();
    layers_.clear();
    layerOrder_ = order;
    for (auto &n : layerOrder_) layer(n);
    for (auto &L : nlayers) layer(L.name) = L;
    curName_ = ncurName;
    msgName_ = nmsgName;
    msgText_ = nmsgText;
    msgId_ = nmsgId;
    bgmFile_ = nbgm;
    choices_.clear();
    timers_.clear();
    audio_.clear();
    overlayImage_.clear();
    overlayVisible_ = overlayPending_ = overlayTrans_ = false;
    overlayDur_ = 0;
    pendingEffectDur_ = 0;
    waitUntil_ = 0;
    titleActive_ = false;
    msgStart_ = clock_;
    ++msgSerial_;
    if (nChoice == 1) {
        // Choice checkpoint: re-execute the saved ShowChoice instruction so the
        // choice menu is offered again while the preceding message stays on
        // screen behind it (same as when the choice first appeared).
        textVisible_ = nTextVisible < 0 ? !msgText_.empty() : (nTextVisible != 0);
        state_ = RunState::Running;
        run();
        return true;
    }
    if (!msgText_.empty() && !stack_.empty()) {
        // Compatibility with saves written by older builds at a message that
        // is immediately followed by a choice/end: the stored frame offset can
        // point at FileEnd (or past the script).  Resuming from there would pop
        // the last frame and end the script on the next click.  Rewind the top
        // frame to just after the DisplayMessage that produced this message so
        // the next click continues the real flow (e.g. re-opens ShowChoice).
        Frame &fr = stack_.back();
        bool atEnd = fr.pc >= fr.script->code.size() || fr.script->code[fr.pc].op == 0xFF;
        if (atEnd) {
            for (size_t i = fr.pc; i > 0; --i) {
                const Instr &in = fr.script->code[i - 1];
                if (in.op == 0x14 && (in.u1 == msgId_ || cleanMessageText(in.s1) == msgText_)) {
                    fr.pc = i;
                    if (g_logLevel >= 1) {
                        uint32_t nextOff = i < fr.script->code.size() ? fr.script->code[i].off : 0xFFFFFFFFu;
                        logf("vm", "legacy save pc at end; rewinding to %s:%u after message",
                             fr.script->name.c_str(), nextOff);
                    }
                    break;
                }
            }
        }
    }
    if (!msgText_.empty()) {
        textVisible_ = true;
        state_ = RunState::WaitingMessage;
    } else {
        textVisible_ = false;
        state_ = RunState::Running;
        run();
    }
    return true;
}
