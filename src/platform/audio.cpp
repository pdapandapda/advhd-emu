#include "audio.h"

#include <vorbis/vorbisfile.h>

#include <algorithm>
#include <cmath>
#include <cstring>
#include <mutex>
#include <string>
#include <vector>

namespace {

constexpr int kRate = 44100;
constexpr int kChannels = 2;
constexpr int kMaxChannels = 16;

struct Pcm {
    std::vector<int16_t> s; // interleaved stereo S16 @ 44100
    size_t frames() const { return s.size() / 2; }
};

// ---- decoders --------------------------------------------------------------
struct MemReader {
    const uint8_t *data;
    size_t size;
    size_t pos;
};

size_t vorbisRead(void *ptr, size_t sz, size_t nmemb, void *ds)
{
    auto *m = static_cast<MemReader *>(ds);
    size_t want = sz * nmemb;
    size_t avail = m->size - m->pos;
    if (want > avail) want = avail;
    memcpy(ptr, m->data + m->pos, want);
    m->pos += want;
    return sz ? want / sz : 0;
}
int vorbisSeek(void *ds, ogg_int64_t off, int whence)
{
    auto *m = static_cast<MemReader *>(ds);
    long long base = 0;
    if (whence == SEEK_CUR) base = (long long)m->pos;
    else if (whence == SEEK_END) base = (long long)m->size;
    else if (whence != SEEK_SET) return -1;
    long long np = base + off;
    if (np < 0) np = 0;
    if (np > (long long)m->size) np = (long long)m->size;
    m->pos = (size_t)np;
    return 0;
}
int vorbisClose(void *) { return 0; }
long vorbisTell(void *ds) { return (long)static_cast<MemReader *>(ds)->pos; }

// Append interleaved float samples (srcCh channels, srcRate) converted to
// stereo 44100 S16 at the end of out (linear-interpolated resampling).
void appendConverted(Pcm &out, const std::vector<float> &in, int srcCh, int srcRate)
{
    size_t srcFrames = srcCh > 0 ? in.size() / (size_t)srcCh : 0;
    if (srcFrames == 0) return;
    // First normalise to stereo float.
    std::vector<float> st(srcFrames * 2);
    for (size_t i = 0; i < srcFrames; ++i) {
        float l, r;
        if (srcCh == 1) {
            l = r = in[i];
        } else {
            l = in[i * srcCh];
            r = in[i * srcCh + 1];
            if (srcCh > 2) {
                float extra = 0.f;
                for (int c = 2; c < srcCh; ++c) extra += in[i * srcCh + c];
                extra *= 0.5f;
                l = l * 0.7f + extra;
                r = r * 0.7f + extra;
            }
        }
        st[i * 2] = l;
        st[i * 2 + 1] = r;
    }
    if (srcRate == kRate) {
        size_t base = out.s.size();
        out.s.resize(base + srcFrames * 2);
        for (size_t i = 0; i < st.size(); ++i) {
            float v = std::max(-1.f, std::min(1.f, st[i]));
            out.s[base + i] = (int16_t)std::lround(v * 32767.f);
        }
        return;
    }
    double ratio = (double)srcRate / (double)kRate;
    size_t outFrames = (size_t)std::ceil(srcFrames / ratio);
    size_t base = out.s.size();
    out.s.resize(base + outFrames * 2);
    for (size_t i = 0; i < outFrames; ++i) {
        double sp = i * ratio;
        size_t i0 = (size_t)sp;
        double frac = sp - (double)i0;
        size_t i1 = std::min(i0 + 1, srcFrames - 1);
        if (i0 >= srcFrames) i0 = srcFrames - 1;
        float l = (float)(st[i0 * 2] * (1.0 - frac) + st[i1 * 2] * frac);
        float r = (float)(st[i0 * 2 + 1] * (1.0 - frac) + st[i1 * 2 + 1] * frac);
        l = std::max(-1.f, std::min(1.f, l));
        r = std::max(-1.f, std::min(1.f, r));
        out.s[base + i * 2] = (int16_t)std::lround(l * 32767.f);
        out.s[base + i * 2 + 1] = (int16_t)std::lround(r * 32767.f);
    }
}

bool decodeOgg(const uint8_t *data, size_t size, Pcm &out)
{
    MemReader mr{data, size, 0};
    OggVorbis_File vf;
    ov_callbacks cb = {vorbisRead, vorbisSeek, vorbisClose, vorbisTell};
    if (ov_open_callbacks(&mr, &vf, nullptr, 0, cb) != 0) return false;
    vorbis_info *vi = ov_info(&vf, -1);
    if (!vi) { ov_clear(&vf); return false; }
    int ch = vi->channels;
    int rate = (int)vi->rate;
    std::vector<float> samples;
    std::vector<int16_t> buf(4096 * 2);
    for (;;) {
        int bitstream = 0;
        long ret = ov_read(&vf, (char *)buf.data(), (int)(buf.size() * sizeof(int16_t)), 0, 2, 1, &bitstream);
        if (ret == 0) break;
        if (ret < 0) continue; // skip hole/error
        int n = (int)(ret / 2);
        size_t base = samples.size();
        samples.resize(base + n);
        for (int i = 0; i < n; ++i) samples[base + i] = buf[i] / 32768.f;
    }
    ov_clear(&vf);
    appendConverted(out, samples, ch, rate);
    return !out.s.empty();
}

bool decodeWav(const uint8_t *data, size_t size, Pcm &out)
{
    SDL_IOStream *io = SDL_IOFromConstMem(data, size);
    if (!io) return false;
    SDL_AudioSpec spec;
    Uint8 *buf = nullptr;
    Uint32 len = 0;
    if (!SDL_LoadWAV_IO(io, true, &spec, &buf, &len)) return false;
    int bytesPerSample = SDL_AUDIO_BYTESIZE(spec.format);
    int ch = spec.channels;
    int rate = spec.freq;
    if (ch <= 0 || bytesPerSample <= 0) { SDL_free(buf); return false; }
    size_t frames = len / ((size_t)bytesPerSample * ch);
    std::vector<float> samples(frames * ch);
    for (size_t i = 0; i < frames * ch; ++i) {
        const uint8_t *p = buf + i * bytesPerSample;
        float v = 0.f;
        switch (spec.format) {
        case SDL_AUDIO_U8: v = ((int)p[0] - 128) / 128.f; break;
        case SDL_AUDIO_S8: v = (int8_t)p[0] / 128.f; break;
        case SDL_AUDIO_S16LE: { int16_t x; memcpy(&x, p, 2); v = x / 32768.f; break; }
        case SDL_AUDIO_S16BE: { int16_t x = (int16_t)((p[0] << 8) | p[1]); v = x / 32768.f; break; }
        case SDL_AUDIO_S32LE: { int32_t x; memcpy(&x, p, 4); v = (float)(x / 2147483648.0); break; }
        case SDL_AUDIO_S32BE: { int32_t x = (int32_t)(((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) | ((uint32_t)p[2] << 8) | p[3]); v = (float)(x / 2147483648.0); break; }
        case SDL_AUDIO_F32LE: { float x; memcpy(&x, p, 4); v = x; break; }
        case SDL_AUDIO_F32BE: { uint32_t u = ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) | ((uint32_t)p[2] << 8) | p[3]; float x; memcpy(&x, &u, 4); v = x; break; }
        default: break;
        }
        samples[i] = v;
    }
    SDL_free(buf);
    appendConverted(out, samples, ch, rate);
    return !out.s.empty();
}

bool decodeAudio(const uint8_t *data, size_t size, Pcm &out)
{
    if (!data || size < 4) return false;
    if (size >= 4 && memcmp(data, "OggS", 4) == 0) return decodeOgg(data, size, out);
    if (size >= 4 && memcmp(data, "RIFF", 4) == 0) return decodeWav(data, size, out);
    // Try OGG anyway (some streams start with an ID3 tag).
    return decodeOgg(data, size, out);
}

bool readAllIO(SDL_IOStream *io, int freesrc, std::vector<uint8_t> &out)
{
    if (!io) return false;
    out.clear();
    uint8_t tmp[16384];
    for (;;) {
        size_t got = SDL_ReadIO(io, tmp, sizeof(tmp));
        if (got == 0) break;
        out.insert(out.end(), tmp, tmp + got);
    }
    if (freesrc) SDL_CloseIO(io);
    return true;
}

} // namespace

