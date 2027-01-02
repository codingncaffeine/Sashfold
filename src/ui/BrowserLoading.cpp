#include "ui/BrowserImpl.h"

namespace sashfold::ui {

std::shared_ptr<net::FetchTicket> Browser::Impl::ask_ahead(Tab& tab, net::Url const& page_url, net::Url url, net::ResourceKind kind,
    net::ContentSecurityPolicy const* policy, std::string_view nonce)
{
    if (kind == net::ResourceKind::Image && own_picture(tab, url))
        return nullptr;
    if (page_url.scheme != "http" && page_url.scheme != "https")
        return nullptr;
    std::string const asked_as = url.serialize(true); // the name a page's pass looks a picture up by
    if (policy) {
        if (policy->upgrade_insecure_requests())
            url = net::upgraded_insecure(url);
        if (!policy->empty() && !policy->allows_quietly(kind, url, nonce))
            return nullptr;
    }
    // A script is parsed the moment it has come, on another thread, for
    // the page that will run it (every engine parses off the main thread
    // what it can): its bytes are offered under the address the page's
    // parse will run it by.
    std::function<void(net::FetchResult const&)> arrived;
    if (kind == net::ResourceKind::Script) {
        if (!tab.scripts_ahead)
            tab.scripts_ahead = std::make_shared<js::ScriptPreparer>();
        arrived = [preparer = std::weak_ptr<js::ScriptPreparer>(tab.scripts_ahead), name = url.serialize()](net::FetchResult const& result) {
            if (!result.response || result.response->status != 200)
                return;
            if (std::shared_ptr<js::ScriptPreparer> const held = preparer.lock())
                held->offer(name, std::string(result.response->body.begin(), result.response->body.end()));
        };
    }
    // A picture likewise is decoded the moment it has come, on the
    // thread that fetched it, for the passes over the page's pictures.
    if (kind == net::ResourceKind::Image) {
        arrived = [decodes = std::weak_ptr<PictureDecodes>(tab.pictures_ahead), name = asked_as](net::FetchResult const& result) {
            if (!result.response || result.response->status != 200)
                return;
            if (std::shared_ptr<PictureDecodes> const held = decodes.lock())
                held->offer(name, result.response->body);
        };
    }
    net::RequestOwnerScope const asking(owner_of(tab));
    return loader.prefetch(url, page_url, referrer_for(&page_url, url), kind, tab.container, std::move(arrived));
}

std::vector<std::shared_ptr<net::FetchTicket>> Browser::Impl::ask_ahead_for_markup(Tab& tab, net::Url const& page_url,
    std::string_view source, net::ContentSecurityPolicy const* policy)
{
    if (page_url.scheme != "http" && page_url.scheme != "https")
        return {};
    return ask_ahead_for_scan(tab, page_url, html::scan_for_preloads(source), policy);
}

std::vector<std::shared_ptr<net::FetchTicket>> Browser::Impl::ask_ahead_for_scan(Tab& tab, net::Url const& page_url,
    html::PreloadScan const& scan, net::ContentSecurityPolicy const* policy)
{
    std::vector<std::shared_ptr<net::FetchTicket>> asked;
    std::optional<net::ContentSecurityPolicy> with_meta;
    if (!scan.meta_policies.empty()) {
        with_meta.emplace(policy ? *policy : net::ContentSecurityPolicy(page_url));
        for (std::string const& content : scan.meta_policies)
            with_meta->add_meta(content);
        policy = &*with_meta;
    }
    std::optional<net::Url> const based
        = scan.base_href.empty() ? std::optional<net::Url>(page_url) : net::parse_url(scan.base_href, &page_url);
    net::Url const& base = based ? *based : page_url;
    for (html::Preload const& resource : scan.resources) {
        std::optional<net::Url> const url = net::parse_url(resource.url, &base);
        if (!url)
            continue;
        net::ResourceKind kind = net::ResourceKind::Stylesheet;
        switch (resource.kind) {
        case html::Preload::Kind::Preconnect:
        case html::Preload::Kind::DnsPrefetch:
            // A connection warmed, or a name looked up: nothing is
            // fetched, so nothing waits on it.
            if (page_url.scheme == "http" || page_url.scheme == "https")
                loader.preconnect(*url, page_url, resource.kind == html::Preload::Kind::DnsPrefetch, tab.container);
            continue;
        case html::Preload::Kind::Script: kind = net::ResourceKind::Script; break;
        case html::Preload::Kind::Stylesheet: kind = net::ResourceKind::Stylesheet; break;
        case html::Preload::Kind::Font: kind = net::ResourceKind::Font; break;
        case html::Preload::Kind::Image: kind = net::ResourceKind::Image; break;
        }
        if (std::shared_ptr<net::FetchTicket> ticket = ask_ahead(tab, page_url, *url, kind, policy, resource.nonce)) {
            // A page's parse waits for the sheets and scripts its tags
            // name; what a hint asked for is taken when the page asks.
            if (!resource.hint)
                asked.push_back(std::move(ticket));
        }
    }
    return asked;
}

void Browser::Impl::scan_arriving(Tab& tab, Navigating& navigating)
{
    if (!navigating.tap || navigating.entry)
        return;
    if (navigating.scanning.valid()) {
        if (navigating.scanning.wait_for(std::chrono::seconds(0)) != std::future_status::ready)
            return;
        std::optional<ArrivingScan> const found = navigating.scanning.get();
        if (found && (found->url.scheme == "http" || found->url.scheme == "https")) {
            net::ContentSecurityPolicy policy(found->url);
            for (std::string const& header : found->policies)
                policy.add_header(header, false);
            ask_ahead_for_scan(tab, found->url, found->scan, &policy);
        }
    }
    std::size_t const arrived = navigating.tap->size();
    if (arrived < navigating.scanned_bytes + arriving_scan_step)
        return;
    navigating.scanned_bytes = arrived;
    navigating.scanning = std::async(std::launch::async, [tap = navigating.tap]() -> std::optional<ArrivingScan> {
        net::BodyTap::Snapshot const sofar = tap->snapshot();
        std::optional<std::vector<std::uint8_t>> const decoded
            = net::decode_content_prefix(sofar.encoding, sofar.raw, 64u * 1024u * 1024u);
        if (!decoded)
            return std::nullopt;
        std::string_view source(reinterpret_cast<char const*>(decoded->data()), decoded->size());
        std::size_t const last_tag = source.rfind('>');
        if (last_tag == std::string_view::npos)
            return std::nullopt;
        return ArrivingScan { html::scan_for_preloads(source.substr(0, last_tag + 1)), sofar.url, sofar.policies };
    });
}

HistoryEntry const* Browser::Impl::own_picture(Tab& tab, net::Url const& url)
{
    HistoryEntry const* const entry = tab.current();
    if (!entry || entry->bytes.empty() || entry->final_url.serialize(true) != url.serialize(true)
        || document_kind(entry->content_type, bytes_view(entry->bytes)) != DocumentKind::Image)
        return nullptr;
    return entry;
}

std::vector<std::uint8_t> Browser::Impl::own_picture_bytes(PictureOrigins& origins, net::Url const& url, HistoryEntry const& entry)
{
    PictureOrigin origin;
    origin.from = entry.final_url;
    origins[url.serialize(true)] = std::move(origin);
    return entry.bytes;
}

ImageFetcher Browser::Impl::image_fetcher(Tab& tab)
{
    HistoryEntry const* const entry = tab.current();
    net::Url const page_url = entry ? entry->final_url : net::Url {};
    net::ContentSecurityPolicy* const policy = tab.policy.get();
    std::string const container = tab.container;
    std::shared_ptr<PictureOrigins> const origins = tab.picture_origins;
    return [this, &tab, page_url, policy, container, origins, owner = owner_of(tab)](net::Url const& url) -> std::optional<std::vector<std::uint8_t>> {
        if (HistoryEntry const* const own = own_picture(tab, url))
            return own_picture_bytes(*origins, url, *own);
        net::RequestOwnerScope const asking(owner);
        net::RequestGuard const guard = policy ? policy->guard(net::ResourceKind::Image) : net::RequestGuard {};
        net::FetchResult result = loader.load_subresource(url, page_url, referrer_for(&page_url, url),
            net::ResourceKind::Image, guard, container);
        if (!result.response || result.response->status != 200)
            return std::nullopt;
        note_picture_origin(*origins, url, *result.response);
        return std::move(result.response->body);
    };
}

std::function<bool(net::Url const&)> Browser::Impl::picture_arrived(Tab& tab)
{
    net::ContentSecurityPolicy const* const policy = tab.policy.get();
    bool const upgrades = policy && policy->upgrade_insecure_requests();
    std::string const container = tab.container;
    return [this, upgrades, container](net::Url const& url) {
        return !loader.ahead_pending(upgrades ? net::upgraded_insecure(url) : url, net::ResourceKind::Image, container);
    };
}

bool Browser::Impl::pictures_ready(Tab const& tab)
{
    if (!tab.images_owed)
        return false;
    if (!tab.pictures_asked_ahead)
        return true;
    bool const spaced = std::chrono::steady_clock::now() - tab.pictures_taken_at >= std::chrono::milliseconds(100);
    // None of them followed any more, yet some still owed: they are on
    // their way on somebody else's asking (another tab's, an older
    // load's). Looked for again at the same unhurried pace.
    if (tab.pictures_coming.empty())
        return spaced;
    bool const all = std::all_of(tab.pictures_coming.begin(), tab.pictures_coming.end(),
        [](std::shared_ptr<net::FetchTicket> const& ticket) { return ticket->done(); });
    bool const any = std::any_of(tab.pictures_coming.begin(), tab.pictures_coming.end(),
        [](std::shared_ptr<net::FetchTicket> const& ticket) { return ticket->done(); });
    return all || (any && spaced);
}

void Browser::Impl::continue_images(Tab& tab)
{
    tab.images_owed = false;
    HistoryEntry const* const entry = tab.current();
    if (!entry || !tab.document)
        return;
    // Those that have come are this pass's: what is left is still coming.
    std::erase_if(tab.pictures_coming, [](std::shared_ptr<net::FetchTicket> const& ticket) { return ticket->done(); });
    tab.pictures_taken_at = std::chrono::steady_clock::now();
    layout::EmbeddedStates const embedded = tab.realm ? bindings::embedded_states(*tab.realm) : layout::EmbeddedStates {};
    bool more = false;
    bool took_some = false;
    {
        Stopwatch const collecting(profile.images_ms);
        layout::ImageMap fresh = collect_images(*tab.document, &entry->final_url, image_fetcher(tab), media_context(tab),
            tab.realm ? &embedded : nullptr, ImagePass { &tab.images, images_per_pass, &more, picture_arrived(tab), tab.pictures_ahead.get(), &tab.moving });
        took_some = !fresh.empty();
        take_pictures(tab, fresh);
    }
    tab.images_owed = more;
    // Laid out again only when a picture came: a pass that found them
    // all still on their way changes nothing.
    if (took_some) {
        relayout(tab);
        dirty.covered();
    }
    if (tab.realm)
        tab.realm->pictures_came();
}

bool Browser::Impl::fonts_ready(Tab const& tab)
{
    if (!tab.fonts_owed)
        return false;
    bool const spaced = std::chrono::steady_clock::now() - tab.fonts_taken_at >= std::chrono::milliseconds(300);
    if (tab.fonts_coming.empty())
        return spaced;
    bool const all = std::all_of(tab.fonts_coming.begin(), tab.fonts_coming.end(),
        [](std::shared_ptr<net::FetchTicket> const& ticket) { return ticket->done(); });
    bool const any = std::any_of(tab.fonts_coming.begin(), tab.fonts_coming.end(),
        [](std::shared_ptr<net::FetchTicket> const& ticket) { return ticket->done(); });
    return all || (any && spaced);
}

css::SheetFetcher Browser::Impl::font_fetcher_now(Tab& tab, css::SheetFetcher const& fetch_font, bool& owed)
{
    net::ContentSecurityPolicy const* const policy = tab.policy.get();
    bool const upgrades = policy && policy->upgrade_insecure_requests();
    std::string const container = tab.container;
    return [this, upgrades, container, &fetch_font, &owed](net::Url const& url, std::string_view nonce) -> std::optional<css::FetchedSheet> {
        if (loader.ahead_pending(upgrades ? net::upgraded_insecure(url) : url, net::ResourceKind::Font, container)) {
            owed = true;
            css::FetchedSheet waiting { {}, "" };
            waiting.pending = true;
            return waiting;
        }
        return fetch_font(url, nonce);
    };
}

std::optional<css::FetchedSheet> Browser::Impl::fetch_font_bytes(Tab& tab, net::Url const& page_url, net::Url const& url,
    std::string_view nonce)
{
    std::string const key = url.serialize(true);
    if (auto const held = tab.font_bytes.find(key); held != tab.font_bytes.end())
        return css::FetchedSheet { *held->second, "" };
    std::string const failure_key = "font " + url.serialize();
    if (tab.sheet_failures.contains(failure_key))
        return std::nullopt;
    net::ContentSecurityPolicy* const policy = tab.policy.get();
    net::RequestGuard const guard = policy ? policy->guard(net::ResourceKind::Font, std::string(nonce)) : net::RequestGuard {};
    net::RequestOwnerScope const asking(owner_of(tab));
    net::FetchResult result = loader.load_subresource(url, page_url, referrer_for(&page_url, url),
        net::ResourceKind::Font, guard, tab.container);
    if (!result.response || result.response->status != 200) {
        tab.sheet_failures.insert(failure_key);
        return std::nullopt;
    }
    std::string const* header = net::find_header(result.response->headers, "content-type");
    auto bytes = std::make_shared<std::vector<std::uint8_t> const>(std::move(result.response->body));
    tab.font_bytes.emplace(key, bytes);
    return css::FetchedSheet { *bytes, header ? *header : "" };
}

std::shared_ptr<text::PageFontLoader> const& Browser::Impl::font_loader_of(Tab& tab)
{
    if (!tab.font_loader) {
        dom::Document const* const document = tab.document.get();
        tab.font_loader = std::make_shared<text::PageFontLoader>([this, document](text::PageFontWait const& wait) {
            Tab* const owner = tab_of(document);
            return owner ? load_font(*owner, wait) : text::PageFontLoad {};
        });
    }
    return tab.font_loader;
}

text::PageFontLoad Browser::Impl::load_font(Tab& tab, text::PageFontWait const& wait)
{
    text::PageFontLoad load;
    HistoryEntry const* const entry = tab.current();
    std::optional<net::Url> const url = wait.urls.empty() ? std::nullopt : net::parse_url(wait.urls.front());
    if (!entry || !url)
        return load;
    ++profile.fonts_asked;
    // Every collection from here on takes it as it has come, and its
    // fallbacks should this source fail.
    tab.fonts_asked.insert(wait.urls.front());
    net::Url const page_url = entry->final_url;
    // Held already: nothing is asked of the network for it again.
    if (tab.font_bytes.contains(url->serialize(true))) {
        if (std::optional<text::PageFontLoad> loaded = css::loaded_page_font(wait.urls.front(), fetch_font_bytes(tab, page_url, *url)))
            return std::move(*loaded);
    }
    if (std::shared_ptr<net::FetchTicket> ticket = ask_ahead(tab, page_url, *url, net::ResourceKind::Font, tab.policy.get())) {
        if (!ticket->done()) {
            auto const from = std::chrono::steady_clock::now();
            ticket->wait_for(std::max(2, tab.font_grace_ms));
            auto const waited = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - from).count();
            tab.font_grace_ms = std::max(0, tab.font_grace_ms - static_cast<int>(waited));
        }
        if (!ticket->done()) {
            tab.fonts_coming.push_back(std::move(ticket));
            tab.fonts_owed = true;
            load.outcome = text::PageFontLoad::Outcome::Coming;
            return load;
        }
    }
    // Here — or not something asked for ahead at all: a local page's
    // file, a data: URL, a request the page's policy refuses — and taken
    // where it stands.
    if (std::optional<text::PageFontLoad> loaded = css::loaded_page_font(wait.urls.front(), fetch_font_bytes(tab, page_url, *url)))
        return std::move(*loaded);
    // The first source gave nothing: the others, where there are any,
    // are tried in order by the next pass, as a collection tries them.
    if (wait.urls.size() > 1) {
        tab.fonts_owed = true;
        load.outcome = text::PageFontLoad::Outcome::Coming;
    }
    return load;
}

