#include "store.h"
#include "shared/app_data.h"

#include "library.h"
#include "xkit/media_file.h"

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <sys/capsicum.h>
#include <sys/stat.h>
#include <unistd.h>

namespace music::store {
using fbx::xserver::UniqueFd;

namespace {

int g_root = -1;
std::string g_last_left;

std::string read(const char* name) {
    std::string out;
    const UniqueFd fd(::openat(g_root, name, O_RDONLY | O_CLOEXEC));
    if (!fd || !fbx::xkit::readAllFd(fd.get(), out)) out.clear();
    return out;
}

// Whole, or not at all: the old one stays until the new one is on the disk.
bool write(const char* name, const std::string& data) {
    const std::string tmp = std::string(name) + ".tmp";
    UniqueFd fd(::openat(g_root, tmp.c_str(), O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0600));
    if (!fd) return false;
    for (size_t done = 0; done < data.size();) {
        const ssize_t n = ::write(fd.get(), data.data() + done, data.size() - done);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) return false;
        done += static_cast<size_t>(n);
    }
    if (::fsync(fd.get()) != 0) return false;
    fd = {};
    return ::renameat(g_root, tmp.c_str(), g_root, name) == 0;
}

template <typename F> void eachLine(const std::string& text, const F& f) {
    for (size_t at = 0; at < text.size();) {
        const size_t end = std::min(text.find('\n', at), text.size());
        f(std::string_view(text).substr(at, end - at));
        at = end + 1;
    }
}

std::string oneLine(std::string s) {
    std::string out;
    for (const char c : s) { if (c == '\n') out += "\\n"; else if (c == '\\') out += "\\\\"; else out += c; }
    return out;
}
std::string asItWas(std::string_view s) {
    std::string out;
    for (size_t i = 0; i < s.size(); ++i) { if (s[i] == '\\' && i + 1 < s.size()) { ++i; out += s[i] == 'n' ? '\n' : s[i]; } else out += s[i]; }
    return out;
}

}  // namespace

void open() {
    const std::string path = fbx::shared::appdata::data("com.freebsdx.musicplayer", "library");   // (was ~/.freebsdx-music)
    (void)::mkdir(path.c_str(), 0700);
    g_root = ::open(path.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (g_root < 0) { std::fprintf(stderr, "[MusicPlayer] can't open %s: %s\n", path.c_str(), std::strerror(errno)); return; }
    cap_rights_t rights;
    cap_rights_init(&rights, CAP_LOOKUP, CAP_CREATE, CAP_READ, CAP_WRITE, CAP_SEEK, CAP_FTRUNCATE, CAP_FSTAT, CAP_FCNTL, CAP_FSYNC,
                    CAP_RENAMEAT_SOURCE, CAP_RENAMEAT_TARGET, CAP_UNLINKAT);   // (UNLINKAT: over the one before)
    (void)cap_rights_limit(g_root, &rights);
}

std::vector<Song> songs(const std::string& folder) {
    std::vector<Song> out;
    bool first = true, ours = false;
    eachLine(read("songs"), [&](std::string_view line) {
        if (std::exchange(first, false)) { ours = asItWas(line) == folder; return; }
        Song s;
        if (ours && parseSong(line, s)) out.push_back(std::move(s));
    });
    return out;
}
void keepSongs(const std::string& folder, const std::vector<Song>& songs) {
    std::string out = oneLine(folder) + "\n";
    for (const auto& s : songs) out += songLine(s) + "\n";
    (void)write("songs", out);
}

// "P name", then "S path" for each of its songs.
std::vector<Playlist> playlists() {
    std::vector<Playlist> out;
    eachLine(read("playlists"), [&](std::string_view line) {
        if (line.size() < 3 || line[1] != ' ') return;
        if (line[0] == 'P') out.push_back({asItWas(line.substr(2)), {}});
        else if (line[0] == 'S' && !out.empty()) out.back().songs.push_back(asItWas(line.substr(2)));
    });
    return out;
}
bool keepPlaylists(const std::vector<Playlist>& all) {
    std::string out;
    for (const auto& p : all) {
        out += "P " + oneLine(p.name) + "\n";
        for (const auto& s : p.songs) out += "S " + oneLine(s) + "\n";
    }
    return write("playlists", out);
}

// "at ms shuffled repeat", then a song to a line: its place, a space, and what it is.
Left left() {
    Left l;
    bool first = true;
    long at = -1;
    eachLine(read("queue"), [&](std::string_view line) {
        if (std::exchange(first, false)) {
            int shuffled = 0, repeat = 0;
            if (std::sscanf(std::string(line).c_str(), "%ld %u %d %d", &at, &l.ms, &shuffled, &repeat) != 4) at = -1;
            l.shuffled = shuffled == 1;
            l.repeat = static_cast<Repeat>(std::clamp(repeat, 0, 2));
            return;
        }
        const size_t space = line.find(' ');
        Queue::Item i;
        if (space == std::string_view::npos || !parseSong(line.substr(space + 1), i.song)) return;
        i.put = std::strtoull(std::string(line.substr(0, space)).c_str(), nullptr, 10);
        l.items.push_back(std::move(i));
    });
    if (at >= 0 && static_cast<size_t>(at) < l.items.size()) l.at = static_cast<size_t>(at); else l.ms = 0;
    return l;
}
void keepLeft(const Queue& q, uint32_t ms) {
    std::string songs;
    long at = -1, n = 0;
    for (size_t i = 0; i < q.items().size(); ++i) {
        const auto& item = q.items()[i];
        if (item.song.file) continue;
        if (q.current() == i) at = n;
        songs += std::to_string(item.put) + " " + songLine(item.song) + "\n";
        ++n;
    }
    std::string out = std::to_string(at) + " " + std::to_string(at >= 0 ? ms : 0) + " " + (q.shuffled() ? "1 " : "0 ") + std::to_string(static_cast<int>(q.repeat())) + "\n" + songs;
    if (out == g_last_left) return;
    if (write("queue", out)) g_last_left = std::move(out);
}

}  // namespace music::store
