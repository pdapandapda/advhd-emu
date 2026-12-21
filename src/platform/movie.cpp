// AdvHD movie playback (ED.dat) using FFmpeg libraries + SDL audio queue.
#include "movie.h"
#include "core/util.h"

#include "sdlcompat.h"
#include "audio.h"

extern "C" {
#include <libavcodec/avcodec.h>
#include <libavformat/avformat.h>
#include <libavutil/channel_layout.h>
#include <libavutil/imgutils.h>
#include <libavutil/opt.h>
#include <libswresample/swresample.h>
#include <libswscale/swscale.h>
}

#include <algorithm>
#include <cmath>
#include <cstring>

namespace {

AVFormatContext *FMT(void *p) { return static_cast<AVFormatContext *>(p); }
AVCodecContext *CTX(void *p) { return static_cast<AVCodecContext *>(p); }
AVPacket *PKT(void *p) { return static_cast<AVPacket *>(p); }
AVFrame *FRM(void *p) { return static_cast<AVFrame *>(p); }
SwsContext *SWS(void *p) { return static_cast<SwsContext *>(p); }
SwrContext *SWR(void *p) { return static_cast<SwrContext *>(p); }

} // namespace

std::shared_ptr<std::vector<uint8_t>> MoviePlayer::acquire()
{
    if (!pool_.empty()) {
        auto b = std::move(pool_.back());
        pool_.pop_back();
        return b;
    }
    return std::make_shared<std::vector<uint8_t>>();
}

void MoviePlayer::release(std::shared_ptr<std::vector<uint8_t>> &b)
{
    if (!b) return;
    if (pool_.size() < 6) pool_.push_back(std::move(b));
    b.reset();
}

