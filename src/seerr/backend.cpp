#include "seerr/backend.hpp"

#include <mutex>
#include <utility>

#include "jellyfin/json.hpp"
#include "net/url.hpp"
#include "seerr/parse.hpp"

namespace playfin::seerr {

namespace {

namespace json = jellyfin::json;

constexpr std::size_t kMaxReply = 4u * 1024u * 1024u;  // a series' page is about 100 KB
constexpr char kExtension[] = "/JellyfinEnhanced/jellyseerr";
constexpr char kApi[] = "/api/v1";

// Seerr's language tags: two letters, except Chinese
std::string seerrLanguage(const std::string& tag) {
    if (tag == "zh-Hans") {
        return "zh-CN";
    }
    if (tag == "zh-Hant") {
        return "zh-TW";
    }
    return tag.size() >= 2 ? tag.substr(0, 2) : std::string("en");
}

std::string requestBody(Kind kind, int tmdbId, const std::vector<int>& seasons) {
    json::Writer writer;
    writer.object();
    writer.key("mediaType").value(std::string(kind == Kind::Movie ? "movie" : "tv"));
    writer.key("mediaId").value(tmdbId);
    if (kind == Kind::Series) {
        if (seasons.empty()) {
            writer.key("seasons").value(std::string("all"));
        } else {
            writer.key("seasons").array();
            for (const int season : seasons) {
                writer.value(season);
            }
            writer.end();
        }
    }
    writer.end();
    return writer.str();
}

SearchAnswer searchAnswer(const core::Result<net::HttpResponse>& response, int* totalPages = nullptr) {
    SearchAnswer answer;
    if (!response.ok()) {
        answer.failure = Failure::Unreachable;
        return answer;
    }
    answer.failure = failureOf(response.value().status, response.value().body);
    if (answer.failure == Failure::None) {
        auto titles = parseSearch(response.value().body, totalPages);
        if (titles.ok()) {
            answer.titles = std::move(titles.value());
        } else {
            answer.failure = Failure::Other;
        }
    }
    return answer;
}

DetailsAnswer detailsAnswer(const core::Result<net::HttpResponse>& response, Kind kind) {
    DetailsAnswer answer;
    if (!response.ok()) {
        answer.failure = Failure::Unreachable;
        return answer;
    }
    answer.failure = failureOf(response.value().status, response.value().body);
    if (answer.failure == Failure::None) {
        auto details = parseDetails(response.value().body, kind);
        if (details.ok()) {
            answer.details = std::move(details.value());
        } else {
            answer.failure = Failure::Other;
        }
    }
    return answer;
}

QuotaAnswer quotaAnswer(const core::Result<net::HttpResponse>& response) {
    QuotaAnswer answer;
    if (!response.ok()) {
        answer.failure = Failure::Unreachable;
        return answer;
    }
    answer.failure = failureOf(response.value().status, response.value().body);
    if (answer.failure == Failure::None) {
        auto quotas = parseQuotas(response.value().body);
        if (quotas.ok()) {
            answer.quotas = quotas.value();
        } else {
            answer.failure = Failure::Other;
        }
    }
    return answer;
}

Failure requestFailure(const core::Result<net::HttpResponse>& response) {
    return response.ok() ? failureOf(response.value().status, response.value().body) : Failure::Unreachable;
}

constexpr int kSearchPages = 3;  // 60 results: enough for the title looked for to be among them
// A search must not keep the user waiting on a slow line: the first page gets some time, the next ones little
// (what came is shown without them).
constexpr long kFirstPageMs = 12000;
constexpr long kNextPageMs = 5000;
long pageTimeout(int page) { return page == 1 ? kFirstPageMs : kNextPageMs; }

// The first pages of a search (`ask(page)` fetches one), without the same title twice, in the order rankTitles
// gives. A later page that fails is left out: what the first ones gave is shown.
template <typename Ask>
SearchAnswer searchRanked(const std::string& term, const core::CancelToken& token, Ask ask) {
    SearchAnswer all;
    int pages = 1;
    for (int page = 1; page <= kSearchPages && page <= pages && !token.cancelled(); ++page) {
        int total = 0;
        SearchAnswer one = searchAnswer(ask(page), &total);
        if (one.failure != Failure::None) {
            if (page == 1) {
                return one;
            }
            break;
        }
        pages = total;
        std::size_t added = 0;
        for (Title& title : one.titles) {
            bool known = false;
            for (const Title& have : all.titles) {
                known = known || (have.kind == title.kind && have.tmdbId == title.tmdbId);
            }
            if (!known) {
                all.titles.push_back(std::move(title));
                ++added;
            }
        }
        if (added == 0) {
            break;  // a way that gives the same page whatever is asked
        }
    }
    rankTitles(all.titles, term);
    return all;
}

const char* pathOf(Kind kind) { return kind == Kind::Movie ? "/movie/" : "/tv/"; }

class ExtensionBackend : public Backend {
public:
    explicit ExtensionBackend(std::shared_ptr<const jellyfin::Client> client) : client_(std::move(client)) {}

