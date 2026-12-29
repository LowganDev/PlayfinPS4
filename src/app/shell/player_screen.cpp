#include <algorithm>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include "app/shell/downloads.hpp"
#include "app/shell/usb.hpp"
#include "app/shell/trickplay_preview.hpp"
#include "app/shell/tv_guide.hpp"
#include "app/shell/engine_options.hpp"
#include "app/shell/format.hpp"
#include "app/shell/guide.hpp"
#include "app/shell/music_player.hpp"
#include "app/shell/screen.hpp"
#include "app/shell/screens.hpp"
#include "core/log.hpp"
#include "platform/platform.hpp"
#include "player/engine.hpp"
#include "player/profile.hpp"
#include "player/seek.hpp"
#include "player/session.hpp"
#include "player/tracks.hpp"
#include "player/trickplay.hpp"
#include "ui/context.hpp"
#include "ui/i18n.hpp"
#include "ui/image_view.hpp"
#include "ui/label.hpp"
#include "ui/theme.hpp"
#include "ui/video_source.hpp"
#include "ui/widgets.hpp"

namespace playfin::app {

namespace {

constexpr std::int64_t kBarMs = 4000;          // the bar hides after 4 s without input
constexpr std::int64_t kHoldGapMs = 450;       // presses closer than this are one held button (first repeat: 400)
constexpr std::int64_t kStatsMs = 1000;
constexpr std::int64_t kDirectStartMs = 8000;  // a channel's own stream: no picture by then, the server's relay
constexpr std::int64_t kStallMs = 15000;       // a channel without a new picture this long is opened again
constexpr std::int64_t kWakeMs = 4000;         // after a return from rest mode, the time the network takes to come back
constexpr std::int64_t kJumpWaitMs = 500;      // a jump without its data for this long shows the spinner

jellyfin::PlayMethod playMethod(const std::string& setting) {
    if (setting == "direct") {
        return jellyfin::PlayMethod::DirectOnly;
    }
    return setting == "transcode" ? jellyfin::PlayMethod::TranscodeOnly : jellyfin::PlayMethod::Auto;
}

struct Loaded {
    core::Result<jellyfin::PlaybackInfo> info = core::makeError(core::ErrorKind::Cancelled, "");
    core::Result<player::StreamChoice> choice = core::makeError(core::ErrorKind::Cancelled, "");
};

// A channel's stream stays open on the server (and holds a tuner) until it is closed. The stream a PlaybackInfo
// opened passes from the worker to the screen here: whichever of the two finds the other gone closes it.
struct LiveHandOff {
    std::mutex mutex;
    std::vector<std::string> pending;  // opened, not taken by the screen yet
    bool screenGone = false;
};

void closeOnServer(const std::shared_ptr<const jellyfin::Client>& client, const std::string& id) {
    const auto result = client->closeLiveStream(id);
    if (!result.ok()) {
        PF_LOG_DEBUG("player: live stream not closed: %s", result.error().message.c_str());
    }
}

struct Extras {
    std::vector<jellyfin::MediaSegment> segments;
    std::optional<jellyfin::Item> previous;
    std::optional<jellyfin::Item> next;
    std::vector<jellyfin::Item> channels;  // live: the channels to change to, with their programme on now
    std::map<std::string, std::vector<jellyfin::TrickplayInfo>> trickplay;  // the server's preview pictures
    bool away = false;  // part of it got no answer
};

// over the video: on the dark stage whatever the theme (ui::DarkStage first, so its views are built on it)
class PlayerScreen : private ui::DarkStage, public ShellScreen, public ui::VideoSource {
public:
    PlayerScreen(AppSession& session, jellyfin::Item item, std::int64_t startTicks, std::string mediaSourceId,
                 double speed)
        : ShellScreen(session),
          item_(std::move(item)),
          mediaSourceId_(std::move(mediaSourceId)),
          live_(item_.type == jellyfin::ItemType::TvChannel),
          lastPosition_(static_cast<double>(startTicks) / player::kTicksPerSecond),
          speed_(item_.type == jellyfin::ItemType::TvChannel ? 1.0 : speed),
          reporter_([this](player::ReportKind kind, const jellyfin::PlaybackState& state) { send(kind, state); }) {
        focusable = true;
        buildOverlay();
        bindControls();
    }
    ~PlayerScreen() override { release(); }

    void onShow() override {
        if (ui::Application* app = ui::Application::current()) {
            app->setVideoSource(this);
        }
        if (!started_) {
            started_ = true;
            showBar();
            start();
        }
    }
    void onHide() override { release(); }
    bool onStage() const override { return true; }

    bool renderVideo() override {
        if (!engine_) {
            return false;
        }
        watchWake();  // before mpv's events: a stream the sleep killed may have ended
        for (player::EngineEvent event : engine_->drainEvents()) {
            onEngineEvent(event);
        }
        const bool fresh = engine_->renderIfDue(frame_);
        tick(fresh);
        return fresh;
    }

    platform::VideoLayer videoLayer() const override {
        platform::VideoLayer layer{frame_.pixels.empty() ? nullptr : frame_.pixels.data(), frame_.width,
                                   frame_.height, false};
        const std::string& fit = session().settings().pictureFit;
        layer.fit = fit == "fill"      ? platform::VideoFit::Fill
                    : fit == "stretch" ? platform::VideoFit::Stretch
                                       : platform::VideoFit::Fit;
        layer.scale = session().settings().pictureSize / 100.0;
        return layer;
    }

private:
    static std::int64_t now() { return static_cast<std::int64_t>(ui::context().timeMs); }

    // ---- overlay

    void buildOverlay() {
        auto* middle = add<ui::Stack>();
        middle->width = ui::SizeSpec::fill();
        middle->height = ui::SizeSpec::fill();
        middle->horizontal = ui::CrossAlign::Center;
        middle->vertical = ui::CrossAlign::Center;
        spinner_ = middle->add<ui::Spinner>();

        auto* bottom = add<ui::Box>(ui::Axis::Column);
        bottom->width = ui::SizeSpec::fill();
        bottom->height = ui::SizeSpec::fill();
        bottom->align = ui::Align::End;
        bottom->padding = {0, 96, 104, 96};  // the hints bar below the bar, on the video
        bottom->gap = ui::theme().spacingL;

        buildNextCard(*bottom);
        buildHoldPanel(*bottom);

        auto* skipRow = bottom->add<ui::Box>(ui::Axis::Row);
        skipRow->width = ui::SizeSpec::fill();
        skipRow->align = ui::Align::End;
        skip_ = skipRow->add<ui::Button>("", [this] { pressSkip(); });
        skip_->setPrimary(true);
        skip_->visible = false;

        bar_ = bottom->add<ui::Box>(ui::Axis::Column);
        bar_->width = ui::SizeSpec::fill();
        bar_->background = ui::withAlpha(ui::theme().surfaceRaised, 0xD9);
        bar_->cornerRadius = ui::theme().radius;
        bar_->padding = ui::Insets::all(ui::theme().spacingL);
        bar_->gap = ui::theme().spacingM;
        title_ = bar_->add<ui::Label>(barTitle(), ui::FontStyle{ui::theme().fontTitle, ui::FontWeight::SemiBold});
        progress_ = bar_->add<ui::ProgressBar>();
        progress_->width = ui::SizeSpec::fill();
        time_ = bar_->add<ui::Label>("", ui::FontStyle{ui::theme().fontBody, ui::FontWeight::Regular});
        time_->color = ui::theme().textSecondary;
        preview_ = add<TrickplayPreview>();  // over the bar
        preview_->setAnchor(progress_, bar_);
    }

    // L2 / R2 held: what comes after 3 s, filling up meanwhile
    void buildHoldPanel(ui::Box& bottom) {
        auto* row = bottom.add<ui::Box>(ui::Axis::Row);
        row->width = ui::SizeSpec::fill();
        row->align = ui::Align::Center;
        holdPanel_ = row->add<ui::Box>(ui::Axis::Column);
        holdPanel_->background = ui::withAlpha(ui::theme().surfaceRaised, 0xF0);
        holdPanel_->cornerRadius = ui::theme().radius;
        holdPanel_->padding = ui::Insets::all(ui::theme().spacingM);
        holdPanel_->gap = ui::theme().spacingS;
        holdPanel_->visible = false;
        holdLabel_ = holdPanel_->add<ui::Label>("", ui::FontStyle{ui::theme().fontBody, ui::FontWeight::SemiBold});
        holdProgress_ = holdPanel_->add<ui::ProgressBar>();
        holdProgress_->width = ui::SizeSpec::fixed(420);
    }

