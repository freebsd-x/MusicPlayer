// MusicPlayer.xapp — the user's music.
//
// They choose the folder it's in, once; it's shown by song, album and artist, with
// playlists of their own, and comes back as it was left. Single files can be opened too.
//
//   library  what the files say of themselves      queue   what plays, and in which order
//   player   the sound, one song into the next     store   what's kept between two times
//
// The app's own folder is opened before XApplication::Run, the sandbox being on after
// that; the music folder comes from the desktop (MediaFolder), to read only.

#include "shared/aside.h"
#include "library.h"
#include "player.h"
#include "queue.h"
#include "ring_out.h"
#include "store.h"
#include "shared/icons.h"

#include "shared/protocol.h"
#include "xkit/app_settings.h"
#include "xkit/application.h"
#include "xkit/translator.h"
#include "xkit/dialog.h"
#include "xkit/file_dialog.h"
#include "xkit/list_view.h"
#include "xkit/media_file.h"
#include "xkit/media_folder.h"
#include "xkit/menu.h"
#include "xkit/overlay.h"
#include "xkit/theme.h"
#include "xkit/widget.h"
#include "xkit/xbus_client.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <dirent.h>
#include <fcntl.h>
#include <format>
#include <memory>
#include <string>
#include <sys/mman.h>
#include <thread>
#include <unistd.h>
#include <unordered_map>
#include <vector>

using namespace fbx::xkit;
using namespace fbx::shared;
using namespace music;
using fbx::xserver::UniqueFd;
using Clock = std::chrono::steady_clock;

namespace {

constexpr ThemeRole kText = ThemeRole::Text, kSoft = ThemeRole::TextSecondary, kButton = ThemeRole::SurfaceRaised, kChosen = ThemeRole::AccentSubtle;
constexpr const char* kNoArtist = "Unknown Artist";

std::string time(uint64_t ms) {
    const uint64_t s = ms / 1000;
    return s >= 3600 ? std::format("{}:{:02}:{:02}", s / 3600, s / 60 % 60, s % 60) : std::format("{}:{:02}", s / 60, s % 60);
}
// "3 songs", in the desktop's language.
std::string count(size_t n, const char* what) { return fbx::xkit::trf(std::string("{0} ") + what + (n == 1 ? "" : "s"), {std::to_string(n)}); }
std::string brief(const std::string& s, size_t most) {
    size_t n = 0, chars = 0;
    for (; n < s.size(); ++n) if ((static_cast<unsigned char>(s[n]) & 0xC0) != 0x80 && chars++ == most) break;
    return n < s.size() ? s.substr(0, n) + "…" : s;
}
std::string uriToPath(std::string p) {
    if (p.starts_with("file://")) p = p.substr(7);
    while (!p.empty() && (p.back() == '\n' || p.back() == '\r' || p.back() == ' ')) p.pop_back();
    return p;
}

class App {
public:
    App() : player_([this](const int16_t* pcm, size_t frames) { out_.write(pcm, frames); }, [this] { out_.drop(); }, [this] { return out_.waitingMs(); }) {}
    std::shared_ptr<Widget> build();
    void start(XBusClient& bus, const std::vector<std::string>& files);

private:
    music::RingOut out_;                     // (before the player, whose thread uses it)
    enum class Show { Songs, Albums, Artists, Playlists, Queue, Album, Artist, Playlist };
    // A row: songs, or a group of them.
    struct Row { std::vector<Song> songs; size_t which = 0; };

    // Playing
    [[nodiscard]] std::shared_ptr<UniqueFd> openSong(const Song& s);
    void playAt(size_t i, uint32_t from_ms = 0, bool playing = true);
    void playSongs(std::vector<Song> songs, size_t first);
    void arm();                              // what follows this one by itself
    void followed(uint64_t id);
    void cantPlay(uint64_t id);
    void ended();
    void setPlaying(bool on);
    void next() { if (const auto n = queue_.next(false)) playAt(*n); }
    void previous();
    void seek(uint32_t ms) { if (queue_.song()) { player_.seek(std::min(ms, length())); showTime(); } }
    void setVolume(int percent, bool keep);
    void queueChanged();
    [[nodiscard]] uint32_t length() const { const uint32_t d = player_.duration(); return d || !queue_.song() ? d : queue_.song()->ms; }
    void report();
    void remember() { if (resume_ms_) return; store::keepLeft(queue_, player_.position()); kept_at_ = Clock::now(); }

    // The folder and what's in it
    void haveFolder(MediaFolder::Got got, bool asked);
    void lostFolder();
    void scanFolder();
    void openFiles();
    void openOne(UniqueFd fd, const std::string& path, bool play);

    // Showing
    void show(Show what, std::string name = {}, std::string by = {});
    void fill();
    void showSong();
    void showTime();
    void cover();
    void fitCover() {                        // (in the room there is for it)
        if (!cover_shown_) return;
        const float fit = static_cast<float>(art_size_) / std::max(cover_w_, cover_h_);
        cover_shown_->setFixedSize(cover_w_ * fit, cover_h_ * fit);
    }
    void say(const std::string& s) { info_->setText(fbx::xkit::tr(s)); said_until_ = Clock::now() + std::chrono::seconds(5); XApplication::requestFrame(); }
    void tick();
    bool key(const InputMessage& m);

    // Menus
    [[nodiscard]] std::vector<Song> chosen(size_t row) const;
    void menu(size_t row, float x, float y);
    void addTo(float x, float y, std::vector<Song> songs);
    void askName(const std::string& title, const std::string& name, const std::string& ok, std::function<void(const std::string&)> then);
    void moveInQueue(size_t row, int by);
    void removeRows(size_t row);
    [[nodiscard]] Playlist* playlist() { return open_list_ < lists_.size() ? &lists_[open_list_] : nullptr; }
    void keepLists() { if (!store::keepPlaylists(lists_)) say("The playlists couldn't be saved."); }

    XBusClient* bus_ = nullptr;
    Queue queue_;
    int volume_ = 80;
    uint64_t armed_ = 0, cover_count_ = 0, scans_ = 0;
    std::string cover_of_;
    MediaPlayerState reported_{};
    bool ours_ = true;                       // the desktop's media keys are for whoever played last
    int failed_ = 0;
    std::optional<uint32_t> resume_ms_;      // where last time's song was, till it can be opened
    Clock::time_point kept_at_{}, said_until_{}, reported_at_{}, ticked_at_{};

    UniqueFd folder_;
    std::string folder_name_, problem_;
    std::vector<Song> songs_;
    std::vector<Group> albums_, artists_;
    std::vector<size_t> by_title_;
    std::vector<Playlist> lists_;
    std::atomic<bool> stop_{false};
    bool scanning_ = false;

    Show show_ = Show::Songs;
    std::string open_name_, open_by_, find_;
    size_t open_list_ = 0;
    std::vector<Row> rows_;
    int width_ = 0;
    std::shared_ptr<ImageWidget> cover_shown_;
    float cover_w_ = 1, cover_h_ = 1;
    int art_size_ = 220;   // (the cover's side, smaller in a short window)

