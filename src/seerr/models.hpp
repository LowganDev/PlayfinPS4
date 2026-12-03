#pragma once

#include <string>
#include <vector>

// What Seerr (the request manager: Overseerr and Jellyseerr merged) says of the titles one can ask for.
namespace playfin::seerr {

enum class Kind { Movie, Series };

// Where a title stands for the server: nothing known, asked for, being fetched, partly or wholly there, refused.
enum class State { Missing, Pending, Processing, Partial, Available, Blocked };

struct Title {
    Kind kind = Kind::Movie;
    int tmdbId = 0;
    std::string name;
    int year = 0;  // 0: not known
    int votes = 0;  // how many people rated it on TMDB: how well known it is
    std::string overview;
    std::string posterPath;  // TMDB's, "/name.jpg"; see posterUrl()
    State state = State::Missing;
    std::string jellyfinId;  // the item of the library, when it is there
};

struct Season {
    int number = 0;
    int episodes = 0;
    bool available = false;
    bool requested = false;  // asked for and not refused
};

struct Details {
    Title title;
    std::vector<Season> seasons;  // a series' seasons, the specials (season 0) left out
};

// How many requests the account may still make (a server may limit them, films and series apart; a series counts
// one for each season asked).
struct Quota {
    bool limited = false;  // false: as many as wanted
    int remaining = 0;     // when limited: what is left in the current period
    int days = 0;          // the period's length (0: not said)
};
struct Quotas {
    Quota movie;
    Quota series;
};

// Why a call to Seerr did not do what was asked.
enum class Failure { None, AlreadyRequested, NotAllowed, QuotaReached, SignedOut, Unlinked, Unreachable, Other };

}  // namespace playfin::seerr