    // "Épisode suivant": its picture, its number and title, the seconds left; ✕ plays it now, ◯ cancels
    void buildNextCard(ui::Box& bottom) {
        auto* row = bottom.add<ui::Box>(ui::Axis::Row);
        row->width = ui::SizeSpec::fill();
        row->align = ui::Align::End;
        nextCard_ = row->add<ui::Box>(ui::Axis::Row);
        nextCard_->background = ui::withAlpha(ui::theme().surfaceRaised, 0xF0);
        nextCard_->cornerRadius = ui::theme().radius;
        nextCard_->padding = ui::Insets::all(ui::theme().spacingM);
        nextCard_->gap = ui::theme().spacingL;
        nextCard_->crossAlign = ui::CrossAlign::Center;
        nextCard_->focusable = true;
        nextCard_->drawsOwnFocus = true;
        nextCard_->visible = false;
        nextImage_ = nextCard_->add<ui::ImageView>();
        nextImage_->width = ui::SizeSpec::fixed(320);
        nextImage_->height = ui::SizeSpec::fixed(180);
        nextImage_->cornerRadius = 8;
        nextImage_->clip = true;
        nextImage_->background = ui::theme().surface;
        auto* texts = nextCard_->add<ui::Box>(ui::Axis::Column);
        texts->gap = ui::theme().spacingS;
        auto* heading = texts->add<ui::Label>(ui::tr("player.next_episode"),
                                              ui::FontStyle{ui::theme().fontBody, ui::FontWeight::Regular});
        heading->color = ui::theme().textSecondary;
        nextTitle_ = texts->add<ui::Label>("", ui::FontStyle{ui::theme().fontTitle, ui::FontWeight::SemiBold});
        nextTitle_->width = ui::SizeSpec::fixed(560);
        nextTitle_->maxLines = 2;
        nextCountdown_ = texts->add<ui::Label>("", ui::FontStyle{ui::theme().fontBody, ui::FontWeight::SemiBold});
        nextCountdown_->color = ui::theme().accent;
        nextCard_->bind(platform::Action::Confirm, ui::tr("player.play_now"), [this] {
            playNext();
            return true;
        });
        nextCard_->bind(platform::Action::Back, ui::tr("ui.cancel"), [this] {
            nextCardState_.cancel();
            hideNextCard();
            return true;
        });
    }

    std::string barTitle() const {
        if (live_ && item_.currentProgram) {
            return item_.name.empty() ? item_.currentProgram->name
                                      : item_.name + " \xC2\xB7 " + item_.currentProgram->name;
        }
        if (item_.type == jellyfin::ItemType::Episode && !item_.seriesName.empty()) {
            return item_.seriesName + " · " + item_.name;
        }
        return item_.name;
    }

    void showBar() {
        barUntil_ = now() + kBarMs;
        if (!bar_->visible) {
            bar_->visible = true;
            markDirty();
        }
    }

    // □: the bar (and its hints) away at once, even paused, to see the whole picture; again, it comes back
    void toggleBar() {
        if (!bar_->visible) {
            showBar();
            return;
        }
        bar_->visible = false;
        markDirty();
    }

    void refreshBar(const player::Engine::State& state) {
        if (live_) {
            refreshLiveBar();
            return;
        }
        const double position = seek_.pending() ? seek_.target() : state.position;
        preview_->update(seek_.pending(), position, state.duration, lastDirection_, clockText(position));
        std::string text = clockText(position) + " / " + clockText(state.duration);
        if (state.duration > 0) {  // when it would end, playing on from here
            const std::int64_t at = session().now();
            const auto end = at + static_cast<std::int64_t>(player::remainingSeconds(state.duration, position, speed_));
            text += " \xC2\xB7 " + ui::tr("player.ends_at", {clock24(end, session().utcOffsetMinutes(end))});
        }
        if (text != time_->text()) {
            time_->setText(text);
        }
        const float value = state.duration > 0 ? static_cast<float>(position / state.duration) : 0.0f;
        if (value != progress_->value) {
            progress_->value = value;
            progress_->markDirty();
        }
    }

    // a channel: the programme on now, its times and progress
    void refreshLiveBar() {
        const jellyfin::Item* program = item_.currentProgram.get();
        if (program == nullptr) {
            return;
        }
        const std::int64_t at = session().now();
        const std::string text = timeRange(*program, session().utcOffsetMinutes(program->startUtc));
        if (text != time_->text()) {
            time_->setText(text);
        }
        const auto value = static_cast<float>(progress(*program, at));
        if (value != progress_->value) {
            progress_->value = value;
            progress_->markDirty();
        }
    }

    // ---- controls

    void bindControls() {
        navigationHint = false;  // the hints list what each button does, while the bar shows
        const auto bar = [this] { return bar_ != nullptr && bar_->visible; };
        const auto video = [this, bar] { return bar() && !live_; };
        const auto channel = [this, bar] { return bar() && live_; };
        const auto playing = [this, bar] { return bar() && engine_ && !engine_->state().paused; };
        const auto paused = [this, bar] { return bar() && engine_ && engine_->state().paused; };
        const auto nothing = [] { return false; };  // a second label of a button: its first binding acts
        bind(platform::Action::Confirm, ui::tr("player.hint.pause"), [this] { return press([this] { togglePause(); }); },
             playing);
        bind(platform::Action::Confirm, ui::tr("player.hint.play"), nothing, paused);
        // a live channel cannot be sought: ← / → show the bar, L1 / R1 change channel
        bind(platform::Action::Left, ui::tr("player.hint.seek"),
             [this] { return press([this] { live_ ? showBar() : seekPress(-1, platform::Action::Left); }); }, video);
        bind(platform::Action::Right, ui::tr("player.hint.seek"),
             [this] { return press([this] { live_ ? showBar() : seekPress(1, platform::Action::Right); }); }, video);
        // L1 / R1: as ← / → on a video (held: repeated, longer and longer steps); a channel: the previous or next one
        bind(platform::Action::L1, ui::tr("player.hint.seek"), [this] { return press([this] { shoulder(-1); }); },
             video);
        bind(platform::Action::L1, ui::tr("player.hint.channel"), nothing, channel);
        bind(platform::Action::R1, ui::tr("player.hint.seek"), [this] { return press([this] { shoulder(1); }); },
             video);
        bind(platform::Action::R1, ui::tr("player.hint.channel"), nothing, channel);
        // L2 / R2 held 3 s: the previous or next episode (or channel)
        const auto skippable = [this, bar] { return bar() && (previous_ || next_ || channels_.size() > 1); };
        bind(platform::Action::L2, ui::tr(live_ ? "player.hint.hold_channel" : "player.hint.hold_episode"),
             [this] { return press([this] { startHold(-1); }); }, skippable);
        bind(platform::Action::R2, ui::tr(live_ ? "player.hint.hold_channel" : "player.hint.hold_episode"),
             [this] { return press([this] { startHold(1); }); }, skippable);
        // a channel: ↑ / ↓ set the volume; a video: they show the bar
        bind(platform::Action::Up, ui::tr("player.hint.volume"),
             [this] { return press([this] { live_ ? stepVolume(10) : showBar(); }); }, channel);
        bind(platform::Action::Down, ui::tr("player.hint.volume"),
             [this] { return press([this] { live_ ? stepVolume(-10) : showBar(); }); }, channel);
        bind(platform::Action::Options, ui::tr("player.hint.options"), [this] { return press([this] { openTracks(); }); },
             bar);
        bind(platform::Action::Menu, "", [this] { return press([this] { openTracks(); }); });
        bind(platform::Action::Context, ui::tr("player.hint.hide"), [this] { return press([this] { toggleBar(); }); },
             bar);
        // ◯ leaves (the application's back); its hint while the bar shows
        bind(platform::Action::Back, ui::tr("player.hint.stop"), [] { return false; }, bar);
    }