std::vector<text::PageFont> Browser::Impl::collect_fonts(Tab& tab, css::SheetFetcher const& fetch_font, bool& owed)
{
    if (!text::page_fonts_on_demand())
        return css::collect_page_fonts(tab.sheets, font_fetcher_now(tab, fetch_font, owed), media_context(tab));
    return css::collect_page_fonts(tab.sheets, font_fetcher_now(tab, fetch_font, owed), media_context(tab), font_loader_of(tab),
        [&tab](std::string const& source) { return tab.fonts_asked.contains(source); });
}

void Browser::Impl::collect_every_font(Tab& tab, net::Url const& page_url, css::SheetFetcher const& fetch_font)
{
    tab.fonts_coming.clear();
    {
        std::vector<net::Url> wanted;
        css::collect_page_fonts(tab.sheets,
            [&wanted](net::Url const& url, std::string_view) -> std::optional<css::FetchedSheet> {
                wanted.push_back(url);
                return css::FetchedSheet { std::vector<std::uint8_t> { 0 }, "" };
            },
            media_context(tab));
        for (net::Url const& url : wanted) {
            if (std::shared_ptr<net::FetchTicket> ticket = ask_ahead(tab, page_url, url, net::ResourceKind::Font, tab.policy.get()))
                tab.fonts_coming.push_back(std::move(ticket));
        }
    }
    // The page is not held for its fonts: what has come is taken,
    // the text is laid out in the fonts the machine has for the
    // rest, and laid out again in the page's own as they arrive
    // (the swap every engine shows). A moment is given first, so a
    // font the cache holds is in from the start and nothing swaps.
    {
        auto const deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(50);
        for (std::shared_ptr<net::FetchTicket> const& ticket : tab.fonts_coming) {
            auto const left = std::chrono::duration_cast<std::chrono::milliseconds>(deadline - std::chrono::steady_clock::now()).count();
            if (left <= 0)
                break;
            if (!ticket->done())
                ticket->wait_for(static_cast<int>(left));
        }
    }
    bool owed = false;
    tab.fonts = css::collect_page_fonts(tab.sheets, font_fetcher_now(tab, fetch_font, owed), media_context(tab));
    tab.fonts_owed = owed;
}

std::pair<std::size_t, std::size_t> Browser::Impl::fonts_standing(Tab const& tab)
{
    std::size_t usable = 0;
    for (text::PageFont const& font : tab.fonts)
        usable += !font.waiting || font.waiting->came() ? 1 : 0;
    return { usable, tab.fonts.size() };
}

void Browser::Impl::continue_fonts(Tab& tab)
{
    tab.fonts_owed = false;
    HistoryEntry const* const entry = tab.current();
    if (!entry || !tab.document)
        return;
    std::erase_if(tab.fonts_coming, [](std::shared_ptr<net::FetchTicket> const& ticket) { return ticket->done(); });
    tab.fonts_taken_at = std::chrono::steady_clock::now();
    net::Url const page_url = entry->final_url;
    css::SheetFetcher const fetch_font = [&](net::Url const& url, std::string_view nonce) -> std::optional<css::FetchedSheet> {
        return fetch_font_bytes(tab, page_url, url, nonce);
    };
    bool owed = false;
    std::pair<std::size_t, std::size_t> const had = fonts_standing(tab);
    {
        Stopwatch const fonting(profile.fonts_ms);
        tab.fonts = collect_fonts(tab, fetch_font, owed);
    }
    tab.fonts_owed = owed;
    // Laid out again only when a font came: a pass that found them all
    // still on their way changes nothing.
    if (fonts_standing(tab) != had) {
        // The ex and ch lengths are measured in these faces: the next
        // restyle computes everything.
        tab.document->mark_style_everything();
        relayout(tab);
        dirty.mark();
    }
}

std::string Browser::Impl::sheet_signature(dom::Node const& node)
{
    std::string signature;
    add_sheet_signature(node, signature);
    return signature;
}