struct Mix_Music {
    Pcm pcm;
    bool playing = false;
    size_t pos = 0;
    int loops = 0;
    double fadeRemain = 0.0;
    double fadeTotal = 0.0;
    bool fading = false;
};

struct Mix_Chunk {
    Pcm pcm;
};

namespace {

struct Channel {
    Mix_Chunk *chunk = nullptr;
    bool playing = false;
    size_t pos = 0;
    int loops = 0;
    int volume = MIX_MAX_VOLUME;
};

struct AudioState {
    SDL_AudioStream *stream = nullptr;
    bool open = false;
    std::mutex mtx;
    std::string err;
    Mix_Music *music = nullptr;
    int musicVolume = MIX_MAX_VOLUME;
    Channel ch[kMaxChannels];
    int numChannels = kMaxChannels;
    void (*hook)(void *, unsigned char *, int) = nullptr;
    void *hookUser = nullptr;
};

AudioState &S()
{
    static AudioState s;
    return s;
}

void SDLCALL audioStreamCb(void *udata, SDL_AudioStream *stream, int additional, int total)
{
    (void)total;
    auto *st = static_cast<AudioState *>(udata);
    if (additional <= 0) return;
    std::vector<uint8_t> out((size_t)additional, 0);
    void (*hook)(void *, unsigned char *, int) = nullptr;
    void *hookUser = nullptr;
    {
        std::lock_guard<std::mutex> lk(st->mtx);
        hook = st->hook;
        hookUser = st->hookUser;
    }
    if (hook) {
        hook(hookUser, out.data(), additional);
        SDL_PutAudioStreamData(stream, out.data(), additional);
        return;
    }
    size_t frames = (size_t)additional / (2 * sizeof(int16_t));
    if (frames == 0) {
        SDL_PutAudioStreamData(stream, out.data(), additional);
        return;
    }
    std::vector<float> mix(frames * 2, 0.f);
    {
        std::lock_guard<std::mutex> lk(st->mtx);
        // music
        Mix_Music *m = st->music;
        if (m && m->playing && m->pcm.frames() > 0) {
            size_t total = m->pcm.frames();
            float baseGain = (float)st->musicVolume / (float)MIX_MAX_VOLUME;
            for (size_t i = 0; i < frames; ++i) {
                if (m->pos >= total) {
                    if (m->loops == 0) { m->playing = false; break; }
                    if (m->loops > 0) --m->loops;
                    m->pos %= total;
                }
                float g = baseGain;
                if (m->fading) {
                    g *= (float)(m->fadeRemain / m->fadeTotal);
                    m->fadeRemain -= 1.0;
                    if (m->fadeRemain <= 0.0) { m->playing = false; m->fading = false; break; }
                }
                const int16_t *p = &m->pcm.s[m->pos * 2];
                mix[i * 2] += (p[0] / 32768.f) * g;
                mix[i * 2 + 1] += (p[1] / 32768.f) * g;
                ++m->pos;
            }
        }
        // channels
        for (int c = 0; c < st->numChannels; ++c) {
            Channel &ch = st->ch[c];
            if (!ch.playing || !ch.chunk) continue;
            Mix_Chunk *ck = ch.chunk;
            size_t total = ck->pcm.frames();
            if (total == 0) { ch.playing = false; continue; }
            float g = (float)ch.volume / (float)MIX_MAX_VOLUME;
            for (size_t i = 0; i < frames; ++i) {
                if (ch.pos >= total) {
                    if (ch.loops == 0) { ch.playing = false; break; }
                    if (ch.loops > 0) --ch.loops;
                    ch.pos %= total;
                }
                const int16_t *p = &ck->pcm.s[ch.pos * 2];
                mix[i * 2] += (p[0] / 32768.f) * g;
                mix[i * 2 + 1] += (p[1] / 32768.f) * g;
                ++ch.pos;
            }
        }
    }
    int16_t *dst = reinterpret_cast<int16_t *>(out.data());
    for (size_t i = 0; i < frames * 2; ++i) {
        float v = std::max(-1.f, std::min(1.f, mix[i]));
        dst[i] = (int16_t)std::lround(v * 32767.f);
    }
    SDL_PutAudioStreamData(stream, out.data(), additional);
}

} // namespace