    template <typename Action>
    bool press(Action action) {
        action();
        return true;
    }

    void togglePause() {
        if (!engine_) {
            return;
        }
        const bool paused = !engine_->state().paused;
        engine_->setPaused(paused);
        showBar();
        reporter_.onPause(now(), playbackState(paused));
    }

    void seekBy(int direction) {
        const std::int64_t t = now();
        const bool held = direction == lastDirection_ && t - lastSeekPressMs_ < kHoldGapMs;
        if (!held) {
            holdStartMs_ = t;
        }
        lastDirection_ = direction;
        lastSeekPressMs_ = t;
        seekSeconds(direction * player::seekStep(t - holdStartMs_));
    }

    void shoulder(int direction) {
        if (live_) {
            zap(direction);
            return;
        }
        seekPress(direction, direction < 0 ? platform::Action::L1 : platform::Action::R1);
    }

    // ← / → and L1 / R1 alike: one seek, then ours repeats while the button is held (the platform's repeats of a
    // held arrow come on frames: ignored)
    void seekPress(int direction, platform::Action button) {
        if (ui::Application::current() != nullptr && ui::Application::current()->repeating()) {
            return;
        }
        seekBy(direction);
        seekRepeat_.press(direction, now());
        seekButton_ = button;
    }

    // L2 / R2 down: the panel fills for 3 s; released before, nothing happens
    void startHold(int direction) {
        const bool possible = live_ ? channels_.size() > 1 : (direction < 0 ? previous_.has_value() : next_.has_value());
        if (!possible || leaving_) {
            return;
        }
        hold_.press(direction, now());
        const char* key = live_ ? (direction < 0 ? "player.hold.previous_channel" : "player.hold.next_channel")
                                : (direction < 0 ? "player.hold.previous_episode" : "player.hold.next_episode");
        holdLabel_->setText(ui::tr(key));
        holdProgress_->value = 0;
        holdPanel_->visible = true;
        markDirty();
    }

    // every frame: the seek and shoulder buttons held (repeat, hold) or released
    void updateHeld(std::int64_t t) {
        ui::Application* app = ui::Application::current();
        if (app == nullptr) {
            return;
        }
        if (seekRepeat_.direction() != 0) {
            if (!app->held(seekButton_) || app->hasModal()) {
                seekRepeat_.release();
            } else {
                for (int due = seekRepeat_.poll(t); due > 0; --due) {
                    seekBy(seekRepeat_.direction());
                }
            }
        }
        if (hold_.direction() == 0) {
            return;
        }
        const int direction = hold_.direction();
        const auto button = direction < 0 ? platform::Action::L2 : platform::Action::R2;
        if (!app->held(button) || app->hasModal()) {
            hold_.release();
            holdPanel_->visible = false;
            markDirty();
            return;
        }
        holdProgress_->value = static_cast<float>(hold_.progress(t));
        holdProgress_->markDirty();
        if (hold_.due(t)) {
            holdPanel_->visible = false;
            markDirty();
            if (live_) {
                zap(direction);
            } else if (direction < 0) {
                playItem(previous_);
            } else {
                playNext();
            }
        }
    }

    void seekSeconds(double delta) {
        if (!engine_) {
            return;
        }
        const player::Engine::State state = knownState();
        if (state.duration <= 0) {  // nothing is known of the video yet: a jump would go to its start
            showBar();
            return;
        }
        seek_.press(delta, now(), state.position, state.duration);
        showBar();
        refreshBar(state);
    }

    // the previous or next channel (wrapping) takes this screen's place
    void zap(int step) {
        if (channels_.size() < 2) {
            return;
        }
        int index = 0;
        for (std::size_t i = 0; i < channels_.size(); ++i) {
            if (channels_[i].id == item_.id) {
                index = static_cast<int>(i);
            }
        }
        const int count = static_cast<int>(channels_.size());
        const jellyfin::Item next = channels_[static_cast<std::size_t>(((index + step) % count + count) % count)];
        AppSession* appSession = &session();
        later([appSession, next] {
            if (ui::Application* app = ui::Application::current()) {
                app->replaceTop(makePlayer(*appSession, next, 0));
            }
        });
    }

    void pressSkip() {
        if (shownButton_.kind != player::SegmentButton::None && engine_) {
            seek_.to(shownButton_.seekTo, now());
            hideSkip();
        }
    }

    // mpv goes there, or the stream it waits for will start there
    void jumpTo(double seconds) {
        lastPosition_ = seconds;
        if (engine_->state().open) {
            engine_->seekTo(seconds);
        }
        reporter_.onSeek(now(), playbackState());
    }

    // ---- loading

    // From the last known place: where it was asked to start, then where it plays.
    void start() {
        if (!item_.localUrl.empty()) {  // a file on a USB drive
            startLocal(item_.localUrl);
            findUsbSubtitles(item_.localUrl);
            return;
        }
        if (!live_) {  // a download plays from the console, server or not
            if (const auto file = session().downloads().localFile(item_.id)) {
                startLocal(*file);
                return;
            }
        }
        const auto client = session().client();
        if (!client) {
            showError();
            return;
        }
        if (!engine_ && !createEngine(*client)) {
            showError();
            return;
        }
        session().music().stop();  // a video or a channel takes over the sound
        const jellyfin::Item item = item_;
        jellyfin::PlaybackRequest request;
        request.startTicks = live_ ? 0 : ticks(lastPosition_);
        request.mediaSourceId = mediaSourceId_;
        request.audioIndex = audioIndex_;
        request.subtitleIndex = subtitleIndex_;
        request.maxBitrate = session().settings().maxBitrate;
        request.liveTv = live_;
        if (!live_) {  // a channel is the server's relay or its own stream, whatever the setting
            request.method = playMethod(session().settings().playMethod);
        }
        player::DirectPlayLimits limits;
        limits.maxBitrate = request.maxBitrate;
        request.deviceProfileJson = player::deviceProfileJson(limits);
        const core::CancelToken token = cancelToken();
        const std::shared_ptr<LiveHandOff> handOff = handOff_;
        const int asked = ++asked_;
        run<Loaded>(
            [client, item, request, token, handOff] {
                Loaded loaded;
                loaded.info = client->playbackInfo(item.id, request, token);
                if (!loaded.info.ok()) {
                    return loaded;
                }
                loaded.choice = player::chooseStream(client->session(), item.id, loaded.info.value(),
                                                     player::MediaKind::Video, request.method);
                const auto& sources = loaded.info.value().sources;
                const std::string opened = sources.empty() ? std::string() : sources.front().liveStreamId;
                if (!opened.empty()) {
                    std::unique_lock<std::mutex> lock(handOff->mutex);
                    if (handOff->screenGone || !loaded.choice.ok()) {
                        lock.unlock();
                        closeOnServer(client, opened);
                    } else {
                        handOff->pending.push_back(opened);
                    }
                }
                return loaded;
            },
            [this, asked](Loaded loaded) { onLoaded(std::move(loaded), asked); });
        if (!extrasLoaded_) {
            askExtras(client);
        }
    }

