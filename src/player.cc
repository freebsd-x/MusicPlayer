#include "player.h"

#include "xkit/media_file.h"
#include "xkit/sound_shape.h"

extern "C" {
#include <libavcodec/avcodec.h>
#include <libavformat/avformat.h>
}

#include <algorithm>
#include <chrono>
#include <memory>
#include <vector>

namespace music {

// One file being decoded.
struct Player::Source {
    Track track;
    AVFormatContext* fc = nullptr;
    AVCodecContext* cc = nullptr;
    std::unique_ptr<fbx::xkit::SoundShape> shape;   // to two channels of 16 bits at kRate, by xkit's mixer and resampler
    AVPacket* pkt = av_packet_alloc();
    AVFrame* frame = av_frame_alloc();
    int stream = -1, errors = 0;
    bool sent_all = false, done = false;
    int64_t skip_to_us = -1;                 // a seek lands on a packet before: the sound up to there is left out
    int64_t frames = 0, base_ms = 0;         // given out since base_ms

    explicit Source(Track t) : track(std::move(t)) {}
    Source(const Source&) = delete;
    ~Source() {
        av_frame_free(&frame);
        av_packet_free(&pkt);
        avcodec_free_context(&cc);
        if (fc) fbx::xkit::closeMediaFd(fc);
    }

