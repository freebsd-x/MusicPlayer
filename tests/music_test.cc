#include "../src/library.h"
#include "../src/player.h"
#include "../src/queue.h"
#include "../src/ring_out.h"

#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <fcntl.h>
#include <filesystem>
#include <fstream>
#include <gtest/gtest.h>
#include <atomic>
#include <chrono>
#include <sys/mman.h>
#include <thread>
#include <utility>
#include <set>
#include <unistd.h>

using namespace music;
using fbx::xserver::UniqueFd;

namespace {
Song song(const std::string& t, const std::string& artist = "", const std::string& album = "", uint32_t track = 0) {
    Song s;
    s.path = album + "/" + t + ".flac";
    s.title = t;
    s.artist = artist;
    s.album = album;
    s.track = track;
    return s;
}
std::vector<Song> letters(const char* s) { std::vector<Song> v; for (; *s; ++s) v.push_back(song(std::string(1, *s))); return v; }
std::string order(const Queue& q) { std::string s; for (const auto& i : q.items()) s += i.song.title; return s; }
std::string sorted(std::string s) { std::sort(s.begin(), s.end()); return s; }

struct Folder {
    std::string path;
    Folder() { char t[] = "/tmp/fbx-music-XXXXXX"; path = ::mkdtemp(t); }
    ~Folder() { std::error_code ec; std::filesystem::remove_all(path, ec); }
    // A sound of `frames`, as a WAV file: 0, 1, 2 … going up, from `from`.
    void wav(const std::string& name, int from, uint32_t frames) const {
        std::ofstream f(path + "/" + name, std::ios::binary);
        const auto u32 = [&](uint32_t v) { f.write(reinterpret_cast<const char*>(&v), 4); };
        const auto u16 = [&](uint16_t v) { f.write(reinterpret_cast<const char*>(&v), 2); };
        f << "RIFF"; u32(36 + frames * 4); f << "WAVEfmt "; u32(16); u16(1); u16(2); u32(44100); u32(44100 * 4); u16(4); u16(16); f << "data"; u32(frames * 4);
        for (uint32_t i = 0; i < frames; ++i) for (int c = 0; c < 2; ++c) u16(static_cast<uint16_t>((static_cast<uint32_t>(from) + i) % 30000));
    }
    Player::Track track(const std::string& name, uint64_t id) const { return {std::make_shared<UniqueFd>(::open((path + "/" + name).c_str(), O_RDONLY)), name, id}; }
};
template <typename F> bool soon(F f) { for (int i = 0; i < 500; ++i) { if (f()) return true; ::usleep(10000); } return false; }
}  // namespace

TEST(Library, TagsOfOlderKoreanFiles) {
    prepareEncodings();
    EXPECT_EQ(readable("\xB1\xE8\xB9\xCE\xBC\xF6"), "김민수");
    EXPECT_EQ(readable("±è¹Î¼ö"), "김민수");                               // (as ffmpeg gives it)
    EXPECT_EQ(readable("\xB3\xAA\xB4\xC2 Love (\xB3\xEB\xB7\xA1)"), "나는 Love (노래)");
    EXPECT_EQ(readable("A song that is long, \xB1\xE8\xB9\xCE\xBC\xF6 \xB1\xE8"), "A song that is long, 김민수 김");
    EXPECT_EQ(readable("A song that is long, .\xB1\xE8\xB9\xCE\xBC\xF6 \xB1"), "A song that is long, .김민수 ");   // (cut at 30 bytes)
    for (const char* as_it_is : {"", "Plain", "김민수", "Motörhead", "Café", "Björk", "Sigur Rós", "Ágætis byrjun", "Für Elise", "¿Qué?", "Ärzte", "ÄÖÜ", "Êèíî",
                                 "Beyoncé & Jay‐Z", "宇多田ヒカル", "Caf\xE9", "Mot\xF6rhead"})
        EXPECT_EQ(readable(as_it_is), as_it_is);
    // A library kept from before.
    Song s, back;
    s.path = "a/b.mp3";
    s.title = "±è¹Î¼ö";
    s.artist = "Motörhead";
    ASSERT_TRUE(parseSong(songLine(s), back));
    EXPECT_EQ(back.title, "김민수");
    EXPECT_EQ(back.artist, "Motörhead");
    EXPECT_EQ(back.path, "a/b.mp3");
}

