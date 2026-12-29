#include <dlfcn.h>
#include <doctest/doctest.h>
#include <mpv/client.h>
#include <mpv/stream_cb.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <cstdlib>
#include <fstream>
#include <iterator>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include "player/engine.hpp"

using namespace playfin;

namespace {

const std::string kClip = std::string(PLAYFIN_TEST_FIXTURES) + "/media/clip.mp4";
const std::string kSquare = std::string(PLAYFIN_TEST_FIXTURES) + "/media/square.mp4";
const std::string kNarrow = std::string(PLAYFIN_TEST_FIXTURES) + "/media/narrow.mp4";
const std::string kSubtitle = std::string(PLAYFIN_TEST_FIXTURES) + "/media/one.vtt";

// The console's mpv has no zimg and converts its pictures with swscale; this one would use zimg.
bool gWithoutZimg = false;
mpv_handle* gMpv = nullptr;  // the last engine's

// What the last engine gave mpv to open its USB files, to call it in the order mpv may.
mpv_stream_cb_open_ro_fn gUsbOpen = nullptr;
void* gUsbUser = nullptr;

// The main loop of a test: waits for the engine's wake-ups, renders, collects events.
class Pump {
public:
    Pump() {
        player::EngineOptions options;
        options.audioOutput = "null";
        engine = player::Engine::create(options, [this] {
            std::lock_guard<std::mutex> lock(mutex_);
            woken_ = true;
            wake_.notify_one();
        });
    }

    // Runs until `done` returns true or `ms` elapse; false on timeout.
    template <typename Done>
    bool until(int ms, Done done) {
        const auto end = std::chrono::steady_clock::now() + std::chrono::milliseconds(ms);
        while (std::chrono::steady_clock::now() < end) {
            {
                std::unique_lock<std::mutex> lock(mutex_);
                wake_.wait_for(lock, std::chrono::milliseconds(20), [this] { return woken_; });
                woken_ = false;
            }
            for (player::EngineEvent event : engine->drainEvents()) {
                events.push_back(event);
            }
            engine->renderIfDue(frame);
            if (done()) {
                return true;
            }
        }
        return false;
    }

    bool saw(player::EngineEvent event) const {
        for (player::EngineEvent e : events) {
            if (e == event) {
                return true;
            }
        }
        return false;
    }

    std::unique_ptr<player::Engine> engine;
    player::VideoFrame frame;
    std::vector<player::EngineEvent> events;

private:
    std::mutex mutex_;
    std::condition_variable wake_;
    bool woken_ = false;
};

}  // namespace

// The engine's call comes here first (the program's own function goes before the library's): the one moment when an
// option can be given to its mpv.
extern "C" int mpv_initialize(mpv_handle* mpv) {
    gMpv = mpv;
    mpv_set_option_string(mpv, "ao", "null");  // the tests make no sound, whatever player they open
    if (gWithoutZimg) {
        mpv_set_option_string(mpv, "sws-allow-zimg", "no");
    }
    static const auto real = reinterpret_cast<int (*)(mpv_handle*)>(dlsym(RTLD_NEXT, "mpv_initialize"));
    return real != nullptr ? real(mpv) : MPV_ERROR_UNINITIALIZED;
}

extern "C" int mpv_stream_cb_add_ro(mpv_handle* mpv, const char* protocol, void* user, mpv_stream_cb_open_ro_fn open) {
    gUsbOpen = open;
    gUsbUser = user;
    static const auto real = reinterpret_cast<decltype(&mpv_stream_cb_add_ro)>(dlsym(RTLD_NEXT, "mpv_stream_cb_add_ro"));
    return real != nullptr ? real(mpv, protocol, user, open) : MPV_ERROR_UNINITIALIZED;
}

// What the last engine's mpv says of itself, for the tests of the player's screen (-1: nothing).
double mpvNumber(const char* property);
double mpvNumber(const char* property) {
    double value = 0;
    return mpv_get_property(gMpv, property, MPV_FORMAT_DOUBLE, &value) >= 0 ? value : -1;
}
bool mpvPaused();
bool mpvPaused() {
    int paused = 0;
    return mpv_get_property(gMpv, "pause", MPV_FORMAT_FLAG, &paused) >= 0 && paused != 0;
}

