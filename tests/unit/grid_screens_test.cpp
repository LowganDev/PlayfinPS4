#include <doctest/doctest.h>

#include <nanovg.h>
#include <unistd.h>

#include <algorithm>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "app/shell/cards.hpp"
#include "app/shell/screens.hpp"
#include "app/shell/session.hpp"
#include "core/task.hpp"
#include "render/nvg_sw.hpp"
#include "render/raster.hpp"
#include "support/fake_jellyfin.hpp"
#include "support/fake_server.hpp"
#include "support/files.hpp"
#include "support/fixed_metrics.hpp"
#include "ui/application.hpp"
#include "ui/i18n.hpp"
#include "ui/label.hpp"
#include "ui/list.hpp"
#include "ui/nvg_backend.hpp"
#include "ui/theme.hpp"
#include "ui/widgets.hpp"

using namespace playfin;
using platform::Action;
using platform::Event;

namespace {

constexpr float kHintsTop = 1080 - 104;  // where the hints bar's fade begins

struct TempDir {
    std::string path;
    TempDir() {
        char tmpl[] = "/tmp/playfin-grids-XXXXXX";
        REQUIRE(mkdtemp(tmpl) != nullptr);
        path = tmpl;
    }
    ~TempDir() { std::filesystem::remove_all(path); }
};

// A server whose every list is `count` items in the order of their names, `perLetter` to each letter of the alphabet:
// episodes, or albums when albums are asked for. Its later pages can be held back.
class Catalogue {
public:
    explicit Catalogue(int count, int perLetter = 1) : count_(count), perLetter_(perLetter) {
        server_.http().Get(R"(/(Users/[^/]+/)?Items)", [this](const httplib::Request& req, httplib::Response& res) {
            answer(req, res);
        });
        server_.start();
    }
    ~Catalogue() { holdPages(false); }
    std::string baseUrl() const { return server_.baseUrl(); }
    void holdPages(bool hold) {
        {
            const std::lock_guard<std::mutex> lock(mutex_);
            hold_ = hold;
        }
        released_.notify_all();
    }
    // where each page asked for starts, in the order they were asked
    std::vector<int> pages() const {
        const std::lock_guard<std::mutex> lock(mutex_);
        return pages_;
    }

private:
    std::string letterOf(int index) const {
        return std::string(1, static_cast<char>('A' + std::min(25, index / perLetter_)));
    }

    std::string item(int index, bool album) const {
        // second lines whose letters go far below the line, in several scripts
        static const char* const kLow[] = {"\xC3\x87gjpqy,", "\xD8\xAC\xD9\x85\xD9\x8A\xD8\xB9 \xD8\xAD\xD8\xAC",
                                           "\xE0\xB8\x8D\xE0\xB8\xB9\xE0\xB8\x8E\xE0\xB8\xB8",
                                           "\xE1\xBA\xACgj\xE1\xBB\xB5"};
        char number[8];
        std::snprintf(number, sizeof number, "%03d", index);
        const std::string low = kLow[index % 4];
        const std::string name = letterOf(index) + " title " + number;
        const std::string id = std::string(R"({"Id":"i-)") + number + R"(",)";
        return album ? id + R"("Type":"MusicAlbum","Name":")" + name + R"(","AlbumArtist":")" + low + "\"}"
                     : id + R"("Type":"Episode","SeriesName":")" + name + R"(","Name":")" + low + "\"}";
    }

    void answer(const httplib::Request& req, httplib::Response& res) {
        const auto number = [&req](const char* name, int otherwise) {
            return req.has_param(name) ? std::stoi(req.get_param_value(name)) : otherwise;
        };
        const int start = number("startIndex", 0);
        const int limit = number("limit", 100);
        const bool album = req.get_param_value("includeItemTypes") == "MusicAlbum";
        const std::string before = req.get_param_value("nameLessThan");
        {
            std::unique_lock<std::mutex> lock(mutex_);
            if (before.empty()) {  // else a count, for the letters
                pages_.push_back(start);
            }
            released_.wait_for(lock, std::chrono::seconds(10), [this, start] { return start == 0 || !hold_; });
        }
        int total = 0;
        while (total < count_ && (before.empty() || letterOf(total) < before)) {
            ++total;
        }
        std::string body = R"({"Items":[)";
        for (int i = start; i < std::min(total, start + limit); ++i) {
            body += (i > start ? "," : "") + item(i, album);
        }
        res.set_content(body + R"(],"TotalRecordCount":)" + std::to_string(total) + "}", "application/json");
    }

