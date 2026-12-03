#pragma once

#include <string>
#include <string_view>
#include <vector>

#include "core/result.hpp"
#include "seerr/models.hpp"

namespace playfin::seerr {

// A page of Seerr's search: films and series (people left out), at most 40.
core::Result<std::vector<Title>> parseSearch(std::string_view text, int* totalPages = nullptr);

// Puts first what the user most likely looks for: TMDB's own order buries a famous film under obscure series whose
// name merely holds the word. A title named as typed, or starting with it, goes up; the rest by how many people
// rated it. `term` is what was typed.
void rankTitles(std::vector<Title>& titles, const std::string& term);

// A film's or a series' page: the title and, for a series, its seasons with what is there and what was asked for.
core::Result<Details> parseDetails(std::string_view json, Kind kind);

// What an answer's status and body mean: 200 / 201 None; 409 AlreadyRequested; 401, or a body asking for the
// session cookie, SignedOut; 403 NotAllowed (QuotaReached when the body speaks of a quota); 404 with the
// extension's code "unlinked" Unlinked; anything else Other. The body's own words are never shown.
Failure failureOf(long status, std::string_view body);

// The account's quotas (Seerr's /user/<id>/quota, the same through the extension). A kind without a "limit", or
// with 0, is not limited.
core::Result<Quotas> parseQuotas(std::string_view text);
// The id of the signed-in Seerr user (/auth/me); 0 when the answer has none.
int parseUserId(std::string_view text);

// TMDB's picture server, the only place posterUrl() points to.
constexpr char kPosterHost[] = "https://image.tmdb.org/t/p/";

// Where the picture of a poster path is, 342 px wide; "" unless the path is "/<letters, digits, _ or ->.<ext>".
std::string posterUrl(const std::string& posterPath);

}  // namespace playfin::seerr