    // What goes with the video: its segments, the episodes around it, the preview pictures; the channels. When the
    // network was away for a part of it, it is all asked for again with the next stream.
    void askExtras(const std::shared_ptr<const jellyfin::Client>& client) {
        extrasLoaded_ = true;  // or on their way: one request at a time
        const jellyfin::Item item = item_;
        const core::CancelToken token = cancelToken();
        const int asked = asked_;
        const bool live = live_;
        run<Extras>(
            [client, item, live, token] {
                Extras extras;
                const auto came = [&extras](const auto& answer) {
                    extras.away = extras.away || (!answer.ok() && player::serverAway(answer.error()));
                    return answer.ok();
                };
                if (live) {
                    auto channels = client->liveTvChannels(token);
                    if (came(channels)) {
                        extras.channels = std::move(channels.value().items);
                    }
                    return extras;
                }
                // the item as the server gives it alone (chapters, trickplay pictures): asked once, if needed
                std::optional<jellyfin::Item> details;
                const auto fetchDetails = [&details, &client, &item, &token, &came] {
                    if (!details) {
                        if (auto answer = client->item(item.id, token); came(answer)) {
                            details = std::move(answer.value());
                        }
                    }
                    return details.has_value();
                };
                extras.trickplay = item.trickplay;
                if (extras.trickplay.empty() && fetchDetails()) {
                    extras.trickplay = details->trickplay;
                }
                auto segments = client->mediaSegments(item.id, token);
                if (came(segments)) {
                    extras.segments = std::move(segments.value());
                }
                // without the server's markers: the chapters named as an intro or credits
                if (extras.segments.empty()) {
                    std::vector<jellyfin::Chapter> chapters = item.chapters;
                    std::int64_t runTicks = item.runTimeTicks;
                    if (chapters.empty() && fetchDetails()) {
                        chapters = details->chapters;
                        runTicks = details->runTimeTicks > 0 ? details->runTimeTicks : runTicks;
                    }
                    extras.segments = player::segmentsFromChapters(chapters, runTicks);
                    if (!extras.segments.empty()) {
                        PF_LOG_INFO("player: %zu segments from the chapters", extras.segments.size());
                    }
                }
                // the episodes around this one, across seasons (the last of a season goes on to the next)
                if (item.type == jellyfin::ItemType::Episode && !item.seriesId.empty()) {
                    const auto episodes = client->episodes(item.seriesId, "", token);
                    if (came(episodes)) {
                        auto around = jellyfin::adjacentEpisodes(episodes.value().items, item.id);
                        extras.previous = std::move(around.previous);
                        extras.next = std::move(around.next);
                    }
                }
                return extras;
            },
            [this, client, asked](Extras extras) {
                extrasLoaded_ = !extras.away;
                // what came the time before is kept
                segments_ = extras.segments.empty() ? segments_ : std::move(extras.segments);
                previous_ = extras.previous ? std::move(extras.previous) : previous_;
                next_ = extras.next ? std::move(extras.next) : next_;
                trickplay_ = extras.trickplay.empty() ? trickplay_ : std::move(extras.trickplay);
                setupPreview();
                channels_ = extras.channels.empty() ? channels_ : std::move(extras.channels);
                session().tvGuide().fill(channels_, session().now());
                for (const auto& channel : channels_) {
                    if (channel.id == item_.id) {  // opened from a programme card: the channel as listed
                        item_.name = channel.name;
                        item_.currentProgram = channel.currentProgram;
                        title_->setText(barTitle());
                    }
                }
                if (extras.away && asked != asked_ && !aboutToAsk()) {  // the next stream was asked for meanwhile
                    askExtras(client);
                }
            });
    }

    void startLocal(const std::string& file) {
        // downloaded while the server's stream played: the tracks chosen are the server's, as those the engine keeps
        const bool streamed = !source_.id.empty();
        if (streamed) {
            reporter_.stop(playbackState());  // with its tracks; the file tells the server nothing
            source_ = {};
            audioIndex_ = -1;
            subtitleIndex_ = -1;
            subtitleChosen_ = false;
        }
        local_ = true;
        usb_ = file.compare(0, std::strlen(player::kUsbScheme), player::kUsbScheme) == 0;
        recovery_.reset();
        if (!engine_ || streamed) {
            const auto options = engineOptionsLocal(session().synchronous, usbOpener(session().usbFtp));
            if (!useEngine(player::Engine::create(withSubtitles(options), [] {}))) {
                showError();
                return;
            }
        }
        session().music().stop();
        PF_LOG_INFO("player: %s from %s", item_.id.c_str(), usb_ ? "a USB drive" : "the console");
        fileLoaded_ = false;
        load(file, lastPosition_);
    }

    // the engine opens `url`: no picture of it yet
    void load(const std::string& url, double seconds) {
        frameShown_ = false;
        engine_->load(url, seconds);
        applySpeed();
        if (session().synchronous) {
            showFirstPictureNow();
        }
    }

    // the engine that plays from now on, paused as the one before was
    bool useEngine(std::unique_ptr<player::Engine> engine) {
        if (!engine) {
            return false;
        }
        engine->setVolume(session().settings().volume);
        if (engine_ && engine_->state().paused) {
            engine->setPaused(true);
        }
        engine_ = std::move(engine);
        return true;
    }

    bool createEngine(const jellyfin::Client& client) {
        // the frame loop polls the engine every frame
        player::EngineOptions options = withSubtitles(engineOptionsFor(client, session().synchronous));
        options.reconnect = live_;
        return useEngine(player::Engine::create(options, [] {}));
    }

    // the last stream asked for has not come yet
    bool asking() const { return answered_ != asked_; }
    // a recovery that will ask for it
    bool aboutToAsk() const { return recovery_ && !asking(); }

    void onLoaded(Loaded loaded, int asked) {
        if (loaded.choice.ok()) {
            std::lock_guard<std::mutex> lock(handOff_->mutex);
            auto& pending = handOff_->pending;
            const auto taken = std::find(pending.begin(), pending.end(), loaded.choice.value().liveStreamId);
            if (taken != pending.end()) {
                pending.erase(taken);
            }
        }
        if (asked != asked_) {  // another one was asked for since (other tracks), or the console slept
            if (loaded.choice.ok() && loaded.choice.value().liveStreamId != choice_.liveStreamId) {
                closeLiveStream(loaded.choice.value().liveStreamId);
            }
            return;
        }
        answered_ = asked;
        if (!loaded.info.ok() || !loaded.choice.ok()) {
            const core::Error& error = !loaded.info.ok() ? loaded.info.error() : loaded.choice.error();
            PF_LOG_WARN("player: %s cannot be played: %s", item_.id.c_str(), error.message.c_str());
            lastCutAt_ = -1;  // the server was not there: a cut before says nothing of the file
            if (!recovery_ || !askAgain(error)) {
                showError();
            }
            return;
        }
        recovery_.reset();
        // a restart (other tracks, retry): the previous play session ends, its live stream closes
        if (reporter_.started()) {
            reporter_.stop(playbackState());
            reporter_ = player::Reporter(
                [this](player::ReportKind kind, const jellyfin::PlaybackState& state) { send(kind, state); });
        }
        if (choice_.liveStreamId != loaded.choice.value().liveStreamId) {
            closeLiveStream();
        }
        choice_ = loaded.choice.value();
        liveClosed_ = false;
        source_ = loaded.info.value().sources.front();
        setupPreview();
        if (audioIndex_ < 0) {
            audioIndex_ = source_.defaultAudioIndex;
        }
        if (!subtitleChosen_) {
            subtitleIndex_ = source_.defaultSubtitleIndex;
        }
        if (live_ && !choice_.sourceUrl.empty() && startDirect()) {
            return;
        }
        if (direct_) {  // the engine of a channel's own stream has no Jellyfin header
            direct_ = false;
            const auto client = session().client();
            if (!client || !createEngine(*client)) {
                showError();
                return;
            }
        }
        load(choice_.url, live_ ? 0 : lastPosition_);
    }

    // ---- a stream that was cut, or killed by the console's sleep: asked for again, it plays on from the last place

    // Asks for it `delayMs` from now. An answer on its way is not waited for any more.
    void recover(std::int64_t delayMs) {
        answered_ = ++asked_;
        recovery_ = Recovery{0, now(), now() + delayMs};
    }

    // the server did not answer: true when it will be asked again
    bool askAgain(const core::Error& error) {
        if (!player::serverAway(error)) {
            return false;
        }
        const auto wait = player::askAgainMs(++recovery_->failures, now() - recovery_->sinceMs);
        if (wait) {
            recovery_->askAtMs = now() + *wait;
        }
        return wait.has_value();
    }

    // The stream ended: with much left to play it was cut on the way, unless it ends there again.
    bool cutShort() {
        if (live_ || local_ || !player::streamCutShort(lastPosition_, lastDuration_, lastCutAt_)) {
            return false;
        }
        PF_LOG_WARN("player: %s: its stream was cut, it plays on from there", item_.id.c_str());
        lastCutAt_ = lastPosition_;
        recover(0);
        return true;
    }

    // Back from rest mode: the stream is opened again, paused or not (the pause stays), but a file on the console's own
    // disk plays on by itself.
    void watchWake() {
        if (wake_.woke(session().now()) && !errorShown_ && !leaving_ && (!local_ || usb_)) {
            PF_LOG_INFO("player: %s: back from rest mode, its stream is opened again", item_.id.c_str());
            recover(kWakeMs);
        }
    }

