#include "support/fake_jellyfin.hpp"

#include <stb/stb_image_write.h>

#include <algorithm>
#include <chrono>
#include <cctype>
#include <cstdlib>
#include <cstdio>
#include <functional>
#include <initializer_list>
#include <iterator>
#include <fstream>
#include <set>
#include <thread>
#include <vector>

#include "jellyfin/json.hpp"
#include "net/crypto.hpp"
#include "support/files.hpp"

namespace playfin::test {

namespace {

// the live stream of the recorded PlaybackInfo of a channel
const char* const kLiveId =
    "e2329f4997b378e64ccf8fa396deb76e_af999c25a00715699361240d4c6c7a53_5d3aff9566faa64d7ae0e237d2d7499c";

// an HLS playlist of one segment, "clip.ts" next to it (the test clip)
const char* const kHlsPlaylist =
    "#EXTM3U\n#EXT-X-VERSION:3\n#EXT-X-TARGETDURATION:4\n#EXT-X-MEDIA-SEQUENCE:0\n#EXTINF:4.0,\nclip.ts\n"
    "#EXT-X-ENDLIST\n";

// the film's transcode: the second its part at `offset` of long.ts starts at (its playlist: a part every 2 s)
int filmSecond(std::size_t offset) {
    static const std::string playlist = readFixture("media/long.m3u8");
    int second = -2;
    for (std::size_t at = 0; (at = playlist.find("BYTERANGE:", at)) != std::string::npos; ++at) {
        if (std::stoul(playlist.substr(playlist.find('@', at) + 1)) > offset) {
            break;
        }
        second += 2;
    }
    return second;
}

using Handler = std::function<void(const httplib::Request&, httplib::Response&)>;

bool authorized(const httplib::Request& req) {
    return req.get_header_value("Authorization").find("Token=\"tok-demo\"") != std::string::npos;
}

Handler guarded(Handler handler) {
    return [handler](const httplib::Request& req, httplib::Response& res) {
        if (!authorized(req)) {
            res.status = 401;
            return;
        }
        handler(req, res);
    };
}

Handler fixture(const std::string& name) {
    return [name](const httplib::Request&, httplib::Response& res) {
        res.set_content(readFixture("jellyfin/" + name), "application/json");
    };
}

std::string lower(std::string text) {
    for (char& c : text) {
        c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    }
    return text;
}

std::string movieName(int index) {
    char name[32];
    std::snprintf(name, sizeof(name), "Movie %03d", index);
    return name;
}

std::set<std::string> idsIn(std::initializer_list<const char*> fixtures) {
    std::set<std::string> out;
    for (const char* name : fixtures) {
        const auto doc = jellyfin::json::Document::parse(readFixture(name));
        yyjson_val* items = doc ? jellyfin::json::array(doc->root(), "Items") : nullptr;
        yyjson_arr_iter iter = yyjson_arr_iter_with(items);
        while (yyjson_val* item = items != nullptr ? yyjson_arr_iter_next(&iter) : nullptr) {
            out.insert(jellyfin::json::string(item, "Id"));
        }
    }
    return out;
}

// the ids of the recorded albums (their tracks are the recorded album's)
const std::set<std::string>& albumIds() {
    static const std::set<std::string> ids = idsIn({"jellyfin/ts/music_albums.json", "jellyfin/ts/artist_albums.json"});
    return ids;
}

// the ids of the recorded music tracks (their PlaybackInfo is the recorded audio one)
const std::set<std::string>& audioIds() {
    static const std::set<std::string> ids = idsIn({"jellyfin/ts/album_tracks.json", "jellyfin/ts/playlist_items.json"});
    return ids;
}

// GET /Items: generated movies, paged, filtered by searchTerm and filters, reversed when descending
void items(const httplib::Request& req, httplib::Response& res) {
    const int start = req.has_param("startIndex") ? std::stoi(req.get_param_value("startIndex")) : 0;
    const int limit = req.has_param("limit") ? std::stoi(req.get_param_value("limit")) : 100;
    const std::string term = lower(req.get_param_value("searchTerm"));
    const std::string types = req.get_param_value("includeItemTypes");
    // music (answers recorded on the test server): albums, an artist's albums, playlists, an album's tracks
    const std::string parentId = req.get_param_value("parentId");
    if (types.find("MusicAlbum") != std::string::npos && !term.empty()) {  // searches find no music
        res.set_content(R"({"Items":[],"TotalRecordCount":0,"StartIndex":0})", "application/json");
        return;
    }
    if (types.find("MusicAlbum") != std::string::npos) {
        const char* name = req.has_param("albumArtistIds") ? "ts/artist_albums.json" : "ts/music_albums.json";
        res.set_content(readFixture(std::string("jellyfin/") + name), "application/json");
        return;
    }
    if (types.find("Playlist") != std::string::npos) {
        res.set_content(readFixture("jellyfin/ts/music_playlists.json"), "application/json");
        return;
    }
    if (types == "Audio" || albumIds().count(parentId) != 0) {
        res.set_content(readFixture("jellyfin/ts/album_tracks.json"), "application/json");
        return;
    }
    if (req.get_param_value("sortBy") == "Random") {  // the screensaver: Big Buck Bunny has a backdrop
        res.set_content(R"({"Items":[)" + readFixture("jellyfin/item_movie.json") + R"(],"TotalRecordCount":1,"StartIndex":0})",
                        "application/json");
        return;
    }
    if (types == "Person") {  // the cast of Big Buck Bunny
        const bool match = term.empty() || std::string("frank bunny").find(term) != std::string::npos;
        res.set_content(std::string(R"({"Items":[)") +
                            (match ? R"({"Name":"Frank Bunny","Id":"p-1","Type":"Person","ImageTags":{"Primary":"t-p1"}})" : "") +
                            R"(],"TotalRecordCount":)" + (match ? "1" : "0") + R"(,"StartIndex":0})",
                        "application/json");
        return;
    }
    if (types == "TvChannel") {
        res.set_content(R"({"Items":[],"TotalRecordCount":0,"StartIndex":0})", "application/json");
        return;
    }
    if (!types.empty() && types.find("Movie") == std::string::npos) {
        // series s-1 "Test Show" and its episode e-1 "Pilot", for searches
        const bool series = types.find("Series") != std::string::npos;
        const std::string name = series ? "test show" : "pilot";
        const bool match = term.empty() || name.find(term) != std::string::npos;
        const std::string item =
            series ? R"({"Name":"Test Show","Id":"s-1","Type":"Series"})"
                   : R"({"Name":"Pilot","Id":"e-1","Type":"Episode","SeriesName":"Test Show","SeriesId":"s-1","SeasonId":"se-1","IndexNumber":1,"ParentIndexNumber":1})";
        res.set_content(std::string(R"({"Items":[)") + (match ? item : "") + R"(],"TotalRecordCount":)" +
                            (match ? "1" : "0") + R"(,"StartIndex":0})",
                        "application/json");
        return;
    }
    const std::string filters = req.get_param_value("filters");
    std::vector<int> matches;
    for (int i = 0; i < FakeJellyfin::kMovieCount; ++i) {
        // every 10th movie is a favourite; the odd ones are unwatched
        if ((filters.find("IsFavorite") != std::string::npos && i % 10 != 0) ||
            (filters.find("IsUnplayed") != std::string::npos && i % 2 == 0)) {
            continue;
        }
        const std::string lessThan = req.get_param_value("nameLessThan");
        if (!lessThan.empty() && !(movieName(i) < lessThan)) {
            continue;
        }
        if (term.empty() || lower(movieName(i)).find(term) != std::string::npos) {
            matches.push_back(i);
        }
    }
    if (req.get_param_value("sortOrder") == "Descending") {
        std::reverse(matches.begin(), matches.end());
    }
    std::string body = R"({"Items":[)";
    for (int i = start; i < static_cast<int>(matches.size()) && i < start + limit; ++i) {
        char entry[160];
        std::snprintf(entry, sizeof(entry), R"(%s{"Name":"%s","Id":"mv-%03d","Type":"Movie","ImageTags":{"Primary":"t-%03d"}})",
                      i == start ? "" : ",", movieName(matches[static_cast<std::size_t>(i)]).c_str(),
                      matches[static_cast<std::size_t>(i)], matches[static_cast<std::size_t>(i)]);
        body += entry;
    }
    body += R"(],"TotalRecordCount":)" + std::to_string(matches.size()) + R"(,"StartIndex":)" + std::to_string(start) +
            "}";
    res.set_content(body, "application/json");
}

void writeToString(void* context, void* data, int size) {
    static_cast<std::string*>(context)->append(static_cast<const char*>(data), static_cast<std::size_t>(size));
}

// a 16x24 JPEG poster
std::string posterJpeg() {
    std::vector<unsigned char> pixels(16 * 24 * 3);
    for (std::size_t i = 0; i < pixels.size(); i += 3) {
        pixels[i] = 0x40;
        pixels[i + 1] = 0x80;
        pixels[i + 2] = 0xC0;
    }
    std::string out;
    stbi_write_jpg_to_func(writeToString, &out, 16, 24, 3, pixels.data(), 90);
    return out;
}


// ---- showcase (README screenshots): the Blender Foundation's open films, free artwork

struct ShowcaseFilm {
    const char* id;
    const char* name;
    int year;
    int minutes;
    const char* rating;
    double community;
    const char* genres;
    const char* director;
    const char* overview;
};

const ShowcaseFilm kShowcase[] = {
    {"sc-bbb", "Big Buck Bunny", 2008, 10, "G", 6.5, R"("Animation","Comédie")", "Sacha Goedegebure",
     "Un lapin géant et paisible voit sa forêt troublée par trois rongeurs farceurs. Il décide de leur donner une "
     "leçon."},
    {"sc-sintel", "Sintel", 2010, 15, "PG-13", 7.4, R"("Animation","Fantastique")", "Colin Levy",
     "Une jeune femme parcourt des terres hostiles à la recherche du bébé dragon qu'elle avait recueilli."},
    {"sc-tos", "Tears of Steel", 2012, 12, "PG-13", 6.0, R"("Science-fiction","Action")", "Ian Hubert",
     "À Amsterdam, un groupe de scientifiques tente de sauver le monde des robots en revivant une rupture."},
    {"sc-ed", "Elephants Dream", 2006, 11, "PG", 6.2, R"("Animation","Science-fiction")", "Bassam Kurdali",
     "Deux hommes explorent une machine immense et étrange, chacun la voyant à sa façon."},
    {"sc-cosmos", "Cosmos Laundromat", 2015, 12, "PG", 7.1, R"("Animation","Comédie")", "Mathieu Auvray",
     "Sur une île déserte, un mouton suicidaire rencontre un vendeur mystérieux qui lui offre une vie nouvelle."},
    {"sc-spring", "Spring", 2019, 8, "G", 7.3, R"("Animation","Fantastique")", "Andy Goralczyk",
     "Une bergère et son chien affrontent les esprits anciens pour que le printemps revienne."},
    {"sc-llamigos", "Caminandes : Llamigos", 2016, 3, "G", 7.0, R"("Animation","Comédie")", "Pablo Vazquez",
     "En Patagonie, le lama Koro et le manchot Oti se disputent les dernières baies de l'hiver."},
};

std::string showcaseItem(const ShowcaseFilm& film, bool details) {
    char head[512];
    std::snprintf(head, sizeof(head),
                  R"({"Name":"%s","Id":"%s","ServerId":"f1e2d3c4b5a6","Type":"Movie","ProductionYear":%d,)"
                  R"("RunTimeTicks":%lld,"OfficialRating":"%s","CommunityRating":%.1f,)",
                  film.name, film.id, film.year, static_cast<long long>(film.minutes) * 600000000LL, film.rating,
                  film.community);
    std::string out = head;
    out += std::string(R"("Genres":[)") + film.genres + "],";
    out += std::string(R"("Overview":")") + film.overview + R"(",)";
    out += std::string(R"("ImageTags":{"Primary":"p-)") + film.id + R"("},"BackdropImageTags":["b-)" + film.id + R"("],)";
    out += R"("PrimaryImageAspectRatio":0.6667,)";
    const bool resumed = std::string(film.id) == "sc-sintel";
    out += std::string(R"("UserData":{"PlaybackPositionTicks":)") + (resumed ? "3600000000" : "0") +
           R"(,"Played":false,"IsFavorite":false,"PlayedPercentage":)" + (resumed ? "40" : "0") + "}";
    if (details) {
        out += std::string(R"(,"People":[{"Name":")") + film.director + R"(","Id":"pd-)" + film.id +
               R"(","Type":"Director"}])";
        out += std::string(R"(,"MediaSources":[{"Id":"ms-)") + film.id + R"(","Container":"mkv","Name":")" +
               film.name + R"(","MediaStreams":[{"Index":0,"Type":"Video","Codec":"h264","Width":1920,"Height":1080,)"
               R"("VideoRangeType":"SDR"},{"Index":1,"Type":"Audio","Codec":"aac","Channels":6,"IsDefault":true}]}])";
    }
    return out + "}";
}

std::string showcasePage(std::initializer_list<const char*> ids) {
    std::string items;
    int count = 0;
    for (const ShowcaseFilm& film : kShowcase) {
        bool wanted = ids.size() == 0;
        for (const char* id : ids) {
            wanted = wanted || std::string(id) == film.id;
        }
        if (wanted) {
            items += (count++ == 0 ? "" : ",") + showcaseItem(film, false);
        }
    }
    return R"({"Items":[)" + items + R"(],"TotalRecordCount":)" + std::to_string(count) + R"(,"StartIndex":0})";
}

}  // namespace

bool FakeJellyfin::serveShowcase(const httplib::Request& req, httplib::Response& res) const {
    std::string dir;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        dir = showcaseDir_;
    }
    if (dir.empty() || req.method != "GET") {
        return false;
    }
    const std::string& path = req.path;
    const auto json = [&res](const std::string& body) { res.set_content(body, "application/json"); };
    if (path == "/UserViews") {
        json(R"({"Items":[{"Name":"Films","Id":"lib-showcase","Type":"CollectionFolder","CollectionType":"movies",)"
             R"("ImageTags":{"Primary":"p-sc-tos"}}],"TotalRecordCount":1,"StartIndex":0})");
        return true;
    }
    if (path == "/Items/Latest") {
        const std::string page = showcasePage({"sc-spring", "sc-cosmos", "sc-llamigos", "sc-tos", "sc-bbb", "sc-ed"});
        json(page.substr(page.find('['), page.rfind(']') - page.find('[') + 1));  // Latest answers an array
        return true;
    }
    if (path == "/UserItems/Resume") {
        json(showcasePage({"sc-sintel"}));
        return true;
    }
    if (path == "/Shows/NextUp" || path == "/LiveTv/Programs/Recommended") {
        json(R"({"Items":[],"TotalRecordCount":0,"StartIndex":0})");
        return true;
    }
    if (path == "/Items") {  // films only; a search keeps the names that hold it
        const std::string types = req.get_param_value("includeItemTypes");
        const std::string term = lower(req.get_param_value("searchTerm"));
        if (!types.empty() && types.find("Movie") == std::string::npos) {
            json(R"({"Items":[],"TotalRecordCount":0,"StartIndex":0})");
            return true;
        }
        std::string items;
        int count = 0;
        for (const ShowcaseFilm& film : kShowcase) {
            if (term.empty() || lower(film.name).find(term) != std::string::npos) {
                items += (count++ == 0 ? "" : ",") + showcaseItem(film, false);
            }
        }
        json(R"({"Items":[)" + items + R"(],"TotalRecordCount":)" + std::to_string(count) + R"(,"StartIndex":0})");
        return true;
    }
    // a film's video: its artwork as a still picture (made by readme-shots.sh), else the test clip
    const std::string videos = "/Videos/";
    if (path.rfind(videos, 0) == 0 && path.size() > videos.size() + 7 &&
        path.compare(path.size() - 7, 7, "/stream") == 0) {
        const std::string id = path.substr(videos.size(), path.size() - videos.size() - 7);
        std::ifstream in(dir + "/" + id + ".mp4", std::ios::binary);
        if (!in || id.find('/') != std::string::npos) {
            return false;
        }
        res.set_content(std::string(std::istreambuf_iterator<char>(in), {}), "video/mp4");
        return true;
    }
    const std::string prefix = "/Items/";
    if (path.rfind(prefix, 0) == 0) {
        const std::string rest = path.substr(prefix.size());
        const std::string id = rest.substr(0, rest.find('/'));
        if (rest.find("/Images/") != std::string::npos) {
            const bool backdrop = rest.find("/Images/Backdrop") != std::string::npos;
            const std::string file = dir + "/" + (id == "lib-showcase" ? "sc-tos" : id) +
                                     (backdrop ? "-backdrop.jpg" : "-primary.jpg");
            std::ifstream in(file, std::ios::binary);
            if (!in) {
                res.status = 404;
                return true;
            }
            res.set_content(std::string(std::istreambuf_iterator<char>(in), {}), "image/jpeg");
            return true;
        }
        for (const ShowcaseFilm& film : kShowcase) {
            if (id == film.id && rest == id) {
                json(showcaseItem(film, true));
                return true;
            }
        }
    }
    return false;
}

