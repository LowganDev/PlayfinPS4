#include "app/shell/session.hpp"

#include <cstdlib>

#include "app/shell/usb.hpp"

#include <algorithm>
#include <ctime>

#include "app/shell/downloads.hpp"
#include "app/shell/music_player.hpp"
#include "app/shell/tv_guide.hpp"
#include "core/data_dir.hpp"
#include "core/file_io.hpp"
#include "core/log.hpp"
#include "core/version.hpp"
#include "net/url.hpp"
#include "platform/platform.hpp"
#include "seerr/parse.hpp"
#include "ui/application.hpp"

namespace playfin::app {

AppSession::AppSession(net::HttpConfig http, std::string storePath, std::string settingsPath)
    : http_(std::move(http)), storePath_(storePath), settingsPath_(std::move(settingsPath)), store_(std::move(storePath)) {
    if (!settingsPath_.empty()) {
        settings_ = loadSettings(settingsPath_);
    }
    languageAtStart = settings_.language;
}

AppSession::~AppSession() { stopTransfers(); }

core::WorkerPool& AppSession::transfers() {
    if (!transfers_) {
        transfers_ = std::make_unique<core::WorkerPool>(1);
    }
    return *transfers_;
}

TvGuide& AppSession::tvGuide() {
    if (!tvGuide_) {
        tvGuide_ = std::make_unique<TvGuide>(*this);
    }
    return *tvGuide_;
}

void AppSession::stopTransfers() {
    if (downloads_) {
        downloads_->stop();
    }
    if (tvGuide_) {
        tvGuide_->stop();
    }
    if (!transfers_) {
        return;
    }
    if (!transfers_->finish(std::chrono::seconds(3))) {
        // a transfer that does not hear its cancel: left running rather than waited for (the app is closing)
        PF_LOG_WARN("exit: a transfer still running after 3 s, left behind");
        static_cast<void>(transfers_.release());
        return;
    }
    transfers_.reset();
}

// before the client changes: the stop is reported to the server the music came from
void AppSession::stopMusic() {
    if (music_) {
        music_->stop();
    }
}

void AppSession::submit(std::function<void()> job) {
    ui::Application* app = ui::Application::current();
    if (synchronous || app == nullptr) {
        job();
    } else {
        app->pool().submit(std::move(job));
    }
}

MusicPlayer& AppSession::music() {
    if (!music_) {
        music_ = std::make_unique<MusicPlayer>(*this);
    }
    return *music_;
}

Downloads& AppSession::downloads() {
    if (!downloads_) {
        downloads_ = std::make_unique<Downloads>(*this);
        if (downloadsFreeSpace) {
            downloads_->freeSpace = downloadsFreeSpace;
        }
        downloads_->load();
    }
    return *downloads_;
}

std::int64_t AppSession::now() const {
    return fixedNow ? *fixedNow : static_cast<std::int64_t>(std::time(nullptr));
}

int AppSession::utcOffsetMinutes(std::int64_t utc) const {
    return fixedUtcOffset ? *fixedUtcOffset : platform::utcOffsetMinutes(utc);
}

bool AppSession::updateMusic() {
    if (!music_) {
        return false;
    }
    const unsigned before = music_->changes();
    music_->update();
    return music_->changes() != before;
}

bool AppSession::saveSettings() { return !settingsPath_.empty() && app::saveSettings(settingsPath_, settings_); }

core::Result<core::Unit> AppSession::load() {
    storeUsable_ = false;
    data_ = jellyfin::StoreData{};
    if (storePath_.empty()) {
        data_.deviceId = jellyfin::newDeviceId();  // this run only
        return core::makeError(core::ErrorKind::Storage, "no data folder");
    }
    auto loaded = store_.load();
    if (!loaded.ok()) {
        PF_LOG_ERROR("servers.json: %s", loaded.error().message.c_str());
        data_.deviceId = jellyfin::newDeviceId();  // the file is kept as it is: never overwritten
        return loaded.error();
    }
    data_ = std::move(loaded.value());
    storeUsable_ = true;
    return core::Unit{};
}

bool AppSession::save() {
    if (!storeUsable_) {
        return false;
    }
    const auto saved = store_.save(data_);
    if (!saved.ok()) {
        PF_LOG_ERROR("cannot save servers.json: %s", saved.error().message.c_str());
        return false;
    }
    return true;
}

jellyfin::Session AppSession::sessionFor(const std::string& baseUrl) const {
    jellyfin::Session session;
    session.baseUrl = baseUrl;
    session.deviceId = data_.deviceId;
    session.deviceName = jellyfin::defaultDeviceName();
    for (const auto& server : data_.servers) {
        if (server.id == serverId_) {
            session.pin = server.pin;
        }
    }
    return session;
}

void AppSession::setClient(std::shared_ptr<const jellyfin::Client> client) {
    {
        std::lock_guard<std::mutex> lock(mutex_);
        client_ = std::move(client);
    }
    // another server or user: the way to Seerr is theirs to find
    ++requestsGeneration_;
    requestsWay_ = RequestsWay::Unknown;
    requests_.reset();
    findingRequests_ = false;
    requestsWaiters_.clear();
}

namespace {

// Seerr reached directly. Its session ends after some weeks; Seerr then answers a search as it does to someone
// without the right (403). When `mayRenew`, the first such answer signs in again (no password is involved) and
// asks once more; the new cookie is handed to `renewed`, on the calling (worker) thread. Once only: each sign-in
// approves a Quick Connect code with the Jellyfin session, which nobody answering for Seerr may trigger at will.
class DirectRequests : public seerr::Backend {
public:
    DirectRequests(const net::HttpClient& http, std::shared_ptr<const jellyfin::Client> client, std::string url,
                   std::string cookie, bool mayRenew, std::function<void(const std::string&)> renewed)
        : http_(http), client_(std::move(client)), url_(std::move(url)), cookie_(std::move(cookie)),
          mayRenew_(mayRenew), renewed_(std::move(renewed)) {}

