#pragma once

#include <functional>
#include <string>
#include <vector>

#include "app/shell/screen.hpp"
#include "seerr/models.hpp"
#include "ui/box.hpp"
#include "ui/list.hpp"

namespace playfin::app {

// "Requested", "Approved", "Partly available", "Available"; "" for a title nobody asked for.
std::string requestStateText(seerr::State state);
// What to tell the user when a request was refused.
std::string requestFailureText(seerr::Failure failure);

// A row of poster cards "Not on the server yet" appended to `column`: the titles Seerr found, each with its year
// and its state; pressing one opens its sheet. The screen must outlive the row.
ui::HList* addRequestsRow(ui::Box& column, ShellScreen& screen, std::vector<seerr::Title> titles);

// The sheet of a title that can be asked for: poster, name, year, overview, state, and "Request" (a film at once;
// a series: every open season or one of them). `changed` gets the title's new state after a request.
void openRequestSheet(ShellScreen& screen, const seerr::Title& title, std::function<void(seerr::State)> changed);

}  // namespace playfin::app