void Browser::Impl::add_sheet_signature(dom::Node const& node, std::string& signature)
{
    if (node.is_element()) {
        auto const& element = static_cast<dom::Element const&>(node);
        if (element.is_html("style") || element.is_svg("style")) {
            signature += "s" + std::to_string(reinterpret_cast<std::uintptr_t>(&element)) + ":";
            for (dom::Node const* child : element.children()) {
                // By what it says, not how long it is: a text of the same
                // length may say something else.
                if (child->is_text())
                    signature += std::to_string(css::sheet_text_mark(static_cast<dom::Text const*>(child)->data)) + ",";
            }
            // Its type and media say whether it applies at all.
            for (char const* const name : { "type", "media" }) {
                if (dom::Attr const* attribute = element.find_attribute(name))
                    signature += std::string(name) + "=" + attribute->value + ";";
            }
        } else if (element.is_html("link")) {
            signature += "l" + std::to_string(reinterpret_cast<std::uintptr_t>(&element)) + ":";
            if (dom::Attr const* href = element.find_attribute("href"))
                signature += href->value;
            if (dom::Attr const* rel = element.find_attribute("rel"))
                signature += rel->value;
            if (dom::Attr const* media = element.find_attribute("media"))
                signature += media->value;
            if (dom::Attr const* type = element.find_attribute("type"))
                signature += "|" + type->value;
            signature += ";";
        }
    }
    for (dom::Node const* child : node.children())
        add_sheet_signature(*child, signature);
}

std::string Browser::Impl::image_source_key(Tab const& tab, dom::Element const& image, net::Url const& base)
{
    std::optional<ImageSource> const source = select_image_source(image, &base, media_context(tab));
    return source ? source->url.serialize(true) : std::string();
}

std::optional<net::Url> Browser::Impl::image_base(Tab const& tab)
{
    HistoryEntry const* const entry = tab.current();
    if (!entry || !tab.document)
        return std::nullopt;
    return html::document_base_url(*tab.document, entry->final_url);
}

void Browser::Impl::take_pictures(Tab& tab, layout::ImageMap& fresh)
{
    std::optional<net::Url> const base = image_base(tab);
    for (auto& [element, image] : fresh) {
        bool const available = image.bitmap != nullptr;
        tab.images[element] = std::move(image);
        if (!base || (!element->is_html("img") && !element->is_svg("image")))
            continue;
        tab.image_sources[element] = image_source_key(tab, *element, *base);
        if (tab.realm)
            tab.realm->resource_settled(*element, available);
    }
}

void Browser::Impl::forget_changed_pictures(Tab& tab)
{
    if (tab.image_sources.empty() || !tab.document)
        return;
    std::optional<net::Url> const base = image_base(tab);
    if (!base)
        return;
    auto const visit = [&](auto const& self, dom::Node const& node) -> void {
        if (node.is_element()) {
            auto const& element = static_cast<dom::Element const&>(node);
            if (element.is_html("img") || element.is_svg("image")) {
                if (auto const it = tab.image_sources.find(&element);
                    it != tab.image_sources.end() && it->second != image_source_key(tab, element, *base)) {
                    tab.images.erase(&element);
                    tab.image_sources.erase(it);
                }
            }
            if (dom::ShadowRoot const* const shadow = element.shadow_root())
                self(self, *shadow);
        }
        for (dom::Node const* child : node.children())
            self(self, *child);
    };
    visit(visit, *tab.document);
}

bindings::ImageState Browser::Impl::image_state(Tab const& tab, dom::Element const& image)
{
    if (!tab.document || &image.root() != tab.document.get())
        return bindings::ImageState::None;
    std::optional<net::Url> const base = image_base(tab);
    if (!base)
        return bindings::ImageState::None;
    std::string const source = image_source_key(tab, image, *base);
    if (source.empty())
        return bindings::ImageState::None;
    auto const had = tab.images.find(&image);
    auto const noted = tab.image_sources.find(&image);
    if (had != tab.images.end() && noted != tab.image_sources.end() && noted->second == source)
        return had->second.bitmap ? bindings::ImageState::Available : bindings::ImageState::Broken;
    return bindings::ImageState::Pending;
}

bool Browser::Impl::pictures_awaited(Tab& tab)
{
    // None is on its way, and no look at the page that would ask for one is
    // due: what it has is all it will get. (A page that is not seen is not
    // looked at again for what its scripts put in it.)
    bool const unlooked_at = tab.page_mutations == ~std::uint64_t(0)
        || (&tab == shown_tab() && tab.realm && tab.page_mutations != tab.realm->tree_mutation_count());
    if (!tab.document || !(tab.images_owed || unlooked_at))
        return false;
    std::optional<net::Url> const base = image_base(tab);
    css::MediaContext const media = media_context(tab);
    auto const awaited = [&](auto const& self, dom::Node const& node) -> bool {
        if (node.is_element()) {
            auto const& element = static_cast<dom::Element const&>(node);
            if ((element.is_html("img") || element.is_svg("image")) && !tab.images.contains(&element)) {
                dom::Attr const* const loading = element.find_attribute("loading");
                bool const lazy = element.is_html("img") && loading && ascii_ci_equals(loading->value, "lazy");
                if (!lazy && base && select_image_source(element, &*base, media))
                    return true;
            }
            if (dom::ShadowRoot const* const shadow = element.shadow_root(); shadow && self(self, *shadow))
                return true;
        }
        return std::any_of(node.children().begin(), node.children().end(), [&](dom::Node const* child) { return self(self, *child); });
    };
    return awaited(awaited, *tab.document);
}

Browser::Impl::Tab* Browser::Impl::tab_owed_pictures()
{
    if (Tab* const shown = shown_tab(); shown && shown->images_owed)
        return shown;
    auto const found = std::find_if(tabs.begin(), tabs.end(), [](Tab const& tab) { return tab.images_owed && tab.realm && tab.realm->load_waits(); });
    return found == tabs.end() ? nullptr : &*found;
}

bool Browser::Impl::has_unfetched_image(dom::Node const& node, layout::ImageMap const& images)
{
    if (node.is_element()) {
        auto const& element = static_cast<dom::Element const&>(node);
        if (element.is_html("img") && !images.contains(&element))
            return true;
        // A video's poster, until the video has a frame of its own.
        if (element.is_html("video") && !images.contains(&element)) {
            dom::Attr const* const poster = element.find_attribute("poster");
            if (poster && !poster->value.empty())
                return true;
        }
        // An inline SVG's <image> that names a resource is fetched too.
        if (element.is_svg("image") && !images.contains(&element)) {
            for (dom::Attr const& attribute : element.attributes()) {
                if (attribute.local_name == "href" && !attribute.value.empty())
                    return true;
            }
        }
        if (dom::ShadowRoot const* const shadow = element.shadow_root(); shadow != nullptr && has_unfetched_image(*shadow, images))
            return true;
    }
    for (dom::Node const* child : node.children()) {
        if (has_unfetched_image(*child, images))
            return true;
    }
    return false;
}

bindings::KeyInit Browser::Impl::key_init_for(KeyEvent const& key)
{
    bindings::KeyInit init;
    init.ctrl = key.ctrl;
    init.shift = key.shift;
    init.alt = key.alt;
    auto const named = [&](char const* name, int code) {
        init.key = name;
        init.code = name;
        init.key_code = code;
    };
    switch (key.key) {
    case Key::Enter: named("Enter", 13); break;
    case Key::Escape: named("Escape", 27); break;
    case Key::Backspace: named("Backspace", 8); break;
    case Key::Delete: named("Delete", 46); break;
    case Key::Tab: named("Tab", 9); break;
    case Key::Space:
        init.key = " ";
        init.code = "Space";
        init.key_code = 32;
        break;
    case Key::Left: named("ArrowLeft", 37); break;
    case Key::Right: named("ArrowRight", 39); break;
    case Key::Up: named("ArrowUp", 38); break;
    case Key::Down: named("ArrowDown", 40); break;
    case Key::Home: named("Home", 36); break;
    case Key::End: named("End", 35); break;
    case Key::PageUp: named("PageUp", 33); break;
    case Key::PageDown: named("PageDown", 34); break;
    case Key::F4: named("F4", 115); break;
    case Key::F5: named("F5", 116); break;
    case Key::F10: named("F10", 121); break;
    case Key::F12: named("F12", 123); break;
    case Key::Menu: named("ContextMenu", 93); break;
    case Key::Letter: {
        char32_t const upper = key.letter;
        if (upper >= U'0' && upper <= U'9') {
            init.key = std::string(1, static_cast<char>(upper));
            init.code = "Digit" + init.key;
        } else if (upper < U'A' || upper > U'Z') {
            // A punctuation key: its code by where it sits on a US
            // keyboard (UI Events KeyboardEvent code), its key the
            // character it gives — Shift's on that keyboard — and the
            // keyCode every browser gives it.
            struct Punctuation {
                char32_t plain;
                char shifted;
                char const* code;
                int key_code;
            };
            static constexpr Punctuation table[] = {
                { U'-', '_', "Minus", 189 }, { U'=', '+', "Equal", 187 }, { U'[', '{', "BracketLeft", 219 },
                { U']', '}', "BracketRight", 221 }, { U'\\', '|', "Backslash", 220 }, { U';', ':', "Semicolon", 186 },
                { U'\'', '"', "Quote", 222 }, { U',', '<', "Comma", 188 }, { U'.', '>', "Period", 190 },
                { U'/', '?', "Slash", 191 }, { U'`', '~', "Backquote", 192 },
            };
            init.key = std::string(1, static_cast<char>(upper));
            init.key_code = static_cast<int>(upper);
            for (Punctuation const& row : table) {
                if (row.plain == upper) {
                    if (key.shift)
                        init.key = std::string(1, row.shifted);
                    init.code = row.code;
                    init.key_code = row.key_code;
                }
            }
            // What the layout really gave, where the window says.
            if (key.produced >= 0x20 && key.produced != 0x7F) {
                init.key.clear();
                append_utf8(init.key, key.produced);
            }
            break;
        } else {
            init.key = std::string(1, static_cast<char>(key.shift ? upper : upper - U'A' + U'a'));
            init.code = "Key" + std::string(1, static_cast<char>(upper));
        }
        init.key_code = static_cast<int>(upper);
        break;
    }
    case Key::None: break;
    }
    return init;
}

std::optional<float> Browser::Impl::fragment_top(layout::Fragment const& fragment,
    dom::Element const* target)
{
    if (fragment.element == target)
        return fragment.y;
    for (layout::TextRun const& run : fragment.runs) {
        for (dom::Node const* node = run.element; node; node = node->parent()) {
            if (node == target)
                return run.baseline_y - run_metrics(run).ascent;
        }
    }
    for (layout::Fragment const& child : fragment.children) {
        if (std::optional<float> const top = fragment_top(child, target))
            return top;
    }
    return std::nullopt;
}

