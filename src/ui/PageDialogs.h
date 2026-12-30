#pragma once

// The questions a page puts to the reader and waits for: alert(), confirm()
// and prompt() (HTML §8.6.1), and whether to leave a page that says it has
// something unsaved (§7.4.2.3, beforeunload).
//
// A page on a thread of its own puts its question here and its thread
// waits; the shell that keeps the window shows it over that page's tab
// (ui/DialogSheet.h) and gives the answer. The wait ends without one when
// the page is told to end or the reader takes its tab elsewhere.
//
// A page that shares its thread with the window cannot wait for what the
// same thread would have to show: it is answered at once, by what a script
// planned (`plan`), or as if the question had been dismissed.

#include <condition_variable>
#include <cstdint>
#include <deque>
#include <functional>
#include <mutex>
#include <optional>
#include <string>
#include <vector>

namespace sashfold::ui {

struct PageDialog {
    enum class Kind : std::uint8_t {
        Alert,
        Confirm,
        Prompt,
        Leave, // beforeunload: the page is being left, or its tab closed
        Reload, // beforeunload: it is being loaded again
    };
    Kind kind = Kind::Alert;
    std::string site; // who asks, as the sheet names it; empty: "This page"
    std::string message;
    std::string text; // what prompt() has in its field to begin with
    // The page has asked before: the reader may have it ask no more.
    bool may_silence = false;
};

struct PageDialogAnswer {
    bool accepted = false;
    std::string text; // of a prompt
    bool silence = false; // and ask nothing more
};

class PageDialogs {
public:
    // Called, from whichever thread asked, when there is something to show.
    void set_wake(std::function<void()> wake);

    // Asks, and waits. `owner` is whose tab it is; `ended`, looked at while
    // waiting, says the page has no more use for an answer.
    PageDialogAnswer ask(void const* owner, PageDialog dialog, std::function<bool()> const& ended);
    // The answer a script planned for the next question, if any: the
    // question is then noted (asked) and never shown.
    std::optional<PageDialogAnswer> planned(PageDialog const& dialog);
    void plan(PageDialogAnswer answer);
    // A question that had to be answered without the reader, noted.
    void note(PageDialog const& dialog);

    struct Open {
        std::uint64_t id = 0;
        PageDialog dialog;
    };
    // The question of an owner's that is open, if one is.
    std::optional<Open> open_for(void const* owner) const;
    bool has_question(void const* owner) const { return open_for(owner).has_value(); }
    void answer(std::uint64_t id, PageDialogAnswer answer);
    // Counts every change of what is open.
    std::uint64_t generation() const;

    // For scripts: what was asked last ("confirm example.org | Delete it?"),
    // emptied by being read.
    std::string take_asked();
    static std::string described(PageDialog const& dialog);

private:
    struct Question {
        std::uint64_t id = 0;
        void const* owner = nullptr;
        PageDialog dialog;
        std::optional<PageDialogAnswer> answer;
    };

    mutable std::mutex m_mutex;
    std::condition_variable m_answered;
    std::deque<Question> m_open;
    std::deque<PageDialogAnswer> m_planned;
    std::string m_asked;
    std::uint64_t m_next = 1;
    std::uint64_t m_generation = 0;
    std::function<void()> m_wake;
};

}