    // ---- a live channel's own stream (an M3U tuner's): straight from its host, the server's relay as the fallback

    bool startDirect() {
        // its own engine: the Jellyfin header must not go to another host
        auto direct = player::Engine::create(withSubtitles(engineOptionsDirect(session().synchronous)), [] {});
        if (!direct) {
            return false;
        }
        useEngine(std::move(direct));
        direct_ = true;
        directSinceMs_ = now();
        PF_LOG_INFO("player: the channel's own stream, without the server");
        load(choice_.sourceUrl, 0);
        return true;
    }

    // the own stream failed or shows nothing: the server's relay (next frame: called from the engine's events)
    void fallBackToServer() {
        if (!direct_) {
            return;
        }
        direct_ = false;
        PF_LOG_INFO("player: the channel's own stream did not play, through the server");
        later([this] {
            const auto client = session().client();
            if (!client || !createEngine(*client)) {
                showError();
                return;
            }
            load(choice_.url, 0);
        });
    }

    // a channel whose picture stopped (the stream dropped): opened again, every kStallMs at most; its own stream
    // that shows nothing within kDirectStartMs: the server's relay
    void watchLive(const player::Engine::State& state, bool freshPicture, std::int64_t t) {
        if (direct_ && !frameShown_ && !freshPicture && t - directSinceMs_ > kDirectStartMs) {
            fallBackToServer();
            return;
        }
        if (freshPicture || !frameShown_ || state.paused) {
            lastPictureMs_ = t;
            return;
        }
        if (t - lastPictureMs_ > kStallMs) {
            lastPictureMs_ = t;
            PF_LOG_WARN("player: no picture for %lld s, the channel is opened again",
                        static_cast<long long>(kStallMs / 1000));
            engine_->load(direct_ ? choice_.sourceUrl : choice_.url, 0);
            applySpeed();
        }
    }

    // Test mode: the first picture before the next frame, then paused on it (deterministic screenshots).
    void showFirstPictureNow() {
        bool shown = false;
        bool loaded = false;  // until then a picture drawn is of the stream before
        bool drawn = false;
        for (int i = 0; i < 2000 && !shown; ++i) {
            for (player::EngineEvent event : engine_->drainEvents()) {
                onEngineEvent(event);
                loaded = loaded || event == player::EngineEvent::FileLoaded;
                shown = shown || event == player::EngineEvent::Error || event == player::EngineEvent::EndOfFile;
            }
            if (!shown && loaded && drawn) {
                shown = true;
                onEngineEvent(player::EngineEvent::FirstFrame);
            }
            drawn = !shown && engine_->renderIfDue(frame_);
            if (!shown && !drawn) {
                std::this_thread::sleep_for(std::chrono::milliseconds(5));
            }
        }
        if (engine_ && frameShown_) {
            engine_->setPaused(true);
        }
    }

    void onEngineEvent(player::EngineEvent event) {
        switch (event) {
        case player::EngineEvent::FileLoaded:
            applyTracks();
            break;
        case player::EngineEvent::FirstFrame:
            frameShown_ = true;
            PF_LOG_INFO("player: %s", engine_->describe().c_str());
            if (!local_) {  // a download played offline tells the server nothing
                reporter_.onFirstFrame(now(), playbackState());
            }
            break;
        case player::EngineEvent::Seeked:
            break;
        case player::EngineEvent::EndOfFile:
            if (!replaced() && !cutShort()) {
                ended();
            }
            break;
        case player::EngineEvent::Error:
            if (replaced()) {
                break;
            }
            if (direct_) {
                fallBackToServer();
                break;
            }
            showError();
            break;
        }
    }

    // what becomes of the stream mpv has does not matter: another one is on its way, or the error is said
    bool replaced() const { return recovery_ || asking() || errorShown_; }

    // External subtitles in order (their mpv ids follow the embedded ones), then the chosen tracks.
    void applyTracks() {
        if (local_) {  // the file's own default tracks, or those chosen before it was opened again
            fileLoaded_ = true;
            if (audioIndex_ > 0) {
                engine_->setAudioTrack(audioIndex_);
            }
            if (subtitleChosen_) {
                engine_->setSubtitleTrack(subtitleIndex_);
            }
            addUsbSubtitles();
            return;
        }
        bool external = false;  // the chosen one is a file of its own: mpv has it, and shows it, once it is read
        for (const player::ExternalSubtitle& subtitle : choice_.externalSubtitles) {
            const bool chosen = subtitle.index == subtitleIndex_;
            engine_->addSubtitle(subtitle.url, chosen);
            external = external || chosen;
        }
        for (const player::TrackItem& track : player::audioTracks(source_, audioIndex_)) {
            if (track.current && !choice_.transcoding) {
                engine_->setAudioTrack(track.mpvId);
            }
        }
        int sid = 0;
        for (const player::TrackItem& track : player::subtitleTracks(source_, subtitleIndex_, "")) {
            if (track.current && track.jellyfinIndex >= 0) {
                sid = track.mpvId;
            }
        }
        if (!external) {
            engine_->setSubtitleTrack(sid);
        }
    }

    // ---- subtitle files beside a video on a USB drive ("Film.fr.srt" for "Film.mkv"), offered in the track menu

    void findUsbSubtitles(const std::string& url) {
        const std::string scheme = player::kUsbScheme;
        const auto ftp = session().usbFtp;
        if (!ftp || url.compare(0, scheme.size(), scheme) != 0) {
            return;
        }
        const std::string path = url.substr(scheme.size());
        const std::size_t slash = path.rfind('/');
        if (slash == std::string::npos) {
            return;
        }
        const std::string dir = path.substr(0, slash);
        const std::string name = path.substr(slash + 1);
        const core::CancelToken token = cancelToken();
        run<std::vector<std::string>>(
            [ftp, dir, name, token] {
                std::vector<std::string> urls;
                const auto entries = ftp->list(dir, token);
                if (entries.ok()) {
                    for (const std::string& subtitle : usbSubtitlesFor(name, entries.value())) {
                        urls.push_back(usbUrl(dir + "/" + subtitle));
                    }
                }
                return urls;
            },
            [this](std::vector<std::string> urls) {
                usbSubtitles_ = std::move(urls);
                if (fileLoaded_) {
                    addUsbSubtitles();
                }
            });
    }

    void addUsbSubtitles() {
        if (!engine_ || usbSubtitles_.empty()) {
            return;
        }
        for (const std::string& url : usbSubtitles_) {
            engine_->addSubtitle(url, url.substr(url.rfind('/') + 1) == subtitleFile_);
        }
        PF_LOG_INFO("player: %zu subtitle files beside the video", usbSubtitles_.size());
        usbSubtitles_.clear();
    }

    // ---- per frame

    void tick(bool freshPicture) {
        const std::int64_t t = now();
        if (aboutToAsk() && t >= recovery_->askAtMs) {
            start();
            return;
        }
        player::Engine::State state = knownState();
        const bool plays = state.open && !state.seeking;
        if (plays) {
            lastPosition_ = state.position;
            lastDuration_ = state.duration > 0 ? state.duration : lastDuration_;
        }
        updateHeld(t);
        if (plays || frameShown_ || recovery_) {  // a jump asked while a stream opens waits until it plays
            if (const auto target = seek_.due(t)) {
                jumpTo(*target);
                state.position = *target;
            }
        }
        reporter_.tick(t, playbackState());
        if (const bool awaited = waits(state, t); awaited != spinner_->visible) {
            spinner_->visible = awaited;
            markDirty();
        }
        if (live_ && !recovery_) {
            watchLive(state, freshPicture, t);
        }
        if (bar_->visible) {
            refreshBar(state);
            if (t > barUntil_ && !state.paused && !seek_.pending()) {
                bar_->visible = false;
                markDirty();
            }
        }
        if (!bar_->visible) {  // hidden (□ included): no preview without its bar
            preview_->update(false, 0, 0, 0, {});
        }
        if (!seek_.pending()) {  // the pictures around the playing position, ready for the next seek
            preview_->follow(state.position);
        }
        updateSkip(state, t);
        updateNextCard(state);
        logStats(freshPicture, t);
    }