void Browser::Impl::scroll_to_fragment(Tab& tab, std::string const& fragment)
{
    if (!tab.document)
        return;
    dom::Element const* const target = find_anchor_target(*tab.document, fragment);
    // :target is the element the fragment names, or none (selectors-4 §10.2).
    tab.document->set_target(target);
    if (!target)
        return;
    // Tab goes on from the target (HTML §7.4.6.3 "scroll to the
    // fragment": the sequential focus navigation starting point).
    tab.focus_start = target;
    // A target inside a box that scrolls needs that box moved as well;
    // its box is read again after each one, having travelled with it. A
    // target with no box of its own — an anchor that is only a name —
    // still moves the page below.
    if (layout::Fragment const* const box = fragment_for(tab.layout.root, target)) {
        // As scrollIntoView has it: the target's scroll-margin, the
        // scrollers' scroll-padding, scroll-behavior and snap points.
        if (tab.realm) {
            tab.realm->show_element(const_cast<dom::Element&>(*target));
            return;
        }
        auto const box_of_target = [box] {
            return Rect { static_cast<int>(box->x), static_cast<int>(box->y),
                static_cast<int>(box->width) + 1, static_cast<int>(box->height) + 1 };
        };
        std::vector<layout::Fragment const*> chain;
        if (scroll_chain(tab.layout.root, box, nullptr, chain) && !chain.empty())
            reveal_within_boxes(tab, chain, box_of_target);
    }
    if (std::optional<float> const top = fragment_top(tab.layout.root, target))
        set_scroll(tab, static_cast<int>(*top));
}

void Browser::Impl::queue(std::size_t tab_index, net::Url url, Mode mode, bool https_first,
    std::optional<PostedForm> post, bool typed, SentBy by, HandedLoad handed)
{
    if (tab_index >= tabs.size())
        return;
    if (typed) {
        // The reader has gone on to something else: no tab goes back now.
        for (Tab& tab : tabs)
            tab.returns_to_opener = false;
    }
    if (pages_in_engines) {
        // The load is the page's engine's to make, from the tab as it
        // stands there.
        // (A tab that is still the blank one it began as has nothing to ask
        // about before it is left.)
        if (Tab& tab = tabs[tab_index]; tab.loads_sent == 0 && tab.history.size() == 1 && is_about_blank(tab.history.front().url))
            change_engine(tab, kind_of(url));
        may_show(tabs[tab_index], url);
        leave_script(tabs[tab_index]);
        if (Engine* const engine = engine_of(tabs[tab_index])) {
            engine->heading = loading::site_shown(url);
            tell_of_its_site(tabs[tab_index]);
        }
        std::uint64_t const sent = ++tabs[tab_index].loads_sent;
        tabs[tab_index].load_address = url.serialize();
        news::Load told;
        told.address = tabs[tab_index].load_address;
        told.how = mode == Mode::Push ? news::Load::How::Push : mode == Mode::Replace ? news::Load::How::Replace : news::Load::How::Reload;
        told.https_first = https_first;
        if (post)
            told.form = news::Load::Form { std::move(post->content_type), std::move(post->body), std::move(post->origin) };
        told.typed = typed;
        told.by = sender_told(by);
        told.sent = sent;
        told.handed = handed.number;
        told.over_http = handed.over_http;
        told.form_sent = handed.form_sent;
        told.by_script = handed.by_script;
        tell_page(tabs[tab_index], told);
        dirty.mark();
        return;
    }
    tabs[tab_index].status = "Loading " + url.serialize();
    // What an internal page's address asks to be done — a bookmark
    // removed, a theme put on — is honoured only when it was asked from
    // that page: one of its links or forms, or the reader's typing over
    // it. A page of the web can name such an address too, in a link or a
    // script. Decided now, as it is asked, not as it is performed: a page
    // can ask for two loads in a row, the internal page and then the
    // act, and by the second the tab is showing the first. Nor is it
    // enough that the tab shows the page: an extension can send any tab on,
    // and whoever does is named in `by`, which the page itself never is.
    HistoryEntry const* const from = tabs[tab_index].current();
    bool const own_page = by.address.empty() && !by.opaque && from && from->internal && from->url.scheme == "about" && url.scheme == "about"
        && from->url.serialize_path() == url.serialize_path();
    pending.push_back(Pending { tab_index, std::move(url), mode, https_first, own_page, std::move(post), typed, false, std::move(by), handed });
    dirty.mark();
}

SentBy Browser::Impl::sender_of(Tab const& tab)
{
    HistoryEntry const* const entry = tab.current();
    if (!entry || entry->internal)
        return {};
    return { entry->final_url.serialize(), tab.realm && tab.realm->origin_text() == "null" };
}

SentBy Browser::Impl::sender_of(Tab const& tab, net::Url const& to, dom::Element const* link)
{
    SentBy by = sender_of(tab);
    if (tab.realm && !by.address.empty())
        by.referrer = tab.realm->referrer_to(to, link);
    return by;
}

// The link there, when it is the page's own; a frame's is not looked for.
dom::Element const* Browser::Impl::link_under_pointer(Tab const& tab) const
{
    dom::Node const* at = hover_link_frame ? nullptr : element_under(tab, mouse_x, mouse_y);
    while (at && !(at->is_element() && (static_cast<dom::Element const&>(*at).local_name() == "a" || static_cast<dom::Element const&>(*at).local_name() == "area")))
        at = at->parent();
    return static_cast<dom::Element const*>(at);
}

void Browser::Impl::set_document(HistoryEntry& entry, std::string const& html)
{
    entry.bytes.assign(html.begin(), html.end());
    entry.content_type = "text/html";
}

void Browser::Impl::fail_entry(HistoryEntry& entry, net::Url const& url, std::string const& error)
{
    entry.internal = true;
    entry.error = error;
    std::string const host = host_of(url);
    if (is_certificate_failure(error)) {
        // "certificate validation failed: <reason> [sha256 <hex>]", the
        // fingerprint where the validator is ours (TlsPosix).
        std::size_t const after = error.rfind("certificate validation failed");
        std::string reason = error.substr(after + 29);
        if (reason.starts_with(": "))
            reason.erase(0, 2);
        std::string fingerprint;
        if (std::size_t const mark = reason.find(" [sha256 "); mark != std::string::npos) {
            std::size_t const end = reason.find(']', mark);
            fingerprint = reason.substr(mark + 9, end == std::string::npos ? std::string::npos : end - mark - 9);
            reason.erase(mark);
        }
        // The way on, unless the site asked to be reached securely only
        // (HSTS: neither Chrome nor Firefox lets it be passed) or the
        // certificate is revoked.
        std::string proceed;
        std::string no_proceed;
        if (engine_self && engine_self->kind == PageKind::Web) {
            // (What is shown of a site in another way: its source, its text.)
            no_proceed = "Open the site itself to see what you can do.";
        } else if (reason.find("revoked") != std::string::npos) {
            no_proceed = "A revoked certificate cannot be passed.";
        } else if (requires_https(host)) {
            no_proceed = host + " normally uses encryption to protect your information and has asked browsers to "
                                "connect to it securely only, so you cannot go on to it now.";
        } else if (!fingerprint.empty()) {
            std::array<std::uint8_t, 16> secret {};
            platform::fill_random(secret);
            std::string token;
            for (std::uint8_t const byte : secret) {
                token += "0123456789abcdef"[byte >> 4];
                token += "0123456789abcdef"[byte & 15];
            }
            entry.certificate_token = token;
            entry.certificate_host = host;
            entry.certificate_sha256 = fingerprint;
            proceed = "about:certificate?proceed=" + token;
        }
        set_document(entry, certificate_error_page(host, url.serialize(), reason, proceed, no_proceed));
        entry.error = "Certificate validation failed for " + host;
    } else if (error.starts_with("blocked by an extension: ")) {
        // One of the reader's extensions refused the navigation.
        std::string const name = error.substr(25);
        set_document(entry, extension_blocked_page(url.serialize(), name));
        entry.error = "Blocked " + host + " (" + name + ")";
    } else if (error.starts_with("kept off by ") || error.starts_with("blocked by ")) {
        // The loader's blocklists refused the navigation: "<why> <list>: <rule>".
        bool const nefarious = error.starts_with("kept off by ");
        std::string const rest = error.substr(nefarious ? 12 : 11);
        std::size_t const colon = rest.find(": ");
        std::string const list = colon == std::string::npos ? rest : rest.substr(0, colon);
        std::string const rule = colon == std::string::npos ? std::string() : rest.substr(colon + 2);
        set_document(entry, blocked_page(url.serialize(), list, rule, nefarious));
        entry.error = (nefarious ? "Kept off " : "Blocked ") + host + " (" + list + ")";
    } else {
        set_document(entry, error_page("Sashfold can't reach " + host, error, url.serialize()));
    }
}

std::string Browser::Impl::theme_words(std::string const& name)
{
    return "Theme put on: " + name + " \xe2\x80\x94 it is under Themes in the menu from now on";
}

std::string Browser::Impl::receive_download(HistoryEntry& entry, net::FetchResponse& response,
    std::string const* disposition, std::string const& referrer)
{
    std::string const name = download_file_name(disposition, response.final_url);
    std::string const type = entry.content_type;
    std::string const url = response.final_url.serialize();
    // A theme of Firefox's or Chrome's: converted into the reader's themes
    // from the bytes that arrived, offered from now on, and put on. No
    // file is saved for it and the reader's page stays (see perform).
    if (std::optional<std::string> const put_on = adopt_theme(name, type, response.body)) {
        theme_adopted = true;
        return theme_words(*put_on);
    }
    // An extension's package: looked at and offered on the add-ons page,
    // where the reader adds it or does not. Nothing is installed here.
    if (ascii_ci_equals(type, "application/x-xpinstall") || ascii_ci_equals(type, "application/x-chrome-extension") || name.ends_with(".xpi")
        || name.ends_with(".crx")) {
        if (std::optional<std::pair<std::uint64_t, std::string>> const offer = offer_extension(name, response.body)) {
            extension_offered = offer->first;
            return "Offered on the add-ons page: " + offer->second;
        }
    }
    if (downloads_directory.empty()) {
        entry.internal = true;
        set_document(entry, unsupported_content_page(url, type, response.body.size()));
        return "Not saved, no downloads folder: " + name + " ("
            + std::to_string(response.body.size()) + " bytes)";
    }
    // Saved, and listed among the downloads; the tab stays on the page
    // it shows, as in every browser.
    download_taken = true;
    return download_words(save_listed(name, response.body, response.final_url, referrer, type), response.body.size());
}

