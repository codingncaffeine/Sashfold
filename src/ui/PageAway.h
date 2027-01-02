#pragma once

// The window, to a page that has a process of its own: what the page's code
// otherwise finds on the shell it is a tab of. Each of these is a message or a
// question over the page's line (ui/PageLine.h, ui/BrowserAway.cpp); safe from
// any thread.

#include "auth/Client.h"
#include "bindings/Realm.h"
#include "ext/Api.h"
#include "ext/Bus.h"
#include "platform/Audio.h"
#include "storage/IndexedDbSession.h"
#include "ui/CaptureDoor.h"
#include "ui/ChosenFiles.h"
#include "ui/FilesDoor.h"
#include "ui/PageDialogs.h"
#include "ui/PageDrawn.h"
#include "ui/PageLineWords.h"

#include <cstdint>
#include <functional>
#include <memory>
#include <string_view>
#include <vector>

namespace sashfold::ui {

class PageAway {
public:
    virtual ~PageAway() = default;

    // A window the page opens: the page that will be in it finds the link by
    // this number, which the window is asked for it with.
    virtual void offers_link(bindings::OpenerLinkName name, std::shared_ptr<bindings::OpenerLink> link) = 0;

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

    // --- Extensions ---
    // A member of the page's own bus takes its place on the window's, whose
    // events for it come back to the page's.
    virtual void extension_joins(ext::Context const& context) = 0; // by its `id`
    virtual void extension_named(std::uint64_t member, std::string document, std::string origin) = 0;
    virtual void extension_leaves(std::uint64_t member) = 0;
    virtual ext::ApiAnswer extension_calls(std::uint64_t member, std::string_view method, std::string_view arguments) = 0;
    virtual void extension_reply(line::Reply const& reply) = 0;
    virtual void extension_shows(line::Shows const& shows) = 0;
    virtual void extension_navigates(line::Navigates const& navigates) = 0;
    virtual void extension_page_begins() = 0;
    virtual line::Rows extension_rows(asks::MenuPlace const& place) = 0;

    // --- What the page says ---
    virtual void said(std::vector<std::uint8_t> const& bytes) = 0; // said::Said
    virtual void where(std::vector<std::uint8_t> const& bytes) = 0; // said::Where
    virtual void drawn(SaidDrawn const& said, bool whole) = 0;
    virtual void fullscreen(bool entered) = 0;
    virtual void waits_for_sign_in(bool waits) = 0;
    virtual void ended() = 0;
};

}