bool MoviePlayer::open(const std::string &path, bool audio, std::string &err)
{
    close();
    av_log_set_level(AV_LOG_ERROR);

    AVFormatContext *fmt = nullptr;
    if (avformat_open_input(&fmt, path.c_str(), nullptr, nullptr) != 0) {
        err = "cannot open " + path;
        return false;
    }
    fmt_ = fmt;
    if (avformat_find_stream_info(fmt, nullptr) < 0) {
        err = "no stream info";
        close();
        return false;
    }
    vstream_ = av_find_best_stream(fmt, AVMEDIA_TYPE_VIDEO, -1, -1, nullptr, 0);
    if (vstream_ < 0) {
        err = "no video stream";
        close();
        return false;
    }
    if (audio) astream_ = av_find_best_stream(fmt, AVMEDIA_TYPE_AUDIO, -1, -1, nullptr, 0);

    // ---- video decoder ----------------------------------------------------
    AVStream *vs = fmt->streams[vstream_];
    const AVCodec *vdec = avcodec_find_decoder(vs->codecpar->codec_id);
    if (!vdec) {
        err = "no decoder for video stream";
        close();
        return false;
    }
    AVCodecContext *vctx = avcodec_alloc_context3(vdec);
    avcodec_parameters_to_context(vctx, vs->codecpar);
    vctx->thread_count = 0;
    if (avcodec_open2(vctx, vdec, nullptr) < 0) {
        avcodec_free_context(&vctx);
        err = "cannot open video decoder";
        close();
        return false;
    }
    vctx_ = vctx;
    width_ = vctx->width > 0 ? vctx->width : vs->codecpar->width;
    height_ = vctx->height > 0 ? vctx->height : vs->codecpar->height;
    AVRational fr = vs->avg_frame_rate;
    if (fr.num <= 0 || fr.den <= 0) fr = vs->r_frame_rate;
    fps_ = (fr.num > 0 && fr.den > 0) ? av_q2d(fr) : 30.0;
    if (fps_ < 1.0 || fps_ > 240.0) fps_ = 30.0;
    if (width_ <= 0 || height_ <= 0) {
        err = "invalid video dimensions";
        close();
        return false;
    }
    AVPixelFormat srcFmt = (AVPixelFormat)vs->codecpar->format;
    if (srcFmt != AV_PIX_FMT_NONE) {
        sws_ = sws_getContext(width_, height_, srcFmt, width_, height_, AV_PIX_FMT_RGBA,
                              SWS_BILINEAR, nullptr, nullptr, nullptr);
    }

    pkt_ = av_packet_alloc();
    vframe_ = av_frame_alloc();

    baseTime_ = (fmt->start_time != AV_NOPTS_VALUE) ? (double)fmt->start_time / AV_TIME_BASE : 0.0;
    duration_ = (fmt->duration != AV_NOPTS_VALUE) ? (double)fmt->duration / AV_TIME_BASE : 0.0;
    if (duration_ <= 0.0) {
        if (vs->duration != AV_NOPTS_VALUE) duration_ = (double)vs->duration * av_q2d(vs->time_base);
        if (duration_ <= 0.0) duration_ = 1e9;
    }

    // ---- audio decoder + SDL_mixer hook -----------------------------------
    if (astream_ >= 0) {
        int mixRate = 0, mixCh = 0;
        SDL_AudioFormat mixFmt = SDL_AUDIO_S16LE;
        bool haveMixer = Mix_QuerySpec(&mixRate, &mixFmt, &mixCh) && mixFmt == SDL_AUDIO_S16LE && mixCh > 0;
        AVStream *as = fmt->streams[astream_];
        const AVCodec *adec = haveMixer ? avcodec_find_decoder(as->codecpar->codec_id) : nullptr;
        if (adec) {
            AVCodecContext *actx = avcodec_alloc_context3(adec);
            avcodec_parameters_to_context(actx, as->codecpar);
            if (avcodec_open2(actx, adec, nullptr) == 0) {
                audioRate_ = mixRate;
                audioChannels_ = mixCh;
                AVChannelLayout outLayout;
                av_channel_layout_default(&outLayout, audioChannels_);
                SwrContext *sw = nullptr;
                if (swr_alloc_set_opts2(&sw, &outLayout, AV_SAMPLE_FMT_S16, audioRate_,
                                        &actx->ch_layout, actx->sample_fmt, actx->sample_rate,
                                        0, nullptr) < 0 || swr_init(sw) < 0) {
                    logf("movie", "swr init failed (playing silent)");
                    if (sw) swr_free(&sw);
                    AVCodecContext *ac = actx;
                    avcodec_free_context(&ac);
                } else {
                    actx_ = actx;
                    aframe_ = av_frame_alloc();
                    swr_ = sw;
                    {
                        std::lock_guard<std::mutex> lk(audioMtx_);
                        ring_.clear();
                        ringHead_ = 0;
                    }
                    Mix_HookMusic(&MoviePlayer::mixCallback, this);
                    audioHooked_ = true;
                }
                av_channel_layout_uninit(&outLayout);
            } else {
                avcodec_free_context(&actx);
            }
        }
    }

    open_ = true;
    finished_ = false;
    audioErrLogged_ = false;
    eof_ = false;
    flushed_ = false;
    clock_ = 0;
    serial_ = 0;
    lastFrameSerial_ = 0;
    cur_.reset();
    vqueue_.clear();
    pool_.clear();

    logf("movie", "opened %s: %dx%d %.3gfps %.1fs, video=%s audio=%s (%dHz %dch -> mixer %dHz %dch hooked=%d)",
         path.c_str(), width_, height_, fps_, duration_,
         vdec->name, actx_ ? avcodec_get_name(CTX(actx_)->codec_id) : "none",
         actx_ ? CTX(actx_)->sample_rate : 0, actx_ ? CTX(actx_)->ch_layout.nb_channels : 0,
         audioRate_, audioChannels_, (int)audioHooked_);
    return true;
}

void MoviePlayer::close()
{
    if (audioHooked_) {
        Mix_HookMusic(nullptr, nullptr);
        audioHooked_ = false;
    }
    {
        std::lock_guard<std::mutex> lk(audioMtx_);
        ring_.clear();
        ringHead_ = 0;
    }
    if (swr_) {
        SwrContext *sw = SWR(swr_);
        swr_free(&sw);
        swr_ = nullptr;
    }
    if (sws_) sws_freeContext(SWS(sws_));
    sws_ = nullptr;
    if (aframe_) {
        AVFrame *f = FRM(aframe_);
        av_frame_free(&f);
        aframe_ = nullptr;
    }
    if (vframe_) {
        AVFrame *f = FRM(vframe_);
        av_frame_free(&f);
        vframe_ = nullptr;
    }
    if (pkt_) {
        AVPacket *p = PKT(pkt_);
        av_packet_free(&p);
        pkt_ = nullptr;
    }
    if (actx_) {
        AVCodecContext *c = CTX(actx_);
        avcodec_free_context(&c);
        actx_ = nullptr;
    }
    if (vctx_) {
        AVCodecContext *c = CTX(vctx_);
        avcodec_free_context(&c);
        vctx_ = nullptr;
    }
    if (fmt_) {
        AVFormatContext *f = FMT(fmt_);
        avformat_close_input(&f);
        fmt_ = nullptr;
    }
    vqueue_.clear();
    cur_.reset();
    pool_.clear();
    open_ = false;
    finished_ = false;
    eof_ = false;
    flushed_ = false;
    vstream_ = astream_ = -1;
}

