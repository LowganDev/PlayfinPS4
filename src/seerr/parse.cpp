#include "seerr/parse.hpp"

#include <algorithm>
#include <cstdlib>

#include "jellyfin/json.hpp"

namespace playfin::seerr {

namespace {

namespace json = jellyfin::json;

constexpr std::size_t kMaxTitles = 40;
constexpr std::size_t kMaxSeasons = 200;
constexpr std::size_t kMaxOverview = 2000;

core::Error bad(const char* what) { return core::makeError(core::ErrorKind::BadResponse, what); }

State stateOf(std::int64_t status) {
    switch (status) {
    case 2:
        return State::Pending;
    case 3:
        return State::Processing;
    case 4:
        return State::Partial;
    case 5:
        return State::Available;
    case 6:
        return State::Blocked;
    default:  // 1 unknown, 7 deleted, anything else: can be asked for
        return State::Missing;
    }
}

int yearOf(const std::string& date) {  // "1979-05-19"
    if (date.size() < 4) {
        return 0;
    }
    int year = 0;
    for (std::size_t i = 0; i < 4; ++i) {
        if (date[i] < '0' || date[i] > '9') {
            return 0;
        }
        year = year * 10 + (date[i] - '0');
    }
    return year;
}

int smallInt(yyjson_val* object, const char* key) {
    const std::int64_t value = json::integer(object, key, 0);
    return value < 0 || value > 1000000000 ? 0 : static_cast<int>(value);
}

// A title of `kind` from a search result or a details page; false when it has no id or no name.
bool readTitle(yyjson_val* object, Kind kind, Title& out) {
    out.kind = kind;
    out.tmdbId = smallInt(object, "id");
    out.name = json::string(object, kind == Kind::Movie ? "title" : "name");
    if (out.tmdbId <= 0 || out.name.empty()) {
        return false;
    }
    out.year = yearOf(json::string(object, kind == Kind::Movie ? "releaseDate" : "firstAirDate"));
    out.overview = json::string(object, "overview");
    if (out.overview.size() > kMaxOverview) {
        out.overview.resize(kMaxOverview);
    }
    out.votes = smallInt(object, "voteCount");
    out.posterPath = json::string(object, "posterPath");
    if (posterUrl(out.posterPath).empty()) {
        out.posterPath.clear();
    }
    yyjson_val* info = json::object(object, "mediaInfo");
    out.state = stateOf(json::integer(info, "status", 1));
    out.jellyfinId = json::string(info, "jellyfinMediaId");
    return true;
}

template <typename Each>
void forEach(yyjson_val* array, std::size_t limit, Each each) {
    if (array == nullptr) {
        return;
    }
    std::size_t index = 0;
    std::size_t max = 0;
    yyjson_val* item = nullptr;
    yyjson_arr_foreach(array, index, max, item) {
        if (index >= limit) {
            break;
        }
        each(item);
    }
}

bool contains(std::string_view text, std::string_view part) { return text.find(part) != std::string_view::npos; }

}  // namespace

core::Result<std::vector<Title>> parseSearch(std::string_view text, int* totalPages) {
    const auto document = json::Document::parse(text);
    if (!document) {
        return bad("Seerr's search is not JSON");
    }
    yyjson_val* results = json::array(document->root(), "results");
    if (results == nullptr) {
        return bad("Seerr's search has no results");
    }
    if (totalPages != nullptr) {
        *totalPages = smallInt(document->root(), "totalPages");
    }
    std::vector<Title> titles;
    forEach(results, json::kMaxArray, [&titles](yyjson_val* item) {
        if (titles.size() >= kMaxTitles) {
            return;
        }
        const std::string type = json::string(item, "mediaType");
        if (type != "movie" && type != "tv") {
            return;  // people, collections
        }
        Title title;
        if (readTitle(item, type == "movie" ? Kind::Movie : Kind::Series, title)) {
            titles.push_back(std::move(title));
        }
    });
    return titles;
}

core::Result<Details> parseDetails(std::string_view text, Kind kind) {
    const auto document = json::Document::parse(text);
    if (!document) {
        return bad("Seerr's page is not JSON");
    }
    Details details;
    if (!readTitle(document->root(), kind, details.title)) {
        return bad("Seerr's page has no title");
    }
    if (kind != Kind::Series) {
        return details;
    }
    forEach(json::array(document->root(), "seasons"), kMaxSeasons, [&details](yyjson_val* item) {
        Season season;
        season.number = smallInt(item, "seasonNumber");
        season.episodes = smallInt(item, "episodeCount");
        if (season.number > 0) {  // 0: the specials
            details.seasons.push_back(season);
        }
    });
    const auto find = [&details](int number) -> Season* {
        for (Season& season : details.seasons) {
            if (season.number == number) {
                return &season;
            }
        }
        return nullptr;
    };
    yyjson_val* info = json::object(document->root(), "mediaInfo");
    forEach(json::array(info, "seasons"), kMaxSeasons, [&find](yyjson_val* item) {
        if (Season* season = find(smallInt(item, "seasonNumber"))) {
            const State state = stateOf(json::integer(item, "status", 1));
            season->available = state == State::Available;
            season->requested = season->requested || state == State::Pending || state == State::Processing;
        }
    });
    forEach(json::array(info, "requests"), json::kMaxArray, [&find](yyjson_val* request) {
        const std::int64_t status = json::integer(request, "status", 0);
        if (status == 3) {  // declined: may be asked for again
            return;
        }
        forEach(json::array(request, "seasons"), kMaxSeasons, [&find](yyjson_val* item) {
            if (Season* season = find(smallInt(item, "seasonNumber"))) {
                season->requested = true;
            }
        });
    });
    for (Season& season : details.seasons) {
        if (season.available) {
            season.requested = false;
        }
    }
    return details;
}

core::Result<Quotas> parseQuotas(std::string_view text) {
    const auto document = json::Document::parse(text);
    if (!document || !yyjson_is_obj(document->root())) {
        return bad("Seerr's quota is not JSON");
    }
    const auto read = [&document](const char* key) {
        Quota quota;
        yyjson_val* part = json::object(document->root(), key);
        const int limit = smallInt(part, "limit");
        quota.limited = limit > 0;
        quota.remaining = quota.limited ? smallInt(part, "remaining") : 0;
        quota.days = smallInt(part, "days");
        return quota;
    };
    Quotas quotas;
    quotas.movie = read("movie");
    quotas.series = read("tv");
    return quotas;
}

int parseUserId(std::string_view text) {
    const auto document = json::Document::parse(text);
    return document ? smallInt(document->root(), "id") : 0;
}

namespace {

// lower case (ASCII) and every run of what is neither a letter nor a digit as one space: "Mr. Robot" → "mr robot"
std::string plain(std::string_view text) {
    std::string out;
    for (const char c : text) {
        const auto byte = static_cast<unsigned char>(c);
        if (byte >= 0x80 || (c >= '0' && c <= '9') || (c >= 'a' && c <= 'z')) {
            out += c;
        } else if (c >= 'A' && c <= 'Z') {
            out += static_cast<char>(c - 'A' + 'a');
        } else if (!out.empty() && out.back() != ' ') {
            out += ' ';
        }
    }
    while (!out.empty() && out.back() == ' ') {
        out.pop_back();
    }
    return out;
}

// How much a title deserves the top for what was typed: how well known it is (each tenfold of votes counts one),
// plus a bonus when its name is what was typed, starts with it, or holds it as whole words.
double rankOf(const Title& title, const std::string& typed) {
    double score = 0;
    for (int votes = title.votes; votes >= 10; votes /= 10) {
        score += 1;
    }
    if (typed.empty()) {
        return score;
    }
    const std::string name = plain(title.name);
    if (name == typed) {
        score += 3;
    } else if (name.size() > typed.size() && name.compare(0, typed.size(), typed) == 0 && name[typed.size()] == ' ') {
        score += 1.5;
    } else if ((" " + name + " ").find(" " + typed + " ") != std::string::npos) {
        score += 1;
    }
    return score;
}

}  // namespace

void rankTitles(std::vector<Title>& titles, const std::string& term) {
    const std::string typed = plain(term);
    std::vector<std::pair<double, std::size_t>> order;
    order.reserve(titles.size());
    for (std::size_t i = 0; i < titles.size(); ++i) {
        order.emplace_back(rankOf(titles[i], typed), i);
    }
    // the better rank first; Seerr's own order between equals
    std::stable_sort(order.begin(), order.end(),
                     [](const auto& a, const auto& b) { return a.first > b.first; });
    std::vector<Title> ranked;
    ranked.reserve(titles.size());
    for (const auto& entry : order) {
        ranked.push_back(std::move(titles[entry.second]));
    }
    titles = std::move(ranked);
}

Failure failureOf(long status, std::string_view body) {
    if (status == 200 || status == 201) {
        return Failure::None;
    }
    if (status == 409) {
        return Failure::AlreadyRequested;
    }
    if (status == 401 || contains(body, "connect.sid")) {
        return Failure::SignedOut;
    }
    if (status == 403) {
        return contains(body, "uota") ? Failure::QuotaReached : Failure::NotAllowed;
    }
    if (status == 404 && contains(body, "\"unlinked\"")) {
        return Failure::Unlinked;
    }
    return Failure::Other;
}

std::string posterUrl(const std::string& posterPath) {
    if (posterPath.size() < 4 || posterPath.size() > 128 || posterPath[0] != '/') {
        return {};
    }
    std::size_t dots = 0;
    for (std::size_t i = 1; i < posterPath.size(); ++i) {
        const char c = posterPath[i];
        const bool plain = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '_' || c == '-';
        if (c == '.') {
            ++dots;
            if (i == 1 || i + 1 == posterPath.size()) {
                return {};
            }
        } else if (!plain) {
            return {};
        }
    }
    if (dots != 1) {
        return {};
    }
    return std::string(kPosterHost) + "w342" + posterPath;
}

}  // namespace playfin::seerr