TEST(Library, TagsReadFromAFile) {
    prepareEncodings();
    const Folder f;
    f.wav("a.wav", 0, 44100);
    // (An MP3's oldest kind of tag, at the end of a sound that's silent.)
    std::ofstream out(f.path + "/old.mp3", std::ios::binary);
    std::string frame("\xFF\xFB\x90\x00", 4);
    frame.resize(417, '\0');
    for (int i = 0; i < 60; ++i) out.write(frame.data(), static_cast<std::streamsize>(frame.size()));
    std::string tag = "TAG";
    for (const std::string text : {"\xB1\xE8\xB9\xCE\xBC\xF6", "\xB0\xA1\xBC\xF6", "Caf\xE9"}) { std::string t = text; t.resize(30, '\0'); tag += t; }
    tag.resize(128, '\0');
    out.write(tag.data(), 128);
    out.close();
    Song s;
    s.path = "old.mp3";
    const UniqueFd fd(::open((f.path + "/old.mp3").c_str(), O_RDONLY));
    ASSERT_TRUE(readTags(fd.get(), s));
    EXPECT_EQ(s.title, "김민수");
    EXPECT_EQ(s.artist, "가수");
}

TEST(Queue, GoesOnAndAround) {
    Queue q(1);
    q.set(letters("abc"), 1);
    EXPECT_EQ(q.song()->title, "b");
    EXPECT_EQ(q.next(true), 2u);
    EXPECT_EQ(q.previous(), 0u);
    q.go(2);
    EXPECT_FALSE(q.next(true));
    q.setRepeat(Repeat::All);
    EXPECT_EQ(q.next(true), 0u);
    q.setRepeat(Repeat::One);
    EXPECT_EQ(q.next(true), 2u);
    EXPECT_EQ(q.next(false), 0u);   // asked for: on
}

TEST(Queue, ShuffleKeepsWhatPlaysAndGivesTheOrderBack) {
    Queue q(7);
    q.set(letters("abcdefghij"), 2);
    q.setShuffled(true);
    EXPECT_EQ(q.song()->title, "c");
    EXPECT_EQ(order(q).substr(0, 3), "abc");        // what was heard stays
    EXPECT_NE(order(q), "abcdefghij");
    EXPECT_EQ(sorted(order(q)), "abcdefghij");
    q.go(5);
    const std::string playing = q.song()->title;
    q.setShuffled(false);
    EXPECT_EQ(order(q), "abcdefghij");
    EXPECT_EQ(q.song()->title, playing);
    // Chosen while it's shuffled: that one first, and all the others to come.
    q.setShuffled(true);
    q.set(letters("klmno"), 3);
    EXPECT_EQ(*q.current(), 0u);
    EXPECT_EQ(q.song()->title, "n");
    EXPECT_EQ(sorted(order(q)), "klmno");
    q.setShuffled(false);
    EXPECT_EQ(order(q), "klmno");
}

TEST(Queue, MovesAddsAndRemoves) {
    Queue q(1);
    q.set(letters("abcde"), 2);
    q.move(0, 4);
    EXPECT_EQ(order(q), "bcdea");
    EXPECT_EQ(q.song()->title, "c");
    q.move(4, 0);
    EXPECT_EQ(order(q), "abcde");
    EXPECT_EQ(q.song()->title, "c");
    q.move(2, 3);
    EXPECT_EQ(order(q), "abdce");
    EXPECT_EQ(q.song()->title, "c");
    q.playNext(letters("xy"));
    EXPECT_EQ(order(q), "abdcxye");
    q.setShuffled(true);
    q.setShuffled(false);
    EXPECT_EQ(order(q), "abdcxye");                 // the order it was given by hand
    EXPECT_FALSE(q.remove(0));
    EXPECT_EQ(q.song()->title, "c");
    EXPECT_TRUE(q.remove(2));
    EXPECT_EQ(q.song()->title, "x");
    q.removeIf([](const Song& s) { return s.title != "e"; });
    EXPECT_EQ(order(q), "e");
    EXPECT_TRUE(q.remove(0));
    EXPECT_FALSE(q.current());
    q.playNext(letters("z"));
    EXPECT_EQ(q.song()->title, "z");
}