TEST_CASE("the engine renders frames of a local clip") {
    Pump pump;
    REQUIRE(pump.engine != nullptr);
    pump.engine->load(kClip, 0);
    REQUIRE(pump.until(8000, [&] { return pump.saw(player::EngineEvent::FirstFrame) && pump.frame.serial > 0; }));
    CHECK(pump.frame.width == 320);
    CHECK(pump.frame.height == 180);
    REQUIRE(pump.frame.pixels.size() >= 320u * 180u * 4u);
    // on 64 bytes, as its rows: mpv draws straight into it, nothing is copied
    CHECK(reinterpret_cast<std::uintptr_t>(pump.frame.pixels.data()) % 64 == 0);
    bool lit = false;
    for (int y = 0; y < 16; ++y) {
        for (int x = 0; x < 16 * 4; ++x) {
            lit = lit || pump.frame.pixels[static_cast<std::size_t>(y * 320 * 4 + x)] != 0;
        }
    }
    CHECK(lit);
}

TEST_CASE("the engine seeks and pauses") {
    Pump pump;
    REQUIRE(pump.engine != nullptr);
    pump.engine->load(kClip, 0);
    REQUIRE(pump.until(8000, [&] { return pump.saw(player::EngineEvent::FirstFrame); }));
    pump.events.clear();
    pump.engine->seekTo(2.0);
    REQUIRE(pump.until(5000, [&] { return pump.saw(player::EngineEvent::Seeked); }));
    CHECK(pump.engine->state().position >= 1.9);
    pump.engine->setPaused(true);
    pump.until(300, [] { return false; });
    CHECK(pump.engine->state().paused);
}

TEST_CASE("the engine reports the end of the file") {
    Pump pump;
    REQUIRE(pump.engine != nullptr);
    pump.engine->load(kClip, 3.5);
    CHECK(pump.until(8000, [&] { return pump.saw(player::EngineEvent::EndOfFile); }));
}

