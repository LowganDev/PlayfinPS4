#include <doctest/doctest.h>

#include <string>

#include "seerr/parse.hpp"
#include "support/files.hpp"

using namespace playfin;
using playfin::test::readFixture;

TEST_CASE("seerr search: films with their year, poster and state; unknown titles are Missing") {
    const auto before = seerr::parseSearch(readFixture("seerr/search_before.json"));
    REQUIRE(before.ok());
    REQUIRE_FALSE(before.value().empty());
    const seerr::Title& first = before.value().front();
    CHECK(first.kind == seerr::Kind::Movie);
    CHECK(first.tmdbId == 28);
    CHECK(first.name == "Apocalypse Now");
    CHECK(first.year == 1979);
    CHECK(first.posterPath == "/scaiAT7I2KZ2GAeMvoU6Ro1515J.jpg");
    CHECK(first.state == seerr::State::Missing);
    CHECK(first.jellyfinId.empty());
    const auto after = seerr::parseSearch(readFixture("seerr/search_after.json"));
    REQUIRE(after.ok());
    CHECK(after.value().front().tmdbId == 28);
    CHECK(after.value().front().state == seerr::State::Pending);  // asked for since
}

TEST_CASE("seerr search: series take their name and first air year; people are left out; an empty page") {
    const auto tv = seerr::parseSearch(readFixture("seerr/search_tv.json"));
    REQUIRE(tv.ok());
    REQUIRE_FALSE(tv.value().empty());
    CHECK(tv.value().front().kind == seerr::Kind::Series);
    CHECK(tv.value().front().name == "Mr. Robot");
    CHECK(tv.value().front().year == 2015);
    for (const seerr::Title& title : tv.value()) {
        CHECK_FALSE(title.name.empty());
        CHECK(title.tmdbId > 0);
    }
    CHECK(tv.value().size() < 6);  // the page has 6 results, one of them a person
    const auto none = seerr::parseSearch(readFixture("seerr/search_empty.json"));
    REQUIRE(none.ok());
    CHECK(none.value().empty());
}

TEST_CASE("seerr search: every state, a title of the library, and answers that are not a search page") {
    const auto all = seerr::parseSearch(
        R"({"results":[{"id":1,"mediaType":"movie","title":"a","mediaInfo":{"status":1}},)"
        R"({"id":2,"mediaType":"movie","title":"b","mediaInfo":{"status":3}},)"
        R"({"id":3,"mediaType":"tv","name":"c","mediaInfo":{"status":4}},)"
        R"({"id":4,"mediaType":"movie","title":"d","mediaInfo":{"status":5,"jellyfinMediaId":"abc"}},)"
        R"({"id":5,"mediaType":"movie","title":"e","mediaInfo":{"status":6}},)"
        R"({"id":6,"mediaType":"movie","title":"f","mediaInfo":{"status":7}},)"
        R"({"id":0,"mediaType":"movie","title":"no id"},{"id":8,"mediaType":"movie"},{"id":9,"mediaType":"collection","title":"x"}]})");
    REQUIRE(all.ok());
    REQUIRE(all.value().size() == 6);
    CHECK(all.value()[0].state == seerr::State::Missing);
    CHECK(all.value()[1].state == seerr::State::Processing);
    CHECK(all.value()[2].state == seerr::State::Partial);
    CHECK(all.value()[3].state == seerr::State::Available);
    CHECK(all.value()[3].jellyfinId == "abc");
    CHECK(all.value()[4].state == seerr::State::Blocked);
    CHECK(all.value()[5].state == seerr::State::Missing);  // deleted: can be asked for again
    CHECK_FALSE(seerr::parseSearch("not json").ok());
    CHECK_FALSE(seerr::parseSearch(R"({"message":"cookie 'connect.sid' required"})").ok());
    CHECK_FALSE(seerr::parseSearch("[]").ok());
}