std::uint64_t Browser::Impl::list_download(DownloadResult const& saved, std::string const& asked_name, std::string const& url, std::string const& type,
    std::size_t bytes)
{
    DownloadEntry listed;
    listed.file_name = saved.error.empty() ? saved.file_name : asked_name;
    listed.path = saved.error.empty() ? saved.path : std::string();
    listed.url = url;
    listed.content_type = type;
    listed.bytes = bytes;
    listed.time = unix_now();
    listed.error = saved.error;
    return download_list->add(std::move(listed));
}

void Browser::Impl::note_download(DownloadResult const& saved, std::string const& asked_name, std::string const& url, std::string const& type,
    std::size_t bytes, std::uint64_t* listed_as)
{
    std::uint64_t const id = list_download(saved, asked_name, url, type, bytes);
    if (listed_as)
        *listed_as = id;
    if (saved.error.empty())
        ask_where_to_save(id);
}

std::string Browser::Impl::download_words(DownloadResult const& saved, std::size_t bytes)
{
    if (!saved.error.empty())
        return "Download failed: " + saved.error;
    return "Downloaded " + saved.file_name + " (" + std::to_string(bytes) + " bytes)";
}

std::optional<Browser::ThemePreset> Browser::Impl::converted_theme(std::string const& name, std::string const& type,
    std::vector<std::uint8_t> const& bytes, std::string const& folder)
{
    if (folder.empty() || !may_be_theme(name, type))
        return std::nullopt;
    bool const firefox = ascii_ci_equals(type, "application/x-xpinstall") || name.ends_with(".xpi");
    bool const chrome = ascii_ci_equals(type, "application/x-chrome-extension") || name.ends_with(".crx");
    std::vector<std::string> problems;
    std::optional<ImportedTheme> const imported = import_browser_theme_archive(bytes,
        firefox  ? std::optional<BrowserThemeKind>(BrowserThemeKind::Firefox)
        : chrome ? std::optional<BrowserThemeKind>(BrowserThemeKind::Chrome)
                 : std::nullopt,
        name, &problems);
    if (!imported)
        return std::nullopt;
    std::optional<std::string> const written = write_imported_theme(*imported, (std::filesystem::path(folder) / "converted").string(), &problems);
    std::optional<Theme> const converted = written ? Theme::load(*written, &problems) : std::nullopt;
    if (!converted)
        return std::nullopt;
    return Browser::ThemePreset { converted->name, *written };
}

bool Browser::Impl::may_be_theme(std::string const& name, std::string const& type)
{
    return ascii_ci_equals(type, "application/x-xpinstall") || ascii_ci_equals(type, "application/x-chrome-extension") || name.ends_with(".xpi")
        || name.ends_with(".crx") || name.ends_with(".zip");
}

void Browser::Impl::offer_theme(Browser::ThemePreset const& made)
{
    bool const offered = std::any_of(theme_presets.begin(), theme_presets.end(),
        [&](Browser::ThemePreset const& preset) { return preset.path == made.path; });
    if (!offered) {
        theme_presets.push_back(made);
        tell_theme_presets();
    }
    put_on_theme(made.path);
}

std::optional<std::string> Browser::Impl::adopt_theme(std::string const& name, std::string const& type,
    std::vector<std::uint8_t> const& bytes)
{
    if (!may_be_theme(name, type))
        return std::nullopt;
    if (engine_self) {
        door::Answer answer = ask_door(door::TakeTheme { name, type, bytes });
        auto* const taken = std::get_if<door::ThemeTaken>(&answer);
        return taken ? std::optional(std::move(taken->name)) : std::nullopt;
    }
    std::optional<Browser::ThemePreset> const made = converted_theme(name, type, bytes, user_themes_directory);
    if (!made)
        return std::nullopt;
    offer_theme(*made);
    return made->name;
}

std::string Browser::Impl::themes_document(net::Url const& url, std::size_t tab_index, bool reload, bool own_page)
{
    ThemesPage page;
    page.query = gallery_query_of(url.query);
    // Asked from anywhere but this page, the address is only looked at.
    if (!own_page) {
        page.query.use.reset();
        page.query.crx.reset();
    }
    page.can_adopt = !user_themes_directory.empty();
    page.notice = std::move(themes_notice);
    themes_notice.clear();
    if (page.query.use && *page.query.use < theme_presets.size()) {
        Browser::ThemePreset const chosen = theme_presets[*page.query.use];
        put_on_theme(chosen.path);
        page.notice = "Put on: " + chosen.name;
    }
    if (page.query.crx) {
        std::optional<std::string> const id = chrome_theme_id(*page.query.crx);
        std::optional<net::Url> const crx = id ? net::parse_url(chrome_crx_url(*id)) : std::nullopt;
        if (crx) {
            // Fetched like any address; what arrives is a theme, and is put on.
            queue(tab_index, *crx, Mode::Push);
            page.notice = "Fetching that theme from the Chrome Web Store\xe2\x80\xa6";
        } else {
            page.notice = "That is no Chrome Web Store address or id: an id is thirty-two letters, a to p.";
        }
    }
    for (Browser::ThemePreset const& preset : theme_presets)
        page.own.push_back({ preset.name, preset.name == base_theme.name });

    // A harness names a file to read in the catalogue's place; the
    // catalogue itself is asked by a search address.
    bool const catalogue = theme_gallery_api.starts_with("https://") || theme_gallery_api.starts_with("http://");
    std::string const asked = catalogue ? amo_search_url(theme_gallery_api, page.query) : theme_gallery_api;
    if (std::optional<net::Url> const source = net::parse_url(asked)) {
        std::string const container = tab_index < tabs.size() ? tabs[tab_index].container : std::string();
        net::FetchResult result = loader.load(*source, "", reload, container);
        if (!result.response) {
            page.gallery_error = result.error;
        } else if (result.response->status != 200 && result.response->status != 0) {
            page.gallery_error = "the catalogue answered " + std::to_string(result.response->status);
        } else {
            page.gallery = parse_amo_search(bytes_view(result.response->body), result.response->final_url.serialize());
            if (!page.gallery)
                page.gallery_error = "what came back is not the catalogue's answer";
        }
    } else {
        page.gallery_error = "no catalogue address";
    }
    return themes_page(page);
}

void Browser::Impl::open_themes_page()
{
    for (std::size_t i = 0; i < tabs.size(); ++i) {
        HistoryEntry const* const entry = tabs[i].current();
        if (entry && entry->url.scheme == "about" && entry->url.serialize_path() == "themes") {
            select_tab(i);
            return;
        }
    }
    if (std::optional<net::Url> const themes = net::parse_url("about:themes"))
        open_tab_in({}, *themes);
}

void Browser::Impl::show_internal(std::string const& html, net::Url const& url, std::string const& status)
{
    Tab* const tab = active_tab();
    if (!tab)
        return;
    if (pages_in_engines) {
        change_engine(*tab, PageKind::Own);
        tell_page(*tab, news::ShowInternal { html, url.serialize(), status });
        return;
    }
    HistoryEntry entry;
    entry.url = url;
    entry.final_url = url;
    entry.internal = true;
    entry.error = status;
    set_document(entry, html);
    commit(*tab, std::move(entry), Mode::Push);
    tab->status = status;
    sync_address();
}

void Browser::Impl::commit(Tab& tab, HistoryEntry entry, Mode mode)
{
    if (engine_self && engine_self->site)
        static_cast<void>(engine_self->site->is_foreign(entry.final_url)); // (the first says whose the page is)
    if (engine_self && !entry.bytes.empty())
        entry.page = (engine_self->number << 24) + ++pages_committed;
    if (tab.history.empty()) {
        tab.history.push_back(std::move(entry));
        tab.index = 0;
        tab.session.reset();
    } else {
        bindings::SessionHistory& session = *session_of(tab);
        auto place = std::make_shared<bindings::HistoryPlace>();
        place->url = entry.final_url;
        place->document = std::make_shared<bindings::HistoryDocument>();
        if (mode == Mode::Push) {
            session.add(session.top, std::move(place));
            tab.history.resize(tab.index + 1);
            tab.history.push_back(std::move(entry));
            tab.index = tab.history.size() - 1;
        } else {
            HistoryEntry const& before = tab.history[tab.index];
            // The same place fetched again keeps what its scripts left there.
            if (before.url.serialize() == entry.url.serialize()) {
                session.top.current->url = entry.final_url;
                session.top.current->document->nested.clear();
            } else {
                session.put(session.top, std::move(place));
            }
            entry.scroll_y = before.scroll_y;
            tab.history[tab.index] = std::move(entry);
        }
        tab.history[tab.index].step = session.step();
    }
    render(tab);
}

void Browser::Impl::upgrade_to_https(Pending& load) const
{
    // (A form posted to such an address too: what it carries is what
    // the setting is there to keep from being read on the way.)
    if (load.url.scheme != "http" || !settings_for_page().https_only)
        return;
    std::string const host = host_of(load.url);
    if (is_local_host(host) || plain_http_allowed(host))
        return;
    load.url.scheme = "https";
    load.https_only = true;
}

bool Browser::Impl::may_fall_back_to_http(Pending const& load) const
{
    if (load.https_only)
        return false;
    return !settings_for_page().https_only || is_local_host(host_of(load.url)) || plain_http_allowed(host_of(load.url));
}

void Browser::Impl::plain_http_warning(HistoryEntry& entry, net::Url const& tried, std::string const& error)
{
    net::Url http = tried;
    http.scheme = "http";
    std::string const host = host_of(tried);
    entry.internal = true;
    entry.error = "No secure connection to " + host;
    std::string proceed;
    std::string no_proceed;
    if (requires_https(host)) {
        no_proceed = host + " has asked browsers to connect to it securely only, so you cannot go on to it now.";
    } else {
        std::array<std::uint8_t, 16> secret {};
        platform::fill_random(secret);
        std::string token;
        for (std::uint8_t const byte : secret) {
            token += "0123456789abcdef"[byte >> 4];
            token += "0123456789abcdef"[byte & 15];
        }
        entry.plain_http_token = token;
        entry.plain_http_url = http.serialize();
        proceed = "about:https-only?proceed=" + token;
    }
    set_document(entry, https_only_page(host, http.serialize(), error, proceed, no_proceed));
}