    seerr::SearchAnswer search(const std::string& term, const std::string& language, const core::CancelToken& token) override {
        return asked<seerr::SearchAnswer>(token, true, [&](seerr::Backend& way) { return way.search(term, language, token); },
                                          [](seerr::SearchAnswer& answer) -> seerr::Failure& { return answer.failure; });
    }
    seerr::DetailsAnswer details(seerr::Kind kind, int tmdbId, const std::string& language,
                                 const core::CancelToken& token) override {
        return asked<seerr::DetailsAnswer>(token, true, [&](seerr::Backend& way) { return way.details(kind, tmdbId, language, token); },
                                           [](seerr::DetailsAnswer& answer) -> seerr::Failure& { return answer.failure; });
    }
    seerr::Failure request(seerr::Kind kind, int tmdbId, const std::vector<int>& seasons,
                           const core::CancelToken& token) override {
        return asked<seerr::Failure>(token, false, [&](seerr::Backend& way) { return way.request(kind, tmdbId, seasons, token); },
                                     [](seerr::Failure& failure) -> seerr::Failure& { return failure; });
    }

    seerr::QuotaAnswer quota(const core::CancelToken& token) override {
        return asked<seerr::QuotaAnswer>(token, true, [&](seerr::Backend& way) { return way.quota(token); },
                                         [](seerr::QuotaAnswer& answer) -> seerr::Failure& { return answer.failure; });
    }

private:
    std::string cookie() {
        std::lock_guard<std::mutex> lock(mutex_);
        return cookie_;
    }

    // `reading`: a search or a title's page, which every signed-in user may see: refused, the session is gone
    template <typename Answer, typename Ask, typename FailureOf>
    Answer asked(const core::CancelToken& token, bool reading, Ask ask, FailureOf failureOf) {
        const std::string used = cookie();
        Answer answer = ask(*seerr::makeDirectBackend(http_, url_, used));
        seerr::Failure& failure = failureOf(answer);
        if (reading && failure == seerr::Failure::NotAllowed) {
            failure = seerr::Failure::SignedOut;
        }
        if (failure != seerr::Failure::SignedOut || token.cancelled()) {
            return answer;
        }
        std::string fresh;
        {
            std::lock_guard<std::mutex> renewing(renewMutex_);  // one sign-in, whoever asked at the same time
            fresh = cookie();
            if (fresh == used) {
                if (!mayRenew_ || renewedOnce_) {
                    return answer;
                }
                renewedOnce_ = true;
                auto signedIn = seerr::signInDirect(http_, *client_, url_, token);
                if (!signedIn.ok()) {
                    return answer;
                }
                fresh = signedIn.value();
                {
                    std::lock_guard<std::mutex> lock(mutex_);
                    cookie_ = fresh;
                }
                if (renewed_) {
                    renewed_(fresh);
                }
            }
        }
        Answer again = ask(*seerr::makeDirectBackend(http_, url_, fresh));
        seerr::Failure& second = failureOf(again);
        if (reading && second == seerr::Failure::NotAllowed) {
            second = seerr::Failure::SignedOut;
        }
        return again;
    }