void MoviePlayer::drainVideo()
{
    AVFrame *f = FRM(vframe_);
    while (avcodec_receive_frame(CTX(vctx_), f) == 0) {
        int fw = f->width > 0 ? f->width : width_;
        int fh = f->height > 0 ? f->height : height_;
        if (fw != width_ || fh != height_ || !sws_) {
            if (sws_) sws_freeContext(SWS(sws_));
            sws_ = sws_getContext(fw, fh, (AVPixelFormat)f->format, fw, fh, AV_PIX_FMT_RGBA,
                                  SWS_BILINEAR, nullptr, nullptr, nullptr);
            width_ = fw;
            height_ = fh;
            if (!sws_) continue;
        }
        auto buf = acquire();
        buf->resize((size_t)width_ * height_ * 4);
        uint8_t *dst[4] = {buf->data(), nullptr, nullptr, nullptr};
        int dstStride[4] = {width_ * 4, 0, 0, 0};
        sws_scale(SWS(sws_), f->data, f->linesize, 0, fh, dst, dstStride);

        double pts = 0;
        if (f->best_effort_timestamp != AV_NOPTS_VALUE) {
            pts = (double)f->best_effort_timestamp * av_q2d(FMT(fmt_)->streams[vstream_]->time_base) - baseTime_;
        } else if (!vqueue_.empty()) {
            pts = vqueue_.back().pts + 1.0 / fps_;
        }
        if (pts < 0) pts = 0;
        VFrame vf;
        vf.pts = pts;
        vf.data = std::move(buf);
        vqueue_.push_back(std::move(vf));
    }
    av_frame_unref(f);
}

void MoviePlayer::drainAudio()
{
    if (!actx_ || !aframe_) return;
    AVFrame *f = FRM(aframe_);
    while (avcodec_receive_frame(CTX(actx_), f) == 0) {
        if (audioHooked_ && swr_) {
            int outSamples = (int)av_rescale_rnd(
                swr_get_delay(SWR(swr_), CTX(actx_)->sample_rate) + f->nb_samples,
                audioRate_, CTX(actx_)->sample_rate, AV_ROUND_UP);
            if (outSamples > 0) {
                pcmTmp_.resize((size_t)outSamples * audioChannels_ * 2);
                uint8_t *out[1] = {pcmTmp_.data()};
                int got = swr_convert(SWR(swr_), out, outSamples,
                                      (const uint8_t **)f->extended_data, f->nb_samples);
                if (got > 0) {
                    if (volume_ < 0.999f) {
                        int16_t *sp = reinterpret_cast<int16_t *>(pcmTmp_.data());
                        size_t n = (size_t)got * audioChannels_;
                        for (size_t i = 0; i < n; ++i) sp[i] = (int16_t)(sp[i] * volume_);
                    }
                    size_t bytes = (size_t)got * audioChannels_ * 2;
                    {
                        std::lock_guard<std::mutex> lk(audioMtx_);
                        // keep at most ~4s queued so a stalled mixer cannot grow memory
                        size_t avail = ring_.size() - ringHead_;
                        size_t cap = (size_t)audioRate_ * audioChannels_ * 2 * 4;
                        if (avail + bytes > cap) {
                            // drop the oldest chunk to stay in sync with the video clock
                            size_t drop = std::min(avail, avail + bytes - cap);
                            ringHead_ += drop;
                            if (ringHead_ >= ring_.size()) { ring_.clear(); ringHead_ = 0; }
                        }
                        ring_.insert(ring_.end(), pcmTmp_.data(), pcmTmp_.data() + bytes);
                        if (ringHead_ > (1u << 20)) {
                            ring_.erase(ring_.begin(), ring_.begin() + ringHead_);
                            ringHead_ = 0;
                        }
                    }
                }
            }
        }
    }
    av_frame_unref(f);
}