TEST_CASE("the end of a file is not taken for the end of the one opened after it") {
    Pump pump;
    REQUIRE(pump.engine != nullptr);
    pump.engine->load(kClip, 3.9);
    REQUIRE(pump.until(8000, [&] { return pump.saw(player::EngineEvent::FirstFrame); }));
    for (int i = 0; i < 30; ++i) {  // it ends with nobody looking at what mpv says
        pump.engine->renderIfDue(pump.frame);
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    pump.events.clear();
    pump.engine->load(kClip, 0);
    REQUIRE(pump.until(8000, [&] { return pump.saw(player::EngineEvent::FirstFrame); }));
    CHECK_FALSE(pump.saw(player::EngineEvent::EndOfFile));
    CHECK(pump.events.front() == player::EngineEvent::FileLoaded);
}

TEST_CASE("the engine says whether a file is open and a jump waits; stopped, it keeps the pause and the speed") {
    Pump pump;
    REQUIRE(pump.engine != nullptr);
    CHECK_FALSE(pump.engine->state().open);
    pump.engine->load(kClip, 1);
    REQUIRE(pump.until(8000, [&] { return pump.saw(player::EngineEvent::FirstFrame); }));
    CHECK(pump.engine->state().open);
    REQUIRE(pump.until(2000, [&] { return !pump.engine->state().seeking; }));
    pump.engine->setPaused(true);
    pump.engine->setSpeed(1.5);
    pump.engine->seekTo(2);
    bool sought = false;
    CHECK(pump.until(4000, [&] {
        const bool seeking = pump.engine->state().seeking;
        const bool over = sought && !seeking;
        sought = sought || seeking || pump.engine->state().position > 1.9;
        return over;
    }));
    pump.events.clear();
    pump.engine->stop();
    CHECK(pump.until(2000, [&] { return !pump.engine->state().open; }));
    CHECK(pump.events.empty());  // neither an end nor an error
    CHECK(pump.engine->state().position == 0);
    CHECK(pump.engine->state().paused);
    CHECK(pump.engine->speed() == doctest::Approx(1.5));
    pump.engine->load(kClip, 0);
    CHECK(pump.until(8000, [&] { return pump.engine->state().open; }));
}

TEST_CASE("a missing file is an engine error, not a crash") {
    Pump pump;
    REQUIRE(pump.engine != nullptr);
    pump.engine->load("/nonexistent/playfin.mp4", 0);
    CHECK(pump.until(5000, [&] { return pump.saw(player::EngineEvent::Error); }));
}

TEST_CASE("an external subtitle file is added to the engine") {
    Pump pump;
    REQUIRE(pump.engine != nullptr);
    pump.engine->load(kClip, 0);
    REQUIRE(pump.until(8000, [&] { return pump.saw(player::EngineEvent::FileLoaded); }));
    pump.engine->addSubtitle(kSubtitle, true);
    pump.until(500, [] { return false; });
    CHECK(pump.engine->state().subtitleTrack > 0);
    CHECK_FALSE(pump.saw(player::EngineEvent::Error));
}

TEST_CASE("rendering never waits for the picture's display time") {
    Pump pump;
    REQUIRE(pump.engine != nullptr);
    pump.engine->load(kClip, 0);
    REQUIRE(pump.until(8000, [&] { return pump.saw(player::EngineEvent::FirstFrame); }));
    double slowest = 0;
    const std::uint64_t first = pump.frame.serial;
    pump.until(1500, [&] {
        slowest = std::max(slowest, pump.engine->stats().renderMs);
        return false;
    });
    CHECK(pump.frame.serial > first + 10);  // it keeps playing
    CHECK(slowest < 30.0);  // a 25 fps picture would block up to 40 ms (a busy CI runner under ASan: up to 18 ms)
}

TEST_CASE("the player never runs scripts or configuration, nor follows a file to other files or fonts") {
    const auto options = playfin::player::hardeningOptions();
    const auto has = [&](const char* name, const char* value) {
        for (const auto& option : options) {
            if (std::string(option.first) == name) {
                return std::string(option.second) == value;
            }
        }
        return false;
    };
    CHECK(has("config", "no"));
    CHECK(has("load-scripts", "no"));
    CHECK(has("ytdl", "no"));
    CHECK(has("input-default-bindings", "no"));
    CHECK(has("embeddedfonts", "no"));  // fonts attached to a file never reach FreeType
    CHECK(has("access-references", "no"));
    CHECK(has("load-unsafe-playlists", "no"));
}

TEST_CASE("references are followed for an HLS playlist over http(s) only") {
    CHECK(playfin::player::followsReferences("http://192.168.1.2:8098/ch1/index.m3u8"));
    CHECK(playfin::player::followsReferences("https://h:8920/videos/x/master.m3u8?DeviceId=a&b=c"));
    CHECK(playfin::player::followsReferences("https://iptv.example/live/1.M3U8#x"));
    CHECK_FALSE(playfin::player::followsReferences("/data/Playfin/downloads/a.m3u8"));  // a local file
    CHECK_FALSE(playfin::player::followsReferences("file:///tmp/list.m3u8"));
    CHECK_FALSE(playfin::player::followsReferences("https://h:8920/Videos/x/stream?static=true"));
    CHECK_FALSE(playfin::player::followsReferences("https://h:8920/x.m3u8.mp4"));
    CHECK_FALSE(playfin::player::followsReferences("https://h/m3u8"));
}

TEST_CASE("a hardening option this mpv does not know is a warning, except ytdl (built without Lua)") {
    CHECK(playfin::player::optionMayBeMissing("ytdl"));
    for (const auto& option : playfin::player::hardeningOptions()) {
        if (std::string(option.first) != "ytdl") {
            CHECK_FALSE(playfin::player::optionMayBeMissing(option.first));
        }
    }
}

TEST_CASE("the engine plays faster at a higher speed, within 0.5 to 2") {
    Pump pump;
    REQUIRE(pump.engine != nullptr);
    pump.engine->load(kClip, 0);
    REQUIRE(pump.until(8000, [&] { return pump.saw(player::EngineEvent::FirstFrame); }));
    pump.engine->setSpeed(2.0);
    CHECK(pump.engine->speed() == doctest::Approx(2.0));
    const double from = pump.engine->state().position;
    const auto start = std::chrono::steady_clock::now();
    pump.until(800, [] { return false; });
    const double wall = std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count();
    const double advanced = pump.engine->state().position - from;
    CHECK(advanced / wall > 1.4);  // about 2 (sanitizer builds are slower to start)
    pump.engine->setSpeed(3.0);
    CHECK(pump.engine->speed() == doctest::Approx(2.0));
    pump.engine->setSpeed(0.1);
    CHECK(pump.engine->speed() == doctest::Approx(0.5));
}

namespace {
// the clip with "Bonjour" at 1 s: how many pixels of the bottom third differ from the same picture without it
int subtitlePixels(const player::EngineOptions& base) {
    const auto frameAt = [](player::EngineOptions options, bool withSubtitle) {
        options.audioOutput = "null";
        auto engine = player::Engine::create(options, [] {});
        REQUIRE(engine != nullptr);
        engine->load(kClip, 1.0);
        player::VideoFrame frame;
        const auto end = std::chrono::steady_clock::now() + std::chrono::seconds(8);
        bool added = false;
        while (std::chrono::steady_clock::now() < end) {
            for (player::EngineEvent e : engine->drainEvents()) {
                if (e == player::EngineEvent::FileLoaded && withSubtitle && !added) {
                    engine->addSubtitle(kSubtitle, true);
                    added = true;
                }
            }
            engine->setPaused(true);
            engine->renderIfDue(frame);
            std::this_thread::sleep_for(std::chrono::milliseconds(20));
        }
        return frame;
    };
    const player::VideoFrame plain = frameAt(base, false);
    const player::VideoFrame shown = frameAt(base, true);
    REQUIRE(plain.pixels.size() == shown.pixels.size());
    int changed = 0;
    for (int y = plain.height * 2 / 3; y < plain.height; ++y) {
        for (int x = 0; x < plain.width; ++x) {
            const std::size_t at = (static_cast<std::size_t>(y) * static_cast<std::size_t>(plain.width) + static_cast<std::size_t>(x)) * 4;
            int d = 0;
            for (int c = 0; c < 3; ++c) {
                d += std::abs(int(plain.pixels[at + static_cast<std::size_t>(c)]) - int(shown.pixels[at + static_cast<std::size_t>(c)]));
            }
            changed += d > 30 ? 1 : 0;
        }
    }
    return changed;
}
}  // namespace

TEST_CASE("subtitles: larger with a bigger scale, and a box behind them when asked") {
    player::EngineOptions options;
    options.fontsDir = std::string(PLAYFIN_SOURCE_DIR) + "/resources/fonts";
    const int normal = subtitlePixels(options);
    MESSAGE("normal " << normal);
    REQUIRE(normal > 50);
    options.subtitleScale = 1.5;
    const int large = subtitlePixels(options);
    MESSAGE("large " << large);
    CHECK(large > normal * 3 / 2);
    options.subtitleScale = 1.0;
    options.subtitleBackground = true;
    const int boxed = subtitlePixels(options);
    MESSAGE("boxed " << boxed);
    CHECK(boxed > normal * 2);
}

TEST_CASE("a picture whose rows are not on 64 bytes (270 px wide) is drawn and packed into the frame") {
    Pump pump;
    REQUIRE(pump.engine != nullptr);
    pump.engine->load(kSquare, 0);
    REQUIRE(pump.until(8000, [&] { return pump.saw(player::EngineEvent::FirstFrame) && pump.frame.serial > 2; }));
    REQUIRE(pump.frame.width == 270);
    REQUIRE(pump.frame.height == 270);
    CHECK(pump.frame.pixels.size() == 270u * 270u * 4u);
    // testsrc2 is not one flat colour: rows packed at the wrong offset would make the left column shift
    std::size_t differing = 0;
    for (std::size_t i = 4; i < pump.frame.pixels.size(); i += 4) {
        differing += pump.frame.pixels[i] != pump.frame.pixels[0] ? 1 : 0;
    }
    CHECK(differing > 1000);
    // the first pixel of each row matches the left edge of the picture above it (no diagonal drift)
    int drift = 0;
    for (int y = 1; y < 270; ++y) {
        const auto* row = &pump.frame.pixels[static_cast<std::size_t>(y) * 270 * 4];
        const auto* above = &pump.frame.pixels[static_cast<std::size_t>(y - 1) * 270 * 4];
        drift += std::abs(int(row[0]) - int(above[0])) > 40 ? 1 : 0;
    }
    CHECK(drift < 20);
}

TEST_CASE("drawing writes nothing past the end of the picture (152 px wide: rows on 32 bytes, not on 64)") {
    gWithoutZimg = true;
    Pump pump;
    gWithoutZimg = false;
    REQUIRE(pump.engine != nullptr);
    constexpr std::size_t kPicture = 152u * 100u * 4u;
    constexpr std::size_t kAfter = 256;
    constexpr std::uint8_t kMark = 0x5A;
    // the frame's memory goes on past the picture, marked
    pump.frame.pixels.assign(kPicture + kAfter, kMark);
    const std::uint8_t* memory = pump.frame.pixels.data();
    pump.engine->load(kNarrow, 0);
    REQUIRE(pump.until(8000, [&] { return pump.saw(player::EngineEvent::FirstFrame) && pump.frame.serial > 2; }));
    REQUIRE(pump.frame.width == 152);
    REQUIRE(pump.frame.height == 100);
    REQUIRE(pump.frame.pixels.size() == kPicture);
    REQUIRE(pump.frame.pixels.data() == memory);
    std::size_t written = 0;
    for (std::size_t i = 0; i < kAfter; ++i) {
        written += memory[kPicture + i] != kMark ? 1 : 0;
    }
    CHECK(written == 0);
}

namespace {

// A file of a USB drive whose bytes stop coming on the way: it tells what was done to it.
struct UsbLife {
    std::atomic<int> opened{0};
    std::atomic<int> cancelled{0};
    std::atomic<int> gone{0};
};
class StalledReader : public player::StreamReader {
public:
    StalledReader(std::shared_ptr<UsbLife> life, std::string bytes, std::size_t coming)
        : life_(std::move(life)), bytes_(std::move(bytes)), coming_(coming) {
        ++life_->opened;
    }
    ~StalledReader() override { ++life_->gone; }
    long long size() override { return static_cast<long long>(bytes_.size()); }
    long long read(char* buffer, std::size_t size) override {
        while (at_ >= coming_ && !stop_) {
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
        if (stop_) {
            return -1;
        }
        const std::size_t count = std::min(size, coming_ - at_);
        std::copy_n(bytes_.data() + at_, count, buffer);
        at_ += count;
        return static_cast<long long>(count);
    }
    bool seek(long long offset) override {
        at_ = static_cast<std::size_t>(offset);
        return true;
    }
    void cancel() override {
        stop_ = true;
        ++life_->cancelled;
    }

private:
    std::shared_ptr<UsbLife> life_;
    std::string bytes_;
    std::size_t coming_;
    std::size_t at_ = 0;
    std::atomic<bool> stop_{false};
};

std::string clipBytes() {
    std::ifstream in(kClip, std::ios::binary);
    return {std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>()};
}

}  // namespace

TEST_CASE("a USB file closed by mpv is given back at once, and may still be cancelled after") {
    const auto life = std::make_shared<UsbLife>();
    player::EngineOptions options;
    options.audioOutput = "null";
    options.usb = [life](const std::string&) { return std::make_unique<StalledReader>(life, "film", 0); };
    gUsbOpen = nullptr;
    auto engine = player::Engine::create(options, [] {});
    REQUIRE(engine != nullptr);
    REQUIRE(gUsbOpen != nullptr);
    char address[] = "pfusb:///mnt/usb0/film.mkv";
    mpv_stream_cb_info info{};
    REQUIRE(gUsbOpen(gUsbUser, address, &info) == 0);
    info.cancel_fn(info.cookie);
    CHECK(life->cancelled == 1);
    info.close_fn(info.cookie);
    CHECK(life->gone == 1);  // its connection to the drive does not wait for the player's end
    info.cancel_fn(info.cookie);  // mpv takes its cancel callback away only after close_fn
    CHECK(life->cancelled == 1);
    engine.reset();
    CHECK(life->gone == 1);
}

TEST_CASE("closing the player while a USB file is waited for gives it back") {
    const std::string clip = clipBytes();
    REQUIRE(clip.size() > 100000);
    for (int i = 0; i < 10; ++i) {
        const auto life = std::make_shared<UsbLife>();
        player::EngineOptions options;
        options.audioOutput = "null";
        // the beginning only while it opens, or enough to play first
        const std::size_t coming = i % 2 == 0 ? 0 : clip.size() / 2;
        options.usb = [&](const std::string&) { return std::make_unique<StalledReader>(life, clip, coming); };
        auto engine = player::Engine::create(options, [] {});
        REQUIRE(engine != nullptr);
        engine->load("pfusb:///mnt/usb0/film.mp4", 0);
        for (int ms = 0; ms < 8000 && life->opened == 0; ++ms) {
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
        REQUIRE(life->opened > 0);
        std::this_thread::sleep_for(std::chrono::milliseconds(60));
        engine.reset();
        CHECK(life->gone == life->opened);
    }
}

namespace {

bool isColour(const player::VideoFrame& frame, int x, int y, int r, int g, int b) {
    const std::uint8_t* pixel = &frame.pixels[static_cast<std::size_t>(y * frame.width + x) * 4];
    CAPTURE(x);
    CAPTURE(y);
    CAPTURE(int(pixel[0]));
    CAPTURE(int(pixel[1]));
    CAPTURE(int(pixel[2]));
    const bool same = std::abs(pixel[0] - r) < 24 && std::abs(pixel[1] - g) < 24 && std::abs(pixel[2] - b) < 24;
    CHECK(same);
    return same;
}

// The very first picture is upright already: the turn is known before anything is decoded.
void checkUpright(Pump& pump, const char* file) {
    REQUIRE(pump.engine != nullptr);
    const std::uint64_t before = pump.frame.serial;
    pump.engine->load(std::string(PLAYFIN_TEST_FIXTURES) + "/media/" + file, 0);
    REQUIRE(pump.until(8000, [&] { return pump.frame.serial > before; }));
    REQUIRE(pump.frame.width == 72);
    REQUIRE(pump.frame.height == 128);
    isColour(pump.frame, 8, 8, 255, 0, 0);
    isColour(pump.frame, 63, 8, 0, 255, 0);
    isColour(pump.frame, 8, 119, 0, 0, 255);
    isColour(pump.frame, 63, 119, 255, 255, 255);
    // Not needed here, but on the console: without it, its FFmpeg and mpv turn the picture back and end the app.
    char* filters = mpv_get_property_string(gMpv, "vf");
    REQUIRE(filters != nullptr);
    const std::string chain = filters;
    mpv_free(filters);
    CAPTURE(chain);
    const std::string last = "format=rotate=0";
    REQUIRE(chain.size() > last.size());
    CHECK(chain.compare(chain.size() - last.size(), last.size(), last) == 0);
}

}  // namespace

TEST_CASE("a video its file says to turn by 90 degrees (a phone held upright) shows upright") {
    Pump pump;
    checkUpright(pump, "turned90.mp4");
}

TEST_CASE("a video its file says to turn by 180 degrees shows upright") {
    Pump pump;
    checkUpright(pump, "turned180.mp4");
}

TEST_CASE("a video its file says to turn by 270 degrees shows upright, and the next one is not turned") {
    Pump pump;
    checkUpright(pump, "turned270.mp4");
    pump.engine->load(kClip, 0);  // 320x180
    CHECK(pump.until(8000, [&] { return pump.frame.width != 72; }));
    CHECK(pump.frame.width == 320);
    CHECK(pump.frame.height == 180);
}

TEST_CASE("of two videos in a file, it is the one played that says whether to turn") {
    Pump pump;
    checkUpright(pump, "second_turned.mp4");
    pump.engine->load(std::string(PLAYFIN_TEST_FIXTURES) + "/media/second_plain.mp4", 0);  // shown as stored: 128x72
    CHECK(pump.until(8000, [&] { return pump.frame.width != 72; }));
    CHECK(pump.frame.width == 128);
    CHECK(pump.frame.height == 72);
}

TEST_CASE("the player closed before it has looked at anything mpv said ends at once") {
    for (const int waited : {0, 5, 200}) {
        Pump pump;
        REQUIRE(pump.engine != nullptr);
        pump.engine->load(kClip, 0);
        std::this_thread::sleep_for(std::chrono::milliseconds(waited));
        const auto start = std::chrono::steady_clock::now();
        pump.engine.reset();
        CHECK(std::chrono::steady_clock::now() - start < std::chrono::seconds(2));
    }
}