    const net::HttpClient& http_;
    std::shared_ptr<const jellyfin::Client> client_;
    std::string url_;
    std::mutex mutex_;
    std::string cookie_;
    std::mutex renewMutex_;
    bool mayRenew_;
    bool renewedOnce_ = false;  // under renewMutex_
    std::function<void(const std::string&)> renewed_;
};

}  // namespace

std::shared_ptr<seerr::Backend> AppSession::directRequests(const std::string& url, const std::string& cookie) {
    const std::weak_ptr<bool> alive = alive_;
    const int generation = requestsGeneration_;
    const std::string serverId = serverId_;
    const std::string userId = data_.lastUserId;
    // the renewed cookie is kept, on the main thread, if this session and its user are still there
    const auto keep = [this, alive, generation, serverId, userId, url](const std::string& cookie) {
        const auto store = [this, alive, generation, serverId, userId, url, cookie] {
            if (alive.expired() || generation != requestsGeneration_) {
                return;
            }
            // only while this Seerr is still the server's and the user still connected to it (not after
            // "Disconnect", nor into the entry of another Seerr connected since)
            jellyfin::StoredServer* stored = jellyfin::findServer(data_, serverId);
            if (stored == nullptr || stored->seerrUrl != url) {
                return;
            }
            for (jellyfin::StoredUser& user : stored->users) {
                if (user.id == userId && !user.seerrCookie.empty()) {
                    user.seerrCookie = cookie;
                    save();
                }
            }
        };
        ui::Application* app = ui::Application::current();
        if (synchronous || app == nullptr) {
            store();
        } else {
            app->mainQueue().post(store);
        }
    };
    // Signing in again by itself is kept for when it opens nothing more than the user already accepted: Seerr over
    // https, or a Jellyfin that is itself on plain http. A Seerr on http beside a Jellyfin on https is connected
    // again by the user, in the settings.
    const bool mayRenew = url.rfind("https://", 0) == 0 || baseUrl_.rfind("https://", 0) != 0;
    return std::make_shared<DirectRequests>(http_, client(), url, cookie, mayRenew, keep);
}

std::string AppSession::seerrUrl() {
    const jellyfin::StoredServer* stored = server();
    return stored != nullptr ? stored->seerrUrl : std::string();
}

void AppSession::finishFindingRequests() {
    const auto waiters = std::move(requestsWaiters_);
    requestsWaiters_.clear();
    for (const auto& waiter : waiters) {
        waiter();
    }
}

void AppSession::findRequests(std::function<void()> done) {
    if (requestsWay_ != RequestsWay::Unknown) {
        if (done) {
            done();
        }
        return;
    }
    if (done) {
        requestsWaiters_.push_back(std::move(done));
    }
    if (findingRequests_) {
        return;
    }
    const auto current = client();
    std::string cookie;
    const std::string url = seerrUrl();
    if (const jellyfin::StoredServer* stored = server()) {
        for (const auto& user : stored->users) {
            if (user.id == data_.lastUserId) {
                cookie = user.seerrCookie;
            }
        }
    }
    const int generation = requestsGeneration_;
    const auto apply = [this, generation, current, url, cookie](seerr::Probe probe) {
        if (generation != requestsGeneration_) {
            return;
        }
        findingRequests_ = false;
        if (requestsWay_ == RequestsWay::Direct && probe != seerr::Probe::Ready) {
            return finishFindingRequests();  // connected in the settings while the server was asked
        }
        if (probe == seerr::Probe::Ready) {
            requestsWay_ = RequestsWay::Extension;
            requests_ = seerr::makeExtensionBackend(current);
        } else if (!url.empty() && !cookie.empty()) {
            requestsWay_ = RequestsWay::Direct;
            requests_ = directRequests(url, cookie);
        } else {
            requestsWay_ = RequestsWay::None;
            requests_.reset();
        }
        PF_LOG_INFO("requests: %s", requestsWay_ == RequestsWay::Extension ? "through the server's extension"
                                    : requestsWay_ == RequestsWay::Direct  ? "through Seerr"
                                                                           : "none");
        finishFindingRequests();
    };
    if (!current || current->session().token.empty()) {
        apply(seerr::Probe::Absent);
        return;
    }
    findingRequests_ = true;
    ui::Application* app = ui::Application::current();
    if (synchronous || app == nullptr) {
        apply(seerr::probeExtension(*current));
        return;
    }
    const std::weak_ptr<bool> alive = alive_;
    core::runAsync<seerr::Probe>(app->pool(), app->mainQueue(), [current] { return seerr::probeExtension(*current); },
                                 [alive, apply](seerr::Probe probe) {
                                     if (!alive.expired()) {
                                         apply(probe);
                                     }
                                 },
                                 core::CancelToken{});
}

void AppSession::connectSeerr(const std::string& url, std::function<void(core::Result<core::Unit>)> done) {
    const auto current = client();
    if (!current || url.empty()) {
        done(core::makeError(core::ErrorKind::InvalidAddress, "no Seerr address"));
        return;
    }
    const int generation = requestsGeneration_;
    const auto apply = [this, generation, url, done](core::Result<std::string> cookie) {
        if (generation != requestsGeneration_) {
            return;
        }
        if (!cookie.ok()) {
            PF_LOG_INFO("requests: Seerr not connected: %s", cookie.error().message.c_str());
            done(cookie.error());
            return;
        }
        if (jellyfin::StoredServer* stored = server()) {
            if (stored->seerrUrl != url) {  // another Seerr: the other users' sessions were the old one's
                for (auto& user : stored->users) {
                    user.seerrCookie.clear();
                }
            }
            stored->seerrUrl = url;
            jellyfin::upsertUser(*stored, data_.lastUserId).seerrCookie = cookie.value();
            save();
        }
        if (requestsWay_ != RequestsWay::Extension) {
            requestsWay_ = RequestsWay::Direct;
            requests_ = directRequests(url, cookie.value());
        }
        done(core::Unit{});
    };
    const net::HttpClient* http = &http_;
    ui::Application* app = ui::Application::current();
    if (synchronous || app == nullptr) {
        apply(seerr::signInDirect(*http, *current, url));
        return;
    }
    const std::weak_ptr<bool> alive = alive_;
    core::runAsync<core::Result<std::string>>(app->pool(), app->mainQueue(),
                                              [http, current, url] { return seerr::signInDirect(*http, *current, url); },
                                              [alive, apply](core::Result<std::string> cookie) {
                                                  if (!alive.expired()) {
                                                      apply(std::move(cookie));
                                                  }
                                              },
                                              core::CancelToken{});
}

void AppSession::disconnectSeerr() {
    jellyfin::StoredServer* stored = server();
    if (stored == nullptr) {
        return;
    }
    const std::string url = stored->seerrUrl;
    std::string mine;
    for (auto& user : stored->users) {
        if (user.id == data_.lastUserId) {
            mine = user.seerrCookie;
        }
        user.seerrCookie.clear();
    }
    stored->seerrUrl.clear();
    save();
    if (requestsWay_ == RequestsWay::Direct) {
        requestsWay_ = RequestsWay::None;
        requests_.reset();
    }
    if (!url.empty() && !mine.empty()) {
        const net::HttpClient* http = &http_;
        submit([http, url, mine] { seerr::signOutDirect(*http, url, mine); });
    }
}

std::shared_ptr<const jellyfin::Client> AppSession::client() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return client_;
}

