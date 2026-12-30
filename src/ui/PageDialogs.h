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
//
// Signing in to a site is asked for here too, by the fetch that the server
// answered so (Loader::SignInAsk): the page may not be there yet.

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
        SignIn, // a server or a proxy wants a user name and a password
    };
    Kind kind = Kind::Alert;
    std::string site; // who asks, as the sheet names it; empty: "This page"
    std::string message;
    std::string text; // what prompt() has in its field to begin with
    // The page has asked before: the reader may have it ask no more.
    bool may_silence = false;
    // Of a sign-in, whose `message` is what the server calls the place and
    // whose `text` is the user name to begin with.
    bool refused = false; // what was typed before was not accepted
    bool in_the_clear = false; // what is typed can be read on its way
    bool proxy = false;
};

struct PageDialogAnswer {
    bool accepted = false;
    std::string text; // of a prompt; the user name of a sign-in
    std::string password; // of a sign-in
    bool silence = false; // and ask nothing more
};

class PageDialogs {
public:
    // Called, from whichever thread asked, when there is something to show.
    void set_wake(std::function<void()> wake);

    // Asks, and waits. `owner` is whose tab it is; `ended`, looked at while
    // waiting, says the page has no more use for an answer. A question that
    // a fetch asks, and not a page's own thread, has no owner but a tab.
    PageDialogAnswer ask(void const* owner, PageDialog dialog, std::function<bool()> const& ended, std::int64_t tab = -1);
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
    std::optional<Open> open_for(void const* owner, std::int64_t tab = -1) const;
    bool has_question(void const* owner, std::int64_t tab = -1) const { return open_for(owner, tab).has_value(); }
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
        std::int64_t tab = -1;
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