    int count_;
    int perLetter_;
    mutable std::mutex mutex_;
    std::condition_variable released_;
    bool hold_ = false;
    std::vector<int> pages_;
    test::FakeServer server_;  // the last one: it stops before what its answers use goes
};

// The shell signed in at `url`, its network jobs inline unless `synchronous` is false.
struct Shell {
    TempDir dir;
    core::WorkerPool pool{1};
    core::MainQueue mainQueue;
    test::FixedMetrics fixed;
    app::AppSession session{net::HttpConfig{}, dir.path + "/servers.json", dir.path + "/settings.json"};
    std::unique_ptr<ui::Application> application;

    explicit Shell(const std::string& url, bool synchronous = true, ui::TextMetrics* metrics = nullptr) {
        ui::translator().load(std::string(PLAYFIN_SOURCE_DIR) + "/resources/i18n", "en");
        REQUIRE(session.load().ok());
        session.synchronous = synchronous;
        session.discovery = false;
        session.tmdbPosters = false;
        jellyfin::upsertServer(session.data(), "server");
        session.useServer("server", url);
        jellyfin::StoredUser user;
        user.id = "u-demo";
        user.token = "tok-demo";
        session.useStoredUser(user);
        application = std::make_unique<ui::Application>(
            ui::Application::Services{pool, mainQueue, metrics != nullptr ? *metrics : fixed, nullptr});
        application->push(std::make_unique<ui::Screen>());
    }
    void frames(int count) {
        for (int i = 0; i < count; ++i) {
            application->update(1000.0f / 60.0f);
        }
    }
    void send(Action action) {
        Event event;
        event.type = Event::Type::ActionDown;
        event.action = action;
        application->handle(event);
    }
    void press(Action action, int times = 1) {
        for (int i = 0; i < times; ++i) {
            send(action);
            frames(20);  // longer than a scroll and than a card's step into the light
        }
    }
    ui::View* focused() { return application->focus().focused(); }
    // frames until `done`, for what comes from the network
    template <typename Done>
    void until(const Done& done) {
        for (int i = 0; i < 1000 && !done(); ++i) {
            std::this_thread::sleep_for(std::chrono::milliseconds(2));
            frames(1);
        }
        REQUIRE(done());
    }
};

enum class Page { Library, Albums };

jellyfin::Item libraryItem(Page page) {
    jellyfin::Item library;
    library.id = "library";
    library.name = "Library";
    library.type = jellyfin::ItemType::CollectionFolder;
    library.collectionType = page == Page::Albums ? "music" : "movies";
    return library;
}

// the grid of the screen on top
ui::Grid* gridIn(ui::View& view) {
    if (auto* grid = dynamic_cast<ui::Grid*>(&view)) {
        return grid;
    }
    for (const auto& child : view.children()) {
        if (ui::Grid* grid = gridIn(*child)) {
            return grid;
        }
    }
    return nullptr;
}

ui::Grid& open(Shell& shell, Page page) {
    shell.application->push(page == Page::Albums ? app::makeMusicLibrary(shell.session, libraryItem(page))
                                                 : app::makeLibrary(shell.session, libraryItem(page)));
    shell.frames(40);
    ui::Grid* grid = gridIn(*shell.application->top());
    REQUIRE(grid != nullptr);
    return *grid;
}

float strideOf(const ui::Grid& grid) { return grid.itemSize.height + grid.spacing; }

