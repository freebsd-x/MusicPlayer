#include "library.h"

#include "shared/hangul_names.h"
#include "shared/letter_case.h"
#include "xkit/folder_walk.h"
#include "xkit/media_file.h"
#include "xkit/natural_order.h"

extern "C" {
#include <libavcodec/avcodec.h>
#include <libavformat/avformat.h>
}

#include <algorithm>
#include <cerrno>
#include <charconv>
#include <cstdlib>
#include <fcntl.h>
#define LIBICONV_PLUG   // the system's own, whatever other header is found first
#include <iconv.h>
#include <map>
#include <mutex>
#include <strings.h>
#include <unordered_map>

namespace music {
using fbx::xserver::UniqueFd;

namespace {

bool endsWith(std::string_view name, std::initializer_list<std::string_view> ends) {
    for (const auto e : ends)
        if (name.size() > e.size() && ::strncasecmp(name.data() + name.size() - e.size(), e.data(), e.size()) == 0) return true;
    return false;
}

// Small letters for finding and for telling two spellings of one name apart from two names.
// Korean in whole syllables.
std::string folded(std::string_view text) { return fbx::shared::lowerCase(fbx::shared::wholeSyllables(text)); }

std::string_view folderOf(std::string_view path) {
    const size_t slash = path.rfind('/');
    return slash == std::string_view::npos ? std::string_view{} : path.substr(0, slash);
}

uint32_t number(const char* s) { const long v = std::strtol(s, nullptr, 10); return v > 0 && v < 100000 ? static_cast<uint32_t>(v) : 0; }

// The folder an album is in, and which disc of it: "The Wall" and 2 for a song in "The Wall/CD 2".
struct AlbumFolder { std::string_view path; uint32_t disc = 0; };
AlbumFolder albumFolder(std::string_view path) {
    const std::string_view in = folderOf(path);
    const size_t slash = in.rfind('/');
    if (slash == std::string_view::npos) return {in};                // (at the top: of no one album)
    std::string last = folded(in.substr(slash + 1));
    for (const std::string_view disc : {"cd", "disc", "disk", "디스크"}) {
        if (!last.starts_with(disc)) continue;
        size_t at = disc.size();
        while (at < last.size() && (last[at] == ' ' || last[at] == '-' || last[at] == '_' || last[at] == '.')) ++at;
        const size_t digits = last.find_first_not_of("0123456789", at);
        if (at < last.size() && digits == std::string::npos && last.size() - at <= 2) return {in.substr(0, slash), number(last.c_str() + at)};
    }
    return {in};
}

// "The Cure" is looked for under C.
bool nameLess(const std::string& a, const std::string& b) {
    const auto bare = [](const std::string& s) { return ::strncasecmp(s.c_str(), "the ", 4) == 0 ? s.substr(4) : s; };
    return fbx::xkit::nameBefore(bare(a), bare(b));
}

std::string clean(std::string s) {
    for (char& c : s) if (static_cast<unsigned char>(c) < 0x20) c = ' ';
    while (!s.empty() && s.back() == ' ') s.pop_back();
    s.erase(0, std::min(s.find_first_not_of(' '), s.size()));
    if (s.size() > 400) { size_t n = 400; while (n && (static_cast<unsigned char>(s[n]) & 0xC0) == 0x80) --n; s.resize(n); }
    return s;
}

std::mutex g_korean_mutex;
iconv_t g_korean = reinterpret_cast<iconv_t>(-1);

// Its characters as numbers; nothing if it isn't UTF-8.
std::vector<uint32_t> letters(std::string_view s, bool& good) {
    std::vector<uint32_t> out;
    good = true;
    for (size_t i = 0; i < s.size() && good;) {
        const auto c = static_cast<unsigned char>(s[i]);
        const size_t n = c < 0x80 ? 1 : c >= 0xC2 && c < 0xE0 ? 2 : c >= 0xE0 && c < 0xF0 ? 3 : c >= 0xF0 && c < 0xF5 ? 4 : 0;
        if (!n || i + n > s.size()) { good = false; break; }
        uint32_t u = n == 1 ? c : c & (0x7Fu >> n);
        for (size_t k = 1; k < n; ++k) {
            const auto x = static_cast<unsigned char>(s[i + k]);
            if ((x & 0xC0) != 0x80) good = false;
            u = u << 6 | (x & 0x3Fu);
        }
        out.push_back(u);
        i += n;
    }
    return out;
}

std::string fromKorean(std::string bytes) {
    std::lock_guard lock(g_korean_mutex);
    if (g_korean == reinterpret_cast<iconv_t>(-1)) return {};
    (void)::iconv(g_korean, nullptr, nullptr, nullptr, nullptr);
    std::string out(bytes.size() * 2, '\0');               // (two bytes of it are three)
    char *in = bytes.data(), *to = out.data();
    size_t left = bytes.size(), room = out.size();
    // (The oldest tags hold 30 bytes: the last letter may be cut in half.)
    if (::iconv(g_korean, &in, &left, &to, &room) == static_cast<size_t>(-1) && !(errno == EINVAL && left == 1 && bytes.size() == 30)) return {};
    out.resize(out.size() - room);
    return out;
}

}  // namespace

void prepareEncodings() noexcept {
    {
        std::lock_guard lock(g_korean_mutex);
        if (g_korean != reinterpret_cast<iconv_t>(-1)) return;
        g_korean = ::iconv_open("UTF-8", "CP949");
    }
    (void)fromKorean("\xB0\xA1");                        // (the first use reads the rest of the tables)
}

std::string readable(const std::string& tag) {
    if (std::all_of(tag.begin(), tag.end(), [](char c) { return static_cast<unsigned char>(c) < 0x80; })) return tag;
    bool good = false;
    std::string bytes;
    const auto was = letters(tag, good);
    if (good) {
        for (const uint32_t u : was) { if (u > 0xFF) return tag; bytes += static_cast<char>(u); }
    } else {
        bytes = tag;
    }
    // Two by two, as Korean is; an accent in a word stands alone, or by a plain letter.
    for (size_t i = 0; i < bytes.size(); ++i) {
        const auto lead = static_cast<unsigned char>(bytes[i]);
        if (lead >= 0x80 && ++i < bytes.size() && lead > 0xA0 && static_cast<unsigned char>(bytes[i]) < 0xA1) return tag;
    }
    std::string out = fromKorean(std::move(bytes));
    bool some = false, all = true;
    for (const uint32_t u : letters(out, good)) {
        if (u >= 0xAC00 && u <= 0xD7A3) some = true;
        else if (u >= 0x80 && !(u >= 0x2010 && u <= 0x2606) && !(u >= 0x3000 && u <= 0x303F) && u != 0xB7) all = false;
    }
    return some && all ? out : tag;
}

bool isMusic(std::string_view n) {
    return endsWith(n, {".mp3", ".flac", ".m4a", ".ogg", ".oga", ".opus", ".wav", ".aac", ".wma", ".aif", ".aiff", ".ape", ".wv", ".mka", ".mpc", ".tta", ".alac"});
}

bool readTags(int fd, Song& s) {
    const std::string name = s.path.substr(s.path.rfind('/') + 1);
    s.title = name.substr(0, name.rfind('.') == 0 ? std::string::npos : name.rfind('.'));
    AVFormatContext* fc = fbx::xkit::openMediaFd(fd, name);
    if (!fc) return false;
    if (fc->duration <= 0 || fc->nb_streams == 0) (void)avformat_find_stream_info(fc, nullptr);
    bool sound = false;
    AVDictionary* of_stream = nullptr;   // (Ogg and Opus have them there)
    for (unsigned i = 0; i < fc->nb_streams; ++i)
        if (fc->streams[i]->codecpar->codec_type == AVMEDIA_TYPE_AUDIO) { if (!sound) of_stream = fc->streams[i]->metadata; sound = true; }
    const auto tag = [&](const char* key) -> std::string {
        for (const AVDictionary* from : {static_cast<const AVDictionary*>(fc->metadata), static_cast<const AVDictionary*>(of_stream)})
            if (const AVDictionaryEntry* e = av_dict_get(from, key, nullptr, 0); e && *e->value) return clean(readable(e->value));
        return {};
    };
    if (auto t = tag("title"); !t.empty()) s.title = std::move(t);
    s.artist = tag("artist");
    s.album = tag("album");
    s.album_artist = tag("album_artist");
    s.track = number(tag("track").c_str());
    s.disc = number(tag("disc").c_str());
    if (fc->duration > 0) s.ms = static_cast<uint32_t>(std::min<int64_t>(fc->duration / 1000, UINT32_MAX));
    fbx::xkit::closeMediaFd(fc);
    return sound;
}

std::string pictureIn(int fd, const std::string& name) {
    AVFormatContext* fc = fbx::xkit::openMediaFd(fd, name);
    if (!fc) return {};
    std::string out;
    for (unsigned i = 0; i < fc->nb_streams; ++i) {
        const AVStream* st = fc->streams[i];
        if (!(st->disposition & AV_DISPOSITION_ATTACHED_PIC) || st->attached_pic.size <= 0) continue;
        // The front of the album, if it says which is which; else the first there is.
        const AVDictionaryEntry* e = av_dict_get(st->metadata, "comment", nullptr, 0);
        const bool front = e && ::strcasecmp(e->value, "Cover (front)") == 0;
        if (out.empty() || front) out.assign(reinterpret_cast<const char*>(st->attached_pic.data), static_cast<size_t>(st->attached_pic.size));
        if (front) break;
    }
    fbx::xkit::closeMediaFd(fc);
    return out;
}

std::string coverAmong(const std::vector<std::string>& names) {
    std::string best;
    int rank = 99;
    std::vector<std::string> sorted = names;
    std::sort(sorted.begin(), sorted.end(), fbx::xkit::nameBefore);
    for (const auto& n : sorted) {
        if (!endsWith(n, {".jpg", ".jpeg", ".png", ".webp"})) continue;
        const std::string stem = folded(std::string_view(n).substr(0, n.rfind('.')));
        const int r = stem == "cover" ? 0 : stem == "folder" ? 1 : stem == "front" ? 2 : stem == "album" ? 3 : stem.find("cover") != std::string::npos ? 4 : stem.find("front") != std::string::npos ? 5 : 6;
        if (r < rank) { rank = r; best = n; }
    }
    return best;
}

std::vector<Song> scan(int folder, const std::vector<Song>& known, const std::atomic<bool>& stop, const std::function<void(size_t, size_t)>& step) {
    const auto files = fbx::xkit::walkFolder(folder, isMusic, 100000, &stop);
    std::unordered_map<std::string_view, const Song*> had;
    for (const auto& s : known) had.emplace(s.path, &s);
    std::vector<Song> out;
    out.reserve(files.size());
    for (size_t i = 0; i < files.size() && !stop.load(); ++i) {
        const auto& f = files[i];
        if (step && i % 50 == 0) step(i, files.size());
        if (const auto it = had.find(f.path); it != had.end() && it->second->size == f.size && it->second->mtime == f.mtime) { out.push_back(*it->second); continue; }
        Song s;
        s.path = f.path;
        s.size = f.size;
        s.mtime = f.mtime;
        const UniqueFd fd(::openat(folder, f.path.c_str(), O_RDONLY | O_CLOEXEC));
        if (fd && readTags(fd.get(), s)) out.push_back(std::move(s));
    }
    return out;
}

std::string songLine(const Song& s) {
    std::string out;
    for (const std::string* f : {&s.path, &s.title, &s.artist, &s.album, &s.album_artist}) {
        for (const char c : *f) {
            if (c == '\t') out += "\\t";
            else if (c == '\n') out += "\\n";
            else if (c == '\\') out += "\\\\";
            else out += c;
        }
        out += '\t';
    }
    return out + std::to_string(s.track) + '\t' + std::to_string(s.disc) + '\t' + std::to_string(s.ms) + '\t' + std::to_string(s.size) + '\t' + std::to_string(s.mtime);
}

bool parseSong(std::string_view line, Song& s) {
    std::vector<std::string> f(1);
    for (size_t i = 0; i < line.size(); ++i) {
        if (line[i] == '\t') f.emplace_back();
        else if (line[i] == '\\' && i + 1 < line.size()) { const char c = line[++i]; f.back() += c == 't' ? '\t' : c == 'n' ? '\n' : c; }
        else f.back() += line[i];
    }
    if (f.size() != 10 || f[0].empty()) return false;
    s = {};
    s.path = std::move(f[0]);
    s.title = readable(f[1]);                             // (kept before it knew of these)
    s.artist = readable(f[2]);
    s.album = readable(f[3]);
    s.album_artist = readable(f[4]);
    const auto num = [](const std::string& t, auto& to) { return std::from_chars(t.data(), t.data() + t.size(), to).ec == std::errc{}; };
    return num(f[5], s.track) && num(f[6], s.disc) && num(f[7], s.ms) && num(f[8], s.size) && num(f[9], s.mtime);
}

std::vector<size_t> byTitle(const std::vector<Song>& songs) {
    std::vector<size_t> out(songs.size());
    for (size_t i = 0; i < out.size(); ++i) out[i] = i;
    std::stable_sort(out.begin(), out.end(), [&](size_t a, size_t b) { return fbx::xkit::nameBefore(songs[a].title, songs[b].title); });
    return out;
}

std::vector<Group> albums(const std::vector<Song>& songs) {
    // One album is one name by one artist; with no word of whose it is, what's in one
    // folder (two records called "Greatest Hits" are two; "CD 1" and "CD 2" in one are one).
    std::map<std::string, Group> all;
    for (size_t i = 0; i < songs.size(); ++i) {
        const Song& s = songs[i];
        if (s.album.empty()) continue;
        const std::string key = folded(s.album) + '\n' + (s.album_artist.empty() ? "/" + std::string(albumFolder(s.path).path) : folded(s.album_artist));
        Group& g = all[key];
        if (g.songs.empty()) { g.name = s.album; g.by = s.by(); }
        else if (folded(g.by) != folded(s.by())) g.by = "Various Artists";
        g.songs.push_back(i);
    }
    std::vector<Group> out;
    for (auto& [key, g] : all) {
        std::stable_sort(g.songs.begin(), g.songs.end(), [&](size_t a, size_t b) {
            const Song &x = songs[a], &y = songs[b];
            const auto disc = [](const Song& s) { return s.disc ? s.disc : albumFolder(s.path).disc; };
            if (const uint32_t a = disc(x), b = disc(y); a != b) return a < b;
            if (x.track != y.track) return x.track < y.track;
            return fbx::xkit::nameBefore(x.path, y.path);
        });
        out.push_back(std::move(g));
    }
    std::stable_sort(out.begin(), out.end(), [](const Group& a, const Group& b) { return nameLess(a.name, b.name); });
    return out;
}

std::vector<Group> artists(const std::vector<Song>& songs) {
    std::map<std::string, Group> all;
    for (const Group& a : albums(songs))
        for (const size_t i : a.songs) {
            Group& g = all[folded(songs[i].by())];
            if (g.songs.empty()) g.name = songs[i].by();
            g.songs.push_back(i);
        }
    for (size_t i = 0; i < songs.size(); ++i) {
        if (!songs[i].album.empty()) continue;
        Group& g = all[folded(songs[i].by())];
        if (g.songs.empty()) g.name = songs[i].by();
        g.songs.push_back(i);
    }
    std::vector<Group> out;
    for (auto& [key, g] : all) out.push_back(std::move(g));
    std::stable_sort(out.begin(), out.end(), [](const Group& a, const Group& b) {
        if (a.name.empty() != b.name.empty()) return b.name.empty();   // (nobody's, at the end)
        return nameLess(a.name, b.name);
    });
    return out;
}

bool matches(const Song& s, const std::string& words) {
    const std::string in = folded(s.title + "\n" + s.artist + "\n" + s.album + "\n" + s.album_artist), want = folded(words);
    for (size_t at = 0; at < want.size();) {
        const size_t end = std::min(want.find(' ', at), want.size());
        if (end > at && in.find(want.substr(at, end - at)) == std::string::npos) return false;
        at = end + 1;
    }
    return true;
}

}  // namespace music