bool Mix_OpenAudio(int frequency, SDL_AudioFormat format, int channels, int chunksize)
{
    (void)frequency; (void)format; (void)channels; (void)chunksize;
    AudioState &st = S();
    std::lock_guard<std::mutex> lk(st.mtx);
    if (st.stream) return true;
    if (!SDL_InitSubSystem(SDL_INIT_AUDIO)) {
        st.err = std::string("SDL audio init failed: ") + SDL_GetError();
        return false;
    }
    SDL_AudioSpec spec{SDL_AUDIO_S16LE, kChannels, kRate};
    st.stream = SDL_OpenAudioDeviceStream(SDL_AUDIO_DEVICE_DEFAULT_PLAYBACK, &spec, audioStreamCb, &st);
    if (!st.stream) {
        st.err = std::string("OpenAudioDeviceStream failed: ") + SDL_GetError();
        return false;
    }
    SDL_ResumeAudioStreamDevice(st.stream);
    st.open = true;
    return true;
}

void Mix_CloseAudio()
{
    AudioState &st = S();
    SDL_AudioStream *stream = nullptr;
    {
        std::lock_guard<std::mutex> lk(st.mtx);
        stream = st.stream;
        st.stream = nullptr;
        st.open = false;
        st.music = nullptr;
        for (auto &c : st.ch) { c.playing = false; c.chunk = nullptr; }
    }
    if (stream) SDL_DestroyAudioStream(stream);
}

