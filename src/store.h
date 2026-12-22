#pragma once
// What Music Player keeps, under its data folder (shared/app_data.h): what it read of the songs in the
// music folder, the playlists, and what was playing. Opened before the sandbox starts.

#include "queue.h"
#include "song.h"

#include <string>
#include <vector>

namespace music {

struct Playlist { std::string name; std::vector<std::string> songs; };   // paths in the folder

namespace store {

void open();
// Of that folder; nothing if it was another.
[[nodiscard]] std::vector<Song> songs(const std::string& folder);
void keepSongs(const std::string& folder, const std::vector<Song>& songs);
[[nodiscard]] std::vector<Playlist> playlists();
bool keepPlaylists(const std::vector<Playlist>& all);

struct Left { std::vector<Queue::Item> items; std::optional<size_t> at; uint32_t ms = 0; bool shuffled = false; Repeat repeat = Repeat::Off; };
[[nodiscard]] Left left();
// Those the user opened by themselves aren't in it: they can't be opened again.
void keepLeft(const Queue& q, uint32_t ms);

}  // namespace store
}  // namespace music