// how far the grid's first row starts below the grid's own top, on screen
float firstRowTop(const ui::Grid& grid) { return grid.absoluteFrame().y + grid.padding.top; }

// The focused card: its picture's place on screen, and the bottom of its last line once it has grown.
struct FocusedCard {
    ui::Rect picture;
    float textBottom = 0;
};
FocusedCard focusedCard(Shell& shell) {
    FocusedCard card;
    const auto* view = dynamic_cast<const app::ItemCard*>(shell.focused());
    REQUIRE(view != nullptr);
    card.picture = view->children().front()->absoluteFrame();
    const float centre = card.picture.y + card.picture.height / 2;
    card.textBottom = centre + (view->children().back()->absoluteFrame().bottom() - centre) * 1.07f;
    return card;
}

ui::View* buttonNamed(ui::View& view, const std::string& text) {
    if (dynamic_cast<ui::Button*>(&view) != nullptr) {
        for (const auto& child : view.children()) {
            const auto* label = dynamic_cast<const ui::Label*>(child.get());
            if (label != nullptr && label->text() == text) {
                return &view;
            }
        }
    }
    for (const auto& child : view.children()) {
        if (ui::View* found = buttonNamed(*child, text)) {
            return found;
        }
    }
    return nullptr;
}

void jumpTo(Shell& shell, const std::string& letter) {
    shell.press(Action::Left);
    REQUIRE(shell.application->hasModal());
    ui::View* button = buttonNamed(shell.application->root(), letter);
    REQUIRE(button != nullptr);
    REQUIRE(shell.application->focus().focus(button));
    shell.press(Action::Confirm);
    REQUIRE_FALSE(shell.application->hasModal());
}

// A canvas of the screen's size with the theme fonts; the UI goes back to the default theme and font after it.
struct Canvas {
    render::Surface surface{1920, 1080};
    NVGcontext* vg = render::createSoftwareCanvas(surface);
    ui::NanoVgText text{vg};
    void use(const ui::ThemeChoice& theme) {
        ui::applyTheme(theme);
        REQUIRE(text.useFont(std::string(PLAYFIN_SOURCE_DIR) + "/resources/fonts", "en", theme.tokens.font));
    }
    ~Canvas() {
        ui::applyTheme(ui::themeChoices().front());
        ui::setFontFamily("Sora");
        ui::setTextGeometry({});
        render::destroySoftwareCanvas(vg);
    }
    void draw(const ui::Application& application) {
        const ui::Color ground = application.clearColor();
        surface.clear(ground.r, ground.g, ground.b, ground.a);
        nvgBeginFrame(vg, 1920, 1080, 1);
        application.draw(vg);
        nvgEndFrame(vg);
    }
    // the rows of the picture from `top` to `bottom`, whole
    std::vector<std::uint8_t> rows(float top, float bottom) const {
        const auto at = [this](float y) {
            return surface.rgba.begin() + static_cast<std::ptrdiff_t>(y) * surface.width * 4;
        };
        return std::vector<std::uint8_t>(at(top), at(bottom));
    }
    bool isColour(float x, float y, ui::Color colour) const {
        const std::size_t i = (static_cast<std::size_t>(y) * 1920 + static_cast<std::size_t>(x)) * 4;
        const auto near = [](std::uint8_t a, std::uint8_t b) { return std::abs(int{a} - int{b}) <= 8; };
        return near(surface.rgba[i], colour.r) && near(surface.rgba[i + 1], colour.g) &&
               near(surface.rgba[i + 2], colour.b);
    }
};

// How many rows of `band` differ from `clean`, counted from the first one to the last that does.
int rowsShowing(const std::vector<std::uint8_t>& band, const std::vector<std::uint8_t>& clean) {
    REQUIRE(band.size() == clean.size());
    for (std::size_t i = band.size(); i > 0; --i) {
        if (band[i - 1] != clean[i - 1]) {
            return static_cast<int>((i - 1) / (1920 * 4)) + 1;
        }
    }
    return 0;
}

}  // namespace