    SearchAnswer search(const std::string& term, const std::string& language, const core::CancelToken& token) override {
        return searchRanked(term, token, [&](int page) {
            return client_->plugin("GET",
                                   kExtension + ("/search" + net::Query()
                                                                 .add("query", term)
                                                                 .add("page", page)
                                                                 .add("language", seerrLanguage(language))
                                                                 .str()),
                                   {}, token, pageTimeout(page));
        });
    }
    DetailsAnswer details(Kind kind, int tmdbId, const std::string&, const core::CancelToken& token) override {
        return detailsAnswer(client_->plugin("GET", kExtension + (pathOf(kind) + std::to_string(tmdbId)), {}, token), kind);
    }
    Failure request(Kind kind, int tmdbId, const std::vector<int>& seasons, const core::CancelToken& token) override {
        return requestFailure(client_->plugin("POST", std::string(kExtension) + "/request", requestBody(kind, tmdbId, seasons), token));
    }
    QuotaAnswer quota(const core::CancelToken& token) override {
        return quotaAnswer(client_->plugin("GET", std::string(kExtension) + "/quota", {}, token, kFirstPageMs));
    }

private:
    std::shared_ptr<const jellyfin::Client> client_;
};

class DirectBackend : public Backend {
public:
    DirectBackend(const net::HttpClient& http, std::string url, std::string cookie)
        : http_(http), url_(std::move(url)), cookie_(std::move(cookie)) {}

    SearchAnswer search(const std::string& term, const std::string& language, const core::CancelToken& token) override {
        return searchRanked(term, token, [&](int page) {
            return send("GET",
                        "/search" + net::Query().add("query", term).add("page", page).add("language", seerrLanguage(language)).str(),
                        {}, token, pageTimeout(page));
        });
    }
    DetailsAnswer details(Kind kind, int tmdbId, const std::string& language, const core::CancelToken& token) override {
        return detailsAnswer(send("GET", pathOf(kind) + std::to_string(tmdbId) + net::Query().add("language", seerrLanguage(language)).str(), {}, token), kind);
    }
    Failure request(Kind kind, int tmdbId, const std::vector<int>& seasons, const core::CancelToken& token) override {
        return requestFailure(send("POST", "/request", requestBody(kind, tmdbId, seasons), token));
    }
    QuotaAnswer quota(const core::CancelToken& token) override {
        int user = 0;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            user = user_;
        }
        if (user <= 0) {  // Seerr's quota is asked by the user's id: its own account says which
            const auto me = send("GET", "/auth/me", {}, token, kFirstPageMs);
            if (!me.ok()) {
                return quotaAnswer(me);
            }
            const Failure failure = failureOf(me.value().status, me.value().body);
            user = parseUserId(me.value().body);
            if (failure != Failure::None || user <= 0) {
                QuotaAnswer answer;
                answer.failure = failure != Failure::None ? failure : Failure::Other;
                return answer;
            }
            std::lock_guard<std::mutex> lock(mutex_);
            user_ = user;
        }
        return quotaAnswer(send("GET", "/user/" + std::to_string(user) + "/quota", {}, token, kFirstPageMs));
    }

private:
    core::Result<net::HttpResponse> send(const char* method, const std::string& path, const std::string& body,
                                         const core::CancelToken& token, long timeoutMs = 20000) const {
        net::HttpRequest request;
        request.method = method;
        request.url = url_ + kApi + path;
        request.maxBodyBytes = kMaxReply;
        request.timeoutMs = timeoutMs;
        request.headers = {{"Accept", "application/json"}, {"Cookie", cookie_}};
        if (!body.empty()) {
            request.headers.emplace_back("Content-Type", "application/json");
        }
        request.body = body;
        return http_.send(request, {}, token);
    }

    const net::HttpClient& http_;
    std::string url_;
    std::string cookie_;
    std::mutex mutex_;
    int user_ = 0;  // the Seerr user's id, once asked
};

// the session cookie among those a response set ("" when it set none)
std::string sessionCookie(const net::HttpResponse& response) {
    for (const std::string& cookie : response.setCookies) {
        if (cookie.rfind("connect.sid=", 0) == 0 && cookie.size() > 12 && cookie.find_first_of("\r\n") == std::string::npos) {
            return cookie;
        }
    }
    return {};
}

}  // namespace

Probe probeExtension(const jellyfin::Client& client, const core::CancelToken& token) {
    const auto status = client.plugin("GET", std::string(kExtension) + "/status", {}, token);
    if (!status.ok() || status.value().status != 200) {
        return Probe::Absent;
    }
    const auto active = json::Document::parse(status.value().body);
    if (!active || !json::boolean(active->root(), "active")) {
        return Probe::Absent;
    }
    const auto user = client.plugin("GET", std::string(kExtension) + "/user-status", {}, token);
    if (!user.ok() || user.value().status != 200) {
        return Probe::Absent;
    }
    const auto linked = json::Document::parse(user.value().body);
    if (!linked) {
        return Probe::Absent;
    }
    return json::boolean(linked->root(), "userFound") ? Probe::Ready : Probe::Unlinked;
}

