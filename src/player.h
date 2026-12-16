#pragma once
// Plays one file after another with nothing between them: the next is begun as the last
// one's samples run out, into the same stream of sound.

#include "xserver/ipc_socket.h"

#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <thread>

namespace music {

class Player {
public:
    static constexpr int kRate = 44100;
    struct Track { std::shared_ptr<fbx::xserver::UniqueFd> file; std::string name; uint64_t id = 0; };
    // Where the sound goes: 16 bits, two channels. Returns once it's taken.
    using Sink = std::function<void(const int16_t* pcm, size_t frames)>;

    // All called on the player's thread. The next one (setNext) has begun by itself; there
    // was none; this one can't be played.
    std::function<void(uint64_t id)> on_next;
    std::function<void()> on_end;
    std::function<void(uint64_t id)> on_failed;

    Player(Sink sink, std::function<void()> drop = {}, std::function<uint32_t()> waiting_ms = {});
    ~Player();

    void play(Track t, uint32_t from_ms, bool playing);
    // What's to follow by itself.
    void setNext(std::optional<Track> t);
    void setPlaying(bool on);
    void stop();
    void seek(uint32_t ms);
    void setVolume(uint32_t percent) { volume_ = percent; }

    [[nodiscard]] bool playing() const { return playing_; }
    [[nodiscard]] uint32_t position() const { return position_; }
    [[nodiscard]] uint32_t duration() const { return duration_; }

private:
    struct Source;
    void run();

    Sink sink_;
    std::function<void()> drop_;             // what's waiting to be heard, forgotten
    std::function<uint32_t()> waiting_ms_;   // how much that is
    std::mutex mutex_;
    std::condition_variable wake_;
    std::optional<Track> wanted_, next_;
    uint32_t from_ms_ = 0;
    std::optional<uint32_t> seek_;
    bool stopped_ = false, quit_ = false;
    std::atomic<bool> playing_{false};
    std::atomic<uint32_t> position_{0}, duration_{0}, volume_{80};
    std::thread thread_;
};

}  // namespace music