bool Browser::Impl::perform(Pending const& queued)
{
    if (queued.tab >= tabs.size())
        return false;
    Pending load = queued;
    if (load.handed.number == 0)
        upgrade_to_https(load);
    Tab& tab = tabs[load.tab];
    net::RequestOwner asks = owner_of(tab);
    asks.sent_by = load.by.address;
    asks.sent_by_opaque = load.by.opaque;
    net::RequestOwnerScope const asking(std::move(asks));
    // What extensions counted for the page the tab had ends with it. (A
    // document that is here already was counted as it was asked for.)
    if (load.handed.number == 0) {
        if (std::shared_ptr<PageAway> const& window = window_away())
            window->extension_page_begins();
        else if (!tab.side && tab.id != 0)
            extensions->requests().page_begins(static_cast<std::int64_t>(tab.id));
    }
    if (load.url.scheme == k_pdf_scheme) {
        // The viewer's download button: its document saved as it came,
        // the viewer left where it is. Only that document's own viewer
        // may ask.
        HistoryEntry const* const from = tab.current();
        std::shared_ptr<PdfHandle> const handle = find_pdf(load.url.host);
        if (handle && from && from->pdf == handle && load.url.serialize_path() == "/file") {
            if (downloads_directory.empty()) {
                tab.status = "Not saved, no downloads folder: " + handle->file_name;
            } else {
                // With what the reader typed into its form fields, as Chrome's viewer saves it.
                std::vector<std::uint8_t> const bytes = pdf_bytes_to_save(*handle);
                tab.status = download_words(save_listed(handle->file_name, bytes, handle->url, "", "application/pdf"), bytes.size());
            }
        }
        dirty.mark();
        return true;
    }
    // The certificate warning's "Proceed": honored only while the tab
    // shows that warning, by the random token its own link carries — a
    // page that names the address cannot know it. The exception is made
    // for that host and that certificate, and the site is loaded again in
    // the warning's place; any other use of the address is let go.
    // The same for the HTTPS-everywhere warning's "Continue": the site
    // is the reader's to reach over plain HTTP for the rest of the run.
    if (load.url.scheme == "about" && load.url.serialize_path() == "https-only") {
        HistoryEntry const* const shown = tab.current();
        std::string const asked_token = load.url.query && load.url.query->starts_with("proceed=") ? load.url.query->substr(8) : std::string();
        if (shown && shown->internal && !shown->plain_http_token.empty() && asked_token == shown->plain_http_token) {
            if (std::optional<net::Url> const site = net::parse_url(shown->plain_http_url)) {
                site_rules->allow_plain_http(host_of(*site));
                queue(load.tab, *site, Mode::Replace);
            }
        }
        dirty.mark();
        return true;
    }
    if (load.url.scheme == "about" && load.url.serialize_path() == "certificate") {
        HistoryEntry const* const shown = tab.current();
        std::string const asked = load.url.query && load.url.query->starts_with("proceed=") ? load.url.query->substr(8) : std::string();
        if (shown && shown->internal && !shown->certificate_token.empty() && asked == shown->certificate_token) {
            platform::add_certificate_exception(shown->certificate_host, shown->certificate_sha256);
            // Kept for later runs where the reader's settings say so.
            if (settings_for_page().keep_certificate_exceptions)
                site_rules->note_certificate(shown->certificate_host, shown->certificate_sha256);
            net::Url const site = shown->url;
            queue(load.tab, site, Mode::Replace);
        }
        dirty.mark();
        return true;
    }
    // The page there may have the reader asked first; a load that is a
    // step of one already agreed to is not asked about again.
    bool const agreed = std::exchange(tab.leave_agreed, false);
    if (!agreed && !may_leave_page(tab, load.mode == Mode::Reload)) {
        tab.status = "Done";
        sync_address();
        dirty.mark();
        return true;
    }
    if (is_elsewhere(load.url)) {
        if (HistoryEntry* const entry = tab.current())
            entry->scroll_y = tab.scroll_y;
        news::Load on;
        on.address = queued.url.serialize(); // (as it was asked for: it is the other's to ask for it over HTTPS)
        on.how = load.mode == Mode::Push ? news::Load::How::Push : news::Load::How::Replace;
        on.https_first = load.https_first;
        if (load.post)
            on.form = news::Load::Form { load.post->content_type, load.post->body, load.post->origin };
        on.typed = load.typed;
        on.by = sender_told(load.by);
        go_elsewhere(std::move(on), 0);
        return true;
    }
    // A load on its way for this tab is let go of: this one takes its place.
    tab.navigating.reset();
    ++tab.loads_begun;
    navigation_begins(tab, load);
    net::RequestOwner sent = net::current_request_owner();
    sent.stop = tab.coming_requests->stopper();
    net::RequestOwnerScope const sending(std::move(sent));
    HistoryEntry entry;
    entry.url = load.url;
    entry.final_url = load.url;
    bool fell_back_to_http = false;
    std::string download_status;
    entry.navigation_started = script_now();
    entry.sent_by = load.by.address;
    entry.sent_by_opaque = load.by.opaque;

    // The page that is shown by its source, or by its article.
    auto const page_behind = [&](net::Url const& inner) {
        if (load.handed.number != 0) {
            std::shared_ptr<net::FetchTicket> const ticket = loader.load_handed(load.handed.number, nullptr);
            return ticket ? ticket->take() : net::FetchResult { std::nullopt, "the document is no longer there" };
        }
        return loader.load(inner, "", load.mode == Mode::Reload, tab.container);
    };
    if (is_about_blank(load.url)) {
        // The empty document (HTML §7.5.1): nothing is fetched for it.
        entry.content_type = "text/html";
        entry.status = 200;
    } else if (load.url.scheme == "about" && load.url.serialize_path() == "sashfold") {
        set_document(entry, about_sashfold_page(newer_version, update_checks, update_waits, update_installs));
        entry.internal = true;
        entry.status = 200;
    } else if (is_about_newtab(load.url)) {
        set_document(entry, new_tab_document(&tab, &load.url, &entry, load.own_page, load.tab));
        entry.internal = true;
        entry.status = 200;
    } else if (load.url.scheme == "about" && load.url.serialize_path() == "bookmarks") {
        set_document(entry, bookmarks_document(load.url, entry, load.tab, load.own_page));
        entry.internal = true;
        entry.status = 200;
    } else if (load.url.scheme == "about" && load.url.serialize_path() == "downloads") {
        set_document(entry, downloads_document(load.url, entry, load.tab, load.own_page));
        entry.internal = true;
        entry.status = 200;
    } else if (load.url.scheme == "about" && load.url.serialize_path() == "download-bars") {
        set_document(entry, download_bars_document(load.url, entry, load.own_page));
        entry.internal = true;
        entry.status = 200;
    } else if (load.url.scheme == "about" && load.url.serialize_path() == "addons") {
        set_document(entry, addons_document(load.url, entry, load.tab, load.own_page));
        entry.internal = true;
        entry.status = 200;
    } else if (load.url.scheme == "about" && load.url.serialize_path() == "search") {
        set_document(entry, search_document(load.url, entry, load.tab, load.own_page));
        entry.internal = true;
        entry.status = 200;
    } else if (load.url.scheme == "about" && load.url.serialize_path() == "settings") {
        set_document(entry, settings_document(load.url, entry, load.tab, load.own_page));
        entry.internal = true;
        entry.status = 200;
    } else if (load.url.scheme == "about" && load.url.serialize_path() == "private") {
        set_document(entry, private_tab_page(is_private(tab.container)));
        entry.internal = true;
        entry.status = 200;
    } else if (load.url.scheme == "about" && load.url.serialize_path() == "site") {
        set_document(entry, site_document(load.url, entry, load.own_page, is_private(tab.container)));
        entry.internal = true;
        entry.status = 200;
    } else if (load.url.scheme == "about" && load.url.serialize_path() == "history") {
        set_document(entry, history_document(load.url, entry, load.own_page));
        entry.internal = true;
        entry.status = 200;
    } else if (load.url.scheme == "about" && load.url.serialize_path() == "themes") {
        set_document(entry, themes_document(load.url, load.tab, load.mode == Mode::Reload, load.own_page));
        entry.internal = true;
        entry.status = 200;
    } else if (load.url.scheme == "view-source") {
        std::optional<net::Url> const inner = net::parse_url(load.url.serialize_path());
        if (!inner) {
            fail_entry(entry, load.url, "view-source: needs a URL after it");
        } else {
            net::FetchResult result = page_behind(*inner);
            if (result.handed != 0) {
                go_to_other_site(tab, load, load.url, result.handed, false);
                return true;
            }
            if (!result.response) {
                fail_entry(entry, *inner, result.error);
            } else {
                std::string const* const type = net::find_header(result.response->headers, "content-type");
                set_document(entry, source_page(*inner, result.response->body, type ? *type : std::string()));
                entry.internal = true;
                entry.status = result.response->status;
                entry.from_cache = result.response->from_cache;
            }
        }
    } else if (load.url.scheme == "reader") {
        // The page behind the reader: fetched like any document, then
        // reduced to its article.
        std::optional<net::Url> const inner = net::parse_url(load.url.serialize_path());
        if (!inner) {
            fail_entry(entry, load.url, "reader: needs a URL after it");
        } else {
            net::FetchResult result = page_behind(*inner);
            if (result.handed != 0) {
                go_to_other_site(tab, load, load.url, result.handed, false);
                return true;
            }
            if (!result.response) {
                fail_entry(entry, *inner, result.error);
            } else {
                std::unique_ptr<dom::Document> const document
                    = html::parse_document_bytes(bytes_view(result.response->body));
                set_document(entry, reader_page(*document, html::document_base_url(*document, result.response->final_url)));
                entry.internal = true;
                entry.status = result.response->status;
                entry.from_cache = result.response->from_cache;
            }
        }
    } else {
        // The page that led here is named to the site; where the reader
        // went by themselves there is none to name.
        std::optional<net::Url> const led_by = load.by.opaque || load.by.address.empty() ? std::nullopt : net::parse_url(load.by.address);
        std::string const referrer = load.by.referrer ? *load.by.referrer : referrer_for(led_by ? &*led_by : nullptr, load.url);
        entry.referrer = referrer;
        // A page of the web is fetched on another thread, where the
        // loader can: the load is begun here and taken up again when its
        // document has come (advance_navigations), and the window is the
        // reader's in between — the page it shows, the other tabs, the
        // strip and the bar. Whatever the tab was waiting for before
        // this is let go of.
        bool const handed = load.handed.number != 0;
        if (load.url.scheme == "http" || load.url.scheme == "https" || handed) {
            std::shared_ptr<net::BodyTap> tap = load.post && !handed ? nullptr : std::make_shared<net::BodyTap>();
            // (What comes may be a file and no page: the download
            // manager takes that as it arrives, and says so.)
            auto const taken = std::make_shared<loading::TakenFile>();
            if (std::shared_ptr<net::FetchTicket> ticket = handed ? loader.load_handed(load.handed.number, tap)
                    : load.post
                    ? loader.submit_ahead(load.url, referrer, *load.post, tab.container)
                    : loader.load_ahead_into(load.url, referrer, load.mode == Mode::Reload, tab.container, tap,
                          download_sink(referrer, tab.container, taken))) {
                Navigating navigating;
                navigating.taken = taken;
                navigating.load = load;
                navigating.referrer = referrer;
                navigating.document = std::move(ticket);
                navigating.tap = std::move(tap);
                navigating.started = entry.navigation_started;
                tab.navigating = std::move(navigating);
                // A new document: its scripts are parsed for its own page.
                tab.scripts_ahead.reset();
                // And its pictures decoded for it: the last page's are let go.
                tab.pictures_ahead = std::make_shared<PictureDecodes>();
                dirty.mark();
                return true;
            }
        }
        net::FetchResult result = load.post ? loader.submit(load.url, referrer, *load.post, tab.container)
                                            : loader.load(load.url, referrer, load.mode == Mode::Reload, tab.container);
        if (result.handed != 0 && result.error.empty()) {
            go_to_other_site(tab, load, load.url, result.handed, false);
            return true;
        }
        if (!result.response && load.https_first && !load.post && may_fall_back_to_http(load)
            && result.error.find("could not connect") != std::string::npos) {
            // HTTPS-first: a host that does not answer on 443 gets one
            // plain-HTTP try, and the address bar says so.
            net::Url http = load.url;
            http.scheme = "http";
            net::FetchResult retry = loader.load(http, referrer, load.mode == Mode::Reload, tab.container);
            if (retry.handed != 0 && retry.error.empty()) {
                go_to_other_site(tab, load, http, retry.handed, true);
                return true;
            }
            if (retry.response) {
                result = std::move(retry);
                entry.url = http;
                fell_back_to_http = true;
            }
        }
        if (!take_response(tab, load, entry, result, referrer, download_status))
            return true;
    }
    commit_loaded(tab, load, std::move(entry), download_status, fell_back_to_http);
    return true;
}

