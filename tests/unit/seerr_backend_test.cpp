#include <doctest/doctest.h>

#include <memory>
#include <string>

#include "jellyfin/client.hpp"
#include "seerr/backend.hpp"
#include "support/fake_jellyfin.hpp"

using namespace playfin;
using seerr::Failure;
using seerr::Kind;
using test::FakeJellyfin;

namespace {

net::HttpClient http() {
    net::HttpConfig config;
    config.caFile = test::fixturePath("tls/ca.crt");
    return net::HttpClient(config);
}

jellyfin::Session session(const std::string& baseUrl, const std::string& token = "tok-demo") {
    jellyfin::Session s;
    s.baseUrl = baseUrl;
    s.deviceId = "dev-1";
    s.deviceName = "Linux";
    s.userId = "u-demo";
    s.token = token;
    return s;
}

}  // namespace

TEST_CASE("seerr extension: absent, ready, and a user Seerr does not know") {
    FakeJellyfin server;
    const auto client = http();
    const jellyfin::Client jellyfin(client, session(server.baseUrl()));
    CHECK(seerr::probeExtension(jellyfin) == seerr::Probe::Absent);
    server.setExtension(FakeJellyfin::Extension::Ready);
    CHECK(seerr::probeExtension(jellyfin) == seerr::Probe::Ready);
    server.setExtension(FakeJellyfin::Extension::Unlinked);
    CHECK(seerr::probeExtension(jellyfin) == seerr::Probe::Unlinked);
    // a server that is not there, a session that is refused
    const jellyfin::Client nowhere(client, session("http://127.0.0.1:9"));
    CHECK(seerr::probeExtension(nowhere) == seerr::Probe::Absent);
    server.setExtension(FakeJellyfin::Extension::Ready);
    const jellyfin::Client stranger(client, session(server.baseUrl(), "tok-other"));
    CHECK(seerr::probeExtension(stranger) == seerr::Probe::Absent);
}

TEST_CASE("seerr extension: search, a title, a request, the same request again") {
    FakeJellyfin server;
    server.setExtension(FakeJellyfin::Extension::Ready);
    const auto client = http();
    const auto backend = seerr::makeExtensionBackend(std::make_shared<const jellyfin::Client>(client, session(server.baseUrl())));

    const auto found = backend->search("alien & co", "fr", {});
    CHECK(found.failure == Failure::None);
    CHECK(!found.titles.empty());
    CHECK(server.last().target == "/JellyfinEnhanced/jellyseerr/search?query=alien%20%26%20co&page=1&language=fr");
    CHECK(backend->search("nothing", "fr", {}).titles.empty());

    const auto series = backend->details(Kind::Series, 62560, "fr", {});
    CHECK(series.failure == Failure::None);
    CHECK(!series.details.seasons.empty());
    CHECK(server.last().target == "/JellyfinEnhanced/jellyseerr/tv/62560");
    CHECK(backend->details(Kind::Movie, 28, "fr", {}).details.title.kind == Kind::Movie);

    CHECK(backend->request(Kind::Movie, 28, {}, {}) == Failure::None);
    CHECK(server.seerrRequestBody() == R"({"mediaType":"movie","mediaId":28})");
    CHECK(backend->request(Kind::Movie, 28, {}, {}) == Failure::AlreadyRequested);
    CHECK(server.seerrRequests() == 1);
    CHECK(backend->request(Kind::Series, 62560, {}, {}) == Failure::None);
    CHECK(server.seerrRequestBody() == R"({"mediaType":"tv","mediaId":62560,"seasons":"all"})");
    CHECK(backend->request(Kind::Series, 62560, {2, 3}, {}) == Failure::None);
    CHECK(server.seerrRequestBody() == R"({"mediaType":"tv","mediaId":62560,"seasons":[2,3]})");
}

