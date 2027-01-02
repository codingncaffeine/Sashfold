#pragma once

// What a page in a process of its own and the window say to each other, over
// one pipe (platform/linux/PageProcess.h). Most of it is the bytes the doors
// and the news are made of already; here each is put in an envelope that says
// what it is and whose, and a question finds its answer.
//
// Either end may say and ask from any thread. One thread reads (next), and it
// never asks: what it would wait for could only come through itself.

#include "platform/linux/PageProcess.h"

#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <set>
#include <span>
#include <thread>
#include <vector>

namespace sashfold::ui::line {

// The order is the wire's: a new one goes at its end, before Last.
enum class Word : std::uint8_t {
    Answer, // to the question of that number
    Files, // some of those beside the next message, which has more than one may
    // --- To a page's process, on its first line ---
    Hello, // what it goes by that is no page's: the card it paints with, the reader's looks
    Begin, // a page: its line is the file beside it
    LinkOver, // a window that one of its pages opened, or the one that opened it, is closed
    // --- To a page ---
    Turn, // news, with its room
    ToLoader, // loading::Tell
    ToCapture, // capture::Told
    ToDatabase, // idb::Told, of a session
    LetGo, // pictures the window has let go of
    Leave, // the reader went elsewhere: its script ends
    End, // the page is to end
    Seen, // whether anybody can see it
    KeyDone, // a security key's ceremony has ended
    // --- From a page ---
    Said, // said::Said
    Where, // said::Where
    Drawn, // SaidDrawn, its blocks beside it
    Fullscreen,
    WaitsForSignIn,
    Ended, // the page has: what its workers still ask is answered
    Loader, // loading::Ask
    LoaderOver,
    FilesOver, // of a connection
    DatabaseOver, // of a session
    DialogOver, // its question needs no answer any more
    KeyOver,
    PictureDone, // one the window made (gpu/MadePictures.h)
    SoundOver,
    // --- Its questions ---
    AskProfile, // door::Question
    AskFiles, // files::Question, of a connection
    OpenFiles, // an origin's, as the connection of that number
    AskDatabase, // idb::ask::Question, of a session
    OpenDatabase, // an origin's, as the session of that number
    AskCapture, // capture::Question
    OpenGiven, // a file the reader gave it
    AskReader, // a PageDialog
    AskKey, // a security key's ceremony, as that number
    AskPicture, // memory to paint in
    OpenSound,
    AskSound, // of a device
    Print,
    AskPrinted,
    // --- To a page, from a test ---
    Probe, // what the page is asked that nothing but a script or an instrument asks (Impl::probe)
    // --- Extensions, to a page ---
    Extensions, // what there is of them (ext/Mirror.h): the first thing on every page's line
    ToExtension, // an event, for the member of that number
    // --- And from one, whose members it numbers itself ---
    JoinExtension,
    NameExtension, // the document of one that joined before it was there
    LeaveExtension,
    ExtensionReply, // to what an extension asked of the page
    ExtensionShows, // what the page shows, before one is told something
    ExtensionNavigates, // for those that follow navigation
    ExtensionPageBegins, // another page is on its way: what was counted for the last one ends
    AskExtension, // a call of the API
    AskExtensionRows, // what they add to a menu
    AskExtensionFile, // of a package
    // --- For the system's assistive tools ---
    Assisted, // to a page's process, on its first line: whether one is there
    AskTree, // to a page, of its document of that number (a11y/Asked.h)
    Tree, // from a page: a document of its, or what has changed of it (a11y/Copy.h)
    TreeOver,
    TreeReply, // to what was asked of one
    // --- Both ways on a process's first line ---
    Port, // what a message port is sent from another process (bindings::PortDeed)
    Last = Port,
};

struct Message {
    Word word = Word::Answer;
    std::uint64_t number = 0; // of a question, or the one this answers; 0 for what is only said
    std::uint64_t of = 0; // the connection, session or device it is about
    std::vector<std::uint8_t> bytes;
    std::vector<platform::Descriptor> files;
};

class Line {
public:
    // The most files beside one message, sent in as many as it takes.
    static constexpr std::size_t most_files = 8192;

    explicit Line(std::shared_ptr<platform::MessagePipe> pipe);
    explicit Line(platform::Descriptor end);
    ~Line();
    Line(Line const&) = delete;
    Line& operator=(Line const&) = delete;

    // False once the line is over.
    bool say(Word word, std::uint64_t of = 0, std::span<std::uint8_t const> bytes = {}, std::span<int const> files = {});
    struct Answered {
        bool there = false; // none came: the line is over, or the wait was given up
        std::vector<std::uint8_t> bytes;
        std::vector<platform::Descriptor> files;
    };
    // Waits for the answer. `given_up`, looked at while waiting, ends the wait.
    Answered ask(Word word, std::uint64_t of = 0, std::span<std::uint8_t const> bytes = {}, std::function<bool()> const& given_up = {});
    bool answer(std::uint64_t number, std::span<std::uint8_t const> bytes, std::span<int const> files = {});

    // The next that is no answer, waited for; none once the line is over.
    std::optional<Message> next();
    // For both ends, from any thread.
    void end();

private:
    struct Waiting {
        bool came = false;
        Answered answer;
    };
    bool send(Word word, std::uint64_t number, std::uint64_t of, std::span<std::uint8_t const> bytes, std::span<int const> files);
    void over();

    std::shared_ptr<platform::MessagePipe> const m_pipe;
    std::mutex m_sending; // a message and the files sent ahead of it stay together
    std::mutex m_mutex;
    std::condition_variable m_answered;
    bool m_over = false;
    std::uint64_t m_last = 0;
    std::map<std::uint64_t, Waiting*> m_waiting;
    std::vector<platform::Descriptor> m_files; // next()'s alone
};

// Work done on other threads, in order where it is of one thing and side by
// side where it is not.
class Strands {
public:
    explicit Strands(std::size_t threads);
    ~Strands(); // what waits is not done; what runs is waited for
    Strands(Strands const&) = delete;
    Strands& operator=(Strands const&) = delete;
    void submit(std::uint64_t of, std::function<void()> work);

private:
    void run();
    std::size_t const m_most;
    std::mutex m_mutex;
    std::condition_variable m_changed;
    std::map<std::uint64_t, std::deque<std::function<void()>>> m_work;
    std::deque<std::uint64_t> m_ready; // whose next may begin
    std::size_t m_idle = 0;
    bool m_over = false;
    std::vector<std::thread> m_threads;
};

}
