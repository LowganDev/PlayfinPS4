#include "app/shell/request_sheet.hpp"

#include <algorithm>
#include <optional>
#include <memory>
#include <utility>

#include "app/shell/cards.hpp"
#include "seerr/parse.hpp"
#include "ui/i18n.hpp"
#include "ui/image_view.hpp"
#include "ui/widgets.hpp"

namespace playfin::app {

namespace {

constexpr char kDot[] = " \xC2\xB7 ";

// "1979 · Requested", "1979", "Requested"
std::string yearAndState(const seerr::Title& title) {
    std::string line = title.year > 0 ? std::to_string(title.year) : std::string();
    const std::string state = requestStateText(title.state);
    if (!state.empty()) {
        line += (line.empty() ? "" : kDot) + state;
    }
    return line;
}

std::string posterOf(const AppSession& session, const seerr::Title& title) {
    return session.tmdbPosters ? seerr::posterUrl(title.posterPath) : std::string();
}

// the language of the titles and overviews: the UI's
std::string titlesLanguage() {
    const std::string& language = ui::translator().language();
    return language.empty() ? std::string("en") : language;
}

class RequestsSource : public ui::DataSource {
public:
    RequestsSource(ShellScreen& screen, std::vector<seerr::Title> titles) : screen_(screen), titles_(std::move(titles)) {}
    ui::VirtualList* list = nullptr;

