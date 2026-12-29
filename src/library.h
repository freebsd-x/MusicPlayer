#pragma once
// The music in the folder the user chose: what its files say of themselves.

#include "song.h"

#include <atomic>
#include <functional>
#include <string>
#include <string_view>
#include <vector>

namespace music {

[[nodiscard]] bool isMusic(std::string_view name);
// Before the sandbox: what readable() reads its tables from.
void prepareEncodings() noexcept;
// Older Korean files write their tags in CP949, which is then taken for Western letters
// ("±è¹Î¼ö"). Those as they were meant; everything else as it is ("Motörhead").
[[nodiscard]] std::string readable(const std::string& tag);
// Title, artist, album and so on from the file's own tags; its name where it has none.
// False: there's no sound in it.
bool readTags(int fd, Song& song);
// The picture inside the file, as a file of its own (JPEG, PNG), or nothing.
[[nodiscard]] std::string pictureIn(int fd, const std::string& name);
// Of a folder's files the one that's its cover, or nothing.
[[nodiscard]] std::string coverAmong(const std::vector<std::string>& names);

// Everything below `folder`. Those of `known` that haven't changed aren't read again.
// `step(done, all)` now and then.
[[nodiscard]] std::vector<Song> scan(int folder, const std::vector<Song>& known, const std::atomic<bool>& stop,
                                     const std::function<void(size_t, size_t)>& step = {});

// As the app keeps it, and back. (Only those in the folder.)
[[nodiscard]] std::string songLine(const Song& s);
[[nodiscard]] bool parseSong(std::string_view line, Song& s);

struct Group { std::string name, by; std::vector<size_t> songs; };
// All indexes into `songs`, in the order to show.
[[nodiscard]] std::vector<size_t> byTitle(const std::vector<Song>& songs);
[[nodiscard]] std::vector<Group> albums(const std::vector<Song>& songs);   // each in its own order
[[nodiscard]] std::vector<Group> artists(const std::vector<Song>& songs);  // each by album
// Every word is in its title, artist or album, whatever the case.
[[nodiscard]] bool matches(const Song& s, const std::string& words);

}  // namespace music