TEST_CASE("seerr extension: an unknown user and a server that went away are failures, not crashes") {
    FakeJellyfin server;
    server.setExtension(FakeJellyfin::Extension::Unlinked);
    const auto client = http();
    const auto backend = seerr::makeExtensionBackend(std::make_shared<const jellyfin::Client>(client, session(server.baseUrl())));
    CHECK(backend->search("alien", "en", {}).failure == Failure::Unlinked);
    CHECK(backend->details(Kind::Movie, 28, "en", {}).failure == Failure::Unlinked);
    CHECK(backend->request(Kind::Movie, 28, {}, {}) == Failure::Unlinked);
    CHECK(server.seerrRequests() == 0);
    const auto gone = seerr::makeExtensionBackend(std::make_shared<const jellyfin::Client>(client, session("http://127.0.0.1:9")));
    CHECK(gone->search("alien", "en", {}).failure == Failure::Unreachable);
    CHECK(gone->request(Kind::Movie, 28, {}, {}) == Failure::Unreachable);
}

TEST_CASE("seerr direct: signs in through Quick Connect with no password and keeps the cookie") {
    FakeJellyfin server;
    const auto client = http();
    const jellyfin::Client jellyfin(client, session(server.baseUrl()));
    const auto cookie = seerr::signInDirect(client, jellyfin, server.baseUrl());
    REQUIRE(cookie.ok());
    CHECK(cookie.value() == FakeJellyfin::kSeerrCookie);
    CHECK(server.count("/QuickConnect/Authorize") == 1);
}

TEST_CASE("seerr direct: Quick Connect off, a refused Jellyfin session, an address that is not a Seerr") {
    FakeJellyfin server;
    const auto client = http();
    {
        const jellyfin::Client stranger(client, session(server.baseUrl(), "tok-other"));
        const auto cookie = seerr::signInDirect(client, stranger, server.baseUrl());
        REQUIRE(!cookie.ok());
        CHECK(cookie.error().kind == core::ErrorKind::Unauthorized);
    }
    const jellyfin::Client jellyfin(client, session(server.baseUrl()));
    {
        const auto cookie = seerr::signInDirect(client, jellyfin, server.baseUrl() + "/Users");
        REQUIRE(!cookie.ok());
        CHECK(cookie.error().kind == core::ErrorKind::BadResponse);
    }
    CHECK(!seerr::signInDirect(client, jellyfin, "http://127.0.0.1:9").ok());
    server.setQuickConnectEnabled(false);
    const int before = server.count("/api/v1/auth/jellyfin/quickconnect/initiate");
    const auto cookie = seerr::signInDirect(client, jellyfin, server.baseUrl());
    REQUIRE(!cookie.ok());
    CHECK(cookie.error().kind == core::ErrorKind::UnsupportedServer);
    CHECK(server.count("/api/v1/auth/jellyfin/quickconnect/initiate") == before);
}

TEST_CASE("seerr direct: search in the UI's language, a title, a request, the same request again") {
    FakeJellyfin server;
    const auto client = http();
    const auto backend = seerr::makeDirectBackend(client, server.baseUrl(), FakeJellyfin::kSeerrCookie);

    const auto found = backend->search("alien", "zh-Hans", {});
    CHECK(found.failure == Failure::None);
    CHECK(!found.titles.empty());
    CHECK(server.last().target == "/api/v1/search?query=alien&page=1&language=zh-CN");
    const auto series = backend->details(Kind::Series, 62560, "fr", {});
    CHECK(series.failure == Failure::None);
    CHECK(server.last().target == "/api/v1/tv/62560?language=fr");

    CHECK(backend->request(Kind::Movie, 28, {}, {}) == Failure::None);
    CHECK(backend->request(Kind::Movie, 28, {}, {}) == Failure::AlreadyRequested);
    CHECK(server.seerrRequests() == 1);
}

TEST_CASE("seerr direct: a cookie Seerr does not know, a session that ended, a Seerr that went away") {
    FakeJellyfin server;
    const auto client = http();
    const auto stranger = seerr::makeDirectBackend(client, server.baseUrl(), "connect.sid=other");
    // Seerr answers a cookie it does not know as it does someone without the right (seen on 3.5.2)
    CHECK(stranger->search("alien", "en", {}).failure == Failure::NotAllowed);
    CHECK(stranger->request(Kind::Movie, 28, {}, {}) == Failure::NotAllowed);
    const auto backend = seerr::makeDirectBackend(client, server.baseUrl(), FakeJellyfin::kSeerrCookie);
    server.endSeerrSession();
    CHECK(backend->details(Kind::Movie, 28, "en", {}).failure == Failure::NotAllowed);
    const auto gone = seerr::makeDirectBackend(client, "http://127.0.0.1:9", FakeJellyfin::kSeerrCookie);
    CHECK(gone->search("alien", "en", {}).failure == Failure::Unreachable);
}