TEST_CASE("seerr details: a series' seasons, without the specials, with what was asked for") {
    const auto fresh = seerr::parseDetails(readFixture("seerr/tv_fresh.json"), seerr::Kind::Series);
    REQUIRE(fresh.ok());
    CHECK(fresh.value().title.name == "Mr. Robot");
    CHECK(fresh.value().title.state == seerr::State::Missing);
    REQUIRE(fresh.value().seasons.size() == 4);
    CHECK(fresh.value().seasons[0].number == 1);
    CHECK(fresh.value().seasons[0].episodes == 10);
    CHECK_FALSE(fresh.value().seasons[0].requested);
    const auto asked = seerr::parseDetails(readFixture("seerr/tv_requested.json"), seerr::Kind::Series);
    REQUIRE(asked.ok());
    CHECK(asked.value().title.state == seerr::State::Pending);
    REQUIRE(asked.value().seasons.size() == 4);
    for (const seerr::Season& season : asked.value().seasons) {
        CHECK(season.requested);
        CHECK_FALSE(season.available);
    }
}

TEST_CASE("seerr details: seasons there, seasons refused, and a film") {
    const auto mixed = seerr::parseDetails(
        R"({"id":7,"name":"S","firstAirDate":"2001-02-03","seasons":[{"seasonNumber":0,"episodeCount":3},)"
        R"({"seasonNumber":1,"episodeCount":8},{"seasonNumber":2,"episodeCount":9},{"seasonNumber":3,"episodeCount":10}],)"
        R"("mediaInfo":{"status":4,"jellyfinMediaId":"j1","seasons":[{"seasonNumber":1,"status":5},{"seasonNumber":2,"status":2}],)"
        R"("requests":[{"status":3,"seasons":[{"seasonNumber":3}]},{"status":2,"seasons":[{"seasonNumber":2}]}]}})",
        seerr::Kind::Series);
    REQUIRE(mixed.ok());
    CHECK(mixed.value().title.state == seerr::State::Partial);
    CHECK(mixed.value().title.year == 2001);
    REQUIRE(mixed.value().seasons.size() == 3);
    CHECK(mixed.value().seasons[0].available);
    CHECK_FALSE(mixed.value().seasons[0].requested);
    CHECK(mixed.value().seasons[1].requested);
    CHECK_FALSE(mixed.value().seasons[2].requested);  // its request was refused: it can be asked for again
    const auto film = seerr::parseDetails(readFixture("seerr/movie_requested.json"), seerr::Kind::Movie);
    REQUIRE(film.ok());
    CHECK(film.value().title.kind == seerr::Kind::Movie);
    CHECK(film.value().title.tmdbId == 28);
    CHECK(film.value().title.state == seerr::State::Pending);
    CHECK(film.value().seasons.empty());
    CHECK_FALSE(seerr::parseDetails("{}", seerr::Kind::Movie).ok());
    CHECK_FALSE(seerr::parseDetails("nope", seerr::Kind::Series).ok());
}

TEST_CASE("seerr failures: each recorded refusal, from Seerr and through the extension") {
    using seerr::Failure;
    CHECK(seerr::failureOf(201, readFixture("seerr/request_created.json")) == Failure::None);
    CHECK(seerr::failureOf(200, "{}") == Failure::None);
    CHECK(seerr::failureOf(409, readFixture("seerr/direct_request_movie_28_again.json")) == Failure::AlreadyRequested);
    CHECK(seerr::failureOf(409, readFixture("seerr/ext_request_movie_500_again.json")) == Failure::AlreadyRequested);
    CHECK(seerr::failureOf(401, readFixture("seerr/direct_me_signed_out.json")) == Failure::SignedOut);
    CHECK(seerr::failureOf(403, readFixture("seerr/direct_me_after_logout.json")) == Failure::NotAllowed);
    CHECK(seerr::failureOf(404, readFixture("seerr/ext_viewer_request_unlinked.json")) == Failure::Unlinked);
    CHECK(seerr::failureOf(403, R"({"message":"Movie Quota exceeded."})") == Failure::QuotaReached);
    CHECK(seerr::failureOf(404, "not found") == Failure::Other);
    CHECK(seerr::failureOf(500, "") == Failure::Other);
    CHECK(seerr::failureOf(502, R"({"error":true,"code":"UpstreamError","httpStatus":401})") == Failure::Other);
}

TEST_CASE("seerr posters: only a plain TMDB file name becomes an address") {
    CHECK(seerr::posterUrl("/scaiAT7I2KZ2GAeMvoU6Ro1515J.jpg") == "https://image.tmdb.org/t/p/w342/scaiAT7I2KZ2GAeMvoU6Ro1515J.jpg");
    CHECK(seerr::posterUrl("/a_b-C9.png") == "https://image.tmdb.org/t/p/w342/a_b-C9.png");
    for (const char* bad : {"", "x.jpg", "/../x.jpg", "/a/b.jpg", "http://evil.example/x.jpg", "/x.jpg?y=1", "/x", "/.jpg", "/x.jpg#z", "/x y.jpg"}) {
        CAPTURE(bad);
        CHECK(seerr::posterUrl(bad).empty());
    }
}

