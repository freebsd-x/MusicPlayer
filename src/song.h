#pragma once

#include "xserver/ipc_socket.h"

#include <cstdint>
#include <memory>
#include <string>

namespace music {

struct Song {
    std::string path;                  // from the music folder; a file the user opened: its whole path
    std::string title, artist, album, album_artist;
    uint32_t track = 0, disc = 0, ms = 0;
    int64_t  size = 0, mtime = 0;
    // One the user opened, which is nowhere the sandbox reaches: it's held open.
    std::shared_ptr<fbx::xserver::UniqueFd> file;

    // Whose album it's on: a song with a guest is still on the same one.
    [[nodiscard]] const std::string& by() const { return album_artist.empty() ? artist : album_artist; }
};

}  // namespace music