void AppSession::openServer(const jellyfin::Connection& connection, const std::string& pin) {
    stopMusic();
    jellyfin::StoredServer* known = jellyfin::findServer(data_, connection.info.id);
    const bool fresh = known == nullptr;
    jellyfin::StoredServer& server = jellyfin::upsertServer(data_, connection.info.id);
    if (fresh) {
        server.name = connection.info.name;
    }
    // A new address for a known server is only remembered after a sign-in there: anyone can answer with a
    // server's id, and the saved tokens must not follow.
    const bool knownUrl = std::find(server.urls.begin(), server.urls.end(), connection.baseUrl) != server.urls.end();
    if (fresh || knownUrl) {
        jellyfin::rememberUrl(server, connection.baseUrl);
        if (!pin.empty() && connection.baseUrl.rfind("https://", 0) == 0) {
            server.pin = pin;
        }
    }
    pendingPin_ = pin;
    save();
    useServer(connection.info.id, connection.baseUrl);
}

void AppSession::useServer(const std::string& serverId, const std::string& baseUrl) {
    stopMusic();
    serverId_ = serverId;
    baseUrl_ = baseUrl;
    const jellyfin::StoredServer* known = jellyfin::findServer(data_, serverId);
    addressKnown_ = known != nullptr &&
                    std::find(known->urls.begin(), known->urls.end(), baseUrl) != known->urls.end();
    data_.lastServerId = serverId;
    setClient(std::make_shared<const jellyfin::Client>(http_, sessionFor(baseUrl)));
}

