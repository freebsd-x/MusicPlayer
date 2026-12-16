#pragma once
// What plays, in the order it plays in. Shuffled, the songs to come are in their new
// places, so what's seen is what will be heard; not shuffled any more, all are back where
// they were put.

#include "song.h"

#include <algorithm>
#include <cstddef>
#include <optional>
#include <random>
#include <vector>

namespace music {

enum class Repeat : uint8_t { Off, All, One };

class Queue {
public:
    // `put`: its place when not shuffled. `id`: it, wherever it's moved to.
    struct Item { Song song; uint64_t put = 0, id = 0; };

    explicit Queue(uint32_t seed = std::random_device{}()) : random_(seed) {}

    [[nodiscard]] const std::vector<Item>& items() const { return items_; }
    [[nodiscard]] bool empty() const { return items_.empty(); }
    [[nodiscard]] std::optional<size_t> current() const { return at_; }
    [[nodiscard]] const Song* song() const { return at_ ? &items_[*at_].song : nullptr; }
    [[nodiscard]] bool shuffled() const { return shuffled_; }
    [[nodiscard]] Repeat repeat() const { return repeat_; }
    void setRepeat(Repeat r) { repeat_ = r; }

    // These instead of what was there; `first` plays.
    void set(std::vector<Song> songs, size_t first) {
        items_.clear();
        for (auto& s : songs) items_.push_back({std::move(s), ++put_, ++id_});
        at_ = items_.empty() ? std::nullopt : std::optional(std::min(first, items_.size() - 1));
        if (shuffled_ && at_) { std::rotate(items_.begin(), items_.begin() + static_cast<std::ptrdiff_t>(*at_), items_.begin() + static_cast<std::ptrdiff_t>(*at_) + 1); at_ = 0; mix(1); }
    }
    // As they were left, shuffled or not.
    void restore(std::vector<Item> items, std::optional<size_t> at, bool shuffled, Repeat repeat) {
        items_ = std::move(items);
        for (auto& i : items_) { put_ = std::max(put_, i.put); i.id = ++id_; }
        at_ = at && *at < items_.size() ? at : std::nullopt;
        shuffled_ = shuffled;
        repeat_ = repeat;
    }
    void add(std::vector<Song> songs) {
        for (auto& s : songs) items_.push_back({std::move(s), ++put_, ++id_});
        if (!at_ && !items_.empty()) at_ = 0;
    }
    // Straight after the one playing, also once it's not shuffled any more.
    void playNext(std::vector<Song> songs) {
        if (!at_) return add(std::move(songs));
        const uint64_t after = items_[*at_].put;
        for (auto& i : items_) if (i.put > after) i.put += songs.size();
        put_ += songs.size();
        std::vector<Item> in;
        for (size_t k = 0; k < songs.size(); ++k) in.push_back({std::move(songs[k]), after + 1 + k, ++id_});
        items_.insert(items_.begin() + static_cast<std::ptrdiff_t>(*at_) + 1, std::make_move_iterator(in.begin()), std::make_move_iterator(in.end()));
    }
    // True if that was the one playing (the one now in its place is the current one).
    bool remove(size_t i) {
        if (i >= items_.size()) return false;
        items_.erase(items_.begin() + static_cast<std::ptrdiff_t>(i));
        if (!at_) return false;
        const bool was = i == *at_;
        if (i < *at_) --*at_;
        if (items_.empty()) at_.reset(); else if (*at_ >= items_.size()) at_ = items_.size() - 1;
        return was;
    }
    void move(size_t from, size_t to) {
        if (from >= items_.size() || to >= items_.size() || from == to) return;
        const auto b = items_.begin();
        if (from < to) std::rotate(b + static_cast<std::ptrdiff_t>(from), b + static_cast<std::ptrdiff_t>(from) + 1, b + static_cast<std::ptrdiff_t>(to) + 1);
        else std::rotate(b + static_cast<std::ptrdiff_t>(to), b + static_cast<std::ptrdiff_t>(from), b + static_cast<std::ptrdiff_t>(from) + 1);
        if (at_) {
            if (*at_ == from) at_ = to;
            else if (from < *at_ && to >= *at_) --*at_;
            else if (from > *at_ && to <= *at_) ++*at_;
        }
        // Moved by hand while not shuffled: that's its place from now on.
        if (!shuffled_) for (auto& i : items_) i.put = ++put_;
    }
    void clear() { items_.clear(); at_.reset(); }
    // Without those that `gone`.
    template <typename Gone> void removeIf(const Gone& gone) {
        for (size_t i = items_.size(); i-- > 0;) if (gone(items_[i].song)) (void)remove(i);
    }

    void setShuffled(bool on) {
        if (on == shuffled_) return;
        shuffled_ = on;
        if (on) { mix(at_ ? *at_ + 1 : 0); return; }
        const uint64_t now = at_ ? items_[*at_].put : 0;
        std::stable_sort(items_.begin(), items_.end(), [](const Item& a, const Item& b) { return a.put < b.put; });
        for (size_t i = 0; at_ && i < items_.size(); ++i) if (items_[i].put == now) { at_ = i; break; }
    }
    [[nodiscard]] std::optional<size_t> find(uint64_t id) const {
        for (size_t i = 0; i < items_.size(); ++i) if (items_[i].id == id) return i;
        return std::nullopt;
    }
    void go(size_t i) { if (i < items_.size()) at_ = i; }

    // What comes after this one: by itself (a song repeated comes again), or because it
    // was asked for.
    [[nodiscard]] std::optional<size_t> next(bool by_itself) const {
        if (!at_) return std::nullopt;
        if (by_itself && repeat_ == Repeat::One) return at_;
        if (*at_ + 1 < items_.size()) return *at_ + 1;
        return repeat_ == Repeat::Off ? std::nullopt : std::optional<size_t>(0);
    }
    [[nodiscard]] std::optional<size_t> previous() const {
        if (!at_) return std::nullopt;
        if (*at_ > 0) return *at_ - 1;
        return repeat_ == Repeat::Off ? std::nullopt : std::optional(items_.size() - 1);
    }

private:
    void mix(size_t from) { if (from < items_.size()) std::shuffle(items_.begin() + static_cast<std::ptrdiff_t>(from), items_.end(), random_); }

    std::vector<Item> items_;
    std::optional<size_t> at_;
    bool shuffled_ = false;
    Repeat repeat_ = Repeat::Off;
    uint64_t put_ = 0, id_ = 0;
    std::mt19937 random_;
};

}  // namespace music