TEST_CASE("the library and the albums, on each theme: the focused row whole at the top, nothing of the one above") {
    Catalogue server(23);  // five rows, the last one of three cards
    Canvas canvas;
    for (const ui::ThemeChoice& theme : ui::themeChoices()) {
        for (const Page page : {Page::Library, Page::Albums}) {
            CAPTURE(std::string(theme.id));
            CAPTURE(static_cast<int>(page));
            canvas.use(theme);
            Shell shell(server.baseUrl(), true, &canvas.text);
            const ui::Grid& grid = open(shell, page);
            const float place = focusedCard(shell).picture.y;
            const float gridTop = grid.absoluteFrame().y;
            canvas.draw(*shell.application);
            const std::vector<std::uint8_t> nothingAbove = canvas.rows(gridTop, place);
            for (int row = 0; row < 5; ++row) {
                CAPTURE(row);
                if (row > 0) {
                    shell.press(Action::Down);
                }
                REQUIRE(grid.focusedIndex() == row * grid.columns);
                const FocusedCard card = focusedCard(shell);
                CHECK(card.picture.y == doctest::Approx(place));
                CHECK(card.textBottom <= kHintsTop);
                canvas.draw(*shell.application);
                CHECK(rowsShowing(canvas.rows(gridTop, place), nothingAbove) == 0);  // of the row above
                // the focus mark's upper edge is there, whole: it starts lower than where the grid is cut
                const ui::Theme& t = ui::theme();
                const ui::Color mark =
                    t.focusStyle == ui::FocusStyle::Glow || t.focusInAccent ? t.focusRing : t.focusColor;
                const float middle = card.picture.x + card.picture.width / 2;
                CHECK_FALSE(canvas.isColour(middle, gridTop, mark));
                int thick = 0;
                for (float y = gridTop; y < place; ++y) {
                    thick += canvas.isColour(middle, y, mark) ? 1 : 0;
                }
                CHECK(thick >= 2);
            }
        }
    }
}

TEST_CASE("the A-Z jump puts the letter's row whole at the top") {
    Catalogue server(182, 7);
    Shell shell(server.baseUrl());
    const ui::Grid& grid = open(shell, Page::Library);
    jumpTo(shell, "N");  // 91 names before it: row 18, on the first page
    CHECK(grid.focusedIndex() == 91);
    CHECK(grid.scrollOffset() == doctest::Approx(18 * strideOf(grid)));
    CHECK(focusedCard(shell).picture.y == doctest::Approx(firstRowTop(grid)));
    shell.press(Action::Left);  // the first column, where the letters open
    jumpTo(shell, "Z");  // 175: row 35 of 37, on the second page
    CHECK(grid.focusedIndex() == 175);
    CHECK(grid.scrollOffset() == doctest::Approx(35 * strideOf(grid)));
    CHECK(focusedCard(shell).picture.y == doctest::Approx(firstRowTop(grid)));
    jumpTo(shell, "#");
    CHECK(grid.focusedIndex() == 0);
    CHECK(grid.scrollOffset() == doctest::Approx(0));
}

TEST_CASE("the next page, arriving while the grid scrolls, only lets the focused row reach the top") {
    for (const Page page : {Page::Library, Page::Albums}) {
        CAPTURE(static_cast<int>(page));
        Catalogue server(150);
        server.holdPages(true);
        Shell shell(server.baseUrl(), false);
        ui::Grid& grid = open(shell, page);
        shell.until([&grid] { return grid.source()->count() == 100; });
        shell.press(Action::Down, 18);  // the second page is asked for, and does not come
        REQUIRE(grid.source()->count() == 100);
        CHECK(grid.scrollOffset() == doctest::Approx(18 * strideOf(grid)));
        shell.send(Action::Down);  // the last row there is
        shell.frames(3);
        float at = grid.scrollOffset();
        CHECK(at > 18 * strideOf(grid));
        CHECK(at < 19 * strideOf(grid));
        const ui::View* card = shell.focused();
        server.holdPages(false);
        REQUIRE(shell.pool.finish(std::chrono::seconds(5)));  // the page is there for the next frame
        while (shell.application->animator().active()) {
            shell.frames(1);
            CHECK(grid.scrollOffset() >= at);
            at = grid.scrollOffset();
        }
        CHECK(grid.source()->count() == 150);
        CHECK(shell.focused() == card);
        CHECK(grid.scrollOffset() == doctest::Approx(19 * strideOf(grid)));
    }
}