jellyfin::StoredServer* AppSession::server() { return jellyfin::findServer(data_, serverId_); }

void AppSession::signedIn(const jellyfin::AuthResult& auth) {
    stopMusic();
    jellyfin::StoredServer& stored = jellyfin::upsertServer(data_, serverId_);
    if (!addressKnown_) {  // signed in here: the address is now trusted for this server
        jellyfin::rememberUrl(stored, baseUrl_);
        if (!pendingPin_.empty() && baseUrl_.rfind("https://", 0) == 0) {
            stored.pin = pendingPin_;
        }
        addressKnown_ = true;
    }
    jellyfin::StoredUser& user = jellyfin::upsertUser(stored, auth.user.id);
    user.name = auth.user.name;
    user.token = auth.token;
    data_.lastServerId = serverId_;
    data_.lastUserId = auth.user.id;
    rememberProfile();
    save();
    const jellyfin::StoredUser copy = user;  // `user` points into data_.servers
    useStoredUser(copy);
}

bool AppSession::rememberProfile() {
    if (consoleUser.empty() || data_.lastServerId.empty()) {
        return false;
    }
    for (jellyfin::ConsoleProfile& profile : data_.profiles) {
        if (profile.consoleUser == consoleUser) {
            const bool changed = profile.serverId != data_.lastServerId || profile.userId != data_.lastUserId;
            profile.serverId = data_.lastServerId;
            profile.userId = data_.lastUserId;
            return changed;
        }
    }
    data_.profiles.push_back({consoleUser, data_.lastServerId, data_.lastUserId});
    return true;
}

void AppSession::shareSignIn(bool share) {
    data_.sharedServerId = share ? data_.lastServerId : std::string();
    data_.sharedUserId = share ? data_.lastUserId : std::string();
    save();
}

bool AppSession::signInShared() const {
    return !data_.sharedServerId.empty() && data_.sharedServerId == data_.lastServerId &&
           data_.sharedUserId == data_.lastUserId;
}

void AppSession::useStoredUser(const jellyfin::StoredUser& user) {
    stopMusic();
    jellyfin::Session session = sessionFor(baseUrl_);
    session.token = user.token;
    session.userId = user.id;
    // a saved user chosen: the next start goes there (user ids are per server), for this PS4 account too (another
    // account may have chosen the same user last, so the profile is checked even when the last user is unchanged)
    const bool userChanged = data_.lastUserId != user.id;
    data_.lastUserId = user.id;
    if (rememberProfile() || userChanged) {
        save();
    }
    setClient(std::make_shared<const jellyfin::Client>(http_, session));
}

void AppSession::forgetToken() {
    stopMusic();
    if (jellyfin::StoredServer* stored = server()) {
        for (auto& user : stored->users) {
            if (user.id == data_.lastUserId) {
                user.token.clear();
                if (!user.seerrCookie.empty() && !stored->seerrUrl.empty()) {  // the Seerr session goes with it
                    const net::HttpClient* http = &http_;
                    const std::string url = stored->seerrUrl;
                    const std::string cookie = user.seerrCookie;
                    submit([http, url, cookie] { seerr::signOutDirect(*http, url, cookie); });
                }
                user.seerrCookie.clear();
            }
        }
    }
    save();
    setClient(std::make_shared<const jellyfin::Client>(http_, sessionFor(baseUrl_)));
}

