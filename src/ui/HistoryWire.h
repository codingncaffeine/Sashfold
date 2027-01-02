#pragma once

// An entry of a tab's history as bytes (core/Wire.h), for the messages that
// carry one: what a page says of itself (ui/PageSaid.h) and what a page is
// begun with (ui/PageBeginning.h).

#include "core/Wire.h"
#include "ui/Browser.h"

#include <optional>
#include <string>
#include <utility>

namespace sashfold::ui::wire {

// An address crosses as its text and is parsed again: what is read is never
// parts that no parser would have put together.
struct Address {
    net::Url& url;
    template<typename Wire> void fields(Wire& wire)
    {
        if constexpr (Wire::reads) {
            std::string text;
            wire(text);
            if (text.empty()) {
                url = {};
            } else if (std::optional<net::Url> parsed = net::parse_url(text)) {
                url = std::move(*parsed);
            } else {
                wire.refuse();
            }
        } else {
            wire(url.scheme.empty() ? std::string() : url.serialize());
        }
    }
};

// What of an entry the window is told (said::bare).
struct BareEntry {
    HistoryEntry is;
    template<typename Wire> void fields(Wire& wire)
    {
        Address url { is.url };
        Address final_url { is.final_url };
        wire(url, final_url, is.title, is.content_type, is.status, is.from_cache, is.internal, is.error, is.scroll_y, is.unloaded, is.pushed, is.page, is.elsewhere);
    }
};

}