std::unique_ptr<Backend> makeExtensionBackend(std::shared_ptr<const jellyfin::Client> client) {
    return std::make_unique<ExtensionBackend>(std::move(client));
}

std::string normalizeSeerrUrl(const std::string& typed) {
    std::size_t begin = 0;
    std::size_t end = typed.size();
    while (begin < end && (typed[begin] == ' ' || typed[begin] == '\t')) {
        ++begin;
    }
    while (end > begin && (typed[end - 1] == ' ' || typed[end - 1] == '\t')) {
        --end;
    }
    std::string url = typed.substr(begin, end - begin);
    if (url.empty() || url.size() > 300) {
        return {};
    }
    if (url.find("://") == std::string::npos) {
        url = "http://" + url;
    }
    const bool http = url.rfind("http://", 0) == 0;
    const bool https = url.rfind("https://", 0) == 0;
    const std::size_t host = http ? 7 : 8;
    if (!http && !https) {
        return {};
    }
    while (url.size() > host && url.back() == '/') {
        url.pop_back();
    }
    if (url.size() <= host || url[host] == '/' || url[host] == ':') {
        return {};
    }
    for (const char c : url) {
        if (static_cast<unsigned char>(c) <= ' ' || c == '"' || c == '<' || c == '>' || c == '?' || c == '#' || c == '@') {
            return {};
        }
    }
    return url;
}

core::Result<std::string> signInDirect(const net::HttpClient& http, const jellyfin::Client& client, const std::string& url,
                                       const core::CancelToken& token) {
    const auto enabled = client.quickConnectEnabled(token);
    if (enabled.ok() && !enabled.value()) {
        return core::makeError(core::ErrorKind::UnsupportedServer, "Quick Connect is off on the Jellyfin server");
    }
    std::string cookie;
    const auto call = [&](const std::string& path, const std::string& body) {
        net::HttpRequest request;
        request.method = "POST";
        request.url = url + kApi + path;
        request.maxBodyBytes = 64 * 1024;
        request.timeoutMs = 20000;
        request.headers = {{"Accept", "application/json"}, {"Content-Type", "application/json"}};
        if (!cookie.empty()) {
            request.headers.emplace_back("Cookie", cookie);
        }
        request.body = body.empty() ? "{}" : body;
        auto response = http.send(request, {}, token);
        if (response.ok()) {
            const std::string set = sessionCookie(response.value());
            if (!set.empty()) {
                cookie = set;
            }
        }
        return response;
    };
    const auto started = call("/auth/jellyfin/quickconnect/initiate", {});
    if (!started.ok()) {
        return started.error();
    }
    if (started.value().status != 200) {
        return core::makeError(core::ErrorKind::BadResponse, "Seerr did not start a Quick Connect",
                               static_cast<int>(started.value().status));
    }
    const auto codes = json::Document::parse(started.value().body);
    const std::string code = codes ? json::string(codes->root(), "code") : std::string();
    const std::string secret = codes ? json::string(codes->root(), "secret") : std::string();
    if (code.empty() || secret.empty() || code.size() > 16 || secret.size() > 256) {
        return core::makeError(core::ErrorKind::BadResponse, "Seerr's Quick Connect has no code");
    }
    const auto approved = client.quickConnectAuthorize(code, token);
    if (!approved.ok()) {
        return approved.error();
    }
    if (!approved.value()) {
        return core::makeError(core::ErrorKind::Unauthorized, "the Jellyfin server refused the code");
    }
    const auto finished = call("/auth/jellyfin/quickconnect/authenticate", json::writeObject({{"secret", secret}}));
    if (!finished.ok()) {
        return finished.error();
    }
    if (finished.value().status != 200 || cookie.empty()) {
        return core::makeError(core::ErrorKind::Unauthorized, "Seerr did not sign the user in",
                               static_cast<int>(finished.value().status));
    }
    return cookie;
}

void signOutDirect(const net::HttpClient& http, const std::string& url, const std::string& cookie) {
    net::HttpRequest request;
    request.method = "POST";
    request.url = url + kApi + "/auth/logout";
    request.maxBodyBytes = 64 * 1024;
    request.timeoutMs = 10000;
    request.headers = {{"Accept", "application/json"}, {"Content-Type", "application/json"}, {"Cookie", cookie}};
    request.body = "{}";
    static_cast<void>(http.send(request, {}, {}));
}

std::unique_ptr<Backend> makeDirectBackend(const net::HttpClient& http, std::string url, std::string cookie) {
    return std::make_unique<DirectBackend>(http, std::move(url), std::move(cookie));
}

}  // namespace playfin::seerr