void FakeJellyfin::showcase(std::string dir) {
    std::lock_guard<std::mutex> lock(mutex_);
    showcaseDir_ = std::move(dir);
}

void FakeJellyfin::publishRelease(std::string version, std::string package) {
    std::lock_guard<std::mutex> lock(mutex_);
    releaseVersion_ = std::move(version);
    releasePackage_ = std::move(package);
}

FakeJellyfin::FakeJellyfin(TlsMode mode, std::string version, int port)
    : server_(mode), version_(std::move(version)) {
    httplib::Server& http = server_.http();
    http.Get("/MusicGenres", guarded([](const httplib::Request&, httplib::Response& res) {
        res.set_content(R"({"Items":[{"Name":"Synthwave","Id":"g-synth","Type":"MusicGenre"},)"
                        R"({"Name":"Jazz","Id":"g-jazz","Type":"MusicGenre"}],"TotalRecordCount":2,"StartIndex":0})",
                        "application/json");
    }));
    http.Get("/github/latest", [this](const httplib::Request&, httplib::Response& res) {
        std::lock_guard<std::mutex> lock(mutex_);
        if (releaseVersion_.empty()) {
            res.status = 404;
            return;
        }
        net::Sha256Stream digest;
        digest.update(releasePackage_.data(), releasePackage_.size());
        res.set_content(R"({"tag_name":")" + releaseVersion_ + R"(","assets":[{"name":"IV0001-PLFN.pkg","size":)" +
                            std::to_string(releasePackage_.size()) + R"(,"digest":"sha256:)" +
                            net::hexLower(digest.finish()) + R"(","browser_download_url":")" + server_.baseUrl() +
                            R"(/github/Playfin.pkg"}]})",
                        "application/json");
    });
    http.Get("/github/Playfin.pkg", [this](const httplib::Request&, httplib::Response& res) {
        std::lock_guard<std::mutex> lock(mutex_);
        res.set_content(releasePackage_, "application/octet-stream");
    });
    http.set_pre_routing_handler([this](const httplib::Request& req, httplib::Response& res) {
        {
            std::lock_guard<std::mutex> lock(mutex_);
            last_ = Seen{req.method, req.path, req.target, req.get_header_value("Authorization"), req.body,
                         req.get_header_value("Range")};
            requests_.push_back(last_);
        }
        const int lostMs = req.path == "/Shows/s-1/Episodes" ? episodesLostMs_.exchange(-1) : -1;
        std::this_thread::sleep_for(std::chrono::milliseconds(std::max(0, lostMs)));
        if (away_ || lostMs >= 0) {  // an answer is announced, the connection ends before it
            res.set_content_provider(100, "application/json",
                                     [](std::size_t, std::size_t, httplib::DataSink&) { return false; });
            return httplib::Server::HandlerResponse::Handled;
        }
        return serveShowcase(req, res) ? httplib::Server::HandlerResponse::Handled
                                       : httplib::Server::HandlerResponse::Unhandled;
    });
    http.Get("/System/Info/Public", [this](const httplib::Request&, httplib::Response& res) {
        res.set_content(R"({"LocalAddress":")" + server_.baseUrl() + R"(","ServerName":"Test Server","Version":")" +
                            version_ + R"(","ProductName":"Jellyfin Server","Id":"f1e2d3c4b5a6","StartupWizardCompleted":true})",
                        "application/json");
    });
    http.Get("/Users/Public", fixture("users_public.json"));
    http.Post("/Users/AuthenticateByName", [this](const httplib::Request& req, httplib::Response& res) {
        {
            // the pre-routing handler runs before httplib reads the body
            std::lock_guard<std::mutex> lock(mutex_);
            last_.body = req.body;
        }
        const auto doc = jellyfin::json::Document::parse(req.body);
        if (doc && jellyfin::json::string(doc->root(), "Username") == "demo" &&
            jellyfin::json::string(doc->root(), "Pw") == "secret") {
            res.set_content(readFixture("jellyfin/auth.json"), "application/json");
        } else {
            res.status = 401;
        }
    });
    http.Get("/QuickConnect/Enabled", [this](const httplib::Request&, httplib::Response& res) {
        res.set_content(quickConnect_ ? "true" : "false", "application/json");
    });
    http.Post("/QuickConnect/Authorize", guarded([this](const httplib::Request& req, httplib::Response& res) {
        if (req.get_param_value("code") != "SEERR1" || req.get_param_value("userId").empty()) {
            res.status = 404;
            return;
        }
        seerrApproved_ = true;
        res.set_content("true", "application/json");
    }));

    // What both ways to Seerr answer, from the recordings: a search, a title, a request
    const auto seerrFile = [](const std::string& name) { return readFixture("seerr/" + name + ".json"); };
    const auto seerrSearch = [this, seerrFile](const httplib::Request& req, httplib::Response& res) {
        const std::string term = req.get_param_value("query");
        if (term == "many") {  // two pages, a title on both; the known film is on the second
            res.set_content(req.get_param_value("page") == "2"
                                ? R"({"page":2,"totalPages":2,"results":[
                                    {"id":2,"mediaType":"tv","name":"Many Days","voteCount":12},
                                    {"id":3,"mediaType":"movie","title":"Many","voteCount":9000}]})"
                                : R"({"page":1,"totalPages":2,"results":[
                                    {"id":1,"mediaType":"tv","name":"Too Many Cooks","voteCount":40},
                                    {"id":2,"mediaType":"tv","name":"Many Days","voteCount":12}]})",
                            "application/json");
            return;
        }
        const std::string name = term == "nothing" ? "search_empty" : term == "show" ? "search_tv"
                                 : term == "partial" ? "search_partial"
                                 : seerrRequests_ > 0 ? "search_after" : "search_before";
        res.set_content(seerrFile(name), "application/json");
    };
    const auto seerrTitle = [this, seerrFile](bool film, httplib::Response& res, const std::string& id) {
        if (id == "1396") {
            res.set_content(seerrFile("tv_partial"), "application/json");
            return;
        }
        res.set_content(seerrFile(std::string(film ? "movie" : "tv") + (seerrRequests_ > 0 ? "_requested" : "_fresh")),
                        "application/json");
    };
    // 0: granted; 1: asked already; 2: over the account's limit
    const auto seerrQuota = [this]() {
        const auto part = [](int left, int limit) {
            return left < 0 ? std::string(R"({"used":0,"restricted":false})")
                            : R"({"days":7,"limit":)" + std::to_string(limit) + R"(,"used":)" +
                                  std::to_string(limit - left) + R"(,"remaining":)" + std::to_string(left) +
                                  R"(,"restricted":)" + (left == 0 ? "true" : "false") + "}";
        };
        return R"({"movie":)" + part(filmsLeft_, 10) + R"(,"tv":)" + part(seasonsLeft_, 10) + "}";
    };
    const auto overQuota = [this](const httplib::Request& req) {
        const auto doc = jellyfin::json::Document::parse(req.body);
        if (!doc) {
            return false;
        }
        const bool film = jellyfin::json::string(doc->root(), "mediaType") == "movie";
        if (film) {
            if (filmsLeft_ < 0) {
                return false;
            }
            if (filmsLeft_ == 0) {
                return true;
            }
            --filmsLeft_;
            return false;
        }
        if (seasonsLeft_ < 0) {
            return false;
        }
        yyjson_val* seasons = jellyfin::json::array(doc->root(), "seasons");
        const int wanted = seasons != nullptr ? static_cast<int>(yyjson_arr_size(seasons)) : 99;
        if (wanted > seasonsLeft_) {
            return true;
        }
        seasonsLeft_ -= wanted;
        return false;
    };
    const auto seerrAsk = [this](const httplib::Request& req) {
        std::lock_guard<std::mutex> lock(mutex_);
        const bool again = seerrRequestBody_ == req.body;
        seerrRequestBody_ = req.body;
        if (!again) {
            ++seerrRequests_;
        }
        return !again;
    };
    const auto extension = [this, seerrFile](Handler handler) {
        return guarded([this, seerrFile, handler](const httplib::Request& req, httplib::Response& res) {
            if (extension_ == Extension::Absent) {
                res.status = 404;
            } else if (extension_ == Extension::Unlinked) {
                res.status = 404;
                res.set_content(seerrFile("ext_viewer_request_unlinked"), "application/json");
            } else {
                handler(req, res);
            }
        });
    };
    http.Get("/JellyfinEnhanced/jellyseerr/status", guarded([this, seerrFile](const httplib::Request&, httplib::Response& res) {
        if (extension_ == Extension::Absent) {
            res.status = 404;
            return;
        }
        res.set_content(seerrFile("ext_status"), "application/json");
    }));
    http.Get("/JellyfinEnhanced/jellyseerr/user-status", guarded([this, seerrFile](const httplib::Request&, httplib::Response& res) {
        if (extension_ == Extension::Absent) {
            res.status = 404;
            return;
        }
        res.set_content(seerrFile(extension_ == Extension::Ready ? "ext_user_status" : "ext_viewer_user_status_unlinked"),
                        "application/json");
    }));
    http.Get("/JellyfinEnhanced/jellyseerr/search", extension(seerrSearch));
    http.Get(R"(/JellyfinEnhanced/jellyseerr/(movie|tv)/(\d+))", extension([seerrTitle](const httplib::Request& req, httplib::Response& res) {
        seerrTitle(req.matches[1] == "movie", res, req.matches[2]);
    }));
    http.Get("/JellyfinEnhanced/jellyseerr/quota", extension([seerrQuota](const httplib::Request&, httplib::Response& res) {
        res.set_content(seerrQuota(), "application/json");
    }));
    http.Post("/JellyfinEnhanced/jellyseerr/request", extension([seerrAsk, seerrFile, overQuota](const httplib::Request& req, httplib::Response& res) {
        if (overQuota(req)) {
            res.status = 403;
            res.set_content(seerrFile("ext_quota_refused"), "application/json");
        } else if (seerrAsk(req)) {
            res.set_content(seerrFile("request_created"), "application/json");
        } else {
            res.status = 409;
            res.set_content(seerrFile("ext_request_movie_500_again"), "application/json");
        }
    }));
    const auto seerr = [this, seerrFile](Handler handler) {
        return [this, seerrFile, handler](const httplib::Request& req, httplib::Response& res) {
            if (!req.has_header("Cookie")) {
                res.status = 401;
                res.set_content(seerrFile("direct_me_signed_out"), "application/json");
            } else if (req.has_header("Authorization") || req.has_header("X-Jellyfin-User-Id")) {
                res.status = 400;  // the Jellyfin session must never be sent to Seerr
            } else if (req.get_header_value("Cookie") != kSeerrCookie || seerrExpired_ || seerrSignedOut_) {
                res.status = 403;
                res.set_content(seerrFile("direct_me_after_logout"), "application/json");
            } else {
                handler(req, res);
            }
        };
    };
    http.Post("/api/v1/auth/jellyfin/quickconnect/initiate", [](const httplib::Request&, httplib::Response& res) {
        res.set_content(R"({"code":"SEERR1","secret":"seerr-secret"})", "application/json");
    });
    http.Post("/api/v1/auth/jellyfin/quickconnect/authenticate", [this](const httplib::Request& req, httplib::Response& res) {
        const auto doc = jellyfin::json::Document::parse(req.body);
        if (seerrApproved_ && doc && jellyfin::json::string(doc->root(), "secret") == "seerr-secret") {
            res.set_header("Set-Cookie", std::string(kSeerrCookie) + "; Path=/; HttpOnly; SameSite=Lax");
            seerrExpired_ = false;
            seerrSignedOut_ = false;
            res.set_content(R"({"id":2,"jellyfinUsername":"demo","permissions":32})", "application/json");
        } else {
            res.status = 401;
            res.set_content(R"({"message":"Quick Connect authorization failed."})", "application/json");
        }
    });
    http.Post("/api/v1/auth/logout", seerr([this](const httplib::Request&, httplib::Response& res) {
        seerrSignedOut_ = true;
        res.set_content(R"({"status":"ok"})", "application/json");
    }));
    http.Get("/api/v1/search", seerr(seerrSearch));
    http.Get(R"(/api/v1/(movie|tv)/(\d+))", seerr([seerrTitle](const httplib::Request& req, httplib::Response& res) {
        seerrTitle(req.matches[1] == "movie", res, req.matches[2]);
    }));
    http.Get("/api/v1/auth/me", seerr([](const httplib::Request&, httplib::Response& res) {
        res.set_content(R"({"permissions":32,"id":2,"jellyfinUsername":"demo"})", "application/json");
    }));
    http.Get("/api/v1/user/2/quota", seerr([seerrQuota](const httplib::Request&, httplib::Response& res) {
        res.set_content(seerrQuota(), "application/json");
    }));
    http.Post("/api/v1/request", seerr([seerrAsk, seerrFile, overQuota](const httplib::Request& req, httplib::Response& res) {
        if (overQuota(req)) {
            res.status = 403;
            res.set_content(seerrFile("quota_refused"), "application/json");
        } else if (seerrAsk(req)) {
            res.status = 201;
            res.set_content(seerrFile("request_created"), "application/json");
        } else {
            res.status = 409;
            res.set_content(seerrFile("direct_request_movie_28_again"), "application/json");
        }
    }));
    http.Post("/QuickConnect/Initiate", fixture("quickconnect.json"));
    http.Get("/QuickConnect/Connect", [this](const httplib::Request& req, httplib::Response& res) {
        if (req.get_param_value("secret") != "qc-secret") {
            res.status = 404;
            return;
        }
        res.set_content(std::string(R"({"Authenticated":)") + (approved_ ? "true" : "false") +
                            R"(,"Secret":"qc-secret","Code":"123456"})",
                        "application/json");
    });
    http.Post("/Users/AuthenticateWithQuickConnect", [this](const httplib::Request& req, httplib::Response& res) {
        const auto doc = jellyfin::json::Document::parse(req.body);
        if (approved_ && doc && jellyfin::json::string(doc->root(), "Secret") == "qc-secret") {
            res.set_content(readFixture("jellyfin/auth.json"), "application/json");
        } else {
            res.status = 401;
        }
    });
    http.Get("/Users/Me", guarded(fixture("user_me.json")));
    http.Post("/Sessions/Logout", guarded([](const httplib::Request&, httplib::Response& res) { res.status = 204; }));
    http.Get("/UserViews", guarded([this](const httplib::Request&, httplib::Response& res) {
        res.set_content(readFixture(mediaViews_ ? "jellyfin/ts/views_media.json" : "jellyfin/views.json"),
                        "application/json");
    }));
    http.Get("/Items/Latest", guarded([this](const httplib::Request&, httplib::Response& res) {
        if (!mediaViews_) {
            res.set_content(readFixture("jellyfin/latest.json"), "application/json");
            return;
        }
        // Latest answers an array: the recorded albums
        const auto doc = jellyfin::json::Document::parse(readFixture("jellyfin/ts/music_albums.json"));
        yyjson_val* items = jellyfin::json::array(doc->root(), "Items");
        char* text = yyjson_val_write(items, 0, nullptr);
        res.set_content(text != nullptr ? std::string(text) : std::string("[]"), "application/json");
        std::free(text);
    }));
    // with the test server's views, nothing was watched yet (as on the test server)
    const auto resume = [this](const httplib::Request&, httplib::Response& res) {
        res.set_content(mediaViews_ ? std::string(R"({"Items":[],"TotalRecordCount":0,"StartIndex":0})")
                                    : readFixture("jellyfin/resume.json"),
                        "application/json");
    };
    http.Get("/UserItems/Resume", guarded(resume));
    http.Get("/Shows/NextUp", guarded(resume));
    http.Get("/Items", guarded(items));
    // playback: item m-transcode needs a transcode, the others play directly; e-1 has an intro and an outro
    http.Post(R"(/Items/([^/]+)/PlaybackInfo)", guarded([this](const httplib::Request& req, httplib::Response& res) {
        {
            std::lock_guard<std::mutex> lock(mutex_);
            last_.body = req.body;  // the pre-routing hook runs before the body is read
            playbackInfoBodies_.push_back(req.body);
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(playbackInfoDelayMs_));
        if (playbackInfoStatus_ != 200) {
            res.status = playbackInfoStatus_;
            return;
        }
        if (std::string(req.matches[1]).rfind("gone-", 0) == 0) {  // items that no longer exist
            res.status = 404;
            return;
        }
        std::string name =
            req.matches[1] == "m-transcode" || film_ == Film::Transcode ? "playbackinfo_transcode.json"
                                                                        : "playbackinfo_direct.json";
        if (req.body.find(R"("AutoOpenLiveStream":true)") != std::string::npos) {
            name = "ts/playbackinfo_live.json";
        } else if (audioIds().count(req.matches[1]) != 0) {
            name = "ts/playbackinfo_audio.json";
        }
        std::string body = readFixture("jellyfin/" + name);
        if (name == "ts/playbackinfo_live.json") {  // the tuner's stream, reachable from the tests
            const std::string recorded = "http://streams/ch1/index.m3u8";
            const std::string source = liveSource_.empty() ? baseUrl() + "/iptv/ch1/index.m3u8" : liveSource_;
            body.replace(body.find(recorded), recorded.size(), source);
            // each one opens a stream of its own: the recorded id, then others
            const int opened = liveOpened_++;
            const std::string id = kLiveId;
            for (std::size_t at = 0; opened > 0 && (at = body.find(id, at)) != std::string::npos; at += id.size()) {
                body.insert(at + id.size(), "-" + std::to_string(opened + 1));
            }
        }
        cut_ = cutsLeft_ > 0;
        cutsLeft_ = cutsLeft_ > 0 ? cutsLeft_ - 1 : 0;
        res.set_content(body, "application/json");
    }));
    // an XMLTV guide, as an IPTV provider publishes it (no Jellyfin header expected)
    http.Get("/xmltv/guide.xml", [](const httplib::Request&, httplib::Response& res) {
        res.set_content(readFixture("xmltv/guide.xml"), "application/xml");
    });
    // a channel's own stream, as an M3U tuner gives it: HLS, the test clip as its one segment (the player must reach
    // it without the Jellyfin header)
    http.Get(R"(/iptv/([^/]+)/index.m3u8)", [](const httplib::Request&, httplib::Response& res) {
        res.set_content(kHlsPlaylist, "application/vnd.apple.mpegurl");
    });
    http.Get(R"(/iptv/([^/]+)/clip.ts)", [](const httplib::Request&, httplib::Response& res) {
        static const std::string clip = readFixture("media/clip.ts");
        res.set_content(clip, "video/mp2t");
    });
    http.Get(R"(/MediaSegments/([^/]+))", guarded([](const httplib::Request& req, httplib::Response& res) {
        if (req.matches[1] != "e-1") {
            res.status = 404;
            return;
        }
        res.set_content(readFixture("jellyfin/segments.json"), "application/json");
    }));
    const auto report = [this](const httplib::Request& req, httplib::Response& res) {
        {
            std::lock_guard<std::mutex> lock(mutex_);
            reports_.push_back(Seen{req.method, req.path, req.target, req.get_header_value("Authorization"), req.body, req.get_header_value("Range")});
        }
        res.status = 204;
    };
    http.Post("/Sessions/Playing", guarded(report));
    http.Post("/Sessions/Playing/Progress", guarded(report));
    http.Post("/Sessions/Playing/Stopped", guarded(report));
    http.Get(R"(/Videos/([^/]+)/subtitle.vtt)", guarded([](const httplib::Request&, httplib::Response& res) {
        res.set_content(readFixture("media/one.vtt"), "text/vtt");
    }));
    // every music track streams the test tone
    http.Get(R"(/Audio/([^/]+)/stream)", guarded([](const httplib::Request&, httplib::Response& res) {
        static const std::string tone = readFixture("media/tone.mp3");
        res.set_content(tone, "audio/mpeg");
    }));
    // the relayed live channel (TranscodingUrl of the recorded live PlaybackInfo): HLS as Jellyfin gives it, the test
    // clip as its one segment
    http.Get(R"(/videos/([^/]+)/master.m3u8)", guarded([this](const httplib::Request&, httplib::Response& res) {
        res.set_content(film_ == Film::Transcode ? readFixture("media/long.m3u8") : std::string(kHlsPlaylist),
                        "application/vnd.apple.mpegurl");
    }));
    http.Get(R"(/videos/([^/]+)/long.ts)", guarded([this](const httplib::Request& req, httplib::Response& res) {
        static const std::string film = readFixture("media/long.ts");
        const int second = filmSecond(req.ranges.empty() ? 0 : static_cast<std::size_t>(req.ranges[0].first));
        if (cut_ && second >= cutSeconds_) {
            res.status = 503;
            return;
        }
        if (second >= heldSeconds_) {
            for (int left = heldMs_.exchange(0); left > 0 && !released_; left -= 10) {
                std::this_thread::sleep_for(std::chrono::milliseconds(10));
            }
        }
        res.set_content(film, "video/mp2t");
    }));
    http.Get(R"(/Videos/([^/]+)/([^/]+)/Subtitles/(.+))", guarded([](const httplib::Request&, httplib::Response& res) {
        res.set_content("WEBVTT\n\n00:00.000 --> 00:30.000\nBonjour\n", "text/vtt");
    }));
    http.Get(R"(/videos/([^/]+)/clip.ts)", guarded([](const httplib::Request&, httplib::Response& res) {
        static const std::string clip = readFixture("media/clip.ts");
        res.set_content(clip, "video/mp2t");
    }));
    // downloads: the test clip; "m-transcode" is not allowed (a user without the download right)
    http.Get(R"(/Items/([^/]+)/Download)", guarded([](const httplib::Request& req, httplib::Response& res) {
        if (req.matches[1] == "m-transcode") {
            res.status = 403;
            return;
        }
        if (req.matches[1] == "m-resume") {  // 4 MB of a pattern (byte at offset o: o % 251), quickly, ranges answered
            // the first request (no range) stops at 512 KB and waits for the client to leave: a pause always finds a
            // part, however late it comes (a slow machine once got the whole film before pausing); the resumed one
            // (a range) gets the rest
            const bool first = !req.has_header("Range");
            res.set_content_provider(4 * 1024 * 1024, "video/mp4", [first](std::size_t offset, std::size_t length, httplib::DataSink& sink) {
                if (first && offset >= 512 * 1024) {
                    while (sink.is_writable()) {
                        std::this_thread::sleep_for(std::chrono::milliseconds(10));
                    }
                    return false;
                }
                std::string chunk(std::min<std::size_t>(length, 64 * 1024), '\0');
                for (std::size_t i = 0; i < chunk.size(); ++i) {
                    chunk[i] = static_cast<char>((offset + i) % 251);
                }
                std::this_thread::sleep_for(std::chrono::milliseconds(15));
                return sink.write(chunk.data(), chunk.size());
            });
            return;
        }
        if (req.matches[1] == "m-sized") {  // 64 MB at about 3 MB/s, its length announced
            res.set_content_provider(64 * 1024 * 1024, "video/mp4", [](std::size_t offset, std::size_t, httplib::DataSink& sink) {
                static const std::string chunk(64 * 1024, 'x');
                std::this_thread::sleep_for(std::chrono::milliseconds(20));
                const std::size_t left = 64 * 1024 * 1024 - offset;
                return sink.write(chunk.data(), std::min(left, chunk.size()));
            });
            return;
        }
        if (req.matches[1] == "m-slow") {  // a film that takes long: 64 KB every 20 ms until the client leaves
            res.set_chunked_content_provider("video/mp4", [](std::size_t, httplib::DataSink& sink) {
                static const std::string chunk(64 * 1024, 'x');
                std::this_thread::sleep_for(std::chrono::milliseconds(20));
                return sink.write(chunk.data(), chunk.size());
            });
            return;
        }
        static const std::string clip = readFixture("media/clip.mp4");
        res.set_content(clip, "video/mp4");
    }));
    // every item streams the test clip (httplib answers Range requests from the content)
    http.Get(R"(/Videos/([^/]+)/stream)", guarded([this](const httplib::Request&, httplib::Response& res) {
        static const std::string clip = readFixture("media/clip.mp4");
        static const std::string film = readFixture("media/long.mp4");
        if (film_ != Film::File) {
            res.set_content(clip, "video/mp4");
            return;
        }
        const std::size_t seconds = cut_ ? static_cast<std::size_t>(cutSeconds_) : 30;
        const std::size_t pictures = film.find("mdat");  // its index comes before them
        res.set_content(film.substr(0, pictures + (film.size() - pictures) * seconds / 30), "video/mp4");
    }));
    http.Get(R"(/Users/([^/]+)/Images/Primary)", [](const httplib::Request&, httplib::Response& res) {
        res.set_content(posterJpeg(), "image/jpeg");
    });
    http.Get(R"(/Items/([^/]+)/Images/([A-Za-z]+))", [](const httplib::Request&, httplib::Response& res) {
        res.set_content(posterJpeg(), "image/jpeg");
    });
    // a trickplay sheet: 2 x 2 pictures of 320 x 180, red, green, blue and white
    http.Get(R"(/Videos/([^/]+)/Trickplay/(\d+)/(\d+)\.jpg)", [](const httplib::Request&, httplib::Response& res) {
        std::vector<unsigned char> pixels(640 * 360 * 3);
        for (int y = 0; y < 360; ++y) {
            for (int x = 0; x < 640; ++x) {
                const int cell = (y / 180) * 2 + x / 320;
                unsigned char* p = &pixels[static_cast<std::size_t>((y * 640 + x) * 3)];
                p[0] = cell == 0 || cell == 3 ? 255 : 0;
                p[1] = cell == 1 || cell == 3 ? 255 : 0;
                p[2] = cell == 2 || cell == 3 ? 255 : 0;
            }
        }
        std::string out;
        stbi_write_jpg_to_func(writeToString, &out, 640, 360, 3, pixels.data(), 90);
        res.set_content(out, "image/jpeg");
    });
    http.Get(R"(/Items/([^/]+))", guarded([](const httplib::Request& req, httplib::Response& res) {
        const std::string id = req.matches[1];
        if (id == "m-1") {
            res.set_content(readFixture("jellyfin/item_movie.json"), "application/json");
        } else if (id == "e-1") {
            res.set_content(readFixture("jellyfin/item_episode.json"), "application/json");
        } else if (id == "s-1") {
            res.set_content(readFixture("jellyfin/item_series.json"), "application/json");
        } else if (id == "m-resume") {
            res.set_content(R"({"Id":"m-resume","Name":"Resumed film","Type":"Movie","RunTimeTicks":40000000})",
                            "application/json");
        } else if (id == "m-sized") {
            res.set_content(R"({"Id":"m-sized","Name":"Long film","Type":"Movie","RunTimeTicks":40000000})",
                            "application/json");
        } else if (id == "m-slow") {  // a film whose download takes long
            res.set_content(R"({"Id":"m-slow","Name":"Slow film","Type":"Movie","RunTimeTicks":40000000})",
                            "application/json");
        } else if (id == "m-trick") {  // trickplay pictures for version ms-1: 2 x 2 per sheet, one a second
            res.set_content(R"({"Id":"m-trick","Name":"Previewed","Type":"Movie","RunTimeTicks":40000000,)"
                            R"("Trickplay":{"ms-1":{"320":{"Width":320,"Height":180,"TileWidth":2,"TileHeight":2,)"
                            R"("ThumbnailCount":4,"Interval":1000,"Bandwidth":2000}}}})",
                            "application/json");
        } else if (id == "m-chapters") {  // no media segments; an intro chapter over the 4 s clip's first 3 s
            res.set_content(R"({"Id":"m-chapters","Name":"Chaptered","Type":"Movie","RunTimeTicks":40000000,)"
                            R"("Chapters":[{"StartPositionTicks":0,"Name":"Opening"},)"
                            R"({"StartPositionTicks":30000000,"Name":"Chapter 2"}]})",
                            "application/json");
        } else {
            res.status = 404;
        }
    }));
    http.Get(R"(/Shows/s-1/Seasons)", guarded(fixture("seasons.json")));
    // music and Live TV: answers recorded on the test server (scripts/test-server)
    http.Get("/Artists/AlbumArtists", guarded(fixture("ts/music_artists.json")));
    http.Get(R"(/Playlists/([^/]+)/Items)", guarded(fixture("ts/playlist_items.json")));
    http.Get("/LiveTv/Channels", guarded(fixture("ts/livetv_channels.json")));
    http.Get("/LiveTv/Programs", guarded(fixture("ts/livetv_programs.json")));
    http.Get("/LiveTv/Programs/Recommended", guarded(fixture("ts/livetv_airing.json")));
    http.Get("/LiveTv/Recordings", guarded(fixture("ts/livetv_recordings.json")));
    http.Get("/LiveTv/Timers/Defaults", guarded(fixture("ts/timer_defaults.json")));
    http.Get("/LiveTv/Timers", guarded(fixture("ts/livetv_timers.json")));
    http.Post("/LiveTv/Timers", guarded([this](const httplib::Request& req, httplib::Response& res) {
        std::lock_guard<std::mutex> lock(mutex_);
        timerBody_ = req.body;
        res.status = 204;
    }));
    http.Delete(R"(/LiveTv/Timers/([^/]+))", guarded([](const httplib::Request&, httplib::Response& res) {
        res.status = 204;
    }));
    http.Post("/LiveStreams/Close", guarded([](const httplib::Request&, httplib::Response& res) { res.status = 204; }));
    // season se-2 has its own episode; any other season (or none) lists e-1 and e-2
    http.Get(R"(/Shows/s-1/Episodes)", guarded([](const httplib::Request& req, httplib::Response& res) {
        const std::string season = req.get_param_value("seasonId");
        if (season.empty()) {  // every season's, in order
            res.set_content(readFixture("jellyfin/episodes_all.json"), "application/json");
            return;
        }
        res.set_content(readFixture(season == "se-2" ? "jellyfin/episodes_se2.json" : "jellyfin/episodes.json"),
                        "application/json");
    }));
    const Handler userData = [](const httplib::Request& req, httplib::Response& res) {
        res.set_content(std::string(R"({"IsFavorite":)") + (req.method == "POST" ? "true" : "false") + "}",
                        "application/json");
    };
    http.Post(R"(/UserFavoriteItems/([^/]+))", guarded(userData));
    http.Delete(R"(/UserFavoriteItems/([^/]+))", guarded(userData));
    http.Post(R"(/UserPlayedItems/([^/]+))", guarded(userData));
    http.Delete(R"(/UserPlayedItems/([^/]+))", guarded(userData));
    server_.start(port);
}

std::vector<FakeJellyfin::Seen> FakeJellyfin::reports() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return reports_;
}

std::vector<FakeJellyfin::Seen> FakeJellyfin::requests() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return requests_;
}

int FakeJellyfin::count(const std::string& path) const {
    std::lock_guard<std::mutex> lock(mutex_);
    int n = 0;
    for (const Seen& seen : requests_) {
        n += seen.path == path ? 1 : 0;
    }
    return n;
}

std::string FakeJellyfin::timerBody() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return timerBody_;
}

std::string FakeJellyfin::playbackInfoBody() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return playbackInfoBodies_.empty() ? std::string() : playbackInfoBodies_.back();
}

std::vector<std::string> FakeJellyfin::playbackInfoBodies() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return playbackInfoBodies_;
}

std::string FakeJellyfin::seerrRequestBody() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return seerrRequestBody_;
}

FakeJellyfin::Seen FakeJellyfin::last() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return last_;
}

}  // namespace playfin::test
