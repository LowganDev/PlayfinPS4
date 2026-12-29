#pragma once

#include <atomic>
#include <mutex>
#include <string>
#include <vector>

#include "support/fake_server.hpp"

namespace playfin::test {

// A small Jellyfin 10.10 server: user "demo" / "secret" (token "tok-demo"), libraries "lib-movies" (250 generated
// movies, paged) and "lib-shows" (series "s-1" with seasons "se-1", "se-2"), Quick Connect code 123456.
class FakeJellyfin {
public:
    static constexpr int kMovieCount = 250;

    explicit FakeJellyfin(TlsMode mode = TlsMode::None, std::string version = "10.10.7", int port = 0);

    std::string baseUrl() const { return server_.baseUrl(); }
    void approveQuickConnect() { approved_ = true; }
    // The user views of the test server (Live TV, music, playlists, recordings) instead of movies and shows.
    void showMediaViews() { mediaViews_ = true; }
    // Where the live channels' tuner streams from (their PlaybackInfo's Path): this server's /iptv/ch1 unless set.
    void setLiveSource(std::string url) { liveSource_ = std::move(url); }
    // GitHub's latest release at /github/latest: `version`, its package (`package`, digest included) at
    // /github/Playfin.pkg; an empty version answers 404.
    void publishRelease(std::string version, std::string package);
    // The README's screenshots: a "Films" library of the Blender Foundation's open films, their posters and
    // backdrops read from `dir` (<id>-primary.jpg, <id>-backdrop.jpg; scripts/readme-shots.sh fetches them).
    void showcase(std::string dir);

    // The Jellyfin Enhanced extension's Seerr routes (/JellyfinEnhanced/jellyseerr/…): not installed unless set.
    enum class Extension { Absent, Ready, Unlinked };
    void setExtension(Extension extension) { extension_ = extension; }
    // This server is also a Seerr at /api/v1 (session cookie kSeerrCookie, given by its Quick Connect sign-in once
    // /QuickConnect/Authorize approved the code "SEERR1"). A film or series asked for twice answers 409.
    static constexpr const char* kSeerrCookie = "connect.sid=s%3Atest-session";
    void setQuickConnectEnabled(bool enabled) { quickConnect_ = enabled; }
    void endSeerrSession() { seerrSignedOut_ = true; }
    // The session cookie is no longer known (401) until a new sign-in, which gives it again.
    void expireSeerrSession() { seerrExpired_ = true; }
    int seerrRequests() const { return seerrRequests_; }
    // The account's request limit: what is left for films and for series' seasons (-1, the default: no limit).
    // A request over it is refused as the real ones are (Seerr: 403 "… Quota exceeded."; the extension: its own
    // 403 that does not say why); a granted one counts (a season each for a series).
    void setSeerrQuota(int films, int seasons) {
        filmsLeft_ = films;
        seasonsLeft_ = seasons;
    }
    std::string seerrRequestBody() const;  // the last request for a title, by either way

    // Every video is a film of 30 s instead of the clip: its file, or a transcode (HLS, segments of 2 s).
    enum class Film { None, File, Transcode };
    void showFilm(Film film) { film_ = film; }
    // The streams of the next `answers` PlaybackInfo hold nothing past `seconds` (even), though they announce 30 s.
    void cutFilm(int seconds, int answers) {
        cutSeconds_ = seconds;
        cutsLeft_ = answers;
    }
    // The first of the transcode's segments asked from `seconds` on comes `ms` late, or once releaseFilm() lets it go.
    void holdFilm(int seconds, int ms) {
        heldSeconds_ = seconds;
        heldMs_ = ms;
    }
    void releaseFilm() { released_ = true; }
    // The network is away: every connection ends without its answer.
    void setAway(bool away) { away_ = away; }
    // The next request for a series' episodes ends without its answer, `ms` late.
    void loseEpisodes(int ms) { episodesLostMs_ = ms; }
    // PlaybackInfo refused with this HTTP status (200: answered), or answered `ms` late.
    void setPlaybackInfoStatus(int status) { playbackInfoStatus_ = status; }
    void delayPlaybackInfo(int ms) { playbackInfoDelayMs_ = ms; }

    struct Seen {
        std::string method;
        std::string path;
        std::string target;  // path + raw query
        std::string authorization;
        std::string body;
        std::string range;  // the Range header, if any
    };
    Seen last() const;
    // POSTs to /Sessions/Playing, /Sessions/Playing/Progress and /Sessions/Playing/Stopped, in order
    std::vector<Seen> reports() const;
    // every request, in order (bodies only for PlaybackInfo and the reports)
    std::vector<Seen> requests() const;
    // how many requests had this path
    int count(const std::string& path) const;
    std::string playbackInfoBody() const;
    std::vector<std::string> playbackInfoBodies() const;  // of all those answered, in order
    std::string timerBody() const;  // the last POST /LiveTv/Timers

private:
    bool serveShowcase(const httplib::Request& req, httplib::Response& res) const;
    FakeServer server_;
    std::string version_;
    std::atomic<bool> approved_{false};
    std::atomic<bool> mediaViews_{false};
    std::atomic<Extension> extension_{Extension::Absent};
    std::atomic<bool> quickConnect_{true};
    std::atomic<bool> seerrApproved_{false};
    std::atomic<bool> seerrSignedOut_{false};
    std::atomic<bool> seerrExpired_{false};
    std::atomic<int> seerrRequests_{0};
    std::atomic<int> filmsLeft_{-1};
    std::atomic<int> seasonsLeft_{-1};
    std::atomic<Film> film_{Film::None};
    std::atomic<int> cutSeconds_{0};
    std::atomic<int> cutsLeft_{0};
    std::atomic<bool> cut_{false};  // the streams of the last PlaybackInfo are cut
    std::atomic<int> heldSeconds_{0};
    std::atomic<int> heldMs_{0};
    std::atomic<bool> released_{false};
    std::atomic<bool> away_{false};
    std::atomic<int> episodesLostMs_{-1};
    std::atomic<int> playbackInfoStatus_{200};
    std::atomic<int> playbackInfoDelayMs_{0};
    std::atomic<int> liveOpened_{0};
    std::string seerrRequestBody_;
    std::string liveSource_;  // set before the server answers (tests set it before playing)
    mutable std::mutex mutex_;
    Seen last_;
    std::vector<Seen> reports_;
    std::vector<Seen> requests_;
    std::vector<std::string> playbackInfoBodies_;
    std::string timerBody_;
    std::string showcaseDir_;
    std::string releaseVersion_;
    std::string releasePackage_;
};

}  // namespace playfin::test
