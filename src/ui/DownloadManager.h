#pragma once

// The downloading itself. A download is written to its file as it arrives —
// beside the name it will have, with ".part" after it, until it is whole —
// so its size is bounded by the disk and not by memory, and it can be held
// up, gone on with, given up and tried again:
//
//   pause     what has arrived is kept; nothing more is asked for
//   resume    on from where it stopped when the server serves ranges of the
//             file and it is still the same file there (Range and If-Range),
//             else from its start
//   cancel    what had arrived is deleted; the entry stays, to be tried again
//   retry     resume, for one that failed or was canceled
//
// A download that loses its connection is tried again by itself a few
// times, each after a longer wait, before it is listed as failed. What the
// list shows of each is in ui/DownloadList.h, which this writes to.
//
// The bytes come through the session's own fetch (cookies, the blocklists,
// HTTPS-only hosts), handed in as a function: on a thread of the manager's
// for a download it starts, and on the thread of a navigation for one a
// navigation turned out to be. Every call here is safe from any thread.

#include "net/Http.h"
#include "net/Url.h"
#include "ui/DownloadList.h"

#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <vector>

namespace sashfold::ui {

class DownloadManager {
public:
    // One asking for a download's bytes: where, with what referrer, in which
    // container, and the headers of a range when it goes on from the middle.
    struct Request {
        net::Url url;
        std::string referrer;
        std::string container;
        std::vector<net::Header> headers;
    };
    using Fetch = std::function<net::FetchResult(Request const&, std::shared_ptr<net::BodySink> const&)>;

    explicit DownloadManager(std::shared_ptr<DownloadList> list);
    // Every download on its way is stopped where it is and left to be gone
    // on with at the next start; the manager's threads are waited for.
    ~DownloadManager();
    DownloadManager(DownloadManager const&) = delete;
    DownloadManager& operator=(DownloadManager const&) = delete;

    void set_fetch(Fetch fetch);
    // Where files go. Empty: nothing can be downloaded.
    void set_directory(std::string directory);
    void set_clock(std::function<std::int64_t()> unix_now);
    // Called, on whichever thread it happened, when something the list
    // shows has changed or a moment's worth of bytes has arrived: a window
    // whose loop sleeps wakes it.
    void set_on_change(std::function<void()> wake);
    // How often a download that lost its connection is tried again by
    // itself, and the wait before the first of those tries; each later one
    // waits three times as long.
    void set_retries(int count, int first_wait_ms);

    // A download begun on the reader's asking — a link saved, a picture, a
    // file downloaded again — under the name its response gives it, else
    // `name` when one is given, else the one its address gives it. The
    // entry's id; 0 when there is nowhere to download to.
    std::uint64_t start(net::Url const& url, std::string referrer, std::string container, std::string name = {});

    // For a navigation: a sink that takes the response when its headers say
    // it is a download (ui/Downloads.h, is_download_response) that can be
    // written as it arrives, lists it, and tells `taken` its id at once —
    // on the navigation's thread — so the tab can be let go of while the
    // file comes. A response it does not take is the navigation's as ever.
    std::shared_ptr<net::BodySink> navigation_sink(std::string referrer, std::string container, std::function<void(std::uint64_t id)> taken);

    // The place the reader chose for a download, where they are asked: one
    // on its way is put there when it is whole, one that is whole already
    // is moved there now. False for an id that is not listed, and for a
    // file that could not be moved.
    bool set_destination(std::uint64_t id, std::string path);

    bool pause(std::uint64_t id);
    bool resume(std::uint64_t id);
    bool cancel(std::uint64_t id);
    // Off the list, stopped first when it is on its way; what had arrived
    // of one that is not whole is deleted, a file that is whole is left.
    bool remove(std::uint64_t id);

    // Bytes a second over the last few seconds; 0 for one that is not on
    // its way.
    double speed(std::uint64_t id) const;
    // Whether anything is on its way or waiting to be tried again; and
    // whether any of that has been told to stop and has not yet.
    bool busy() const;
    bool stopping() const;
    // Until nothing is, for a test.
    void wait_idle() const;

    // What the manager's threads and its sinks share; its own business.
    struct State;

private:
    std::shared_ptr<State> m_state;
};

}
