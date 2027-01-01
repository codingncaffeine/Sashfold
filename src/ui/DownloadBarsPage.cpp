#include "ui/DownloadBarsPage.h"

#include "core/Base64.h"
#include "core/Png.h"
#include "ui/InternalPages.h"

#include <algorithm>

namespace sashfold::ui {

std::optional<DownloadBarPreview> download_bar_preview_of(std::string_view mood, std::string_view percent)
{
    using Mood = DownloadBar::Mood;
    DownloadBarPreview preview;
    if (mood == "play")
        return preview;
    int at = 0;
    for (char const c : percent.substr(0, 3))
        at = c >= '0' && c <= '9' ? at * 10 + (c - '0') : at;
    float const fraction = percent.empty() ? 0.6f : static_cast<float>(std::min(at, 100)) / 100;
    if (mood == "moving")
        preview.held = { fraction, Mood::Moving };
    else if (mood == "unknown")
        preview.held = { -1, Mood::Moving };
    else if (mood == "slow")
        preview.held = { fraction, Mood::Stalled };
    else if (mood == "paused")
        preview.held = { fraction, Mood::Paused };
    else if (mood == "finished")
        preview.held = { 1, Mood::Finished };
    else if (mood == "failed")
        preview.held = { fraction, Mood::Failed };
    else
        return std::nullopt;
    return preview;
}

DownloadBarsRequest download_bars_request_of(std::optional<std::string> const& url_query)
{
    DownloadBarsRequest request;
    if (!url_query)
        return request;
    std::string mood;
    std::string percent;
    for (auto const& [name, value] : query_fields(*url_query)) {
        if (name == "use")
            request.use = value;
        else if (name == "preview")
            mood = value;
        else if (name == "at")
            percent = value;
        else if (name == "copy")
            request.copy = value;
        else if (name == "remove")
            request.remove = value;
        else if (name == "sure")
            request.sure = value == "1";
        else if (name == "folder")
            request.folder = true;
    }
    request.preview = download_bar_preview_of(mood, percent);
    return request;
}

std::vector<std::uint8_t> download_bar_picture(DownloadBarKit const& kit, Color accent, Color ground, Color glass, Color glass_edge)
{
    constexpr int scale = 2;
    Bitmap frame(download_bar_picture_width * scale, download_bar_picture_height * scale, ground);
    DownloadBar bar;
    bar.set_look(kit.look);
    Rect const room { 0, 0, frame.width(), frame.height() };
    Rect const tube { 14 * scale, 13 * scale, frame.width() - 28 * scale, 14 * scale };
    DownloadBar::State const state { 0.72f, DownloadBar::Mood::Moving };
    // (Painted once first: it learns how long the tube is by that.)
    bar.paint(frame, room, tube, scale, accent, glass, glass_edge);
    bar.advance(0, state, false);
    bar.advance(6000, state, false);
    frame.fill_rect(room, ground);
    bar.paint(frame, room, tube, scale, accent, glass, glass_edge, &kit.pictures);
    return encode_png(frame);
}

std::string download_bars_page(DownloadBarsPageContent const& content)
{
    std::string body = "<div class=\"top one\"><h1>Download animations</h1></div>\n";
    if (!content.notice.empty())
        body += "<p class=\"notice\">" + html_escape(content.notice) + "</p>\n";

    auto const link = [](std::string const& query, std::string_view label, std::string_view classes) {
        return "<a class=\"" + std::string(classes) + "\" href=\"about:download-bars?" + html_escape(query) + "\">" + html_escape(label) + "</a>";
    };
    body += "<div class=\"card\"><div class=\"head\"><h2>Try it out</h2></div><div class=\"item\"><div class=\"what\">"
            "<div class=\"sub wrap\">The animation you have chosen plays in the status bar at the bottom of the window.";
    if (content.still)
        body += " Motion is reduced in your settings, so nothing moves but the fill.";
    body += "</div><div class=\"tries\">" + link("preview=play", "Play a download", "button primary");
    for (auto const& [mood, label] : { std::pair { "slow", "Stalled" }, std::pair { "paused", "Paused" }, std::pair { "finished", "Finished" },
             std::pair { "failed", "Failed" }, std::pair { "unknown", "Size unknown" } })
        body += link("preview=" + std::string(mood), label, "button");
    body += "</div><form class=\"tries\" action=\"about:download-bars\"><input type=\"hidden\" name=\"preview\" value=\"moving\">"
            "<label for=\"at\">Hold it at</label><input type=\"range\" id=\"at\" name=\"at\" min=\"0\" max=\"100\" value=\"60\">"
            "<button>Show</button></form></div></div></div>\n";

    auto const card = [&](DownloadBarsPageContent::Row const& row) {
        bool const on = row.choice == content.chosen;
        std::string const use = "about:download-bars?use=" + encode_query_value(row.choice);
        std::string html = "<div class=\"kind" + std::string(on ? " on" : "") + "\">";
        if (!row.picture.empty()) {
            html += "<a class=\"shown\" href=\"" + html_escape(use) + "\"><img alt=\"\" width=\"" + std::to_string(download_bar_picture_width)
                + "\" height=\"" + std::to_string(download_bar_picture_height) + "\" src=\"data:image/png;base64," + base64_encode(row.picture) + "\"></a>";
        }
        html += "<div class=\"line\"><a class=\"name\" href=\"" + html_escape(use) + "\">" + html_escape(row.title) + "</a>"
            + (on ? "<span class=\"chosen\">In use</span>" : "");
        if (!row.own_id.empty()) {
            bool const asked = content.removing == row.own_id;
            html += asked ? link("remove=" + encode_query_value(row.own_id) + "&sure=1", "Delete its file", "small danger") + link("", "Keep it", "small")
                          : link("remove=" + encode_query_value(row.own_id), "Delete", "small danger");
        }
        if (row.choice != "none" && !content.folder.empty())
            html += link("copy=" + encode_query_value(row.choice), "Make a copy", "small");
        html += "</div>";
        for (std::string const& problem : row.problems)
            html += "<div class=\"sure\">" + html_escape(problem) + "</div>";
        return html + "</div>\n";
    };
    body += "<div class=\"card\"><div class=\"head\"><h2>Choose one</h2></div><div class=\"kinds\">\n";
    for (DownloadBarsPageContent::Row const& row : content.rows) {
        if (row.own_id.empty())
            body += card(row);
    }
    body += "</div></div>\n<div class=\"card\"><div class=\"head\"><h2>Your own</h2><span class=\"tools\">";
    if (content.can_open_folder && !content.folder.empty())
        body += link("folder=1", "Show the folder", "");
    body += "</span></div>\n<div class=\"kinds\">";
    for (DownloadBarsPageContent::Row const& row : content.rows) {
        if (!row.own_id.empty())
            body += card(row);
    }
    body += "</div><div class=\"how\">";
    if (content.folder.empty()) {
        body += "<p>This run has no profile, so there is nowhere to keep animations of your own.</p>";
    } else {
        body += "<p>Press \xE2\x80\x9CMake a copy\xE2\x80\x9D under any animation, then open the new file in a text editor. Change its colors, what fills "
                "the bar, what floats around in it and how it finishes, save it, and press \xE2\x80\x9CPlay a download\xE2\x80\x9D to see it.</p>"
                "<p>Your own pictures work too, including animated GIF, PNG and WebP files. Put them in the same folder and write their names "
                "under \xE2\x80\x9Cpictures\xE2\x80\x9D. \xE2\x80\x9C" "fill\xE2\x80\x9D is repeated along the bar, and the others stand where the "
                "download has got to.</p><p>To share one, send the file and its pictures. To use someone else\xE2\x80\x99s, put it in this folder:</p>"
                "<p class=\"where\">"
            + html_escape(content.folder) + "</p>";
    }
    body += "</div></div>\n";

    static constexpr std::string_view more_style = R"(<style>
.sub.wrap { white-space: normal }
.tries { display: flex; flex-wrap: wrap; align-items: center; gap: 8px; margin: 12px 0 0 0; font-size: 14px }
.tries input[type=range] { width: 220px; padding: 0 }
.kinds { display: flex; flex-wrap: wrap; gap: 14px; padding: 16px 20px }
.kinds:empty { display: none }
.kind { box-sizing: border-box; width: 318px; padding: 8px; border: 1px solid var(--line); border-radius: 10px }
.kind:hover { border-color: var(--control-line) }
.kind.on { border-color: var(--accent); background-color: var(--chosen) }
.shown { display: block; height: 34px }
.shown img { display: block; border-radius: 6px }
.line { display: flex; align-items: center; gap: 12px; margin: 8px 2px 0 2px }
.line .name { flex: 1; min-width: 0 }
.chosen { font-size: 12px; color: var(--chosen-text); font-weight: 600 }
.small { font-size: 12px; color: var(--muted); text-decoration: none }
.small:hover { color: var(--accent) }
.small.danger:hover { color: var(--bad) }
.kind .sure { margin: 6px 2px 0 2px; overflow-wrap: anywhere }
.how { padding: 4px 20px 16px 20px; font-size: 14px; line-height: 21px; color: var(--muted) }
.how .where { color: var(--text); overflow-wrap: anywhere }
</style>)";
    return internal_page("Download animations", body, std::string(manager_page_style()) + std::string(more_style));
}

}