    // mpv's state, with the last known place and length while it has none: its stream was cut, or another one opens
    player::Engine::State knownState() const {
        player::Engine::State state = engine_->state();
        if (!state.open || state.seeking) {
            state.position = lastPosition_;
            state.duration = state.duration > 0 ? state.duration : lastDuration_;
        }
        return state;
    }

    // what the spinner says: a stream is awaited, or its data (not at a pause: mpv says it through the user's too)
    bool waits(const player::Engine::State& state, std::int64_t t) {
        if (!state.seeking || state.paused) {
            jumpSinceMs_ = -1;
        } else if (jumpSinceMs_ < 0) {
            jumpSinceMs_ = t;
        }
        if (errorShown_) {
            return false;
        }
        const bool jumps = jumpSinceMs_ >= 0 && t - jumpSinceMs_ >= kJumpWaitMs;
        return recovery_ || !frameShown_ || (state.buffering && !state.paused) || jumps;
    }

    void updateSkip(const player::Engine::State& state, std::int64_t t) {
        const double position = seek_.pending() ? seek_.target() : state.position;
        const player::SegmentButton wanted =
            nextCard_->visible ? player::SegmentButton{} : player::buttonAt(position, segments_);
        const player::SegmentButton shown = buttonTimer_.visible(wanted, t);
        if (shown.kind == shownButton_.kind && shown.seekTo == shownButton_.seekTo) {
            return;
        }
        shownButton_ = shown;
        if (shown.kind == player::SegmentButton::None) {
            hideSkip();
            return;
        }
        const char* key = shown.kind == player::SegmentButton::SkipIntro ? "player.skip_intro" : "player.skip_credits";
        skip_->setText(ui::tr(key));
        skip_->visible = true;
        markDirty();
        if (ui::Application* app = ui::Application::current(); app != nullptr && !app->hasModal()) {
            app->focus().focus(skip_);
        }
    }

    void hideSkip() {
        shownButton_ = {};
        if (!skip_->visible) {
            return;
        }
        skip_->visible = false;
        markDirty();
        if (ui::Application* app = ui::Application::current(); app != nullptr && !app->hasModal()) {
            app->focus().focus(this);
        }
    }

    void ended() {
        // where the file really ended against the length announced (the next card counts down to that length)
        PF_LOG_INFO("player: end of file at %.1f s of %.1f s", lastPosition_, lastDuration_);
        if (local_) {  // watched, even if it held less than it says: no place to resume from is kept
            lastPosition_ = lastDuration_;
        }
        if (nextCardState_.playsNextAtEnd(next_.has_value())) {
            playNext();
            return;
        }
        leave();
    }

    void updateNextCard(const player::Engine::State& state) {
        if (live_ || !frameShown_) {
            return;
        }
        const double position = seek_.pending() ? seek_.target() : state.position;
        const player::NextCard::View view = nextCardState_.at(position, state.duration, next_.has_value());
        if (!view.shown) {
            hideNextCard();
            return;
        }
        const std::string text = ui::tr("player.next_in", {std::to_string(view.seconds)});
        if (text != nextCountdown_->text()) {
            nextCountdown_->setText(text);
        }
        if (nextCard_->visible) {
            focusNextCard();  // shown under a dialog: focused once it closes
            return;
        }
        if (const auto client = session().client()) {
            nextImage_->setUrl(imageUrlFor(*client, *next_, true, 320, 180));
        }
        nextTitle_->setText(cardSubtitle(*next_));
        PF_LOG_INFO("player: next card at %.1f s of %.1f s", position, state.duration);
        nextCard_->visible = true;
        hideSkip();
        markDirty();
        focusNextCard();
    }

    // the card has the focus while it shows, unless the user went to the bar's buttons: a dialog closing gives the
    // focus back to the screen, and the card shown under it never had it
    void focusNextCard() {
        ui::Application* app = ui::Application::current();
        if (app == nullptr || app->hasModal() || app->top() != this) {
            return;
        }
        const ui::View* focused = app->focus().focused();
        if (focused == nullptr || focused == this || !isAncestorOf(focused)) {
            app->focus().focus(nextCard_);
        }
    }

    void hideNextCard() {
        if (!nextCard_->visible) {
            return;
        }
        nextCard_->visible = false;
        markDirty();
        if (ui::Application* app = ui::Application::current(); app != nullptr && !app->hasModal()) {
            app->focus().focus(this);
        }
    }

    // ---- leaving

    // Both destroy this screen: they run on the next frame (they are reached from the middle of renderVideo and
    // of key handlers, which still use the screen afterwards).
    void leave() {
        later([] {
            if (ui::Application* app = ui::Application::current()) {
                app->pop();
            }
        });
    }

    void playNext() { playItem(next_); }

    // another episode takes this screen's place
    void playItem(const std::optional<jellyfin::Item>& item) {
        if (!item || leaving_) {
            return;
        }
        leaving_ = true;
        AppSession* appSession = &session();
        const jellyfin::Item next = *item;
        const double speed = speed_;  // the episodes that follow keep the speed
        later([appSession, next, speed] {
            if (ui::Application* app = ui::Application::current()) {
                app->pop();
                app->push(makePlayer(*appSession, next, 0, {}, speed));
            }
        });
    }

    void release() {
        if (ui::Application* app = ui::Application::current(); app != nullptr && app->videoSource() == this) {
            app->setVideoSource(nullptr);
        }
        if (volumeUnsaved_) {
            volumeUnsaved_ = false;
            session().saveSettings();
        }
        if (engine_) {
            if (local_) {  // where it was left, for the next time it is played offline
                const bool nearEnd = lastDuration_ > 0 && lastPosition_ > lastDuration_ - 30;
                session().downloads().setPosition(item_.id, nearEnd ? 0 : ticks(lastPosition_));
            }
            reporter_.stop(playbackState());
            engine_.reset();
        }
        closeLiveStream();
        std::vector<std::string> pending;
        {
            std::lock_guard<std::mutex> lock(handOff_->mutex);
            handOff_->screenGone = true;
            pending.swap(handOff_->pending);
        }
        for (const std::string& id : pending) {
            closeLiveStream(id);
        }
    }

    // the stream being played, once
    void closeLiveStream() {
        if (!liveClosed_) {
            liveClosed_ = true;
            closeLiveStream(choice_.liveStreamId);
        }
    }

    void closeLiveStream(const std::string& id) {
        const auto client = session().client();
        if (id.empty() || !client) {
            return;
        }
        session().submit([client, id] { closeOnServer(client, id); });
    }

    // ---- server side

    static std::int64_t ticks(double seconds) {
        return static_cast<std::int64_t>(seconds * player::kTicksPerSecond + 0.5);
    }

    // at the last known place: mpv has none any more once its stream is over
    jellyfin::PlaybackState playbackState(std::optional<bool> paused = std::nullopt) const {
        jellyfin::PlaybackState state;
        state.itemId = item_.id;
        state.mediaSourceId = choice_.mediaSourceId;
        state.playSessionId = choice_.playSessionId;
        state.liveStreamId = choice_.liveStreamId;
        state.transcoding = choice_.transcoding;
        state.audioIndex = audioIndex_;
        state.subtitleIndex = subtitleIndex_;
        state.positionTicks = ticks(lastPosition_);
        if (engine_) {
            state.paused = paused.value_or(engine_->state().paused);
        }
        return state;
    }

    // Reports go out on the worker pool and outlive the screen (the stop report is sent while it closes).
    void send(player::ReportKind kind, const jellyfin::PlaybackState& state) {
        const auto client = session().client();
        if (!client) {
            return;
        }
        session().submit([client, kind, state] { player::sendReport(*client, kind, state); });
    }

    // ---- tracks