    bool open() {
        if (!track.file || !*track.file || !pkt || !frame) return false;
        fc = fbx::xkit::openMediaFd(track.file->get(), track.name);
        if (!fc || avformat_find_stream_info(fc, nullptr) < 0) return false;
        const AVCodec* codec = nullptr;
        stream = av_find_best_stream(fc, AVMEDIA_TYPE_AUDIO, -1, -1, &codec, 0);
        if (stream < 0 || !codec) return false;
        for (unsigned i = 0; i < fc->nb_streams; ++i) if (static_cast<int>(i) != stream) fc->streams[i]->discard = AVDISCARD_ALL;
        cc = avcodec_alloc_context3(codec);
        if (!cc || avcodec_parameters_to_context(cc, fc->streams[stream]->codecpar) < 0) return false;
        cc->pkt_timebase = fc->streams[stream]->time_base;   // (what's padding at its ends is cut by that)
        return avcodec_open2(cc, codec, nullptr) >= 0;
    }
    void seek(uint32_t ms) {
        const int64_t us = static_cast<int64_t>(ms) * 1000 + (fc->start_time != AV_NOPTS_VALUE ? fc->start_time : 0);
        if (av_seek_frame(fc, -1, us, AVSEEK_FLAG_BACKWARD) < 0) return;
        avcodec_flush_buffers(cc);
        shape.reset();
        sent_all = done = false;
        skip_to_us = us;
        base_ms = ms;
        frames = 0;
    }
    // The next of its sound; nothing at its end.
    bool read(std::vector<int16_t>& pcm) {
        pcm.clear();
        while (!done) {
            const int rc = avcodec_receive_frame(cc, frame);
            if (rc == 0) {
                if (skip_to_us >= 0 && frame->best_effort_timestamp != AV_NOPTS_VALUE) {
                    const int64_t at = av_rescale_q(frame->best_effort_timestamp, fc->streams[stream]->time_base, {1, 1000000});
                    if (at + frame->nb_samples * 1000000LL / std::max(1, frame->sample_rate) <= skip_to_us) { av_frame_unref(frame); continue; }
                }
                skip_to_us = -1;
                if (!shape) shape = fbx::xkit::SoundShape::make(kRate, fbx::media::Resampler::Quality::Best);
                // (False with nothing made is a frame too short to give any yet; a kind of
                // sound that can't be taken gives none ever, and the song ends as one that's broken.)
                (void)shape->convert(*frame, pcm);
                frames += static_cast<int64_t>(pcm.size() / 2);
                av_frame_unref(frame);
                if (!pcm.empty()) return true;
                continue;
            }
            if (rc == AVERROR_EOF) {
                done = true;
                if (shape && shape->finish(pcm)) frames += static_cast<int64_t>(pcm.size() / 2);   // (the last few, kept back by the resampler)
                return !pcm.empty();
            }
            if (rc != AVERROR(EAGAIN) && ++errors > 200) { done = true; return false; }
            if (sent_all) { if (rc != AVERROR(EAGAIN)) continue; done = true; return false; }
            if (av_read_frame(fc, pkt) < 0) { (void)avcodec_send_packet(cc, nullptr); sent_all = true; continue; }
            if (pkt->stream_index == stream) (void)avcodec_send_packet(cc, pkt);
            av_packet_unref(pkt);
        }
        return false;
    }
    [[nodiscard]] uint32_t ms() const { return static_cast<uint32_t>(base_ms + frames * 1000 / kRate); }
    [[nodiscard]] uint32_t length() const { return fc->duration > 0 ? static_cast<uint32_t>(fc->duration / 1000) : 0; }
};

Player::Player(Sink sink, std::function<void()> drop, std::function<uint32_t()> waiting_ms)
    : sink_(std::move(sink)), drop_(std::move(drop)), waiting_ms_(std::move(waiting_ms)), thread_([this] { run(); }) {}

Player::~Player() {
    { std::lock_guard lk(mutex_); quit_ = true; }
    wake_.notify_all();
    thread_.join();
}

void Player::play(Track t, uint32_t from_ms, bool playing) {
    std::lock_guard lk(mutex_);
    wanted_ = std::move(t);
    next_.reset();
    from_ms_ = from_ms;
    seek_.reset();
    stopped_ = false;
    playing_ = playing;
    position_ = from_ms;
    duration_ = 0;
    wake_.notify_all();
}
void Player::setNext(std::optional<Track> t) { std::lock_guard lk(mutex_); next_ = std::move(t); wake_.notify_all(); }
void Player::setPlaying(bool on) { std::lock_guard lk(mutex_); playing_ = on; wake_.notify_all(); }
void Player::stop() {
    std::lock_guard lk(mutex_);
    wanted_.reset();
    next_.reset();
    stopped_ = true;
    playing_ = false;
    position_ = duration_ = 0;
    wake_.notify_all();
}
void Player::seek(uint32_t ms) { std::lock_guard lk(mutex_); seek_ = ms; position_ = ms; wake_.notify_all(); }

void Player::run() {
    std::unique_ptr<Source> now;
    std::vector<int16_t> pcm;
    for (;;) {
        std::optional<Track> wanted;
        std::optional<uint32_t> seek;
        {
            std::unique_lock lk(mutex_);
            wake_.wait(lk, [&] { return quit_ || wanted_ || stopped_ || (seek_ && now) || (playing_ && now); });
            if (quit_) return;
            if (stopped_) { stopped_ = false; lk.unlock(); now.reset(); if (drop_) drop_(); continue; }
            if (wanted_) { wanted = std::exchange(wanted_, std::nullopt); if (from_ms_) seek_ = from_ms_; }
            seek = std::exchange(seek_, std::nullopt);
        }
        if (wanted) {
            if (drop_) drop_();
            const uint64_t id = wanted->id;
            now = std::make_unique<Source>(std::move(*wanted));
            if (!now->open()) {
                now.reset();
                bool told = false;
                { std::lock_guard lk(mutex_); if (!wanted_) { playing_ = false; told = true; } }
                if (told && on_failed) on_failed(id);
                continue;
            }
            duration_ = now->length();
        }
        if (seek) { if (drop_) drop_(); now->seek(*seek); }
        if (!playing_) continue;
        if (now->read(pcm)) {
            const uint32_t vol = std::min(volume_.load(), 100u);
            if (vol != 100) for (auto& s : pcm) s = static_cast<int16_t>(s * static_cast<int>(vol) / 100);
            sink_(pcm.data(), pcm.size() / 2);
            const uint32_t behind = waiting_ms_ ? waiting_ms_() : 0, at = now->ms();
            std::lock_guard lk(mutex_);
            if (!wanted_ && !seek_ && !stopped_) position_ = at > behind ? at - behind : 0;
            continue;
        }
        // The last one's end: once it's been heard, all of it. (What on_end does may drop the rest.)
        if (waiting_ms_) {
            std::unique_lock lk(mutex_);
            if (!next_) wake_.wait_for(lk, std::chrono::milliseconds(waiting_ms_()), [&] { return quit_ || wanted_ || seek_ || stopped_ || next_ || !playing_; });
            if (quit_ || !playing_) continue;    // (paused: its end comes when it goes on)
        }
        // Its end: straight on, with what's left of it still to be heard.
        std::optional<Track> next;
        {
            std::lock_guard lk(mutex_);
            if (wanted_ || seek_ || stopped_) continue;
            next = std::exchange(next_, std::nullopt);
            if (!next) playing_ = false;
        }
        now.reset();
        if (!next) { if (on_end) on_end(); continue; }
        const uint64_t id = next->id;
        now = std::make_unique<Source>(std::move(*next));
        if (!now->open()) {
            now.reset();
            { std::lock_guard lk(mutex_); if (wanted_) continue; playing_ = false; }
            if (on_failed) on_failed(id);
            continue;
        }
        { std::lock_guard lk(mutex_); if (!wanted_) { duration_ = now->length(); position_ = 0; } }
        if (on_next) on_next(id);
    }
}

}  // namespace music