TEST_CASE("seerr ranking: the famous film named as typed comes before obscure titles that hold the word") {
    // what TMDB's search gives for "seven", in its order (votes as seen 2026-12-02)
    const auto titles = seerr::parseSearch(R"({"page":1,"totalPages":257,"results":[
        {"id":1,"mediaType":"tv","name":"Macross 7","voteCount":20},
        {"id":2,"mediaType":"tv","name":"Eureka Seven","voteCount":77},
        {"id":3,"mediaType":"movie","title":"7 Dogs","voteCount":17},
        {"id":4,"mediaType":"tv","name":"Seven Days","voteCount":63},
        {"id":5,"mediaType":"movie","title":"Seven Sisters","voteCount":6660},
        {"id":6,"mediaType":"movie","title":"Se7en","voteCount":24336},
        {"id":7,"mediaType":"movie","title":"Seven","voteCount":24336},
        {"id":8,"mediaType":"movie","title":"Seven","voteCount":3},
        {"id":9,"mediaType":"movie","title":"Scream 7","voteCount":1466}]})");
    REQUIRE(titles.ok());
    std::vector<seerr::Title> ranked = titles.value();
    seerr::rankTitles(ranked, " SEVEN ");
    std::vector<int> ids;
    for (const auto& title : ranked) {
        ids.push_back(title.tmdbId);
    }
    // the film named exactly so and known; then the known ones; a film named so that nobody rated stays above the
    // titles that merely hold the word; the unknown last
    CHECK(ids == std::vector<int>{7, 5, 6, 8, 9, 4, 2, 1, 3});
    int pages = 0;
    CHECK(seerr::parseSearch(R"({"totalPages":257,"results":[]})", &pages).ok());
    CHECK(pages == 257);
    // nothing typed, nothing rated: Seerr's order is kept
    std::vector<seerr::Title> plain = titles.value();
    for (auto& title : plain) {
        title.votes = 0;
    }
    seerr::rankTitles(plain, "");
    CHECK(plain.front().tmdbId == 1);
    CHECK(plain.back().tmdbId == 9);
}

TEST_CASE("seerr quota: what is left for films and for seasons; no limit; what is not a quota") {
    const auto some = seerr::parseQuotas(test::readFixture("seerr/quota_some_left.json"));
    REQUIRE(some.ok());
    CHECK(some.value().movie.limited);
    CHECK(some.value().movie.remaining == 7);
    CHECK(some.value().movie.days == 7);
    CHECK(some.value().series.remaining == 3);
    CHECK(some.value().series.days == 30);
    const auto reached = seerr::parseQuotas(test::readFixture("seerr/ext_quota_reached.json"));  // with the extension's own fields
    REQUIRE(reached.ok());
    CHECK(reached.value().movie.limited);
    CHECK(reached.value().movie.remaining == 0);
    const auto free = seerr::parseQuotas(test::readFixture("seerr/quota_unlimited.json"));
    REQUIRE(free.ok());
    CHECK_FALSE(free.value().movie.limited);
    CHECK_FALSE(free.value().series.limited);
    CHECK_FALSE(seerr::parseQuotas(R"({"movie":{"limit":0,"used":0,"restricted":false}})").value().movie.limited);
    CHECK_FALSE(seerr::parseQuotas("[]").ok());
    CHECK_FALSE(seerr::parseQuotas("nope").ok());
    CHECK(seerr::parseQuotas(R"({"movie":{"limit":5,"remaining":-3}})").value().movie.remaining == 0);
    CHECK(seerr::parseUserId(R"({"id":2,"permissions":32})") == 2);
    CHECK(seerr::parseUserId("{}") == 0);
    // the refusals as recorded: Seerr says it, the extension does not
    CHECK(seerr::failureOf(403, test::readFixture("seerr/quota_refused.json")) == seerr::Failure::QuotaReached);
    CHECK(seerr::failureOf(403, test::readFixture("seerr/ext_quota_refused.json")) == seerr::Failure::NotAllowed);
}
