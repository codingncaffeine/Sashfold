#include "bindings/Internal.h"

// Windows that scripts open (HTML §7.3.1.2, auxiliary browsing contexts) in
// the agent of the page that opens them, for a host that has it so
// (HostHooks::hosts_windows): each is a top-level window with a history of
// its own, reached by its opener and reaching it as frames do. A hidden
// document, the desk, has an iframe for each of them to be shown in: that is
// how one navigates, closes and is found, and no script ever sees it.

#include "bindings/NodeSupport.h"
#include "core/Ascii.h"
#include "core/Unicode.h"
#include "html/TreeBuilder.h"

#include <algorithm>
#include <cmath>
#include <map>

namespace sashfold::bindings {

// --- The features window.open is given ----------------------------------------------------------

namespace {

bool feature_separator(char c) { return c == ' ' || c == '\t' || c == '\n' || c == '\r' || c == '\f' || c == '=' || c == ','; }

// HTML's "tokenize the features argument".
std::map<std::string, std::string> tokenized(std::string_view features)
{
    std::map<std::string, std::string> out;
    std::size_t at = 0;
    while (at < features.size()) {
        std::string name;
        std::string value;
        while (at < features.size() && feature_separator(features[at]))
            ++at;
        while (at < features.size() && !feature_separator(features[at]))
            name += features[at++];
        name = ascii_lower(name);
        if (name == "screenx")
            name = "left";
        else if (name == "screeny")
            name = "top";
        else if (name == "innerwidth")
            name = "width";
        else if (name == "innerheight")
            name = "height";
        while (at < features.size() && features[at] != '=' && features[at] != ',' && feature_separator(features[at]))
            ++at;
        if (at < features.size() && features[at] == '=') {
            while (at < features.size() && feature_separator(features[at]) && features[at] != ',')
                ++at;
            while (at < features.size() && !feature_separator(features[at]))
                value += features[at++];
        }
        if (!name.empty())
            out[name] = ascii_lower(value);
    }
    return out;
}

// The rules for parsing integers (HTML §2.3.4.1); 0 for what is none.
int integer_of(std::string const& value)
{
    char const* const text = value.c_str();
    if (*text != '-' && *text != '+' && !(*text >= '0' && *text <= '9'))
        return 0;
    return static_cast<int>(std::clamp(std::strtol(text, nullptr, 10), -100000L, 100000L));
}

bool boolean_of(std::string const& value)
{
    return value.empty() || value == "yes" || value == "true" || integer_of(value) != 0;
}

// "check if a popup window is requested".
bool popup_requested(std::map<std::string, std::string> const& features)
{
    if (features.empty())
        return false;
    auto const on = [&features](char const* name, bool otherwise = false) {
        auto const found = features.find(name);
        return found == features.end() ? otherwise : boolean_of(found->second);
    };
    if (features.contains("popup"))
        return on("popup");
    if (!on("location") && !on("toolbar"))
        return true;
    return !on("menubar") || !on("resizable", true) || !on("scrollbars") || !on("status");
}

}

bool loads_lazily(dom::Element const& container)
{
    dom::Attr const* const loading = container.is_html("iframe") ? container.find_attribute("loading") : nullptr;
    return loading && ascii_ci_equals(loading->value, "lazy");
}

WindowFeatures window_features(std::string_view text)
{
    std::map<std::string, std::string> features = tokenized(text);
    WindowFeatures out;
    if (auto const found = features.find("noreferrer"); found != features.end()) {
        out.noreferrer = boolean_of(found->second);
        features.erase(found);
    }
    if (auto const found = features.find("noopener"); found != features.end()) {
        out.noopener = boolean_of(found->second);
        features.erase(found);
    }
    out.noopener = out.noopener || out.noreferrer;
    // (One with no opener is a window like any other, whatever is asked.)
    out.popup = !out.noopener && popup_requested(features);
    auto const number = [&features](char const* name) -> std::optional<int> {
        auto const found = features.find(name);
        return found == features.end() ? std::nullopt : std::optional<int>(integer_of(found->second));
    };
    out.left = number("left");
    out.top = number("top");
    out.width = number("width");
    out.height = number("height");
    // (CSSOM View §4.1: no window is off the screen or too small to use; a
    // size of zero is none asked for.)
    for (std::optional<int>* const place : { &out.left, &out.top }) {
        if (*place)
            *place = std::max(**place, 0);
    }
    for (std::optional<int>* const size : { &out.width, &out.height }) {
        if (*size && **size == 0)
            size->reset();
        else if (*size)
            *size = std::max(**size, 100);
    }
    return out;
}

// --- The desk ------------------------------------------------------------------------------------

Realm::Internals& top_of(Realm::Internals& in)
{
    Realm::Internals* top = &in.main_world();
    while (top->parent_realm != nullptr)
        top = top->parent_realm;
    return *top;
}

namespace {

Realm::Internals& desk_of(Realm::Internals& asking)
{
    Realm::Internals& page = *asking.agent.page;
    if (!page.desk) {
        page.desk_document = std::make_unique<dom::Document>();
        html::parse_document_into(*page.desk_document, decode_utf8("<!DOCTYPE html><body><iframe></iframe></body>"), nullptr);
        auto* const first = static_cast<dom::Element*>(body_element(*page.desk_document)->children().front());
        // What the windows' documents ask of the host goes where the page's
        // requests go, as a frame's does.
        HostHooks hooks;
        HostHooks const& theirs = page.hooks;
        hooks.fetch_script = theirs.fetch_script;
        hooks.fetch_resource = theirs.fetch_resource;
        hooks.fetch_in_background = theirs.fetch_in_background;
        hooks.background_on_this_thread = theirs.background_on_this_thread;
        hooks.prefetch_script = theirs.prefetch_script;
        hooks.preflights = theirs.preflights;
        hooks.now = theirs.now;
        hooks.should_stop = theirs.should_stop;
        hooks.cookie_get = theirs.cookie_get;
        hooks.cookie_set = theirs.cookie_set;
        hooks.console = theirs.console;
        hooks.local_storage = theirs.local_storage;
        hooks.session_storage = theirs.session_storage;
        hooks.indexed_db = theirs.indexed_db;
        hooks.file_storage = theirs.file_storage;
        hooks.frame_document = theirs.frame_document;
        hooks.posted_frame_document = theirs.posted_frame_document;
        hooks.frame_went = theirs.frame_went;
        hooks.image_decodes = theirs.image_decodes;
        hooks.image_picture = theirs.image_picture;
        hooks.open_audio = theirs.open_audio;
        hooks.site_permission = theirs.site_permission;
        hooks.capture = theirs.capture;
        hooks.ask_capture = theirs.ask_capture;
        hooks.capture_changed = theirs.capture_changed;
        hooks.capture_salt = theirs.capture_salt;
        hooks.trace = theirs.trace;
        hooks.device_scale = theirs.device_scale;
        hooks.user_agent = theirs.user_agent;
        hooks.worker_threads = theirs.worker_threads;
        hooks.storage_partition = theirs.storage_partition;
        hooks.worker_fetch = theirs.worker_fetch;
        hooks.worker_websocket = theirs.worker_websocket;
        hooks.scrolls_itself = theirs.scrolls_itself;
        hooks.hosts_windows = true;
        page.desk = std::make_unique<Realm>(page, *first, *page.desk_document, *net::parse_url("about:blank"), std::move(hooks));
        Realm::Internals& desk = page.desk->internals();
        desk.parent_realm = nullptr;
        desk.frame_element = nullptr;
        desk.is_desk = true;
        desk.load_over = true;
        first->remove();
    }
    return page.desk->internals();
}

// The desk acts in the name of the document that opens a window or sends it
// on: an about:blank document it gets is of that one's origin and policy.
class InTheNameOf {
public:
    InTheNameOf(Realm::Internals& desk, Realm::Internals& source)
        : m_desk(desk)
        , m_policy(std::exchange(desk.hooks.policy, source.hooks.policy))
    {
        desk.origin_url = source.origin_url;
        desk.opaque_origin_id = document_origin(source).opaque_id;
        desk.domain.share(source.domain);
    }
    ~InTheNameOf() { m_desk.hooks.policy = m_policy; }
    InTheNameOf(InTheNameOf const&) = delete;
    InTheNameOf& operator=(InTheNameOf const&) = delete;

private:
    Realm::Internals& m_desk;
    net::ContentSecurityPolicy* m_policy;
};

}

std::vector<Realm::Internals*> top_windows(Realm::Internals& in)
{
    std::vector<Realm::Internals*> tops;
    Realm::Internals* const page = in.agent.page;
    if (page == nullptr)
        return { &top_of(in) };
    tops.push_back(page);
    if (page->desk) {
        for (ChildFrame const& window : page->desk->internals().child_frames) {
            if (window.realm)
                tops.push_back(&window.realm->internals());
        }
    }
    return tops;
}

bool familiar_with(Realm::Internals& asking, Realm::Internals& window)
{
    // HTML §7.3.1.4 "familiar with", for a window that is not of the asking
    // one's own tree.
    Realm::Internals& top = top_of(window);
    if (&top_of(asking) == &top)
        return true;
    for (Realm::Internals* at = &window; at != nullptr; at = at->parent_realm) {
        if (same_origin(document_origin(asking), document_origin(*at)))
            return true;
    }
    if (WindowProxyObject* const opener = top.auxiliary ? top.opener_window() : nullptr) {
        Realm::Internals& opened_by = window_behind(*opener);
        return !opened_by.discarded && !opened_by.ended && &top_of(opened_by) != &top && familiar_with(asking, opened_by);
    }
    return false;
}

WindowProxyObject* Realm::Internals::opener_window()
{
    Internals& in = main_world();
    if (in.ended || in.discarded || in.holder == nullptr)
        return nullptr;
    auto const found = in.holder->navigables.find(in.frame_element);
    WindowProxyObject* const opener = found == in.holder->navigables.end() ? nullptr : found->second.opener;
    if (opener == nullptr)
        return nullptr;
    // One that is itself gone opened nothing.
    Internals& theirs = window_behind(*opener);
    return theirs.discarded || theirs.ended ? nullptr : opener;
}

void Realm::Internals::set_opener_window(WindowProxyObject* opener)
{
    Internals& in = main_world();
    if (in.ended || in.discarded || in.holder == nullptr)
        return;
    if (auto const found = in.holder->navigables.find(in.frame_element); found != in.holder->navigables.end())
        found->second.opener = opener;
}

Realm::Internals* open_auxiliary_window(Realm::Internals& asking, OpenedWindow const& how)
{
    Realm::Internals& source = asking.main_world();
    Realm::Internals& desk = desk_of(source);
    dom::Element* const container = desk.document->create<dom::Element>(std::string(dom::ns::html), "iframe");
    body_element(*desk.document)->append_child(*container);

    auto window = std::make_shared<AuxiliaryWindow>();
    window->session = std::make_shared<SessionHistory>(*net::parse_url("about:blank"));
    window->features = how.features;
    HostHooks const& page = source.agent.page->hooks;
    window->width = static_cast<float>(how.features.width.value_or(static_cast<int>(page.viewport_width)));
    window->height = static_cast<float>(how.features.height.value_or(static_cast<int>(page.viewport_height)));
    window->apart = how.features.noopener;
    window->creator_base = source.base_url();
    // (A sandbox is inherited by what it opens, unless it lets popups out.)
    if (source.sandbox_flags & sandboxing::propagates_to_auxiliary)
        window->sandbox_flags = source.sandbox_flags;
    if (source.sandbox_flags & sandboxing::navigation)
        window->only_navigator = static_cast<WindowProxyObject*>(source.window_proxy());

    Realm::Internals::HostEntry const host(desk.agent);
    {
        InTheNameOf const name(desk, source);
        desk.arriving = {};
        desk.arriving.initial_blank = true;
        desk.arriving.referrer = how.features.noreferrer ? std::string() : referrer_for(source, *net::parse_url("about:blank"), how.referrer_policy);
        desk.new_window = window;
        desk.open_frame(*container, 0, *net::parse_url("about:blank"));
        desk.new_window.reset();
    }
    Realm* const opened = desk.realm.frame_realm(*container);
    if (opened == nullptr)
        return nullptr;
    for (ChildFrame& listed : desk.child_frames) {
        if (listed.container == container)
            listed.initial_blank = true;
    }
    Realm::Internals::ChildNavigable& navigable = desk.navigables[container];
    navigable.target_name = how.name;
    if (!how.features.noopener)
        navigable.opener = static_cast<WindowProxyObject*>(source.window_proxy());
    Realm::Internals& in = opened->internals();
    in.load_over = true;
    if (how.url && !(how.url->scheme == "about" && how.url->serialize_path() == "blank")) {
        NavigationManner manner;
        manner.in_place = true;
        manner.no_referrer = how.features.noreferrer;
        manner.referrer_policy = how.referrer_policy;
        in.navigate_from_location(*how.url, source, manner, how.post);
    } else if (how.url) {
        in.take_address(*how.url);
        in.history_place->url = *how.url;
    }
    // (It is given its size once it is there.)
    in.post_task([&in] { in.realm.dispatch_event(nullptr, "resize"); });
    return &in;
}

// --- close() -------------------------------------------------------------------------------------

bool close_auxiliary_window(Realm::Internals& asked, Realm::Internals& source)
{
    Realm::Internals& in = asked.main_world();
    if (!in.auxiliary || in.holder == nullptr || in.discarded || in.ended)
        return false;
    if (in.auxiliary->closing)
        return true;
    if (!familiar_with(source, in) || !allowed_by_sandboxing(source, in))
        return true;
    std::shared_ptr<AuxiliaryWindow> const window = in.auxiliary;
    window->closing = true;
    Realm::Internals& desk = *in.holder;
    dom::Element* const container = in.frame_element;
    // (The desk's own task: it is there after the window is not.)
    desk.post_task([&desk, container, window] {
        Realm* const shown = desk.realm.frame_realm(*container);
        if (shown == nullptr)
            return;
        Realm::Internals::HostEntry const host(desk.agent);
        if (!shown->may_leave(false)) {
            window->closing = false;
            return;
        }
        shown->internals().unload_document();
        desk.close_frame(*container);
        container->remove();
    });
    return true;
}

void size_auxiliary_window(Realm::Internals& asked, std::optional<float> width, std::optional<float> height)
{
    Realm::Internals& in = asked.main_world();
    if (!in.auxiliary || in.discarded || in.ended)
        return;
    in.auxiliary->width = std::max(100.0f, width.value_or(in.auxiliary->width));
    in.auxiliary->height = std::max(100.0f, height.value_or(in.auxiliary->height));
    in.realm.viewport_changed(in.auxiliary->width, in.auxiliary->height, 0);
}

// --- Referrers -----------------------------------------------------------------------------------

namespace {

// The policy the last <meta name=referrer> in the document gives it.
std::string meta_referrer_policy(Realm::Internals const& in)
{
    std::string found;
    dom::Element const* const root = in.document ? document_element(*in.document) : nullptr;
    std::vector<dom::Node const*> pending;
    if (root != nullptr) {
        for (dom::Node const* const child : root->children()) {
            if (child->is_element() && static_cast<dom::Element const*>(child)->is_html("head"))
                pending.assign(child->children().begin(), child->children().end());
        }
    }
    for (dom::Node const* const node : pending) {
        if (!node->is_element())
            continue;
        auto const& meta = *static_cast<dom::Element const*>(node);
        dom::Attr const* const name = meta.is_html("meta") ? meta.find_attribute("name") : nullptr;
        dom::Attr const* const content = meta.find_attribute("content");
        if (name == nullptr || content == nullptr || content->value.empty() || !ascii_ci_equals(name->value, "referrer"))
            continue;
        std::string const value = ascii_lower(content->value);
        found = value == "never" ? "no-referrer"
            : value == "default"               ? "strict-origin-when-cross-origin"
            : value == "always"                ? "unsafe-url"
            : value == "origin-when-crossorigin" ? "origin-when-cross-origin"
                                                 : value;
    }
    return found;
}

}

std::string referrer_for(Realm::Internals& asked, net::Url const& target, std::string_view element_policy)
{
    // Referrer Policy §8.3, for the document's own policy unless an element
    // has one: the one a meta element names, or the response's.
    Realm::Internals const* from = &asked.main_world();
    while (from->parent_realm != nullptr && from->url.scheme == "about" && from->url.serialize(true) == "about:srcdoc")
        from = from->parent_realm;
    if (from->url.scheme != "http" && from->url.scheme != "https")
        return {};
    static constexpr std::string_view known[] = { "no-referrer", "no-referrer-when-downgrade", "same-origin", "origin", "strict-origin",
        "origin-when-cross-origin", "strict-origin-when-cross-origin", "unsafe-url" };
    auto const is_policy = [](std::string const& text) { return std::ranges::find(known, text) != std::end(known); };
    std::string policy = ascii_lower(element_policy);
    if (!is_policy(policy))
        policy = meta_referrer_policy(*from);
    if (!is_policy(policy))
        policy = from->hooks.policy ? from->hooks.policy->referrer_policy() : std::string();
    if (!is_policy(policy))
        policy = "strict-origin-when-cross-origin";
    net::Url whole = from->url;
    whole.fragment.reset();
    whole.username.clear();
    whole.password.clear();
    std::string const full = whole.serialize();
    std::string const origin = whole.serialize_origin() + "/";
    bool const same = from->origin_url.serialize_origin() == target.serialize_origin() || target.scheme == "about";
    bool const downgrade = whole.scheme == "https" && target.scheme == "http";
    if (policy == "no-referrer")
        return {};
    if (policy == "unsafe-url")
        return full;
    if (policy == "origin")
        return origin;
    if (policy == "origin-when-cross-origin")
        return same ? full : origin;
    if (policy == "same-origin")
        return same ? full : std::string();
    if (downgrade)
        return {};
    if (policy == "no-referrer-when-downgrade")
        return full;
    if (policy == "strict-origin")
        return origin;
    return same ? full : origin;
}

}