const char *Mix_GetError()
{
    AudioState &st = S();
    if (st.err.empty()) return SDL_GetError();
    return st.err.c_str();
}

int Mix_Init(int) { return MIX_INIT_OGG; }
void Mix_Quit() {}

bool Mix_QuerySpec(int *frequency, SDL_AudioFormat *format, int *channels)
{
    AudioState &st = S();
    std::lock_guard<std::mutex> lk(st.mtx);
    if (!st.open) return false;
    if (frequency) *frequency = kRate;
    if (format) *format = SDL_AUDIO_S16LE;
    if (channels) *channels = kChannels;
    return true;
}

void Mix_HookMusic(void (*mix_func)(void *udata, unsigned char *stream, int len), void *arg)
{
    AudioState &st = S();
    std::lock_guard<std::mutex> lk(st.mtx);
    st.hook = mix_func;
    st.hookUser = arg;
}

int Mix_AllocateChannels(int numchans)
{
    AudioState &st = S();
    std::lock_guard<std::mutex> lk(st.mtx);
    if (numchans > 0) st.numChannels = std::min(numchans, kMaxChannels);
    return st.numChannels;
}

Mix_Music *Mix_LoadMUS_RW(SDL_IOStream *io, int freesrc)
{
    std::vector<uint8_t> raw;
    if (!readAllIO(io, freesrc, raw) || raw.empty()) return nullptr;
    auto *m = new Mix_Music();
    if (!decodeAudio(raw.data(), raw.size(), m->pcm)) {
        S().err = "ogg/wav decode failed";
        delete m;
        return nullptr;
    }
    return m;
}