bool Browser::Impl::is_certificate_failure(std::string_view error) { return error.find("certificate validation failed") != std::string_view::npos; }

// A page of the web has no part in the warning that stands in its place, or
// in the way on from there: the window shows it.
bool Browser::Impl::warned_by_window(Tab& tab, Pending const& load, net::Url const& url, asks::GoElsewhere::Warning warning)
{
    if (!engine_self || engine_self->kind != PageKind::Web)
        return false;
    navigation_dropped(tab);
    news::Load failed;
    failed.address = url.serialize();
    failed.how = load.mode == Mode::Push ? news::Load::How::Push : news::Load::How::Replace;
    go_elsewhere(std::move(failed), 0, warning);
    refresh_hover();
    dirty.mark();
    return true;
}

bool Browser::Impl::take_response(Tab& tab, Pending const& load, HistoryEntry& entry, net::FetchResult& result,
    std::string const& referrer, std::string& download_status)
{
    if (!result.response && result.failed_at) {
        // Led elsewhere, by an extension or by the site, and failed
        // there: that is the address the tab shows.
        entry.url = *result.failed_at;
        entry.final_url = entry.url;
        if (is_certificate_failure(result.error) && warned_by_window(tab, load, entry.url, asks::GoElsewhere::Warning::Failed))
            return false;
        if (result.handed != 0) {
            go_to_other_site(tab, load, load.url, result.handed, false);
            return false;
        }
        fail_entry(entry, *result.failed_at, result.error);
        return true;
    }
    if (!result.response) {
        // Asked for over HTTPS because the reader's settings ask for it
        // everywhere — an address written as plain HTTP, or a bare host
        // that would otherwise have stepped down by itself: the warning,
        // with the way on.
        bool const stepped_up = load.https_only
            || (load.https_first && entry.url.scheme == "https" && settings_for_page().https_only && !may_fall_back_to_http(load));
        if ((stepped_up || is_certificate_failure(result.error))
            && warned_by_window(tab, load, entry.url, stepped_up ? asks::GoElsewhere::Warning::PlainHttp : asks::GoElsewhere::Warning::Failed))
            return false;
        if (result.handed != 0) {
            // (Its failure too is for a page of its own site to show.)
            go_to_other_site(tab, load, load.url, result.handed, false);
            return false;
        }
        if (stepped_up)
            plain_http_warning(entry, entry.url, result.error);
        else
            fail_entry(entry, entry.url, result.error);
        return true;
    }
    net::FetchResponse& response = *result.response;
    // A user name and a password an address brings are for the server
    // alone: neither the page nor the history has them.
    for (net::Url* const url : { &response.final_url, &entry.url }) {
        url->username.clear();
        url->password.clear();
    }
    entry.final_url = response.final_url;
    entry.status = response.status;
    entry.from_cache = response.from_cache;
    if (std::string const* const type = net::find_header(response.headers, "content-type"))
        entry.content_type = *type;
    for (net::Header const& header : response.headers) {
        if (ascii_ci_equals(header.name, "content-security-policy"))
            entry.csp_headers.push_back(header.value);
        else if (ascii_ci_equals(header.name, "content-security-policy-report-only"))
            entry.csp_report_only_headers.push_back(header.value);
        else if (ascii_ci_equals(header.name, "refresh"))
            entry.refresh_header = header.value;
        else if (ascii_ci_equals(header.name, "cross-origin-embedder-policy") || ascii_ci_equals(header.name, "cross-origin-opener-policy")
            || ascii_ci_equals(header.name, "origin-agent-cluster") || ascii_ci_equals(header.name, "referrer-policy"))
            entry.cross_origin_headers.push_back(header);
    }
    std::string const* const disposition = net::find_header(response.headers, "content-disposition");
    bool const attachment = disposition && starts_with_ci(trim(*disposition), "attachment");
    bool const pdf = is_pdf_response(entry.content_type, response.body);
    if (!attachment && pdf && settings_for_page().open_pdfs) {
        // A PDF opens in the viewer, as in every browser; one served as
        // an attachment is still a download, and so is every one where
        // the reader's settings have PDFs saved. The viewer is the
        // reader's page, not the site's: the response's policies are
        // not its.
        std::string const name = download_file_name(disposition, response.final_url);
        entry.pdf = open_pdf(std::move(response.body), response.final_url, name);
        set_document(entry, pdf_viewer_page(*entry.pdf));
        entry.title = pdf_title(*entry.pdf);
        entry.csp_headers.clear();
        entry.csp_report_only_headers.clear();
        entry.cross_origin_headers.clear();
        entry.refresh_header.clear();
    } else if (attachment || pdf || !is_renderable_content_type(entry.content_type)) {
        download_status = receive_download(entry, response, disposition, referrer);
    } else {
        entry.bytes = std::move(response.body);
    }
    if (download_taken) {
        // Saved and listed: nothing was navigated to, and the page the
        // reader was on stays where it is.
        download_taken = false;
        navigation_dropped(tab);
        tab.status = download_status;
        // The downloads page, if that is the page, says so when it is
        // drawn again with the file on it (refresh_downloads_pages).
        HistoryEntry const* const from = tab.current();
        if (from && from->url.scheme == "about" && from->url.serialize_path() == "downloads")
            downloads_notice = download_status + ".";
        refresh_hover();
        dirty.mark();
        return false;
    }
    if (extension_offered != 0) {
        // An extension's package: nothing was saved and nothing added;
        // the tab goes to the page that shows what it is.
        std::uint64_t const token = std::exchange(extension_offered, 0);
        navigation_dropped(tab);
        tab.status = download_status;
        if (std::optional<net::Url> const offer = net::parse_url("about:addons?offer=" + std::to_string(token)))
            queue(load.tab, *offer, Mode::Push);
        refresh_hover();
        dirty.mark();
        return false;
    }
    if (theme_adopted) {
        // A theme, and it is on: the page the reader chose it
        // from stays where it is — nothing was navigated to,
        // nothing was saved — and the themes page, if that is
        // the page, is drawn again to say which is on now.
        theme_adopted = false;
        tab.status = download_status;
        HistoryEntry const* const from = tab.current();
        // (A themes page of another engine is drawn again there: CameBack.)
        if (from && from->url.scheme == "about" && from->url.serialize_path() == "themes" && !is_elsewhere(from->url)) {
            themes_notice = download_status;
            // The same words, order and page as the reader had.
            if (std::optional<net::Url> const again = net::parse_url(gallery_address(gallery_query_of(from->url.query))))
                queue(load.tab, *again, Mode::Replace);
        }
        refresh_hover();
        dirty.mark();
        return false;
    }
    return true;
}

void Browser::Impl::note_visit(Tab const& tab, bool typed)
{
    HistoryEntry const* const entry = tab.current();
    // (Nothing a private tab goes to is kept.)
    if (!(history_store || engine_self) || !entry || entry->internal || entry->unloaded || is_private(tab.container))
        return;
    visited(entry->final_url.serialize(), entry->title, typed);
}

void Browser::Impl::take_title(Tab& tab)
{
    HistoryEntry* const entry = tab.current();
    if (!entry || entry->unloaded || !tab.document) // a restored entry keeps its saved title until its page arrives
        return;
    std::string title = find_title(*tab.document);
    if (title != entry->title) {
        entry->title = std::move(title);
        note_title(tab);
    }
}