TEST(Library, KeepsASongAndReadsItBack) {
    Song s = song("A\\B\tC\nD", "가수", "앨범", 3);
    s.disc = 2; s.ms = 123456; s.size = 1LL << 40; s.mtime = 1700000000; s.album_artist = "x";
    Song t;
    ASSERT_TRUE(parseSong(songLine(s), t));
    EXPECT_EQ(t.title, s.title);
    EXPECT_EQ(t.artist, s.artist);
    EXPECT_EQ(t.size, s.size);
    EXPECT_EQ(t.mtime, s.mtime);
    EXPECT_EQ(t.ms, s.ms);
    EXPECT_EQ(songLine(s).find('\n'), std::string::npos);
    for (const char* bad : {"", "\t\t\t\t\t\t\t\t\t", "a\tb", "a\tb\tc\td\te\tx\t0\t0\t0\t0"}) EXPECT_FALSE(parseSong(bad, t)) << bad;
}

TEST(Library, AlbumsAndArtists) {
    std::vector<Song> all{song("Ten", "The Cure", "Wish", 10), song("Two", "The Cure", "Wish", 2), song("Solo", "Björk"),
                          song("Hit", "ABBA", "Greatest Hits", 1), song("Hit", "Queen", "Greatest Hits", 1), song("노래", "가수", "앨범", 1)};
    all[3].path = "ABBA/Greatest Hits/1.mp3";
    all[4].path = "Queen/Greatest Hits/1.mp3";
    all.push_back(song("Guest", "The Cure & Friend", "Wish", 3));
    all.back().album_artist = "The Cure";
    all[0].album_artist = all[1].album_artist = "THE CURE";
    const auto al = albums(all);
    ASSERT_EQ(al.size(), 4u);                       // two Greatest Hits, one Wish
    EXPECT_EQ(al[0].name, "Greatest Hits");
    EXPECT_EQ(al[1].name, "Greatest Hits");
    EXPECT_EQ(al[2].name, "Wish");
    ASSERT_EQ(al[2].songs.size(), 3u);
    EXPECT_EQ(all[al[2].songs[0]].title, "Two");
    EXPECT_EQ(all[al[2].songs[2]].title, "Ten");
    const auto ar = artists(all);
    ASSERT_EQ(ar.size(), 5u);
    EXPECT_EQ(ar[0].name, "ABBA");
    EXPECT_EQ(ar[1].name, "Björk");
    EXPECT_EQ(ar[2].songs.size(), 3u);              // under C
    EXPECT_TRUE(matches(all[2], "BJÖRK solo"));
    EXPECT_FALSE(matches(all[2], "björk wish"));
    EXPECT_TRUE(matches(all[5], "앨범 노"));
    EXPECT_TRUE(matches(all[5], "  "));
}

TEST(Library, AnAlbumOfTwoDiscsIsOne) {
    std::vector<Song> all;
    for (const char* in : {"Pink Floyd/The Wall/CD1/a.mp3", "Pink Floyd/The Wall/CD 2/b.mp3", "Pink Floyd/The Wall/disc-03/c.mp3"}) {
        all.push_back(song("S", "Pink Floyd", "The Wall", 1));
        all.back().path = in;
        all.back().disc = static_cast<uint32_t>(all.size());
    }
    ASSERT_EQ(albums(all).size(), 1u);
    EXPECT_EQ(albums(all)[0].songs, (std::vector<size_t>{0, 1, 2}));
    // Not said in the songs: as the folders say.
    for (auto& s : all) s.disc = 0;
    all[0].track = 2;
    std::swap(all[1].path, all[2].path);
    EXPECT_EQ(albums(all)[0].songs, (std::vector<size_t>{0, 2, 1}));
    all[1].path = "Pink Floyd/The Wall/Live/b.mp3";                 // (no disc of it)
    all[2].path = "Pink Floyd/The Wall/CD Extra/c.mp3";
    EXPECT_EQ(albums(all).size(), 3u);
}