void Mix_FreeMusic(Mix_Music *music)
{
    if (!music) return;
    AudioState &st = S();
    std::lock_guard<std::mutex> lk(st.mtx);
    if (st.music == music) st.music = nullptr;
    delete music;
}

int Mix_PlayMusic(Mix_Music *music, int loops)
{
    if (!music) return -1;
    AudioState &st = S();
    std::lock_guard<std::mutex> lk(st.mtx);
    music->pos = 0;
    music->loops = loops;
    music->playing = true;
    music->fading = false;
    st.music = music;
    return 0;
}

int Mix_PlayingMusic()
{
    AudioState &st = S();
    std::lock_guard<std::mutex> lk(st.mtx);
    return st.music && st.music->playing ? 1 : 0;
}

void Mix_HaltMusic()
{
    AudioState &st = S();
    std::lock_guard<std::mutex> lk(st.mtx);
    if (st.music) { st.music->playing = false; st.music->fading = false; }
}

void Mix_FadeOutMusic(int ms)
{
    AudioState &st = S();
    std::lock_guard<std::mutex> lk(st.mtx);
    if (st.music && st.music->playing) {
        st.music->fading = true;
        double frames = (double)ms * kRate / 1000.0;
        if (frames < 1.0) frames = 1.0;
        st.music->fadeRemain = frames;
        st.music->fadeTotal = frames;
    }
}

int Mix_VolumeMusic(int volume)
{
    AudioState &st = S();
    std::lock_guard<std::mutex> lk(st.mtx);
    if (volume >= 0) st.musicVolume = std::max(0, std::min(MIX_MAX_VOLUME, volume));
    return st.musicVolume;
}

Mix_Chunk *Mix_LoadWAV_RW(SDL_IOStream *io, int freesrc)
{
    std::vector<uint8_t> raw;
    if (!readAllIO(io, freesrc, raw) || raw.empty()) return nullptr;
    auto *c = new Mix_Chunk();
    if (!decodeAudio(raw.data(), raw.size(), c->pcm)) {
        S().err = "wav/ogg decode failed";
        delete c;
        return nullptr;
    }
    return c;
}

void Mix_FreeChunk(Mix_Chunk *chunk)
{
    if (!chunk) return;
    AudioState &st = S();
    std::lock_guard<std::mutex> lk(st.mtx);
    for (auto &c : st.ch) {
        if (c.chunk == chunk) { c.playing = false; c.chunk = nullptr; }
    }
    delete chunk;
}

int Mix_PlayChannel(int channel, Mix_Chunk *chunk, int loops)
{
    if (!chunk) return -1;
    AudioState &st = S();
    std::lock_guard<std::mutex> lk(st.mtx);
    int c = channel;
    if (c < 0) {
        for (int i = st.numChannels - 1; i >= 0; --i) {
            if (!st.ch[i].playing) { c = i; break; }
        }
        if (c < 0) return -1;
    }
    if (c >= kMaxChannels) return -1;
    Channel &ch = st.ch[c];
    ch.chunk = chunk;
    ch.pos = 0;
    ch.loops = loops;
    ch.playing = true;
    return c;
}

int Mix_HaltChannel(int channel)
{
    AudioState &st = S();
    std::lock_guard<std::mutex> lk(st.mtx);
    if (channel < 0) {
        for (auto &c : st.ch) c.playing = false;
    } else if (channel < kMaxChannels) {
        st.ch[channel].playing = false;
    }
    return 0;
}

int Mix_Volume(int channel, int volume)
{
    AudioState &st = S();
    std::lock_guard<std::mutex> lk(st.mtx);
    if (channel < 0 || channel >= kMaxChannels) return 0;
    if (volume >= 0) st.ch[channel].volume = std::max(0, std::min(MIX_MAX_VOLUME, volume));
    return st.ch[channel].volume;
}
