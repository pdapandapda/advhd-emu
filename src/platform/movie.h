#pragma once
#include <cstdint>
#include <deque>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

// ---------------------------------------------------------------------------
// Movie playback for AdvHD PlayMovie (ED.dat, ASF/WMV3 + WMAPro).
// Decodes video to RGBA frames and audio to S16 stereo, paced against a
// monotonic clock.  Audio is pushed through SDL_mixer's Mix_HookMusic stream
// so it shares the game's existing output device.  One instance is owned by the host.
// ---------------------------------------------------------------------------
class MoviePlayer {
public:
    MoviePlayer() = default;
    ~MoviePlayer() { close(); }
    MoviePlayer(const MoviePlayer &) = delete;
    MoviePlayer &operator=(const MoviePlayer &) = delete;

    // Open a video file.  audio=false decodes video only (headless/no-audio).
    bool open(const std::string &path, bool audio, std::string &err);
    void close();

    bool isOpen() const { return open_; }
    bool finished() const { return finished_; }

    // Advance the playback clock by dt seconds, decode/pump packets and pick
    // the frame to display.  volume is 0..1 (applied to newly queued audio).
    void update(double dt, float volume);
    void skip() { finished_ = true; }

    double duration() const { return duration_; }
    double position() const { return clock_; }
    int width() const { return width_; }
    int height() const { return height_; }

    // Latest displayed frame as tightly packed RGBA bytes (width*height*4).
    const uint8_t *frameData() const { return cur_ ? cur_->data() : nullptr; }
    uint64_t frameSerial() const { return serial_; }
    bool hasAudio() const { return actx_ != nullptr; }

private:
    struct VFrame {
        double pts = 0;
        std::shared_ptr<std::vector<uint8_t>> data;
    };

    void *fmt_ = nullptr;          // AVFormatContext*
    void *vctx_ = nullptr;         // AVCodecContext*
    void *actx_ = nullptr;         // AVCodecContext*
    void *sws_ = nullptr;          // SwsContext*
    void *swr_ = nullptr;          // SwrContext*
    void *pkt_ = nullptr;          // AVPacket*
    void *vframe_ = nullptr;       // AVFrame*
    void *aframe_ = nullptr;       // AVFrame*
    int vstream_ = -1;
    int astream_ = -1;
    bool audioHooked_ = false;     // Mix_HookMusic installed
    bool audioErrLogged_ = false;
    std::mutex audioMtx_;
    std::vector<uint8_t> ring_;    // decoded PCM waiting for the mixer callback
    size_t ringHead_ = 0;
    int audioRate_ = 0;
    int audioChannels_ = 2;

    bool open_ = false;
    bool finished_ = false;
    bool eof_ = false;
    bool flushed_ = false;
    double clock_ = 0;
    double duration_ = 0;
    double baseTime_ = 0;
    double fps_ = 30.0;
    int width_ = 0, height_ = 0;
    int lastFrameSerial_ = 0;

    std::deque<VFrame> vqueue_;
    std::shared_ptr<std::vector<uint8_t>> cur_;
    std::vector<std::shared_ptr<std::vector<uint8_t>>> pool_;
    uint64_t serial_ = 0;
    std::vector<uint8_t> pcmTmp_;
    float volume_ = 1.0f;

    static void mixCallback(void *udata, unsigned char *stream, int len);
    size_t queuedBytes();
    std::shared_ptr<std::vector<uint8_t>> acquire();
    void release(std::shared_ptr<std::vector<uint8_t>> &b);
    bool pumpOnce();
    void drainVideo();
    void drainAudio();
    void flushDecoders();
};