core::Result<std::string> AppSession::fetchImage(const std::string& url, const core::CancelToken& token) const {
    // a download's picture: read from the downloads folder only
    if (url.rfind("file://", 0) == 0) {
        const auto folder = core::dataPath("downloads");
        const std::string path = url.substr(7);
        if (!folder || path.rfind(*folder + "/", 0) != 0 || path.find("..") != std::string::npos) {
            return core::makeError(core::ErrorKind::BadResponse, "not a download's picture");
        }
        std::string bytes;
        if (core::readSmallFile(path, 8 * 1024 * 1024, bytes) != core::ReadStatus::Ok) {
            return core::makeError(core::ErrorKind::NotFound, "no picture");
        }
        return bytes;
    }
    if (url.rfind(seerr::kPosterHost, 0) == 0) {
        if (!tmdbPosters) {
            return core::makeError(core::ErrorKind::NotFound, "no posters from outside");
        }
        net::HttpRequest request;
        request.url = url;
        request.maxBodyBytes = 4 * 1024 * 1024;
        request.timeoutMs = 20000;
        auto response = http_.send(request, {}, token);
        if (!response.ok()) {
            return response.error();
        }
        if (response.value().status != 200) {
            return core::makeError(core::ErrorKind::NotFound, "no poster", static_cast<int>(response.value().status));
        }
        return std::move(response.value().body);
    }
    const auto current = client();
    if (!current) {
        return core::makeError(core::ErrorKind::Unauthorized, "no server");
    }
    return current->fetch(url, token);
}

StartTarget startTarget(AppSession& session) {
    jellyfin::StoreData& data = session.data();
    // the PS4 account's own user; the first account of an installation from before 2.0 keeps its sign-in; an
    // account without one takes the shared sign-in, else chooses
    if (!session.consoleUser.empty()) {
        const jellyfin::ConsoleProfile* mine = nullptr;
        for (const auto& profile : data.profiles) {
            mine = profile.consoleUser == session.consoleUser ? &profile : mine;
        }
        if (mine != nullptr) {
            data.lastServerId = mine->serverId;
            data.lastUserId = mine->userId;
        } else if (data.profiles.empty() && !data.lastUserId.empty()) {
            session.rememberProfile();
            session.save();
        } else if (!data.sharedServerId.empty()) {
            data.lastServerId = data.sharedServerId;
            data.lastUserId = data.sharedUserId;
        } else {
            return StartTarget::Servers;
        }
    }
    jellyfin::StoredServer* server = jellyfin::findServer(data, data.lastServerId);
    if (server == nullptr) {
        return StartTarget::Servers;
    }
    const std::string url = !server->lastUrl.empty() ? server->lastUrl
                                                     : (server->urls.empty() ? std::string() : server->urls.front());
    if (!net::parseUrl(url)) {
        return StartTarget::Servers;
    }
    for (const auto& user : server->users) {
        if (user.id == data.lastUserId && !user.token.empty()) {
            session.useServer(server->id, url);
            session.useStoredUser(user);
            return StartTarget::Home;
        }
    }
    return StartTarget::Servers;
}

std::shared_ptr<const net::FtpClient> AppSession::defaultUsbFtp() {
#ifdef PLAYFIN_PS4
    return std::make_shared<const net::FtpClient>(kConsoleFtp);
#else
    const char* base = std::getenv("PLAYFIN_USB_FTP");
    return base != nullptr && *base != '\0' ? std::make_shared<const net::FtpClient>(base) : nullptr;
#endif
}

void AppSession::checkForUpdate(std::function<void()> done) {
    if (updateChecked || updateUrl.empty()) {
        if (done) {
            done();
        }
        return;
    }
    updateChecked = true;
    const net::HttpClient* http = &http_;
    const std::string url = updateUrl;
    const auto apply = [this, done](core::Result<Release> release) {
        if (release.ok() && newerVersion(release.value().version, core::version())) {
            PF_LOG_INFO("update: %s is available", release.value().version.c_str());
            update = release.value();
        } else if (!release.ok()) {
            PF_LOG_INFO("update: not checked: %s", release.error().message.c_str());
            updateChecked = false;  // asked again from the settings
        }
        if (ui::Application* current = ui::Application::current()) {
            current->requestRedraw();  // the settings tab's dot
        }
        if (done) {
            done();
        }
    };
    ui::Application* app = ui::Application::current();
    if (synchronous || app == nullptr) {
        apply(fetchLatestRelease(*http, url));
        return;
    }
    core::runAsync<core::Result<Release>>(app->pool(), app->mainQueue(),
                                          [http, url] { return fetchLatestRelease(*http, url); }, apply,
                                          core::CancelToken{});
}

}  // namespace playfin::app
