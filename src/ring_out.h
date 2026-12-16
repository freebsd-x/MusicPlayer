#pragma once
// The sound given to the desktop's mixer (com.freebsdx.Audio), which plays it with that of
// the others: a ring in shared memory, written a little ahead of where playing is.

#include "shared/protocol.h"
#include "xserver/unique_fd.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstring>
#include <fcntl.h>
#include <sys/mman.h>
#include <thread>
#include <unistd.h>

namespace music {

class RingOut {
public:
    static constexpr size_t kSamples = 32768;        // both channels: 370 ms
    static constexpr size_t kNear = 1024;            // what's about to be read isn't touched
    static constexpr int kRate = 44100;
    static constexpr size_t kBytes = sizeof(fbx::shared::AudioRingHeader) + kSamples * sizeof(int16_t);

    RingOut() = default;
    RingOut(const RingOut&) = delete;
    ~RingOut() { if (auto* m = map_.load()) ::munmap(m, kBytes); }

    // The ring, made now: the descriptor is the mixer's. None: there's nothing to hear.
    [[nodiscard]] fbx::xserver::UniqueFd open() {
        fbx::xserver::UniqueFd fd(::shm_open(SHM_ANON, O_RDWR | O_CLOEXEC, 0600));
        if (map_.load() || !fd || ::ftruncate(fd.get(), static_cast<off_t>(kBytes)) != 0) return {};
        void* m = ::mmap(nullptr, kBytes, PROT_READ | PROT_WRITE, MAP_SHARED, fd.get(), 0);
        if (m == MAP_FAILED) return {};
        map_ = m;
        return fd;
    }

    // Returns once it's all in the ring. With no one playing it, time goes on all the same.
    void write(const int16_t* pcm, size_t frames) {
        size_t left = frames * 2;
        while (left > 0) {
            auto* m = map_.load();
            if (!m || !alive()) return std::this_thread::sleep_for(std::chrono::microseconds(left / 2 * 1'000'000 / kRate));
            const uint64_t now = played();
            uint64_t at = std::max(written_.load(), now + kNear);
            const size_t room = at < now + kSamples - kNear ? static_cast<size_t>(now + kSamples - kNear - at) : 0, n = std::min(room & ~size_t{1}, left);
            for (size_t i = 0; i < n; ++i) samples()[(at + i) % kSamples] = pcm[i];
            written_ = at + n;
            pcm += n;
            left -= n;
            if (left > 0) std::this_thread::sleep_for(std::chrono::milliseconds(8));
        }
    }
    // What's waiting to be heard, forgotten.
    void drop() {
        if (!map_.load()) return;
        const uint64_t from = played() + kNear, to = written_.load();
        for (uint64_t i = from; i < to; ++i) samples()[i % kSamples] = 0;
        if (to > from) written_ = from;
    }
    [[nodiscard]] uint32_t waitingMs() const {
        const uint64_t now = played(), to = written_.load();
        return map_.load() && to > now ? static_cast<uint32_t>((to - now) / 2 * 1000 / kRate) : 0;
    }

private:
    [[nodiscard]] uint64_t played() const {
        const auto* h = static_cast<const fbx::shared::AudioRingHeader*>(map_.load());
        return h ? __atomic_load_n(&h->played_samples, __ATOMIC_ACQUIRE) : 0;
    }
    [[nodiscard]] int16_t* samples() const { return reinterpret_cast<int16_t*>(static_cast<uint8_t*>(map_.load()) + sizeof(fbx::shared::AudioRingHeader)); }
    // The mixer goes through the ring the whole time, with something in it or not.
    [[nodiscard]] bool alive() {
        const auto t = std::chrono::steady_clock::now();
        if (const uint64_t now = played(); now != seen_ || seen_at_ == std::chrono::steady_clock::time_point{}) { seen_ = now; seen_at_ = t; }
        else if (t - seen_at_ > std::chrono::milliseconds(400) && written_.load() > now + kNear) {
            written_ = 0;                             // (what was written wasn't heard; it may come back)
            return false;
        } else if (t - seen_at_ > std::chrono::milliseconds(400)) return false;
        return true;
    }

    std::atomic<void*> map_{nullptr};
    std::atomic<uint64_t> written_{0};
    uint64_t seen_ = 0;                               // (the player's thread only)
    std::chrono::steady_clock::time_point seen_at_{};
};

}  // namespace music