TEST(Library, FoundWhateverTheCaseInAnyLetters) {
    EXPECT_TRUE(matches(song("Łódź", "ŽIŽEK"), "łódź žižek"));
    EXPECT_TRUE(matches(song("Việt Nam", "ĐẶNG"), "VIỆT đặng"));
}

TEST(Library, TheCoverOfAFolder) {
    EXPECT_EQ(coverAmong({"a.mp3", "back.jpg", "Folder.JPG", "x.png"}), "Folder.JPG");
    EXPECT_EQ(coverAmong({"Folder.jpg", "cover.png"}), "cover.png");
    EXPECT_EQ(coverAmong({"scan.jpeg"}), "scan.jpeg");
    EXPECT_EQ(coverAmong({"a.mp3"}), "");
}

TEST(Library, ScansTagsOnce) {
    const Folder d;
    std::filesystem::create_directories(d.path + "/One");
    d.wav("One/song.wav", 0, 44100);
    std::ofstream(d.path + "/One/broken.mp3") << "not music at all";
    std::ofstream(d.path + "/note.txt") << "x";
    const UniqueFd f(::open(d.path.c_str(), O_RDONLY | O_DIRECTORY));
    const std::atomic<bool> stop{false};
    auto all = scan(f.get(), {}, stop);
    ASSERT_EQ(all.size(), 1u);
    EXPECT_EQ(all[0].path, "One/song.wav");
    EXPECT_EQ(all[0].title, "song");
    EXPECT_NEAR(all[0].ms, 1000, 2);
    all[0].title = "As it was read";                // it hasn't changed: it isn't read again
    auto again = scan(f.get(), all, stop);
    ASSERT_EQ(again.size(), 1u);
    EXPECT_EQ(again[0].title, "As it was read");
    d.wav("One/song.wav", 0, 88200);
    again = scan(f.get(), all, stop);
    EXPECT_EQ(again[0].title, "song");
}

TEST(Player, NothingBetweenTwoSongs) {
    const Folder d;
    d.wav("a.wav", 0, 10000);
    d.wav("b.wav", 10000, 12345);
    std::mutex m;
    std::vector<int16_t> heard;
    std::atomic<int> nexts{0}, ends{0};
    Player p([&](const int16_t* pcm, size_t n) { std::lock_guard lk(m); heard.insert(heard.end(), pcm, pcm + n * 2); });
    p.on_next = [&](uint64_t id) { if (id == 2) ++nexts; };
    p.on_end = [&] { ++ends; };
    p.setVolume(100);
    p.play(d.track("a.wav", 1), 0, false);
    p.setNext(d.track("b.wav", 2));
    ::usleep(50000);
    { std::lock_guard lk(m); EXPECT_TRUE(heard.empty()); }
    p.setPlaying(true);
    ASSERT_TRUE(soon([&] { return ends.load() == 1; }));
    EXPECT_EQ(nexts.load(), 1);
    ASSERT_EQ(heard.size(), 22345u * 2);
    for (size_t i = 0; i < 22345; ++i) ASSERT_EQ(heard[i * 2], static_cast<int16_t>(i)) << i;
    EXPECT_FALSE(p.playing());
}

TEST(Player, SeeksAndSaysWhatItCant) {
    const Folder d;
    d.wav("a.wav", 0, 29000);
    std::ofstream(d.path + "/bad.mp3") << "no";
    std::mutex m;
    std::vector<int16_t> heard;
    std::atomic<int> ends{0};
    std::atomic<uint64_t> failed{0};
    Player p([&](const int16_t* pcm, size_t n) { std::lock_guard lk(m); heard.insert(heard.end(), pcm, pcm + n * 2); });
    p.on_end = [&] { ++ends; };
    p.on_failed = [&](uint64_t id) { failed = id; };
    p.setVolume(100);
    p.play(d.track("a.wav", 1), 500, true);
    ASSERT_TRUE(soon([&] { return ends.load() == 1; }));
    ASSERT_FALSE(heard.empty());
    EXPECT_NEAR(heard[0], 22050, 4100);             // from the piece of sound half a second is in
    EXPECT_EQ(heard.back(), 28999);
    p.play(d.track("bad.mp3", 9), 0, true);
    ASSERT_TRUE(soon([&] { return failed.load() == 9; }));
    EXPECT_FALSE(p.playing());
    p.play({nullptr, "gone", 10}, 0, true);
    ASSERT_TRUE(soon([&] { return failed.load() == 10; }));
    p.play(d.track("a.wav", 1), 0, true);           // and it still plays
    ASSERT_TRUE(soon([&] { return ends.load() == 2; }));
    p.stop();
    EXPECT_EQ(p.position(), 0u);
}

