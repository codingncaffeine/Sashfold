#pragma once

// What the toolbar's downloads button opens: a panel hung under it with the
// downloads that matter now, one row each. A row says what the file is, how
// much of it has arrived, how fast it comes and how long is left, with a bar
// that fills, and has the buttons for what can be done with it as it stands:
// hold it up, go on with it, give it up, try it again, show it in its folder.
// A press on the row itself opens the file, or asks for one still on its way
// to be opened when it is whole.
//
// It is drawn and worked as the pickers are (ui/ControlPickers.h), with the
// mouse or the keyboard alone, and told to a reader of the screen the same
// way. Pure: the shell gives it the rows and does what it is asked.

#include "ui/ControlPickers.h"
#include "ui/DownloadBar.h"
#include "ui/DownloadsPage.h"
#include "ui/Icons.h"

#include <cstdint>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <utility>
#include <vector>

namespace sashfold::ui {

struct DownloadsPanelRow {
    DownloadRow download;
    bool opens_when_done = false;
};

// Which of the downloads, the latest first, the panel has room for: those
// not whole yet come before the others, and all stay in the list's order.
inline constexpr std::size_t downloads_panel_rows = 6;
std::vector<DownloadEntry> downloads_for_panel(std::vector<DownloadEntry> entries);

// The line under a file's name, in plain words.
std::string download_status_words(DownloadsPanelRow const& row);

class DownloadsPanel final : public ControlPicker {
public:
    enum class Act : std::uint8_t { Open, Later, Folder, Pause, Resume, Now, Cancel, Again, Remove, PauseAll, ResumeAll, ShowAll, ClearAll };
    struct Asked {
        Act act = Act::Open;
        std::uint64_t id = 0; // of the download, for what is asked of one

        bool operator==(Asked const&) const = default;
    };

    DownloadsPanel();

    // The rows as they are now; the focus and the light under the pointer
    // stay on what they were on. True when anything differs.
    bool show(std::vector<DownloadsPanelRow> rows);
    // Where the piece of a bar goes that does not know how far it is, from
    // one end (0) to the other (1).
    bool move_unknown(float place);
    bool has_unknown() const;
    // What moves in the bars of the files on their way; nothing: each is a
    // flat line that fills.
    void animate(std::shared_ptr<DownloadBarKit const> kit);
    bool advance_bars(double now_ms, bool still);
    bool bars_move(bool still) const;

    // What the reader asked for with the last press or key.
    std::optional<Asked> take_asked() { return std::exchange(m_asked, std::nullopt); }
    // How wide it is, in CSS px: its right edge is put under the button's.
    static constexpr int width = 400;
    // The rows in words, for scripts: each "name: status", joined by " | ".
    std::string rows_text() const;

    void press(int x, int y) override;
    bool hover(int x, int y) override;
    bool leave() { return hover(-1, -1); }

protected:
    std::pair<int, int> size() const override;
    void lay_out() override;
    void paint_inside(Bitmap& target) const override;
    void press_key(platform::KeyEvent const& key) override;
    std::string name() const override { return "Downloads"; }
    std::vector<PickerPart> parts() const override;

private:
    // One thing that can be pressed.
    struct Stop {
        Asked asked;
        std::size_t row = 0;
        bool whole_row = false;
        Icon icon = Icon::Close;
        std::string name;
        Rect box;
    };
    void make_stops();
    std::optional<std::size_t> stop_at(int x, int y) const;
    std::optional<std::size_t> stop_of(std::optional<Asked> const& asked) const;

    std::vector<DownloadsPanelRow> m_rows;
    std::vector<Stop> m_stops;
    std::vector<Rect> m_row_boxes;
    std::optional<Asked> m_focused;
    std::optional<Asked> m_lit;
    std::optional<Asked> m_asked;
    float m_unknown_at = 0;
    std::shared_ptr<DownloadBarKit const> m_kit;
    std::map<std::uint64_t, DownloadBar> m_bars; // by the download's id
};

}