void MoviePlayer::mixCallback(void *udata, unsigned char *stream, int len)
{
    MoviePlayer *m = static_cast<MoviePlayer *>(udata);
    std::lock_guard<std::mutex> lk(m->audioMtx_);
    size_t avail = m->ring_.size() - m->ringHead_;
    size_t n = std::min(avail, (size_t)len);
    if (n) memcpy(stream, m->ring_.data() + m->ringHead_, n);
    m->ringHead_ += n;
    if (m->ringHead_ >= m->ring_.size()) {
        m->ring_.clear();
        m->ringHead_ = 0;
    } else if (m->ringHead_ > (1u << 20)) {
        m->ring_.erase(m->ring_.begin(), m->ring_.begin() + m->ringHead_);
        m->ringHead_ = 0;
    }
    if (n < (size_t)len) memset(stream + n, 0, (size_t)len - n);
}

size_t MoviePlayer::queuedBytes()
{
    std::lock_guard<std::mutex> lk(audioMtx_);
    return ring_.size() - ringHead_;
}

void MoviePlayer::flushDecoders()
{
    if (flushed_) return;
    flushed_ = true;
    if (vctx_ && pkt_ && vframe_) {
        avcodec_send_packet(CTX(vctx_), nullptr);
        drainVideo();
    }
    if (actx_ && aframe_) {
        avcodec_send_packet(CTX(actx_), nullptr);
        drainAudio();
    }
}

bool MoviePlayer::pumpOnce()
{
    if (eof_) return false;
    AVPacket *p = PKT(pkt_);
    int r = av_read_frame(FMT(fmt_), p);
    if (r < 0) {
        flushDecoders();
        eof_ = true;
        if (g_logLevel >= 1)
            logf("movie", "eof at clock=%.1fs, decode-ahead=%zu frames, lastpts=%.1f (duration %.1fs)",
                 clock_, vqueue_.size(), vqueue_.empty() ? 0.0 : vqueue_.back().pts, duration_);
        return false;
    }
    if (p->stream_index == vstream_) {
        if (avcodec_send_packet(CTX(vctx_), p) >= 0) drainVideo();
    } else if (p->stream_index == astream_ && actx_) {
        int sr = avcodec_send_packet(CTX(actx_), p);
        if (sr >= 0) {
            drainAudio();
        } else if (!audioErrLogged_) {
            audioErrLogged_ = true;
            if (g_logLevel >= 1) logf("movie", "audio decode error %d at %.1fs (video continues)", sr, clock_);
        }
    }
    av_packet_unref(p);
    return true;
}

void MoviePlayer::update(double dt, float volume)
{
    if (!open_ || finished_) return;
    if (dt < 0) dt = 0;
    if (dt > 0.1) dt = 0.1;
    clock_ += dt;
    volume_ = std::max(0.0f, std::min(1.0f, volume));

    const Uint32 audioTarget = (Uint32)((double)audioRate_ * audioChannels_ * 2 * 0.25);
    int guard = 0;
    while (!eof_ && guard++ < 240) {
        bool needVideo = vqueue_.size() < 2;
        bool needAudio = audioHooked_ && actx_ && swr_ && queuedBytes() < audioTarget;
        if (!needVideo && !needAudio) break;
        // never decode more than ~3 s of video ahead: if the audio stream stops
        // producing samples, needAudio would otherwise pull the whole file in
        // one burst and stall the playback clock
        if (vqueue_.size() >= 90) break;
        if (!pumpOnce()) break;
    }

    while (!vqueue_.empty() && vqueue_.front().pts <= clock_ + 0.005) {
        release(cur_);
        cur_ = std::move(vqueue_.front().data);
        vqueue_.pop_front();
        ++serial_;
    }
    if (eof_ && vqueue_.empty()) {
        if (!audioHooked_ || !actx_ || !swr_) {
            if (clock_ >= duration_ - 0.05) finished_ = true;
        } else if ((queuedBytes() == 0 && clock_ >= duration_ - 0.3) ||
                   clock_ >= duration_ + 0.8) {
            finished_ = true;
        }
    }
    // hard deadline: never stall on a stray last frame or audio that the
    // output device is not draining (muted / dummy / suspended devices)
    if (!finished_ && clock_ >= duration_ + 0.5) finished_ = true;
}