TEST_CASE("seerr address: tidied as typed, refused when it is not an http address") {
    CHECK(seerr::normalizeSeerrUrl("  seerr.lan:5055/ ") == "http://seerr.lan:5055");
    CHECK(seerr::normalizeSeerrUrl("https://requests.example.org/seerr//") == "https://requests.example.org/seerr");
    CHECK(seerr::normalizeSeerrUrl("").empty());
    CHECK(seerr::normalizeSeerrUrl("ftp://seerr.lan").empty());
    CHECK(seerr::normalizeSeerrUrl("http://").empty());
    CHECK(seerr::normalizeSeerrUrl("http://user:pw@seerr.lan").empty());
    CHECK(seerr::normalizeSeerrUrl("http://seerr.lan/?x=1").empty());
    CHECK(seerr::normalizeSeerrUrl("seerr lan").empty());
}

TEST_CASE("seerr search: the pages are joined, a title is kept once, the known film named as typed comes first") {
    FakeJellyfin server;
    server.setExtension(FakeJellyfin::Extension::Ready);
    const auto client = http();
    const auto direct = seerr::makeDirectBackend(client, server.baseUrl(), FakeJellyfin::kSeerrCookie);
    const auto found = direct->search("many", "fr", {});
    REQUIRE(found.titles.size() == 3);
    CHECK(found.titles[0].name == "Many");
    CHECK(found.titles[1].name == "Many Days");
    CHECK(found.titles[2].name == "Too Many Cooks");
    CHECK(server.count("/api/v1/search") == 2);
    CHECK(server.last().target == "/api/v1/search?query=many&page=2&language=fr");
    const auto extension = seerr::makeExtensionBackend(std::make_shared<const jellyfin::Client>(client, session(server.baseUrl())));
    CHECK(extension->search("many", "fr", {}).titles.size() == 3);
    CHECK(server.last().target == "/JellyfinEnhanced/jellyseerr/search?query=many&page=2&language=fr");
    // one page: one request
    CHECK(direct->search("alien", "fr", {}).failure == Failure::None);
    CHECK(server.count("/api/v1/search") == 3);
}

TEST_CASE("seerr quota: asked through the extension and directly (the user's id first, once)") {
    FakeJellyfin server;
    server.setExtension(FakeJellyfin::Extension::Ready);
    const auto client = http();
    const auto extension = seerr::makeExtensionBackend(std::make_shared<const jellyfin::Client>(client, session(server.baseUrl())));
    CHECK_FALSE(extension->quota({}).quotas.movie.limited);
    server.setSeerrQuota(2, 0);
    auto answer = extension->quota({});
    CHECK(answer.failure == Failure::None);
    CHECK(answer.quotas.movie.remaining == 2);
    CHECK(answer.quotas.series.limited);
    CHECK(answer.quotas.series.remaining == 0);
    const auto direct = seerr::makeDirectBackend(client, server.baseUrl(), FakeJellyfin::kSeerrCookie);
    CHECK(direct->quota({}).quotas.movie.remaining == 2);
    CHECK(direct->quota({}).quotas.movie.remaining == 2);
    CHECK(server.count("/api/v1/auth/me") == 1);
    CHECK(server.count("/api/v1/user/2/quota") == 2);
    CHECK(direct->request(Kind::Series, 62560, {1}, {}) == Failure::QuotaReached);
    CHECK(extension->request(Kind::Series, 62560, {1}, {}) == Failure::NotAllowed);  // it does not say why
    const auto stranger = seerr::makeDirectBackend(client, server.baseUrl(), "connect.sid=other");
    CHECK(stranger->quota({}).failure != Failure::None);
}