    int count() const override { return static_cast<int>(titles_.size()); }
    std::unique_ptr<ui::View> create() override { return std::make_unique<ItemCard>(CardShape::Poster); }
    void bind(ui::View& view, int index) override {
        auto& card = static_cast<ItemCard&>(view);
        const seerr::Title& title = titles_[static_cast<std::size_t>(index)];
        jellyfin::Item item;  // only what the card shows; it has no id: nothing can open it as a library item
        item.name = title.name;
        item.type = title.kind == seerr::Kind::Movie ? jellyfin::ItemType::Movie : jellyfin::ItemType::Series;
        card.show(item, posterOf(screen_.session(), title), 0);
        card.setSubtitle(yearAndState(title));
        card.onPress = [this, index] {
            if (index >= count()) {
                return;
            }
            openRequestSheet(screen_, titles_[static_cast<std::size_t>(index)], [this, index](seerr::State state) {
                if (index < count()) {
                    titles_[static_cast<std::size_t>(index)].state = state;
                    if (list != nullptr) {
                        if (auto* card = static_cast<ItemCard*>(list->viewAt(index))) {
                            card->setSubtitle(yearAndState(titles_[static_cast<std::size_t>(index)]));
                        }
                    }
                }
            });
        };
    }

private:
    ShellScreen& screen_;
    std::vector<seerr::Title> titles_;
};

// what the sheet's parts and its answers share; gone with the sheet
struct Sheet {
    ShellScreen* screen = nullptr;
    seerr::Title title;
    std::vector<seerr::Season> seasons;  // a series', once its details arrived
    std::function<void(seerr::State)> changed;
    ui::Label* state = nullptr;
    ui::Label* overview = nullptr;
    ui::Label* message = nullptr;
    ui::Label* left = nullptr;  // what the account may still ask for, when the server limits it
    std::optional<seerr::Quota> quota;  // for this title's kind, once known
    ui::Button* request = nullptr;
    ui::Button* close = nullptr;
    bool open = true;   // false once the sheet is closed: late answers are dropped
    bool busy = false;  // a request is on its way
};

std::vector<int> openSeasons(const Sheet& sheet) {
    std::vector<int> numbers;
    for (const seerr::Season& season : sheet.seasons) {
        if (!season.available && !season.requested) {
            numbers.push_back(season.number);
        }
    }
    return numbers;
}

// the account's limit is reached for this kind of title
bool spent(const Sheet& sheet) { return sheet.quota && sheet.quota->limited && sheet.quota->remaining <= 0; }

bool canRequest(const Sheet& sheet) {
    if (spent(sheet)) {
        return false;
    }
    if (sheet.title.kind == seerr::Kind::Movie) {
        return sheet.title.state == seerr::State::Missing;
    }
    return !openSeasons(sheet).empty();
}

void refresh(Sheet& sheet) {
    const std::string state = requestStateText(sheet.title.state);
    sheet.state->setText(state);
    sheet.state->visible = !state.empty();
    const bool can = canRequest(sheet);
    const bool partly = sheet.title.kind == seerr::Kind::Series && openSeasons(sheet).size() < sheet.seasons.size();
    sheet.request->setText(ui::tr(partly ? "requests.request_missing" : "requests.request"));
    if (!can && sheet.request->visible) {
        ui::Application* app = ui::Application::current();
        if (app != nullptr && app->focus().focused() == sheet.request) {
            app->focus().focus(sheet.close);
        }
    }
    sheet.request->visible = can;
    sheet.request->focusable = can;
    // a limited account: what is left, or that nothing is (only for a title that could otherwise be asked for)
    const bool wanted = sheet.title.kind == seerr::Kind::Movie ? sheet.title.state == seerr::State::Missing
                                                               : !openSeasons(sheet).empty();
    if (sheet.quota && sheet.quota->limited && wanted) {
        sheet.left->setText(spent(sheet) ? ui::tr("requests.failed.quota")
                                         : ui::tr(sheet.title.kind == seerr::Kind::Movie ? "requests.quota.left"
                                                                                         : "requests.quota.seasons_left",
                                                  {std::to_string(sheet.quota->remaining)}));
        sheet.left->visible = true;
    } else {
        sheet.left->visible = false;
    }
}

// asks what the account may still request, and shows it
void loadQuota(const std::shared_ptr<Sheet>& sheet, std::function<void()> then = {}) {
    const auto requests = sheet->screen->session().requests();
    if (!requests) {
        return;
    }
    const core::CancelToken token = sheet->screen->cancelToken();
    sheet->screen->run<seerr::QuotaAnswer>(
        [requests, token] { return requests->quota(token); },
        [sheet, then](seerr::QuotaAnswer answer) {
            if (!sheet->open) {
                return;
            }
            if (answer.failure == seerr::Failure::None) {
                sheet->quota = sheet->title.kind == seerr::Kind::Movie ? answer.quotas.movie : answer.quotas.series;
                refresh(*sheet);
            }
            if (then) {
                then();
            }
        });
}

void send(const std::shared_ptr<Sheet>& sheet, std::vector<int> seasons) {
    const auto requests = sheet->screen->session().requests();
    if (!requests || sheet->busy) {
        return;
    }
    sheet->busy = true;
    sheet->message->visible = false;
    const seerr::Kind kind = sheet->title.kind;
    const int id = sheet->title.tmdbId;
    const core::CancelToken token = sheet->screen->cancelToken();
    sheet->screen->run<seerr::Failure>(
        [requests, kind, id, seasons, token] { return requests->request(kind, id, seasons, token); },
        [sheet, seasons](seerr::Failure failure) {
            if (!sheet->open) {
                return;
            }
            sheet->busy = false;
            if (failure == seerr::Failure::None || failure == seerr::Failure::AlreadyRequested) {
                for (seerr::Season& season : sheet->seasons) {
                    bool asked = seasons.empty();
                    for (const int number : seasons) {
                        asked = asked || number == season.number;
                    }
                    season.requested = season.requested || (asked && !season.available);
                }
                if (sheet->title.state == seerr::State::Missing) {
                    sheet->title.state = seerr::State::Pending;
                }
                if (sheet->changed) {
                    sheet->changed(sheet->title.state);
                }
            }
            if (failure == seerr::Failure::None) {
                ui::Application::current()->toast(ui::tr("requests.sent"));
                if (sheet->quota && sheet->quota->limited) {  // one for a film, one for each season asked
                    const int asked = sheet->title.kind == seerr::Kind::Movie ? 1 : static_cast<int>(seasons.size());
                    sheet->quota->remaining = asked > 0 ? std::max(0, sheet->quota->remaining - asked) : 0;
                    loadQuota(sheet);  // (the server's own count follows)
                }
            } else if (failure == seerr::Failure::NotAllowed || failure == seerr::Failure::QuotaReached) {
                // refused: for the limit (the sheet then says so and offers nothing), or for a right the account
                // lacks; through the server's extension the refusal does not tell, the quota does
                loadQuota(sheet, [sheet, failure] {
                    if (!spent(*sheet)) {
                        sheet->message->setText(requestFailureText(failure));
                        sheet->message->visible = true;
                    }
                });
            } else {
                sheet->message->setText(requestFailureText(failure));
                sheet->message->visible = true;
            }
            refresh(*sheet);
        });
}

void pressRequest(const std::shared_ptr<Sheet>& sheet) {
    if (sheet->title.kind == seerr::Kind::Movie) {
        send(sheet, {});
        return;
    }
    const std::vector<int> open = openSeasons(*sheet);
    if (open.empty()) {
        return;
    }
    // a limited account cannot ask for more seasons than it has left: then one season at a time
    const bool allFit = !(sheet->quota && sheet->quota->limited) || static_cast<int>(open.size()) <= sheet->quota->remaining;
    const bool every = open.size() == sheet->seasons.size();
    static_cast<void>(every);
    if (open.size() == 1) {
        send(sheet, open);
        return;
    }
    std::vector<std::string> choices;
    if (allFit) {
        choices.push_back(ui::tr(every ? "requests.all_seasons" : "requests.request_missing"));
    }
    for (const int number : open) {
        choices.push_back(ui::tr("requests.season", {std::to_string(number)}));
    }
    const int first = allFit ? 1 : 0;  // where the seasons start in the list
    ui::Application::current()->showModal(
        ui::makeChoiceDialog(sheet->title.name, std::move(choices), 0, [sheet, open, first](int index) {
            if (!sheet->open) {
                return;
            }
            if (first == 1 && index == 0) {
                send(sheet, open);  // by their numbers: the server counts them one by one
            } else if (index >= first && static_cast<std::size_t>(index - first) < open.size()) {
                send(sheet, {open[static_cast<std::size_t>(index - first)]});
            }
        }));
}

}  // namespace

std::string requestStateText(seerr::State state) {
    switch (state) {
    case seerr::State::Pending:
        return ui::tr("requests.state.pending");
    case seerr::State::Processing:
        return ui::tr("requests.state.processing");
    case seerr::State::Partial:
        return ui::tr("requests.state.partial");
    case seerr::State::Available:
        return ui::tr("requests.state.available");
    case seerr::State::Missing:
    case seerr::State::Blocked:
        break;
    }
    return {};
}

std::string requestFailureText(seerr::Failure failure) {
    switch (failure) {
    case seerr::Failure::AlreadyRequested:
        return ui::tr("requests.failed.already");
    case seerr::Failure::NotAllowed:
    case seerr::Failure::Unlinked:
        return ui::tr("requests.failed.not_allowed");
    case seerr::Failure::QuotaReached:
        return ui::tr("requests.failed.quota");
    case seerr::Failure::SignedOut:
        return ui::tr("requests.failed.signed_out");
    case seerr::Failure::Unreachable:
        return ui::tr("requests.failed.unreachable");
    case seerr::Failure::None:
    case seerr::Failure::Other:
        break;
    }
    return ui::tr("requests.failed.other");
}

ui::HList* addRequestsRow(ui::Box& column, ShellScreen& screen, std::vector<seerr::Title> titles) {
    auto* section = column.add<ui::Box>(ui::Axis::Column);
    section->width = ui::SizeSpec::fill();
    section->gap = 18;
    section->name = "requests";
    section->add<ui::Label>(ui::tr("requests.row"), ui::FontStyle{ui::theme().fontHeading, ui::FontWeight::SemiBold});
    auto* row = section->add<ui::HList>(cardSize(CardShape::Poster), ui::theme().cardGap);
    row->padding = ui::Insets::all(56);  // as addItemRow: room for the grown focused card
    row->margin = ui::Insets::all(-56);
    auto source = std::make_unique<RequestsSource>(screen, std::move(titles));
    source->list = row;
    row->setSource(std::move(source));
    return row;
}

void openRequestSheet(ShellScreen& screen, const seerr::Title& title, std::function<void(seerr::State)> changed) {
    ui::Application* app = ui::Application::current();
    const auto requests = screen.session().requests();
    if (app == nullptr || !requests || title.tmdbId <= 0) {
        return;
    }
    auto sheet = std::make_shared<Sheet>();
    sheet->screen = &screen;
    sheet->title = title;
    sheet->changed = std::move(changed);

    auto overlay = std::make_unique<ui::Stack>();
    overlay->background = ui::theme().scrim;
    overlay->horizontal = ui::CrossAlign::Center;
    overlay->vertical = ui::CrossAlign::Center;
    overlay->name = "request sheet";
    auto* card = overlay->add<ui::Box>(ui::Axis::Row);
    card->padding = ui::Insets::all(ui::theme().spacingXl);
    card->gap = ui::theme().spacingXl;
    card->background = ui::theme().surfaceRaised;
    card->cornerRadius = ui::theme().radius;
    auto* poster = card->add<ui::ImageView>();
    poster->width = ui::SizeSpec::fixed(260);
    poster->height = ui::SizeSpec::fixed(390);
    poster->clip = true;
    poster->setUrl(posterOf(screen.session(), title));
    auto* texts = card->add<ui::Box>(ui::Axis::Column);
    texts->gap = ui::theme().spacingM;
    auto* name = texts->add<ui::Label>(title.name, ui::FontStyle{ui::theme().fontHeading, ui::FontWeight::SemiBold});
    name->width = ui::SizeSpec::fixed(820);
    name->maxLines = 2;
    const auto small = ui::FontStyle{ui::theme().fontBody, ui::FontWeight::Regular};
    std::string meta = ui::tr(title.kind == seerr::Kind::Movie ? "requests.kind.movie" : "requests.kind.series");
    if (title.year > 0) {
        meta += kDot + std::to_string(title.year);
    }
    auto* metaLabel = texts->add<ui::Label>(meta, small);
    metaLabel->color = ui::theme().textSecondary;
    sheet->state = texts->add<ui::Label>("", ui::FontStyle{ui::theme().fontSmall, ui::FontWeight::SemiBold});
    sheet->overview = texts->add<ui::Label>(title.overview, small);
    sheet->overview->width = ui::SizeSpec::fixed(820);
    sheet->overview->maxLines = 6;
    sheet->overview->visible = !title.overview.empty();
    sheet->message = texts->add<ui::Label>("", small);
    sheet->message->width = ui::SizeSpec::fixed(820);
    sheet->message->maxLines = 2;
    sheet->message->color = ui::theme().error;
    sheet->message->visible = false;
    sheet->left = texts->add<ui::Label>("", small);
    sheet->left->width = ui::SizeSpec::fixed(820);
    sheet->left->color = ui::theme().textSecondary;
    sheet->left->visible = false;
    auto* buttons = texts->add<ui::Box>(ui::Axis::Row);
    buttons->gap = ui::theme().spacingM;
    sheet->request = buttons->add<ui::Button>(ui::tr("requests.request"), [sheet] { pressRequest(sheet); });
    sheet->request->setPrimary(true);
    sheet->close = buttons->add<ui::Button>(ui::tr("ui.close"), [] { ui::Application::current()->closeModal(); });
    refresh(*sheet);
    overlay->remembered = sheet->request->visible ? static_cast<ui::View*>(sheet->request) : sheet->close;
    overlay->bind(platform::Action::Back, ui::tr("ui.close"), [] {
        ui::Application::current()->closeModal();
        return true;
    });
    struct Closer : ui::View {
        std::shared_ptr<Sheet> sheet;
        ~Closer() override {
            sheet->open = false;
            sheet->changed = nullptr;
        }
    };
    overlay->add<Closer>()->sheet = sheet;
    app->showModal(std::move(overlay));

    loadQuota(sheet);
    // the title's own page: its state now (the search's may be minutes old) and, for a series, its seasons
    const seerr::Kind kind = title.kind;
    const int id = title.tmdbId;
    const std::string language = titlesLanguage();
    const core::CancelToken token = screen.cancelToken();
    screen.run<seerr::DetailsAnswer>(
        [requests, kind, id, language, token] { return requests->details(kind, id, language, token); },
        [sheet](seerr::DetailsAnswer answer) {
            if (!sheet->open) {
                return;
            }
            if (answer.failure != seerr::Failure::None) {
                if (!sheet->request->visible) {  // nothing can be asked without the title's page: say why
                    sheet->message->setText(requestFailureText(answer.failure));
                    sheet->message->visible = true;
                }
                return;
            }
            const bool couldAsk = sheet->request->visible;
            const seerr::State before = sheet->title.state;
            sheet->title.state = answer.details.title.state;
            sheet->seasons = std::move(answer.details.seasons);
            if (sheet->overview->text().empty() && !answer.details.title.overview.empty()) {
                sheet->overview->setText(answer.details.title.overview);
                sheet->overview->visible = true;
            }
            if (sheet->title.state != before && sheet->changed) {
                sheet->changed(sheet->title.state);
            }
            refresh(*sheet);
            ui::Application* current = ui::Application::current();
            // the button just appeared (a series' seasons arrived): the focus goes to it; never when the user had the
            // choice already and moved to Close
            if (current != nullptr && !couldAsk && sheet->request->visible && current->focus().focused() == sheet->close) {
                current->focus().focus(sheet->request);
            }
        });
}

}  // namespace playfin::app