// What's written isn't heard yet: it ends when it has been, and a song that comes meanwhile follows.
TEST(Player, EndsOnceItsHeard) {
    const Folder d;
    d.wav("a.wav", 0, 4000);
    d.wav("b.wav", 10000, 4000);
    using Clock = std::chrono::steady_clock;
    std::atomic<Clock::rep> last{0};
    std::atomic<int> nexts{0}, ends{0};
    const auto now = [] { return Clock::now().time_since_epoch().count(); };
    const auto since = [&] { return std::chrono::duration_cast<std::chrono::milliseconds>(Clock::duration(now() - last.load())).count(); };
    Player p([&](const int16_t*, size_t) { last = now(); }, [] {}, [&] { return static_cast<uint32_t>(std::max<long long>(0, 400 - since())); });
    std::atomic<long long> after{0};
    p.on_next = [&](uint64_t) { ++nexts; };
    p.on_end = [&] { after = since(), ++ends; };
    p.play(d.track("a.wav", 1), 0, true);
    ASSERT_TRUE(soon([&] { return ends.load() == 1; }));
    EXPECT_GE(after.load(), 390);
    last = 0;
    p.play(d.track("a.wav", 1), 0, true);
    ASSERT_TRUE(soon([&] { return last.load() != 0; }));
    ::usleep(100000);
    p.setNext(d.track("b.wav", 2));
    ASSERT_TRUE(soon([&] { return nexts.load() == 1; }));
    ASSERT_TRUE(soon([&] { return ends.load() == 2; }));
}

// A mixer of our own, as fast as it's told: what it reads is what was written, once, in order.
TEST(RingOut, AllOfItIsHeardInOrder) {
    music::RingOut out;
    auto fd = out.open();
    ASSERT_TRUE(fd);
    auto* m = static_cast<uint8_t*>(::mmap(nullptr, music::RingOut::kBytes, PROT_READ | PROT_WRITE, MAP_SHARED, fd.get(), 0));
    ASSERT_NE(m, MAP_FAILED);
    auto* h = reinterpret_cast<fbx::shared::AudioRingHeader*>(m);
    auto* ring = reinterpret_cast<int16_t*>(m + sizeof(*h));
    std::atomic<bool> stop{false};
    std::vector<int16_t> heard;
    std::thread mixer([&] {
        for (uint64_t at = 0; !stop; at += 512) {
            for (size_t i = 0; i < 512; ++i) {
                int16_t& s = ring[(at + i) % music::RingOut::kSamples];
                if (s) heard.push_back(std::exchange(s, 0));
            }
            __atomic_store_n(&h->played_samples, at + 512, __ATOMIC_RELEASE);
            ::usleep(1000);
        }
    });
    std::vector<int16_t> said(120'000);
    for (size_t i = 0; i < said.size(); ++i) said[i] = static_cast<int16_t>(i % 30'000 + 1);
    for (size_t at = 0; at < said.size(); at += 2000) out.write(&said[at], 1000);
    EXPECT_GT(out.waitingMs(), 0u);
    for (int i = 0; i < 500 && out.waitingMs() > 0; ++i) ::usleep(2000);
    ::usleep(20'000);
    stop = true;
    mixer.join();
    EXPECT_EQ(heard, said);
    // Nobody plays it any more: time goes on.
    const auto t = std::chrono::steady_clock::now();
    for (int i = 0; i < 20; ++i) out.write(said.data(), 4410);
    const double s = std::chrono::duration<double>(std::chrono::steady_clock::now() - t).count();
    EXPECT_GT(s, 1.0);
    EXPECT_LT(s, 3.5);
    ::munmap(m, music::RingOut::kBytes);
}