    void openTracks() {
        if (!engine_) {
            return;
        }
        if (source_.id.empty()) {  // a file without the server (a download, a USB drive's): the tracks mpv found
            std::vector<std::pair<std::string, std::function<void()>>> buttons;
            const auto tracks = engine_->tracks();
            const auto count = [&tracks](bool audio) {
                return std::count_if(tracks.begin(), tracks.end(), [audio](const auto& t) { return t.audio == audio; });
            };
            if (count(true) > 1) {
                buttons.emplace_back(ui::tr("player.audio"), [this] { later([this] { chooseLocalTrack(true); }); });
            }
            if (count(false) > 0) {
                buttons.emplace_back(ui::tr("player.subtitles"), [this] { later([this] { chooseLocalTrack(false); }); });
            }
            buttons.emplace_back(ui::tr("player.speed_value", {speedName(speed_)}),
                                 [this] { later([this] { chooseSpeed(); }); });
            buttons.emplace_back(ui::tr("player.volume_value", {std::to_string(session().settings().volume)}),
                                 [this] { later([this] { chooseVolume(); }); });
            buttons.emplace_back(ui::tr("player.picture"), [this] { later([this] { choosePicture(); }); });
            buttons.emplace_back(ui::tr("ui.cancel"), std::function<void()>{});
            ui::Application::current()->showModal(ui::makeDialog(barTitle(), "", std::move(buttons)));
            return;
        }
        std::string audioName;
        for (const auto& track : player::audioTracks(source_, audioIndex_)) {
            audioName = track.current ? track.label : audioName;
        }
        std::string subtitleName;
        for (const auto& track : player::subtitleTracks(source_, subtitleIndex_, ui::tr("player.subtitles_off"))) {
            subtitleName = track.current ? track.label : subtitleName;
        }
        std::vector<std::pair<std::string, std::function<void()>>> buttons{
            {ui::tr("player.audio"), [this] { chooseTrack(jellyfin::StreamType::Audio); }},
            {ui::tr("player.subtitles"), [this] { chooseTrack(jellyfin::StreamType::Subtitle); }}};
        if (!live_) {
            buttons.emplace_back(ui::tr("player.speed_value", {speedName(speed_)}),
                                 [this] { later([this] { chooseSpeed(); }); });
        }
        buttons.emplace_back(ui::tr("player.volume_value", {std::to_string(session().settings().volume)}),
                             [this] { later([this] { chooseVolume(); }); });
        buttons.emplace_back(ui::tr("player.picture"), [this] { later([this] { choosePicture(); }); });
        buttons.emplace_back(ui::tr("ui.cancel"), std::function<void()>{});
        ui::Application::current()->showModal(ui::makeDialog(
            barTitle(), ui::tr("player.audio") + " : " + audioName + "\n" + ui::tr("player.subtitles") + " : " +
                            subtitleName,
            std::move(buttons)));
    }

    // a file's own audio or subtitle tracks (mpv's ids), subtitles with "Off" first
    void chooseLocalTrack(bool audio) {
        if (!engine_) {
            return;
        }
        std::vector<std::string> names;
        std::vector<int> ids;
        std::vector<std::string> titles;
        int selected = 0;
        if (!audio) {
            names.push_back(ui::tr("player.subtitles_off"));
            ids.push_back(0);
            titles.emplace_back();
        }
        for (const auto& track : engine_->tracks()) {
            if (track.audio != audio) {
                continue;
            }
            std::string name = track.title;
            if (!track.language.empty()) {
                name = name.empty() ? track.language : name + " (" + track.language + ")";
            }
            if (name.empty()) {
                name = std::to_string(track.id);
            }
            if (track.selected) {
                selected = static_cast<int>(names.size());
            }
            names.push_back(name);
            ids.push_back(track.id);
            titles.push_back(track.title);
        }
        const std::string heading = ui::tr(audio ? "player.audio" : "player.subtitles");
        ui::Application::current()->showModal(
            ui::makeChoiceDialog(heading, names, selected, [this, audio, ids, titles](int index) {
                if (!engine_ || index < 0 || static_cast<std::size_t>(index) >= ids.size()) {
                    return;
                }
                const auto at = static_cast<std::size_t>(index);
                if (audio) {
                    audioIndex_ = ids[at];
                    engine_->setAudioTrack(audioIndex_);
                } else {
                    subtitleIndex_ = ids[at];
                    subtitleFile_ = titles[at];
                    subtitleChosen_ = true;
                    engine_->setSubtitleTrack(subtitleIndex_);
                }
            }));
    }

    // ---- volume and picture (kept in the settings for the next videos)

    // `save` false: kept when the player closes (the live channels' ↑/↓ step it often)
    void setVolume(int percent, bool save = true) {
        percent = percent < 0 ? 0 : percent > 100 ? 100 : percent;
        session().settings().volume = percent;
        volumeUnsaved_ = !save;
        if (save) {
            session().saveSettings();
        }
        if (engine_) {
            engine_->setVolume(percent);
        }
    }

    void stepVolume(int delta) {
        setVolume(session().settings().volume + delta, false);
        if (ui::Application* app = ui::Application::current()) {
            app->toast(ui::tr("player.volume_value", {std::to_string(session().settings().volume)}), 1500);
        }
    }

    // "1,5×" with the language's decimal separator, "Normale" for 1×
    static std::string speedName(double speed) {
        if (speed == 1.0) {
            return ui::tr("player.speed.normal");
        }
        char text[16];
        std::snprintf(text, sizeof(text), "%g", speed);
        std::string name = text;
        if (const auto dot = name.find('.'); dot != std::string::npos) {
            name.replace(dot, 1, ui::tr("settings.decimal_separator"));
        }
        return name + "\xC3\x97";
    }

    // the server's pictures of the playing version, for the preview while seeking (not for live channels nor files
    // played without the server)
    void setupPreview() {
        if (live_ || source_.id.empty() || preview_ == nullptr) {
            return;
        }
        const auto found = trickplay_.find(source_.id);
        if (found == trickplay_.end()) {
            return;
        }
        const auto info = player::pickTrickplay(found->second);
        const auto client = session().client();
        if (!info || !client) {
            return;
        }
        const std::string itemId = item_.id;
        const std::string sourceId = source_.id;
        const int width = info->width;
        preview_->setPictures(*info, [client, itemId, sourceId, width](int sheet) {
            return client->trickplayUrl(itemId, sourceId, width, sheet);
        });
        PF_LOG_INFO("player: trickplay pictures at %d px", width);
    }

    // the subtitles' size and background of the settings
    player::EngineOptions withSubtitles(player::EngineOptions options) const {
        options.subtitleScale = subtitleScale(session().settings().subtitleSize);
        options.subtitleBackground = session().settings().subtitleBackground;
        return options;
    }

    void applySpeed() {
        if (engine_ && !live_) {
            engine_->setSpeed(speed_);
        }
    }

    void chooseSpeed() {
        std::vector<std::string> names;
        int selected = 0;
        const auto& speeds = player::speedChoices();
        for (std::size_t i = 0; i < speeds.size(); ++i) {
            names.push_back(speedName(speeds[i]));
            selected = speeds[i] == speed_ ? static_cast<int>(i) : selected;
        }
        ui::Application::current()->showModal(
            ui::makeChoiceDialog(ui::tr("player.speed"), names, selected, [this](int index) {
                speed_ = player::speedChoices()[static_cast<std::size_t>(index)];
                applySpeed();
                PF_LOG_INFO("player: speed %.2f", speed_);
            }));
    }

    void chooseVolume() {
        std::vector<std::string> names;
        int selected = 0;
        for (int i = 0; i <= 10; ++i) {
            const int percent = 100 - i * 10;
            names.push_back(std::to_string(percent) + " %");
            selected = percent == session().settings().volume ? i : selected;
        }
        ui::Application::current()->showModal(ui::makeChoiceDialog(
            ui::tr("player.volume"), names, selected, [this](int index) { setVolume(100 - index * 10); }));
    }

    void choosePicture() {
        static const char* const kFits[] = {"fit", "fill", "stretch"};
        static const int kSizes[] = {100, 95, 90, 85, 80};
        std::vector<std::string> names;
        int selected = 0;
        for (int f = 0; f < 3; ++f) {
            for (int z = 0; z < (f == 0 ? 5 : 1); ++z) {  // a smaller picture only makes sense whole
                std::string name = ui::tr(std::string("player.picture.") + kFits[f]);
                if (f == 0 && z > 0) {
                    name += " \xC2\xB7 " + std::to_string(kSizes[z]) + " %";
                }
                if (session().settings().pictureFit == kFits[f] &&
                    (f != 0 || session().settings().pictureSize == kSizes[z])) {
                    selected = static_cast<int>(names.size());
                }
                names.push_back(name);
            }
        }
        ui::Application::current()->showModal(
            ui::makeChoiceDialog(ui::tr("player.picture"), names, selected, [this](int index) {
                Settings& settings = session().settings();
                settings.pictureFit = index < 5 ? "fit" : index == 5 ? "fill" : "stretch";
                settings.pictureSize = index < 5 ? kSizes[index] : 100;
                session().saveSettings();
                markDirty();
            }));
    }

