#pragma once

#include <memory>
#include <string>
#include <vector>

#include "core/result.hpp"
#include "core/task.hpp"
#include "jellyfin/client.hpp"
#include "net/http.hpp"
#include "seerr/models.hpp"

namespace playfin::seerr {

struct SearchAnswer {
    Failure failure = Failure::None;
    std::vector<Title> titles;
};

struct QuotaAnswer {
    Failure failure = Failure::None;
    Quotas quotas;
};

struct DetailsAnswer {
    Failure failure = Failure::None;
    Details details;
};

// One way to reach Seerr. Blocking: call from worker threads. A server that cannot be reached, or an answer that
// cannot be read, is Failure::Unreachable or Other: never an exception, never the server's own words.
class Backend {
public:
    virtual ~Backend() = default;
    // `language`: the UI's tag ("fr", "pt", "zh-Hans"…), for the titles and overviews where the way allows it.
    virtual SearchAnswer search(const std::string& term, const std::string& language, const core::CancelToken& token) = 0;
    virtual DetailsAnswer details(Kind kind, int tmdbId, const std::string& language, const core::CancelToken& token) = 0;
    // A film; or a series: the seasons listed, every season when the list is empty.
    virtual Failure request(Kind kind, int tmdbId, const std::vector<int>& seasons, const core::CancelToken& token) = 0;
    // What the account may still ask for. (A refusal for a quota is not always told apart from another refusal:
    // through the extension it reads as NotAllowed; this says which it was.)
    virtual QuotaAnswer quota(const core::CancelToken& token) = 0;
};

// The Jellyfin Enhanced extension on the Jellyfin server: Ready when it reaches a Seerr that knows this user,
// Unlinked when Seerr does not know the user yet (every request would be refused), Absent otherwise.
enum class Probe { Ready, Unlinked, Absent };
Probe probeExtension(const jellyfin::Client& client, const core::CancelToken& token = {});

// Through the extension's routes on the Jellyfin server, with the Jellyfin session.
std::unique_ptr<Backend> makeExtensionBackend(std::shared_ptr<const jellyfin::Client> client);

// Seerr's own address as typed: trimmed, without a final "/", "http://" added when no scheme was given; "" when it
// is not an http or https address.
std::string normalizeSeerrUrl(const std::string& typed);

// Signs in to the Seerr at `url` as the Jellyfin user of `client`, with no password: Seerr starts a Quick Connect,
// `client` approves its code on the Jellyfin server, Seerr gives its session cookie ("connect.sid=…"), returned.
// ErrorKind::UnsupportedServer when Quick Connect is off on the Jellyfin server; Unauthorized when Seerr refuses
// the user; Network / Timeout / Tls / BadResponse otherwise. https is checked against the CA list.
core::Result<std::string> signInDirect(const net::HttpClient& http, const jellyfin::Client& client, const std::string& url,
                                       const core::CancelToken& token = {});

// Ends the session `cookie` at the Seerr at `url` (best effort: the answer is not looked at).
void signOutDirect(const net::HttpClient& http, const std::string& url, const std::string& cookie);

// Seerr's own API at `url` with the session `cookie`.
std::unique_ptr<Backend> makeDirectBackend(const net::HttpClient& http, std::string url, std::string cookie);

}  // namespace playfin::seerr
