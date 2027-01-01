#pragma once

// about:download-bars: every animation a download's progress bar can have,
// each drawn as it looks, to choose from and to try out in the window's own
// status bar; and the reader's own, which begin as a copy of any of them. It
// acts as the downloads page does: a link names what is asked in the page's
// address, the shell does it and draws the page again. Pure.

#include "ui/DownloadBar.h"
#include "ui/DownloadBarLook.h"

#include <cstdint>
#include <optional>
#include <string>
#include <vector>

namespace sashfold::ui {

// What is shown of a bar with no download behind it.
struct DownloadBarPreview {
    std::optional<DownloadBar::State> held; // none: a download from its start to its end
    bool chosen = false; // an animation was put to use, and no play was asked for
};
std::optional<DownloadBarPreview> download_bar_preview_of(std::string_view mood, std::string_view percent);

struct DownloadBarsRequest {
    std::optional<std::string> use; // a "download-animation" setting's value
    std::optional<DownloadBarPreview> preview;
    std::optional<std::string> copy; // a bar the reader's own begins as
    std::optional<std::string> remove; // one of the reader's own, by its id
    bool sure = false; // asked twice
    bool folder = false; // shown by the desktop

    bool acts() const { return use || preview || copy || (remove && sure) || folder; }
};
DownloadBarsRequest download_bars_request_of(std::optional<std::string> const& url_query);

struct DownloadBarsPageContent {
    struct Row {
        std::string choice; // the setting's value
        std::string title;
        std::vector<std::uint8_t> picture; // PNG, at two device px per CSS px
        std::vector<std::string> problems;
        std::string own_id; // of one of the reader's own
    };
    std::vector<Row> rows; // the theme's first, then the browser's, then the reader's own
    std::string chosen;
    std::string folder; // empty: this run keeps none
    bool can_open_folder = false;
    bool still = false; // less motion is asked for: nothing moves but the fill
    std::optional<std::string> removing; // the one that is asked about
    std::string notice;
};
inline constexpr int download_bar_picture_width = 300;
inline constexpr int download_bar_picture_height = 34;
// A bar as it looks part of the way, for a row.
std::vector<std::uint8_t> download_bar_picture(DownloadBarKit const& kit, Color accent, Color ground, Color glass, Color glass_edge);

std::string download_bars_page(DownloadBarsPageContent const& content);

}