    void chooseTrack(jellyfin::StreamType type) {
        const bool audio = type == jellyfin::StreamType::Audio;
        const std::vector<player::TrackItem> tracks =
            audio ? player::audioTracks(source_, audioIndex_)
                  : player::subtitleTracks(source_, subtitleIndex_, ui::tr("player.subtitles_off"));
        std::vector<std::pair<std::string, std::function<void()>>> buttons;
        for (const player::TrackItem& track : tracks) {
            buttons.emplace_back((track.current ? "✓ " : "") + track.label,
                                 [this, track, audio] { pickTrack(track, audio); });
        }
        buttons.emplace_back(ui::tr("ui.cancel"), std::function<void()>{});
        // opened next frame: the first dialog closes after its button's action
        later([audio, buttons = std::move(buttons)]() mutable {
            ui::Application::current()->showModal(ui::makeDialog(
                ui::tr(audio ? "player.audio" : "player.subtitles"), "", std::move(buttons)));
        });
    }

    void pickTrack(const player::TrackItem& track, bool audio) {
        const jellyfin::MediaStream* stream = nullptr;
        for (const jellyfin::MediaStream& candidate : source_.streams) {
            stream = candidate.index == track.jellyfinIndex ? &candidate : stream;
        }
        if (audio) {
            audioIndex_ = track.jellyfinIndex;
        } else {
            subtitleIndex_ = track.jellyfinIndex;
            subtitleChosen_ = true;
        }
        if (stream != nullptr && player::needsRestart(choice_.transcoding, *stream)) {
            restart();
            return;
        }
        if (audio) {
            engine_->setAudioTrack(track.mpvId);
        } else {
            engine_->setSubtitleTrack(track.mpvId);
        }
        reporter_.onTrackChange(now(), playbackState());
    }

    // A new PlaybackInfo for the chosen tracks, from the current position.
    void restart() {
        if (!aboutToAsk()) {  // else it will be with these tracks
            start();
        }
    }

    // ---- errors

    void showError() {
        ui::Application* app = ui::Application::current();
        if (app == nullptr || errorShown_) {
            return;
        }
        errorShown_ = true;
        recovery_.reset();
        frameShown_ = false;
        if (engine_) {
            engine_->stop();  // the stream before may still play from what came of it
        }
        spinner_->visible = false;
        auto dialog = ui::makeDialog(ui::tr("player.error"), "",
                                     {{ui::tr("player.retry"),
                                       [this] {
                                           errorShown_ = false;
                                           start();
                                       }},
                                      {ui::tr("player.back"), [this] { leave(); }}});
        // ◯ is its "Back": dismissing the dialog would leave a player with nothing to play
        dialog->bind(platform::Action::Back, ui::tr("player.back"), [this] {
            leave();
            return true;
        });
        app->showModal(std::move(dialog));
    }

    void logStats(bool fresh, std::int64_t t) {
        if (fresh) {
            ++pictures_;
        }
        if (statsStart_ == 0) {
            statsStart_ = t;
            return;
        }
        if (t - statsStart_ < kStatsMs || session().synchronous) {
            return;
        }
        const player::Engine::Stats stats = engine_->stats();
        PF_LOG_DEBUG("player: fps %.1f decoder-drops %ld output-drops %ld render %.1f ms",
                     pictures_ * 1000.0 / static_cast<double>(t - statsStart_), stats.decoderDrops,
                     stats.outputDrops, stats.renderMs);
        statsStart_ = t;
        pictures_ = 0;
    }

    jellyfin::Item item_;
    std::string mediaSourceId_;
    bool live_;  // a Live TV channel
    bool liveClosed_ = false;
    std::shared_ptr<LiveHandOff> handOff_ = std::make_shared<LiveHandOff>();
    std::vector<jellyfin::Item> channels_;
    // the last known place, in seconds: where to start, then where it plays (mpv has none once its stream is over)
    double lastPosition_;
    double speed_;  // the playback speed (1 for live channels); the next episode keeps it
    player::Reporter reporter_;
    std::unique_ptr<player::Engine> engine_;
    player::VideoFrame frame_;
    player::StreamChoice choice_;
    jellyfin::MediaSource source_;
    std::vector<jellyfin::MediaSegment> segments_;
    std::optional<jellyfin::Item> previous_;
    std::optional<jellyfin::Item> next_;
    player::SeekAccumulator seek_;
    player::ButtonTimer buttonTimer_;
    player::SegmentButton shownButton_;

    ui::Spinner* spinner_ = nullptr;
    player::NextCard nextCardState_;
    ui::Box* nextCard_ = nullptr;
    ui::ImageView* nextImage_ = nullptr;
    ui::Label* nextTitle_ = nullptr;
    ui::Label* nextCountdown_ = nullptr;
    ui::Button* skip_ = nullptr;
    ui::Box* bar_ = nullptr;
    ui::Label* title_ = nullptr;
    ui::ProgressBar* progress_ = nullptr;
    TrickplayPreview* preview_ = nullptr;
    std::map<std::string, std::vector<jellyfin::TrickplayInfo>> trickplay_;
    ui::Label* time_ = nullptr;

    bool started_ = false;
    bool extrasLoaded_ = false;
    bool frameShown_ = false;
    bool errorShown_ = false;
    bool subtitleChosen_ = false;
    int audioIndex_ = -1;  // the server's index of the track; of a file without the server, mpv's id once chosen
    int subtitleIndex_ = -1;
    std::string subtitleFile_;  // the subtitle chosen beside a USB file, by its name
    std::int64_t barUntil_ = 0;
    bool leaving_ = false;  // the next episode takes this screen's place
    bool local_ = false;    // a download or a USB file, played without the server
    bool usb_ = false;      // read through the console's FTP server, not from its disk
    bool fileLoaded_ = false;                // a local file is loaded (subtitle files can be added)
    std::vector<std::string> usbSubtitles_;  // found beside a USB file, added once it is loaded
    bool volumeUnsaved_ = false;  // stepped by ↑/↓: saved when the player closes
    bool direct_ = false;               // playing a channel's own stream, not the server's relay
    std::int64_t directSinceMs_ = 0;
    std::int64_t lastPictureMs_ = 0;
    player::ButtonRepeat seekRepeat_;  // ← / → or L1 / R1 held
    platform::Action seekButton_ = platform::Action::Right;
    player::HoldToSkip hold_;              // L2 / R2 held
    ui::Box* holdPanel_ = nullptr;
    ui::Label* holdLabel_ = nullptr;
    ui::ProgressBar* holdProgress_ = nullptr;
    double lastDuration_ = 0;  // the last known length, as lastPosition_
    // A stream awaited to play on from lastPosition_ after a cut or a return from rest mode.
    struct Recovery {
        int failures = 0;          // the server did not answer, this many times in a row
        std::int64_t sinceMs = 0;  // the cut, or the return
        std::int64_t askAtMs = 0;  // when it is asked (again)
    };
    std::optional<Recovery> recovery_;
    int asked_ = 0;          // the streams asked for: only the last one's answer counts
    int answered_ = 0;       // the last of them answered
    double lastCutAt_ = -1;  // where the stream was last cut
    player::WakeDetector wake_;
    std::int64_t jumpSinceMs_ = -1;  // a jump waits for its data since then
    std::int64_t lastSeekPressMs_ = 0;
    std::int64_t holdStartMs_ = 0;
    int lastDirection_ = 0;
    std::int64_t statsStart_ = 0;
    int pictures_ = 0;
};

}  // namespace

std::unique_ptr<ui::Screen> makePlayer(AppSession& session, jellyfin::Item item, std::int64_t startTicks,
                                       std::string mediaSourceId, double speed) {
    return std::make_unique<PlayerScreen>(session, std::move(item), startTicks, std::move(mediaSourceId), speed);
}

}  // namespace playfin::app
