#pragma once

// The window, to a page that has a process of its own: what the page's code
// otherwise finds on the shell it is a tab of. Each of these is a message or a
// question over the page's line (ui/PageLine.h, ui/BrowserAway.cpp); safe from
// any thread.

#include "auth/Client.h"
#include "bindings/Realm.h"
#include "platform/Audio.h"
#include "storage/IndexedDbSession.h"
#include "ui/CaptureDoor.h"
#include "ui/ChosenFiles.h"
#include "ui/FilesDoor.h"
#include "ui/PageDialogs.h"
#include "ui/PageDrawn.h"

#include <cstdint>
#include <functional>
#include <memory>
#include <string_view>
#include <vector>

namespace sashfold::ui {

class PageAway {
public:
    virtual ~PageAway() = default;

    // --- Questions ---
    virtual std::vector<std::uint8_t> profile(std::vector<std::uint8_t> const& question) = 0; // door::Question
    virtual std::shared_ptr<files::Door> files(std::string_view origin) = 0;
    virtual std::shared_ptr<idb::Databases> databases(std::string_view origin) = 0;
    virtual std::shared_ptr<capture::Door> capture() = 0;
    virtual std::shared_ptr<chosen::Opener const> given() = 0;
    virtual PageDialogAnswer ask_reader(PageDialog const& dialog, std::function<bool()> const& ended) = 0;
    virtual std::uint64_t start_key(bindings::HostHooks::SecurityKeyAsk const& ask, auth::Request const& request,
        std::function<void(auth::Outcome)> done) = 0;
    virtual void cancel_key(std::uint64_t id, bool by_page) = 0;

    virtual std::unique_ptr<platform::AudioDevice> open_audio(platform::AudioFormat const& format, std::string& error) = 0;

    // --- What the page says ---
    virtual void said(std::vector<std::uint8_t> const& bytes) = 0; // said::Said
    virtual void where(std::vector<std::uint8_t> const& bytes) = 0; // said::Where
    virtual void drawn(SaidDrawn const& said, bool whole) = 0;
    virtual void fullscreen(bool entered) = 0;
    virtual void waits_for_sign_in(bool waits) = 0;
    virtual void ended() = 0;
};

}