TEST_CASE("a grid's next page is asked for six rows ahead, once, and none after the last one") {
    using Pages = std::vector<int>;
    for (const Page page : {Page::Library, Page::Albums}) {
        CAPTURE(static_cast<int>(page));
        Catalogue server(250);
        server.holdPages(true);
        Shell shell(server.baseUrl(), false);
        ui::Grid& grid = open(shell, page);
        shell.until([&grid] { return grid.source()->count() == 100; });
        shell.press(Action::Down, 13);
        REQUIRE(shell.pool.finish(std::chrono::seconds(5)));
        CHECK(server.pages() == Pages{0});
        shell.press(Action::Down);  // item 70 of 100
        shell.until([&server] { return server.pages().size() == 2; });
        shell.press(Action::Down, 5);  // to the last row while the page is on its way
        shell.press(Action::Right, 4);
        server.holdPages(false);
        REQUIRE(shell.pool.finish(std::chrono::seconds(5)));  // a second request would have waited behind it
        CHECK(server.pages() == Pages{0, 100});
        shell.frames(1);
        CHECK(grid.source()->count() == 200);
        shell.press(Action::Down, 15);  // row 34 of 40
        shell.until([&grid] { return grid.source()->count() == 250; });
        shell.press(Action::Down, 20);
        shell.press(Action::Left, 4);
        CHECK(grid.focusedIndex() == 245);
        REQUIRE(shell.pool.finish(std::chrono::seconds(5)));
        CHECK(server.pages() == Pages{0, 100, 200});
    }
}

TEST_CASE("up from a grid's first row reaches what is above it, and down comes back") {
    for (const Page page : {Page::Library, Page::Albums}) {
        CAPTURE(static_cast<int>(page));
        Catalogue server(60);
        Shell shell(server.baseUrl());
        const ui::Grid& grid = open(shell, page);
        shell.press(Action::Down, 4);
        CHECK(grid.scrollOffset() == doctest::Approx(4 * strideOf(grid)));
        shell.press(Action::Up, 4);
        CHECK(grid.focusedIndex() == 0);
        CHECK(grid.scrollOffset() == doctest::Approx(0));
        shell.press(Action::Up);
        CHECK(dynamic_cast<const ui::Button*>(shell.focused()) != nullptr);
        CHECK(grid.scrollOffset() == doctest::Approx(0));
        shell.press(Action::Down);
        CHECK(shell.focused() == grid.viewAt(0));
        CHECK(grid.scrollOffset() == doctest::Approx(0));
    }
}

TEST_CASE("back from an item's page, a grid is where it was") {
    for (const Page page : {Page::Library, Page::Albums}) {
        CAPTURE(static_cast<int>(page));
        Catalogue server(60);
        Shell shell(server.baseUrl());
        const ui::Grid& grid = open(shell, page);
        shell.press(Action::Down, 4);
        shell.press(Action::Right, 2);
        const ui::View* card = shell.focused();
        REQUIRE(shell.application->depth() == 2);
        shell.press(Action::Confirm);
        REQUIRE(shell.application->depth() == 3);
        shell.press(Action::Back);
        REQUIRE(shell.application->depth() == 2);
        CHECK(shell.focused() == card);
        CHECK(grid.focusedIndex() == 22);
        CHECK(grid.scrollOffset() == doctest::Approx(4 * strideOf(grid)));
        CHECK(focusedCard(shell).picture.y == doctest::Approx(firstRowTop(grid)));
    }
}