void Browser::Impl::note_title(Tab const& tab)
{
    HistoryEntry const* const entry = tab.current();
    if ((history_store || engine_self) && entry && !entry->internal && !entry->title.empty() && !is_private(tab.container))
        visit_named(entry->final_url.serialize(), entry->title);
}

void Browser::Impl::commit_loaded(Tab& tab, Pending const& load, HistoryEntry entry, std::string const& download_status,
    bool fell_back_to_http)
{
    std::string status;
    if (!download_status.empty()) {
        status = download_status;
    } else if (!entry.error.empty()) {
        status = entry.error;
    } else if (fell_back_to_http) {
        status = "Loaded over plain HTTP: the site did not answer on HTTPS";
    } else {
        status = "Done";
        if (entry.status != 0 && entry.status != 200 && !entry.internal)
            status += " (HTTP " + std::to_string(entry.status) + ")";
        if (entry.from_cache)
            status += " (from cache)";
    }
    {
        Stopwatch const committing(profile.commit_ms);
        commit(tab, std::move(entry), load.mode);
    }
    // A page gone to is a visit; a page loaded again, or in an entry's
    // place, is not another.
    if (load.mode == Mode::Push)
        note_visit(tab, load.typed);
    tab.status = status;
    if (&tab == active_tab())
        sync_address();
    refresh_hover();
    dirty.mark();
}

bool Browser::Impl::navigation_ready(Navigating const& navigating)
{
    if (!navigating.entry)
        return navigating.document && navigating.document->done();
    if (std::chrono::steady_clock::now() - navigating.waiting_since > std::chrono::seconds(4))
        return true;
    return std::all_of(navigating.blocking.begin(), navigating.blocking.end(),
        [](std::shared_ptr<net::FetchTicket> const& ticket) { return !ticket || ticket->done(); });
}

bool Browser::Impl::any_navigation_ready() const
{
    return std::any_of(tabs.begin(), tabs.end(), [](Tab const& tab) {
        return tab.navigating && ((tab.navigating->taken && tab.navigating->taken->download() != 0) || navigation_ready(*tab.navigating));
    });
}

std::shared_ptr<net::BodySink> Browser::Impl::download_sink(std::string const& referrer, std::string const& container,
    std::shared_ptr<loading::TakenFile> const& taken)
{
    if (downloads_directory.empty() || !taken)
        return nullptr;
    if (engine_self && engine_self->threaded)
        return std::make_shared<loading::SavedThere>(taken);
    return saving_sink(download_manager, download_list, referrer, container,
        [taken](std::uint64_t id, std::string name) { taken->set(id, std::move(name)); });
}

std::shared_ptr<net::BodySink> Browser::Impl::saving_sink(std::shared_ptr<DownloadManager> const& manager, std::shared_ptr<DownloadList> const& list,
    std::string const& referrer, std::string const& container, std::function<void(std::uint64_t download, std::string name)> taken)
{
    return manager->navigation_sink(referrer, container, [list, taken = std::move(taken)](std::uint64_t id) {
        std::optional<DownloadEntry> const listed = list->find(id);
        taken(id, listed ? listed->file_name : std::string());
    });
}

// Said at the page's foot as a download begins, but for where the status bar
// says it and goes on saying how it is.
std::string Browser::Impl::downloading_words(std::string const& name) const
{
    return settings_for_page().downloads_status_bar ? std::string("Done") : "Downloading " + name;
}

void Browser::Impl::download_link(net::Url const& url)
{
    Tab* const tab = active_tab();
    if (!tab)
        return;
    HistoryEntry const* const entry = tab->current();
    std::string const referrer = referrer_for(entry ? &entry->final_url : nullptr, url);
    std::optional<std::string> const listed = start_download(url, referrer, tab->container);
    tab->status = listed ? downloading_words(*listed) : std::string("There is no downloads folder to download to.");
    dirty.mark();
}

void Browser::Impl::download_named(Tab& tab, net::Url const& url, std::string const& asked, std::optional<bindings::HostHooks::MadeHere> const& made)
{
    dirty.mark();
    if (downloads_directory.empty()) {
        tab.status = "There is no downloads folder to download to.";
        return;
    }
    std::string const name = asked.empty() ? download_file_name(nullptr, url) : safe_file_name(asked);
    HistoryEntry const* const entry = tab.current();
    std::string const referrer = referrer_for(entry ? &entry->final_url : nullptr, url);
    if (made) {
        tab.status = download_words(save_listed(name, made->bytes, url, referrer, made->type), made->bytes.size());
        return;
    }
    std::optional<std::string> const listed = start_download(url, referrer, tab.container, name);
    tab.status = listed ? downloading_words(*listed) : std::string("The download could not begin.");
}

void Browser::Impl::download_began(Tab& tab, std::shared_ptr<loading::TakenFile> const taken)
{
    ask_where_to_save(taken->download());
    navigation_dropped(tab);
    tab.navigating.reset();
    tab.status = taken->name().empty() ? std::string("Downloading") : downloading_words(taken->name());
    refresh_hover();
    dirty.mark();
}

bool Browser::Impl::advance_navigations()
{
    for (std::size_t index = 0; index < tabs.size(); ++index) {
        Tab& tab = tabs[index];
        if (tab.navigating && tab.navigating->taken && tab.navigating->taken->download() != 0) {
            download_began(tab, tab.navigating->taken);
            return true;
        }
        if (tab.navigating)
            scan_arriving(tab, *tab.navigating);
        if (!tab.navigating || !navigation_ready(*tab.navigating))
            continue;
        Navigating& navigating = *tab.navigating;
        Pending load = navigating.load;
        load.tab = index; // tabs may have come and gone since it began
        net::RequestOwnerScope const asking(owner_of(tab));
        if (!navigating.entry) {
            net::FetchResult result = navigating.document->take();
            if (result.handed != 0 && result.error.empty()) {
                // Another site's: the tab goes on to a page of that one.
                net::Url to = load.url;
                if (navigating.fell_back_to_http)
                    to.scheme = "http";
                bool const over_http = navigating.fell_back_to_http;
                std::uint64_t const number = result.handed;
                tab.navigating.reset();
                go_to_other_site(tab, load, to, number, over_http);
                return true;
            }
            if (!result.response && load.https_first && !navigating.fell_back_to_http && may_fall_back_to_http(load)
                && result.error.find("could not connect") != std::string::npos) {
                // HTTPS-first: a host that does not answer on 443 gets one
                // plain-HTTP try, and the address bar says so.
                net::Url http = load.url;
                http.scheme = "http";
                if (std::shared_ptr<net::FetchTicket> retry = loader.load_ahead_into(http, navigating.referrer, load.mode == Mode::Reload,
                        tab.container, nullptr, download_sink(navigating.referrer, tab.container, navigating.taken))) {
                    navigating.first_error = result.error;
                    navigating.first_handed = result.handed;
                    navigating.fell_back_to_http = true;
                    navigating.document = std::move(retry);
                    return true;
                }
            }
            HistoryEntry entry;
            entry.url = load.url;
            entry.final_url = load.url;
            bool fell_back = load.handed.over_http;
            entry.navigation_started = navigating.started;
            entry.sent_by = load.by.address;
            entry.sent_by_opaque = load.by.opaque;
            entry.referrer = navigating.referrer;
            if (navigating.fell_back_to_http) {
                if (result.response) {
                    entry.url.scheme = "http";
                    fell_back = true;
                } else {
                    result.error = navigating.first_error; // what the reader asked for is what failed
                    result.handed = navigating.first_handed;
                }
            }
            std::string download_status;
            if (!take_response(tab, load, entry, result, navigating.referrer, download_status)) {
                tab.navigating.reset();
                return true;
            }
            bool const page = download_status.empty() && entry.error.empty() && !entry.bytes.empty()
                && (entry.content_type.empty() || starts_with_ci(entry.content_type, "text/html")
                    || starts_with_ci(entry.content_type, "application/xhtml"));
            if (!page) {
                tab.navigating.reset();
                commit_loaded(tab, load, std::move(entry), download_status, fell_back);
                return true;
            }
            // The page's policy as its headers state it, to ask ahead by.
            net::ContentSecurityPolicy policy(entry.final_url);
            for (std::string const& header : entry.csp_headers)
                policy.add_header(header, false);
            policy.set_cross_origin_policies(entry.cross_origin_headers);
            navigating.blocking = ask_ahead_for_markup(tab, entry.final_url, bytes_view(entry.bytes), &policy);
            navigating.entry = std::move(entry);
            navigating.fell_back = fell_back;
            navigating.waiting_since = std::chrono::steady_clock::now();
            if (!navigation_ready(navigating))
                return true;
        }
        HistoryEntry entry = std::move(*navigating.entry);
        bool const fell_back = navigating.fell_back;
        tab.navigating.reset();
        commit_loaded(tab, load, std::move(entry), {}, fell_back);
        return true;
    }
    return false;
}

std::optional<net::Url> Browser::Impl::address_of(std::string const& typed, bool& https_first)
{
    https_first = false;
    std::optional<net::Url> url = net::parse_url(typed);
    if (url && is_navigable_scheme(url->scheme))
        return url;
    bool const host_like = typed.find(' ') == std::string::npos
        && (typed.find('.') != std::string::npos || starts_with_ci(typed, "localhost"));
    if (!host_like)
        return std::nullopt;
    url = net::parse_url("https://" + typed);
    https_first = url.has_value();
    return url;
}

void Browser::Impl::navigate(std::string const& typed_raw)
{
    std::string const typed = trim(typed_raw);
    if (typed.empty())
        return;
    if (typed.starts_with("?")) {
        search_for(trim(typed.substr(1)));
        return;
    }
    bool https_first = false;
    std::optional<net::Url> const url = address_of(typed, https_first);
    if (!url) {
        search_for(typed);
        return;
    }
    queue(active, *url, Mode::Push, https_first, std::nullopt, true);
}

void Browser::Impl::search_for(std::string const& words)
{
    if (words.empty())
        return;
    std::string const search_url = settings().search_url;
    std::string const where = search_url.empty() ? "about:search?q=" + encode_query_value(words) : search_address(search_url, words);
    if (std::optional<net::Url> const url = net::parse_url(where))
        queue(active, *url, Mode::Push, false, std::nullopt, !search_url.empty());
}

void Browser::Impl::set_search_engine(std::string const& name, std::string const& url)
{
    Settings changed = settings();
    changed.search_name = name;
    changed.search_url = url;
    settings_store->set(changed);
    settings_changed();
}

}