    std::shared_ptr<SegmentedControlWidget> tabs_;
    std::shared_ptr<TextInputWidget> search_;
    std::shared_ptr<ListViewWidget> list_;
    std::shared_ptr<ScrollViewWidget> scroll_;
    std::shared_ptr<TextWidget> heading_, info_, title_, sub_, time_, play_label_, volume_label_, empty_;
    std::shared_ptr<ButtonWidget> back_, choose_, play_all_, shuffle_all_, new_list_, clear_, shuffle_, repeat_;
    std::shared_ptr<FlexRow> art_, head_, body_;
    std::shared_ptr<FlexColumn> library_, now_, middle_;
    std::shared_ptr<SliderWidget> seek_, volume_slider_;
    uint64_t card_ = 0;

    Player player_;                          // (last: gone first, its thread uses the rest)
};

// ── Playing ─────────────────────────────────────────────────────────────────────

std::shared_ptr<UniqueFd> App::openSong(const Song& s) {
    if (s.file) return s.file;
    return std::make_shared<UniqueFd>(folder_ ? ::openat(folder_.get(), s.path.c_str(), O_RDONLY | O_CLOEXEC) : -1);
}

void App::playAt(size_t i, uint32_t from_ms, bool playing) {
    if (i >= queue_.items().size()) return;
    resume_ms_.reset();
    queue_.go(i);
    const auto& item = queue_.items()[i];
    player_.play({openSong(item.song), item.song.path, item.id}, from_ms, playing);
    arm();
    showSong();
    fill();
    report();
    remember();
}

void App::playSongs(std::vector<Song> songs, size_t first) {
    if (songs.empty()) return;
    failed_ = 0;
    queue_.set(std::move(songs), first);
    playAt(*queue_.current());
}

void App::arm() {
    const auto n = queue_.next(true);
    if (!n) { armed_ = 0; player_.setNext(std::nullopt); return; }
    const auto& item = queue_.items()[*n];
    armed_ = item.id;
    player_.setNext(Player::Track{openSong(item.song), item.song.path, item.id});
}

void App::followed(uint64_t id) {
    failed_ = 0;
    const auto i = queue_.find(id);
    // (Taken out of the queue just as it began: what's there now, then.)
    if (!i) { if (queue_.current()) playAt(*queue_.current()); else player_.stop(); return; }
    queue_.go(*i);
    arm();
    showSong();
    fill();
    report();
    remember();
}

void App::cantPlay(uint64_t id) {
    const auto i = queue_.find(id);
    if (!i) return;
    const std::string name = queue_.items()[*i].song.title;
    queue_.go(*i);
    showSong();
    say(fbx::xkit::trf("Can't play “{0}”.", {brief(name, 40)}));
    // On to the one after, unless none of them can be.
    const auto n = queue_.next(false);
    if (n && *n != *i && ++failed_ < static_cast<int>(std::min<size_t>(queue_.items().size(), 20))) playAt(*n);
    else { sub_->setText(fbx::xkit::tr("Can't play this file")); fill(); report(); }
}

void App::ended() {
    // The last one, over: at its beginning again.
    if (queue_.current()) playAt(queue_.shuffled() || queue_.repeat() != Repeat::Off ? *queue_.current() : 0, 0, false);
}

void App::setPlaying(bool on) {
    if (!queue_.song()) {
        if (on && !rows_.empty() && show_ == Show::Songs) { std::vector<Song> all; for (auto& r : rows_) all.push_back(r.songs.front()); playSongs(std::move(all), 0); }
        return;
    }
    failed_ = 0;
    player_.setPlaying(on);
    showSong();
    report();
    remember();
}

void App::previous() {
    if (player_.position() > 4000) return seek(0);   // (the beginning of this one first)
    if (const auto p = queue_.previous()) playAt(*p);
    else seek(0);
}

void App::setVolume(int percent, bool keep) {
    volume_ = std::clamp(percent, 0, 100);
    player_.setVolume(static_cast<uint32_t>(volume_));
    volume_slider_->setValue(static_cast<float>(volume_));
    volume_label_->setText(fbx::xkit::trf("Vol {0}%", {std::to_string(volume_)}));
    if (keep) AppSettings::save("volume", std::to_string(volume_));
}

// Moved, added to, shuffled: what plays goes on, what follows may be another.
void App::queueChanged() {
    arm();
    showSong();
    fill();
    remember();
}

void App::report() {
    if (!bus_) return;
    MediaPlayerState s{};
    const auto put = [](const std::string& from, auto& to) {
        size_t n = std::min(from.size(), sizeof(to) - 1);
        while (n > 0 && n < from.size() && (static_cast<unsigned char>(from[n]) & 0xC0) == 0x80) --n;
        std::memcpy(to, from.data(), n);
    };
    if (const Song* song = queue_.song()) { put(song->title, s.title_); put(song->artist, s.artist_); put(song->album, s.album_); }
    s.position_ms_ = player_.position();
    s.duration_ms_ = length();
    s.volume_ = static_cast<uint32_t>(volume_);
    s.is_playing_ = player_.playing() ? 1 : 0;
    s.shuffle_ = queue_.shuffled() ? 1 : 0;
    s.repeat_ = static_cast<uint8_t>(queue_.repeat());
    reported_ = s;
    reported_at_ = Clock::now();
    bus_->Call("com.freebsdx.MediaPlayer", static_cast<uint32_t>(MediaPlayerOpcode::ReportState), {reinterpret_cast<const uint8_t*>(&s), sizeof(s)}, nullptr);
}

// ── The folder ──────────────────────────────────────────────────────────────────

void App::haveFolder(MediaFolder::Got got, bool asked) {
    if (got.cancelled) return;
    if (!got.fd) {
        if (!got.error.empty()) { problem_ = got.error; if (asked) say(got.error); }
        fill();
        return;
    }
    const bool another = asked && !folder_name_.empty() && got.folder != folder_name_;
    if (another) lostFolder();
    problem_.clear();
    cover_of_ = "?";                        // (looked for before there was a folder to look in)
    folder_ = std::move(got.fd);
    folder_name_ = got.folder;
    songs_ = store::songs(folder_name_);
    by_title_ = byTitle(songs_);
    albums_ = albums(songs_);
    artists_ = artists(songs_);
    // (What was playing last time, now that it can be opened.)
    if (const auto at = std::exchange(resume_ms_, std::nullopt); at && queue_.song()) playAt(*queue_.current(), *at, false);
    fill();
    scanFolder();
}

void App::lostFolder() {
    ++scans_;
    const bool playing_it = queue_.song() && !queue_.song()->file;
    if (playing_it) player_.stop();
    queue_.removeIf([](const Song& s) { return !s.file; });
    folder_ = UniqueFd{};
    folder_name_.clear();
    songs_.clear();
    albums_.clear();
    artists_.clear();
    by_title_.clear();
    scanning_ = false;
    store::keepSongs("", {});
    if (playing_it && queue_.current()) playAt(*queue_.current(), 0, false); else queueChanged();
    show(Show::Songs);
}

void App::scanFolder() {
    const int fd = ::openat(folder_.get(), ".", O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (fd < 0) return;
    scanning_ = true;
    fbx::aside([this, fd, mine = ++scans_, known = songs_, name = folder_name_] {
        const UniqueFd dir(fd);
        auto found = std::make_shared<std::vector<Song>>(scan(dir.get(), known, stop_, [&](size_t done, size_t all) {
            XApplication::post([this, mine, done, all] {
                if (mine != scans_ || Clock::now() < said_until_) return;
                info_->setText(fbx::xkit::trf("Reading the songs… {0} of {1}", {std::to_string(done), std::to_string(all)}));
                XApplication::requestFrame();
            });
        }));
        if (stop_) return;
        XApplication::post([this, found, mine, name] {
            if (mine != scans_) return;
            scanning_ = false;
            songs_ = std::move(*found);
            store::keepSongs(name, songs_);
            by_title_ = byTitle(songs_);
            albums_ = albums(songs_);
            artists_ = artists(songs_);
            fill();
        });
    });
}

// The sandbox opens no paths: what's picked or dropped is held open.
void App::openOne(UniqueFd fd, const std::string& path, bool play) {
    Song s;
    s.path = path;
    if (!readTags(fd.get(), s)) { say(fbx::xkit::trf("“{0}” has no sound in it that can be played.", {s.title})); return; }
    s.file = std::make_shared<UniqueFd>(std::move(fd));
    const size_t at = queue_.items().size();
    queue_.add({std::move(s)});
    if (play) playAt(queue_.shuffled() || at >= queue_.items().size() ? queue_.items().size() - 1 : at);
    else queueChanged();
}

void App::openFiles() {
    XFileDialog::pickToOpen(*bus_, fbx::xkit::tr("Open Music"), "", [this](XFileDialog::Picked p) {
        if (p.cancelled) return;
        if (!p.fd) { say(fbx::xkit::trf("Couldn't open that file: {0}", {p.error})); return; }
        const bool idle = !player_.playing();
        openOne(std::move(p.fd), p.path, idle);
        if (!idle) say("It's at the end of the queue.");
    });
}

// ── What's shown ────────────────────────────────────────────────────────────────

void App::show(Show what, std::string name, std::string by) {
    const bool same = what == show_ && name == open_name_ && by == open_by_;
    show_ = what;
    open_name_ = std::move(name);
    open_by_ = std::move(by);
    if (!find_.empty() && !same) { find_.clear(); search_->setText(""); }
    const int tab = what <= Show::Queue ? static_cast<int>(what) : static_cast<int>(what) - 4;   // (an album is under Albums)
    tabs_->setSelected(tab);
    list_->pickNone();
    list_->showTop();
    rows_.clear();
    fill();
}

void App::fill() {
    if (!list_) return;
    const uint64_t playing = queue_.current() ? queue_.items()[*queue_.current()].id : 0;
    const std::string now = queue_.song() ? queue_.song()->path : "";
    const bool wide = width_ - 40 > 520;
    std::vector<Row> rows;
    std::vector<ListRow> seen;
    const auto song = [&](const Song& s, bool is_now, bool by_album, uint32_t number = 0) {
        ListRow r;
        r.text = (is_now ? ICON_PLAY "  " : number ? std::to_string(number) + ".  " : std::string{}) + s.title;
        r.cells = {s.artist.empty() && !by_album ? "" : (s.artist != open_by_ || !by_album ? s.artist : std::string{})};
        if (!by_album) r.cells.push_back(s.album);
        r.cells.push_back(s.ms ? time(s.ms) : "");
        if (!wide) r.cells.erase(r.cells.begin(), r.cells.end() - 1);
        seen.push_back(std::move(r));
        rows.push_back({{s}, rows.size()});
    };
    const auto group = [&](const Group& g, const std::string& name, const std::string& by) {
        Row row;
        row.which = rows.size();
        for (const size_t i : g.songs) row.songs.push_back(songs_[i]);
        ListRow r;
        r.text = name;
        if (wide) r.cells.push_back(by);
        r.cells.push_back(count(g.songs.size(), "song"));
        seen.push_back(std::move(r));
        rows.push_back(std::move(row));
    };
    std::string heading, why;
    uint64_t total = 0;
    std::vector<ListColumn> columns;
    if (wide) columns = {{150, false}, {150, false}, {56, true}}; else columns = {{56, true}};
    switch (show_) {
    case Show::Songs:
        for (const size_t i : by_title_) if (find_.empty() || matches(songs_[i], find_)) song(songs_[i], songs_[i].path == now && !now.empty(), false);
        break;
    case Show::Albums:
        for (const auto& g : albums_) if (find_.empty() || matches(Song{.title = g.name, .artist = g.by}, find_)) group(g, g.name, g.by);
        if (wide) columns = {{190, false}, {80, true}}; else columns = {{80, true}};
        break;
    case Show::Artists:
        for (const auto& g : artists_) if (find_.empty() || matches(Song{.artist = g.name}, find_)) group(g, g.name.empty() ? fbx::xkit::tr(kNoArtist) : g.name, "");
        if (wide) columns = {{20, false}, {80, true}}; else columns = {{80, true}};
        break;
    case Show::Playlists:
        for (size_t i = 0; i < lists_.size(); ++i) {
            if (!find_.empty() && !matches(Song{.title = lists_[i].name}, find_)) continue;
            Row row;
            row.which = i;
            std::unordered_map<std::string_view, const Song*> by_path;
            for (const auto& s : songs_) by_path.emplace(s.path, &s);
            for (const auto& p : lists_[i].songs) if (const auto it = by_path.find(p); it != by_path.end()) row.songs.push_back(*it->second);
            seen.push_back({lists_[i].name, ListRow::Icon::None, count(lists_[i].songs.size(), "song")});
            rows.push_back(std::move(row));
        }
        columns.clear();
        why = find_.empty() ? fbx::xkit::trf("No playlists yet. Make one here, or with a song's menu: the right mouse button, or {0}.", {ICON_MORE}) : "";
        break;
    case Show::Queue:
        for (size_t i = 0; i < queue_.items().size(); ++i) {
            const auto& item = queue_.items()[i];
            if (!find_.empty() && !matches(item.song, find_)) continue;
            song(item.song, item.id == playing, false);
            rows.back().which = i;
        }
        why = "Nothing is waiting to be played.";
        break;
    case Show::Album:
        heading = open_name_;
        for (const auto& g : albums_) if (g.name == open_name_ && g.by == open_by_) for (const size_t i : g.songs) if (find_.empty() || matches(songs_[i], find_)) song(songs_[i], songs_[i].path == now && !now.empty(), true, songs_[i].track);
        if (wide) columns = {{190, false}, {56, true}};
        break;
    case Show::Artist:
        heading = open_name_.empty() ? fbx::xkit::tr(kNoArtist) : open_name_;
        for (const auto& g : artists_) if (g.name == open_name_) for (const size_t i : g.songs) if (find_.empty() || matches(songs_[i], find_)) song(songs_[i], songs_[i].path == now && !now.empty(), false);
        break;
    case Show::Playlist: {
        const Playlist* p = playlist();
        if (!p) { show(Show::Playlists); return; }
        heading = p->name;
        std::unordered_map<std::string_view, const Song*> by_path;
        for (const auto& s : songs_) by_path.emplace(s.path, &s);
        for (size_t i = 0; i < p->songs.size(); ++i) {
            const auto it = by_path.find(p->songs[i]);
            Song gone;
            gone.path = p->songs[i];
            gone.title = p->songs[i].substr(p->songs[i].rfind('/') + 1);
            const Song& s = it != by_path.end() ? *it->second : gone;
            if (!find_.empty() && !matches(s, find_)) continue;
            song(s, s.path == now && !now.empty(), false);
            rows.back().which = i;
            if (it == by_path.end()) { seen.back().dim = true; if (wide) seen.back().cells[0] = fbx::xkit::tr("Not in the music folder"); }
        }
        why = fbx::xkit::trf("No songs in this playlist yet. Add some with a song's menu: the right mouse button, or {0}.", {ICON_MORE});
        break;
    }
    }
    for (const auto& r : rows) for (const auto& s : r.songs) total += s.ms;

    // The same rows again (a song over, the next begun): what's picked stays picked.
    const bool same = rows.size() == rows_.size() && std::equal(rows.begin(), rows.end(), rows_.begin(), [](const Row& a, const Row& b) {
        return a.songs.size() == b.songs.size() && (a.songs.empty() || a.songs.front().path == b.songs.front().path);
    });
    const auto picked = same ? list_->pickedRows() : std::vector<size_t>{};
    const size_t current = same ? list_->current() : ListViewWidget::kNone;
    rows_ = std::move(rows);
    list_->setColumns(std::move(columns));
    list_->setRows(std::move(seen));
    for (const size_t r : picked) list_->pick(r, true);
    list_->setCurrent(current);

    const bool inside = show_ > Show::Queue, of_library = show_ != Show::Queue && show_ != Show::Playlists && show_ != Show::Playlist;
    const bool no_folder = !folder_ && (of_library || (show_ == Show::Playlists && lists_.empty()));
    if (no_folder) why = problem_.empty() ? "Choose the folder your music is in, and all its songs are here. This app may then read that folder, and change nothing in it." : problem_;
    else if (of_library && rows_.empty()) why = !find_.empty() ? "" : scanning_ ? "Reading the songs…" : show_ == Show::Albums ? "No song here says which album it's on." : fbx::xkit::trf("No music in {0}.", {folder_name_});
    if (rows_.empty() && !find_.empty()) why = fbx::xkit::trf("Nothing here with “{0}”.", {brief(find_, 30)});

    head_->clearChildren();
    if (inside) { head_->addChild(back_); heading_->setText(brief(heading, wide ? 40 : 20)); head_->addChild(heading_); }
    if (show_ == Show::Playlists) head_->addChild(new_list_);
    if (!rows_.empty() && show_ != Show::Playlists && show_ != Show::Queue) { head_->addChild(play_all_); head_->addChild(shuffle_all_); }
    if (show_ == Show::Queue && !rows_.empty()) head_->addChild(clear_);
    middle_->clearChildren();
    if (rows_.empty()) {
        empty_->setText(fbx::xkit::tr(why));
        middle_->addChild(empty_);
        if (no_folder) middle_->addChild(choose_);
    } else middle_->addChild(scroll_);
    if (Clock::now() >= said_until_ && !scanning_)
        info_->setText(rows_.empty() ? "" : show_ == Show::Albums ? count(rows_.size(), "album") : show_ == Show::Artists ? count(rows_.size(), "artist") : show_ == Show::Playlists ? count(rows_.size(), "playlist")
                       : count(rows_.size(), "song") + " · " + time(total));
    XApplication::requestFrame();
}

void App::showSong() {
    const Song* s = queue_.song();
    title_->setText(s ? brief(s->title, 34) : fbx::xkit::tr("No Track"));
    std::string sub = s ? s->artist : "";
    if (s && !s->album.empty()) sub += (sub.empty() ? "" : " — ") + s->album;
    sub_->setText(brief(sub, 46));
    play_label_->setText(player_.playing() ? ICON_PAUSE : ICON_PLAY);
    shuffle_->setBackgroundColor(queue_.shuffled() ? kChosen : kButton);
    shuffle_->setAccessibilityLabel(fbx::xkit::tr(queue_.shuffled() ? "Shuffle is on" : "Shuffle is off"));
    repeat_->setText(fbx::xkit::tr(queue_.repeat() == Repeat::One ? "Repeat One" : queue_.repeat() == Repeat::All ? "Repeat All" : "Repeat"));
    repeat_->setBackgroundColor(queue_.repeat() == Repeat::Off ? kButton : kChosen);
    repeat_->setAccessibilityLabel(fbx::xkit::tr(queue_.repeat() == Repeat::One ? "Repeating this song" : queue_.repeat() == Repeat::All ? "Repeating all of them" : "Repeat is off"));
    XApplication::setTitle(s && player_.playing() ? s->title : fbx::xkit::tr("Music Player"));
    showTime();
    cover();
}

void App::showTime() {
    const uint32_t at = player_.position(), all = length();
    time_->setText(time(std::min(at, std::max(all, at))) + " / " + time(all));
    seek_->setValue(all ? static_cast<float>(1000.0 * std::min(at, all) / all) : 0);
    XApplication::requestFrame();
}

// The picture in the song's file, or the one beside it; found on a thread of its own.
void App::cover() {
    const Song* s = queue_.song();
    const std::string of = s ? s->path : "";
    if (of == cover_of_) return;
    cover_of_ = of;
    const uint64_t mine = ++cover_count_;
    const auto none = [this] {
        art_->clearChildren();
        cover_shown_ = nullptr;
        auto note = std::make_shared<TextWidget>(ICON_MUSIC, textSize(TextRole::Hero));
        note->setColor(ThemeRole::TextSecondary);
        art_->addChild(note);
        XApplication::requestFrame();
    };
    if (!s) return none();
    const auto file = openSong(*s);
    const size_t slash = of.rfind('/');
    const int dir = s->file || !folder_ ? -1 : ::openat(folder_.get(), slash == std::string::npos ? "." : of.substr(0, slash).c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    fbx::aside([this, file, dir, of, mine, none] {
        const UniqueFd folder(dir);
        std::vector<uint8_t> rgba;
        uint32_t w = 0, h = 0;
        std::string why;
        bool have = false;
        if (*file) if (const std::string picture = pictureIn(file->get(), of); !picture.empty()) {
            const UniqueFd mem(::shm_open(SHM_ANON, O_RDWR | O_CLOEXEC, 0600));
            if (mem && ::ftruncate(mem.get(), static_cast<off_t>(picture.size())) == 0 && ::pwrite(mem.get(), picture.data(), picture.size(), 0) == static_cast<ssize_t>(picture.size()))
                have = decodeImageFd(mem.get(), "", rgba, w, h, why, 480);
        }
        if (!have && folder) {
            std::vector<std::string> names;
            if (DIR* d = ::fdopendir(::dup(folder.get()))) { while (const dirent* e = ::readdir(d)) names.emplace_back(e->d_name); ::closedir(d); }
            if (const std::string n = coverAmong(names); !n.empty()) {
                const UniqueFd fd(::openat(folder.get(), n.c_str(), O_RDONLY | O_CLOEXEC));
                have = fd && decodeImageFd(fd.get(), n, rgba, w, h, why, 480);
            }
        }
        auto pixels = std::make_shared<std::vector<uint8_t>>(std::move(rgba));
        XApplication::post([this, mine, have, pixels, w, h, none] {
            if (mine != cover_count_) return;
            if (!have || !w || !h) return none();
            auto image = std::make_shared<ImageWidget>(std::move(*pixels), w, h);
            cover_shown_ = image, cover_w_ = static_cast<float>(w), cover_h_ = static_cast<float>(h);
            fitCover();
            art_->clearChildren();
            art_->addChild(image);
            XApplication::requestFrame();
        });
    });
}

// Four times a second.
// With every frame. Four times a second while a song plays, seen or not (the taskbar's
// panel is told where it is); otherwise the window isn't woken for it. (A thread woke it as
// often all the time it was open.)
void App::tick() {
    const auto now = Clock::now();
    if (said_until_ != Clock::time_point{}) {
        if (now >= said_until_) { said_until_ = {}; fill(); }
        else XApplication::wakeIn(std::chrono::duration<double, std::milli>(said_until_ - now).count() + 1);
    }
    if (!player_.playing()) return;
    constexpr auto kEvery = std::chrono::milliseconds(250);
    if (const auto left = kEvery - (now - ticked_at_); left > std::chrono::milliseconds(0)) return XApplication::wakeIn(std::chrono::duration<double, std::milli>(left).count());
    ticked_at_ = now;
    XApplication::wakeIn(static_cast<double>(kEvery.count()));
    showTime();
    if (now - reported_at_ >= std::chrono::seconds(1)) report();
    if (now - kept_at_ >= std::chrono::seconds(10)) remember();
}

// ── Menus ───────────────────────────────────────────────────────────────────────

std::vector<Song> App::chosen(size_t row) const {
    std::vector<Song> out;
    const auto take = [&](size_t r) { if (r < rows_.size()) out.insert(out.end(), rows_[r].songs.begin(), rows_[r].songs.end()); };
    if (list_->picked(row) || (row == ListViewWidget::kNone && list_->pickedCount())) for (const size_t r : list_->pickedRows()) take(r);
    else take(row);
    return out;
}

void App::menu(size_t row, float x, float y) {
    if (row >= rows_.size()) return;
    auto songs = chosen(row);
    const bool one = songs.size() == 1 && show_ != Show::Albums && show_ != Show::Artists && show_ != Show::Playlists, in_list = show_ == Show::Playlist, in_queue = show_ == Show::Queue;
    const bool whole = show_ == Show::Albums || show_ == Show::Artists || show_ == Show::Playlists;
    const bool narrowed = !find_.empty();    // (found ones: the places between them aren't shown)
    std::vector<MenuItem> m;
    if (!songs.empty()) {
        m.push_back({"Play", [this, songs, row, whole] { if (whole || list_->picked(row)) playSongs(songs, 0); else list_->open(row); }});
        m.push_back({"Play Next", [this, songs] { queue_.playNext(songs); queueChanged(); say(songs.size() == 1 ? "It's next." : "They're next."); }});
        if (!in_queue) m.push_back({"Add to Queue", [this, songs] { queue_.add(songs); queueChanged(); say(fbx::xkit::trf("{0} added to the queue.", {count(songs.size(), "song")})); }});
        m.push_back({"Add to Playlist…", [this, songs, x, y] { addTo(x, y, songs); }});
    }
    if (one) {
        const Song s = songs.front();
        m.push_back(MenuItem::sep());
        if (!s.album.empty() && show_ != Show::Album && !s.file)
            m.push_back({"Show Album", [this, s] { for (const auto& g : albums_) for (const size_t i : g.songs) if (songs_[i].path == s.path) { const Group found = g; show(Show::Album, found.name, found.by); return; } }});
        if (show_ != Show::Artist && !s.file) m.push_back({"Show Artist", [this, s] { show(Show::Artist, s.by()); }});
    }
    if ((in_queue && !narrowed) || (in_list && !narrowed)) {
        m.push_back(MenuItem::sep());
        m.push_back({"Move Up", [this, row] { moveInQueue(row, -1); }, false, row == 0});
        m.push_back({"Move Down", [this, row] { moveInQueue(row, 1); }, false, row + 1 >= rows_.size()});
    }
    if (in_queue || in_list) m.push_back({in_queue ? "Remove from Queue" : "Remove from Playlist", [this, row] { removeRows(row); }});
    if (show_ == Show::Playlists) {
        const size_t which = rows_[row].which;
        if (!m.empty()) m.push_back(MenuItem::sep());
        m.push_back({"Rename…", [this, which] { askName("Rename Playlist", lists_[which].name, "Rename", [this, which](const std::string& n) { if (which < lists_.size()) lists_[which].name = n; keepLists(); fill(); }); }});
        m.push_back({"Delete…", [this, which] {
            Dialog::confirm(fbx::xkit::trf("Delete “{0}”?", {brief(lists_[which].name, 40)}), "The songs in it stay where they are.", "Delete", [this, which] {
                if (which < lists_.size()) lists_.erase(lists_.begin() + static_cast<std::ptrdiff_t>(which));
                keepLists();
                fill();
            });
        }});
    }
    Menu::showAt(x, y, std::move(m));
}

void App::addTo(float x, float y, std::vector<Song> songs) {
    std::vector<std::string> paths;
    for (const auto& s : songs) if (!s.file) paths.push_back(s.path);
    if (paths.empty()) return say("Only songs in the music folder can be in a playlist.");
    std::vector<MenuItem> m;
    for (size_t i = 0; i < lists_.size() && i < 15; ++i)
        m.push_back({brief(lists_[i].name, 30), [this, i, paths] {
            if (i >= lists_.size()) return;
            lists_[i].songs.insert(lists_[i].songs.end(), paths.begin(), paths.end());
            keepLists();
            fill();
            say(fbx::xkit::trf("{0} added to “{1}”.", {count(paths.size(), "song"), brief(lists_[i].name, 30)}));
        }});
    if (!m.empty()) m.push_back(MenuItem::sep());
    m.push_back({"New Playlist…", [this, paths] {
        askName("New Playlist", "", "Create", [this, paths](const std::string& n) {
            lists_.push_back({n, paths});
            keepLists();
            fill();
            say(fbx::xkit::trf("{0} in “{1}”.", {count(paths.size(), "song"), brief(n, 30)}));
        });
    }});
    // (Once the menu this came from is gone.)
    XApplication::post([x, y, m] { Menu::showAt(x, y, m); });
}

void App::askName(const std::string& title, const std::string& name, const std::string& ok, std::function<void(const std::string&)> then) {
    auto field = std::make_shared<TextInputWidget>(name);
    field->setFixedSize(340, 40);
    field->setPlaceholder(fbx::xkit::tr("Its name"));
    field->setAccessibilityLabel(fbx::xkit::tr("Name"));
    field->setAutofocus(true);
    const auto gone = [this] { if (card_) OverlayManager::instance().dismiss(std::exchange(card_, 0)); XApplication::requestFrame(); };
    const auto done = [field, then, gone] { const std::string s = field->text(); if (s.find_first_not_of(' ') == std::string::npos) return; gone(); then(s); };
    field->setOnSubmit([done](const std::string&) { done(); });
    auto space = std::make_shared<Spacer>(0, 0, true);
    auto yes = std::make_shared<ButtonWidget>(fbx::xkit::tr(ok), done);
    yes->setBackgroundColor(ThemeRole::AccentFill);
    auto buttons = std::make_shared<FlexRow>(std::vector<std::shared_ptr<Widget>>{space, std::make_shared<ButtonWidget>(fbx::xkit::tr("Cancel"), gone), yes});
    buttons->setGap(8);
    auto c = std::make_shared<FlexColumn>(std::vector<std::shared_ptr<Widget>>{std::make_shared<TextWidget>(title, textSize(TextRole::Subtitle)), field, buttons});
    c->setGap(12);
    c->setPadding(20);
    c->setBackgroundColor(ThemeRole::SurfaceRaised);
    c->setRaised(true);
    c->setBorderRadius(radius::card);
    c->setCrossAxisAlignment(CrossAxisAlignment::Stretch);
    // (After the menu it was asked from.)
    XApplication::post([this, c] {
        OverlaySpec spec;
        spec.content = c;
        spec.centered = true;
        spec.modal = true;
        card_ = OverlayManager::instance().show(std::move(spec));
        XApplication::requestFrame();
    });
}

void App::moveInQueue(size_t row, int by) {
    const size_t to = row + static_cast<size_t>(by);
    if (row >= rows_.size() || to >= rows_.size() || !find_.empty()) return;
    if (show_ == Show::Queue) { queue_.move(row, to); queueChanged(); }
    else if (Playlist* p = show_ == Show::Playlist ? playlist() : nullptr) { std::swap(p->songs[row], p->songs[to]); keepLists(); fill(); }
    else return;
    list_->pickNone();
    list_->show(to);
}

void App::removeRows(size_t row) {
    auto gone = list_->pickedCount() && (row == ListViewWidget::kNone || list_->picked(row)) ? list_->pickedRows() : std::vector<size_t>{row};
    std::erase_if(gone, [&](size_t r) { return r >= rows_.size(); });
    if (gone.empty()) return;
    const size_t at = std::min(gone.front(), rows_.size() - gone.size());
    list_->pickNone();
    if (show_ == Show::Queue) {
        bool was = false;
        for (size_t k = gone.size(); k-- > 0;) was |= queue_.remove(rows_[gone[k]].which);
        if (was && queue_.current()) playAt(*queue_.current(), 0, player_.playing());
        else { if (was) player_.stop(); queueChanged(); }
    } else if (Playlist* p = show_ == Show::Playlist ? playlist() : nullptr) {
        for (size_t k = gone.size(); k-- > 0;) if (const size_t i = rows_[gone[k]].which; i < p->songs.size()) p->songs.erase(p->songs.begin() + static_cast<std::ptrdiff_t>(i));
        keepLists();
        fill();
    } else return;
    list_->setCurrent(std::min(at, rows_.empty() ? 0 : rows_.size() - 1));
}

bool App::key(const InputMessage& m) {
    if (m.type_ != InputEventType::KeyPress || m.value_b_ == 0) return false;
    if (card_ && m.value_a_ == 1) { OverlayManager::instance().dismiss(std::exchange(card_, 0)); XApplication::requestFrame(); return true; }
    if (!OverlayManager::instance().empty()) return false;
    const bool ctrl = m.modifiers_ & 2u, alt = m.modifiers_ & 4u;
    std::string role;
    if (const auto f = XApplication::getFocusedElement()) role = f->getSemanticTree().role;
    const bool typing = role == "TextInput";
    if (ctrl && !alt) switch (m.value_a_) {
        case 33: search_->focus(); return true;                              // F
        case 24: openFiles(); return true;                                   // O
        case 25: setPlaying(!player_.playing()); return true;                // P
        case 106: if (typing) return false; next(); return true;
        case 105: if (typing) return false; previous(); return true;
        case 103: setVolume(volume_ + 5, true); return true;
        case 108: setVolume(volume_ - 5, true); return true;
        default: return false;
    }
    if (alt && !ctrl && (m.value_a_ == 103 || m.value_a_ == 108) && (show_ == Show::Queue || show_ == Show::Playlist)) {
        if (list_->current() != ListViewWidget::kNone) moveInQueue(list_->current(), m.value_a_ == 103 ? -1 : 1);
        return true;
    }
    if (ctrl || alt || typing) return false;
    if (m.value_a_ == 111 && (show_ == Show::Queue || show_ == Show::Playlist)) { removeRows(list_->current()); return true; }   // Delete
    if ((m.value_a_ == 14 || m.value_a_ == 1) && show_ > Show::Queue && !list_->pickedCount()) { show(static_cast<Show>(static_cast<int>(show_) - 4)); return true; }   // Backspace, Esc
    return false;
}

// ── The window ──────────────────────────────────────────────────────────────────

std::shared_ptr<Widget> App::build() {
    const auto text = [](const char* s, float size, ThemeRole c) { auto t = std::make_shared<TextWidget>(fbx::xkit::tr(s), size); t->setColor(c); return t; };
    const auto button = [](const char* s, std::function<void()> f, float size = textSize(TextRole::Body)) {
        auto b = std::make_shared<ButtonWidget>(fbx::xkit::tr(s), std::move(f));
        b->setFontSize(size);
        b->setPadding(9);
        b->setBackgroundColor(kButton);
        b->setColor(kText);
        b->setBorderRadius(radius::control);
        return b;
    };

    // The library
    tabs_ = std::make_shared<SegmentedControlWidget>(std::vector<std::string>{fbx::xkit::tr("Songs"), fbx::xkit::tr("Albums"), fbx::xkit::tr("Artists"), fbx::xkit::tr("Playlists"), fbx::xkit::tr("Queue")}, 0, [this](int i) { show(static_cast<Show>(i)); }, 78.0f);
    auto tabs = std::make_shared<FlexRow>(std::vector<std::shared_ptr<Widget>>{tabs_});
    search_ = std::make_shared<TextInputWidget>();
    search_->setPlaceholder(fbx::xkit::tr("Find in what's shown"));
    search_->setAccessibilityLabel(fbx::xkit::tr("Find"));
    search_->setFontSize(textSize(TextRole::Body));
    search_->setFixedSize(0, 34);
    search_->setFlexGrow(1);
    search_->setPadding(8);
    search_->setCrossAxisAlignment(CrossAxisAlignment::Center);
    search_->setBackgroundColor(ThemeRole::Background);   // a field, set into the library
    search_->setBorderRadius(radius::control);
    search_->setOnChanged([this](const std::string& s) { find_ = s; fill(); });
    auto open = button("Open…", [this] { openFiles(); });
    auto folder = button("Folder…", [this] { choose_->onPressed()(); });
    folder->setAccessibilityLabel(fbx::xkit::tr("Choose the music folder"));
    auto tools = std::make_shared<FlexRow>(std::vector<std::shared_ptr<Widget>>{search_, open, folder});
    tools->setGap(8);
    tools->setCrossAxisAlignment(CrossAxisAlignment::Center);
    back_ = button("‹ Back", [this] { show(static_cast<Show>(static_cast<int>(show_) - 4)); });
    heading_ = text("", textSize(TextRole::Subtitle), kText);
    heading_->setFontWeight(600);
    const auto all = [this] { std::vector<Song> s; for (const auto& r : rows_) s.insert(s.end(), r.songs.begin(), r.songs.end()); return s; };
    play_all_ = button(ICON_PLAY " Play All", [this, all] { if (queue_.shuffled()) { queue_.setShuffled(false); } playSongs(all(), 0); });
    shuffle_all_ = button("Shuffle All", [this, all] {
        auto s = all();
        if (s.empty()) return;
        queue_.setShuffled(true);
        const size_t first = static_cast<size_t>(::arc4random_uniform(static_cast<uint32_t>(s.size())));
        playSongs(std::move(s), first);
    });
    new_list_ = button("+ New Playlist", [this] { askName("New Playlist", "", "Create", [this](const std::string& n) { lists_.push_back({n, {}}); keepLists(); fill(); }); });
    clear_ = button("Clear the Queue", [this] { player_.stop(); queue_.clear(); queueChanged(); report(); });
    head_ = std::make_shared<FlexRow>();
    head_->setGap(8);
    head_->setCrossAxisAlignment(CrossAxisAlignment::Center);
    choose_ = button("Choose Folder…", [this] { if (bus_) MediaFolder::choose(*bus_, [this](MediaFolder::Got g) { haveFolder(std::move(g), true); }); }, 13);

    list_ = std::make_shared<ListViewWidget>();
    list_->setAccessibilityLabel(fbx::xkit::tr("Music"));
    list_->setOnMenu([this](size_t r, float x, float y) { menu(r, x, y); });
    list_->setOnOpen([this](size_t r) {
        if (r >= rows_.size()) return;
        switch (show_) {
        case Show::Albums: { const auto& s = rows_[r].songs.front(); for (const auto& g : albums_) for (const size_t i : g.songs) if (songs_[i].path == s.path) { const Group f = g; show(Show::Album, f.name, f.by); return; } return; }
        case Show::Artists: show(Show::Artist, std::string(rows_[r].songs.front().by())); return;
        case Show::Playlists: open_list_ = rows_[r].which; show(Show::Playlist, lists_[open_list_].name); return;
        case Show::Queue: failed_ = 0; playAt(rows_[r].which); return;
        default: {
            std::vector<Song> all;
            for (const auto& row : rows_) all.push_back(row.songs.front());
            playSongs(std::move(all), r);
        }
        }
    });
    scroll_ = std::make_shared<ScrollViewWidget>(list_);
    scroll_->setFlexGrow(1);
    empty_ = text("", textSize(TextRole::Body), kSoft);
    empty_->setPadding(12);
    empty_->setWrap(true);   // (a sentence: on more lines when the column is narrow)
    middle_ = std::make_shared<FlexColumn>();
    middle_->setGap(8);
    middle_->setFlexGrow(1);
    middle_->setCrossAxisAlignment(CrossAxisAlignment::Stretch);
    info_ = text("", textSize(TextRole::Caption), kSoft);
    library_ = std::make_shared<FlexColumn>(std::vector<std::shared_ptr<Widget>>{tabs, tools, head_, middle_, info_});
    library_->setGap(10);
    library_->setPadding(14);
    library_->setCrossAxisAlignment(CrossAxisAlignment::Stretch);
    library_->setBackgroundColor(ThemeRole::Surface);

    // What's playing
    art_ = std::make_shared<FlexRow>();
    art_->setFixedSize(220, 220);
    art_->setBackgroundColor(kButton);
    art_->setBorderRadius(radius::control);
    art_->setMainAxisAlignment(MainAxisAlignment::Center);
    art_->setCrossAxisAlignment(CrossAxisAlignment::Center);
    auto note = text(ICON_MUSIC, textSize(TextRole::Hero), kSoft);
    art_->addChild(note);
    title_ = text("No Track", textSize(TextRole::Title), kText);
    title_->setFontWeight(600);
    sub_ = text("", textSize(TextRole::Body), kSoft);
    time_ = text("0:00 / 0:00", textSize(TextRole::Caption), kSoft);
    seek_ = std::make_shared<SliderWidget>(0.0f, 0.0f, 1000.0f, [this](float v) { seek(static_cast<uint32_t>(static_cast<double>(v) / 1000.0 * length())); });
    seek_->setFixedSize(252, 0);   // (as wide as the five buttons under it)
    seek_->setAccessibilityLabel(fbx::xkit::tr("Position"));
    const auto step = [&](const char* s, const char* name, std::function<void()> f) {
        auto b = button(s, std::move(f), textSize(TextRole::Title));
        b->setPadding(10);
        b->setFixedSize(44, 44);
        b->setAccessibilityLabel(fbx::xkit::tr(name));   // (the symbol says nothing to a screen reader)
        return b;
    };
    play_label_ = text(ICON_PLAY, textSize(TextRole::Title), kText);
    auto play = std::make_shared<ButtonWidget>(play_label_, [this] { if (queue_.song() || (folder_ && show_ == Show::Songs && !rows_.empty())) setPlaying(!player_.playing()); else openFiles(); });
    play->setPadding(10);
    play->setBackgroundColor(kButton);
    play->setFixedSize(44, 44);
    play->setBorderRadius(radius::control);
    play->setAccessibilityLabel(fbx::xkit::tr("Play or pause"));
    auto steps = std::make_shared<FlexRow>(std::vector<std::shared_ptr<Widget>>{
        step(ICON_SKIP_BACK, "Previous track", [this] { previous(); }), step(ICON_REWIND, "Back ten seconds", [this] { const uint32_t at = player_.position(); seek(at > 10000 ? at - 10000 : 0); }), play,
        step(ICON_FORWARD, "On ten seconds", [this] { seek(player_.position() + 10000); }), step(ICON_SKIP_NEXT, "Next track", [this] { next(); })});
    steps->setGap(8);
    steps->setCrossAxisAlignment(CrossAxisAlignment::Center);
    shuffle_ = button("Shuffle", [this] { queue_.setShuffled(!queue_.shuffled()); queueChanged(); report(); });
    repeat_ = button("Repeat", [this] { queue_.setRepeat(static_cast<Repeat>((static_cast<int>(queue_.repeat()) + 1) % 3)); queueChanged(); report(); });
    auto ways = std::make_shared<FlexRow>(std::vector<std::shared_ptr<Widget>>{shuffle_, repeat_});
    ways->setGap(8);
    volume_label_ = text("Vol 80%", textSize(TextRole::Caption), kSoft);
    volume_label_->setFixedSize(55, 0);
    volume_slider_ = std::make_shared<SliderWidget>(80.0f, 0.0f, 100.0f, [this](float v) { setVolume(static_cast<int>(std::lround(v)), true); });
    volume_slider_->setFixedSize(200, 0);
    volume_slider_->setAccessibilityLabel(fbx::xkit::tr("Volume"));
    auto loud = std::make_shared<FlexRow>(std::vector<std::shared_ptr<Widget>>{volume_label_, volume_slider_});
    loud->setGap(8);
    loud->setCrossAxisAlignment(CrossAxisAlignment::Center);
    now_ = std::make_shared<FlexColumn>(std::vector<std::shared_ptr<Widget>>{art_, title_, sub_, seek_, time_, steps, ways, loud});
    now_->setPadding(24);
    now_->setGap(12);
    now_->setCrossAxisAlignment(CrossAxisAlignment::Center);
    now_->setMainAxisAlignment(MainAxisAlignment::Center);
    now_->setFlexGrow(1);

    body_ = std::make_shared<FlexRow>(std::vector<std::shared_ptr<Widget>>{library_, now_});
    body_->setCrossAxisAlignment(CrossAxisAlignment::Stretch);
    auto root = std::make_shared<ContainerWidget>(body_);
    root->setBackgroundColor(ThemeRole::Background);

    XApplication::setOnShortcut([this](const InputMessage& m) { return key(m); });
    XApplication::setOnFrame([this] {
        tick();
        int w = 0, h = 0;
        XApplication::windowSize(w, h);
        // The library, and the rest for what's playing: at least the 252 its slider and
        // five buttons take, and its sides (at 200% the window is narrow, and the last
        // button was cut off); there the sides are narrower, and the library keeps the
        // room its tabs need.
        const int side = std::max(200, std::max(std::min(430, w - 284), w - 400));
        // The cover, smaller in a short window: below it are the name, the slider, the
        // buttons and the volume, ~320 high (at 200% the volume was cut off below).
        const int art = std::clamp(h - 320, 96, 220);
        if (art != art_size_) {
            art_size_ = art;
            art_->setFixedSize(static_cast<float>(art), static_cast<float>(art));
            fitCover();
        }
        if (side == width_) return;
        width_ = side;
        now_->setPadding(w - side < 300 ? 16.0f : 24.0f);
        library_->setFixedSize(static_cast<float>(side), 0);
        fill();                              // (other columns, maybe)
    });
    XApplication::setOnEnding([this] { remember(); AppSettings::flush(); });
    XApplication::setOnCloseRequest([this] {
        stop_ = true;
        remember();
        if (reported_.is_playing_) { player_.setPlaying(false); report(); }
        AppSettings::flush();
        XApplication::closeWindow();
    });
    return root;
}

void App::start(XBusClient& bus, const std::vector<std::string>& files) {
    // Sound, unless it's a test that only keeps time (FBX_NO_AUDIO).
    if (!std::getenv("FBX_NO_AUDIO")) if (auto fd = out_.open()) {
        AudioStreamRequest r{};
        r.sample_rate_ = music::RingOut::kRate;
        r.channels_ = 2;
        r.bit_depth_ = 16;
        r.buffer_size_ = static_cast<uint32_t>(music::RingOut::kBytes);
        r.flags_ = kAudioStreamClocked;
        bus.Call("com.freebsdx.Audio", static_cast<uint32_t>(AudioOpcode::OpenStream), {reinterpret_cast<const uint8_t*>(&r), sizeof(r)}, nullptr, std::move(fd));
    }
    bus_ = &bus;
    XApplication::setTitle(fbx::xkit::tr("Music Player"));
    player_.on_next = [this](uint64_t id) { XApplication::post([this, id] { followed(id); }); };
    player_.on_end = [this] { XApplication::post([this] { if (!player_.playing()) ended(); }); };
    player_.on_failed = [this](uint64_t id) { XApplication::post([this, id] { cantPlay(id); }); };
    AppSettings::load("volume", [this](const std::string& v) { setVolume(std::atoi(v.c_str()), false); });

    lists_ = store::playlists();
    auto left = store::left();
    const uint32_t at = left.ms;
    queue_.restore(std::move(left.items), left.at, left.shuffled, left.repeat);
    if (queue_.song() && files.empty()) resume_ms_ = at;
    showSong();

    // (This runs before the sandbox starts, so paths still open.)
    if (!files.empty()) {
        bool first = true;
        for (const auto& f : files) {
            UniqueFd fd(::open(f.c_str(), O_RDONLY | O_CLOEXEC));
            if (fd) openOne(std::move(fd), f, std::exchange(first, false));
            else say(fbx::xkit::trf("Couldn't open {0}", {f.substr(f.rfind('/') + 1)}));
        }
        show(Show::Queue);
    }
    MediaFolder::open(bus, [this](MediaFolder::Got g) { haveFolder(std::move(g), false); });

    bus.OnBroadcast([this](const XBusMessage& m) {
        if (MediaFolder::isRevoked(m)) { lostFolder(); problem_ = fbx::xkit::tr("The music folder was taken back in Settings. Choose one again to see your songs here."); fill(); return; }
        if (std::strcmp(m.service_name_, "com.freebsdx.MediaPlayer") != 0) return;
        using Op = MediaPlayerOpcode;
        const auto op = static_cast<Op>(m.opcode_);
        if (op == Op::StateChanged) {
            MediaPlayerState s{};
            std::memcpy(&s, m.payload_, sizeof(s));
            ours_ = std::strncmp(s.title_, reported_.title_, sizeof(s.title_)) == 0 && s.duration_ms_ == reported_.duration_ms_;
            return;
        }
        if (!ours_) return;                  // (they're for another player: it was heard last)
        uint32_t v = 0;
        std::memcpy(&v, m.payload_, sizeof(v));
        if (op == Op::MediaKey) {
            if (v == 0) setPlaying(!player_.playing());
            else if (v == 1) setPlaying(false);
            else if (v == 2) next();
            else if (v == 3) previous();
        } else if (op == Op::Play) setPlaying(true);
        else if (op == Op::Pause || op == Op::Stop) setPlaying(false);
        else if (op == Op::Next) next();
        else if (op == Op::Previous) previous();
        else if (op == Op::Seek) seek(v);
        else if (op == Op::SetVolume) setVolume(static_cast<int>(std::min(v, 100u)), true);
    });
    XApplication::setOnDrop("text/uri-list", [this](float, float, const std::string& data) {
        const std::string path = uriToPath(data);
        auto fd = XApplication::takeDroppedFile();
        if (path.empty() || !isMusic(path)) return;
        if (!fd) return openFiles();
        openOne(std::move(fd), path, !player_.playing());
    });
    fill();
}

}  // namespace

int main(int argc, char* argv[]) {
    prepareEncodings();                      // (before the songs that are kept are read)
    store::open();
    std::vector<std::string> files;
    for (int i = 1; i < argc; ++i) if (argv[i][0] != '-') files.emplace_back(argv[i]);   // (xshell's "--open" isn't one)
    static App app;                          // (its threads may outlast main's end)
    auto root = app.build();
    return XApplication::Run(root, "/tmp/freebsdx.sock", false, false, [files](XBusClient& bus) { app.start(bus, files); });
}
