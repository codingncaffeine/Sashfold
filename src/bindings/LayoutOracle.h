#pragma once

// Answers a script's geometry questions for a host that keeps no live page
// of its own — the renderer, the test runners: styles and layout computed
// from the document as it stands the first time a script asks, and again
// whenever the realm has counted a change since. The shell answers from
// its tab instead; both share find_element_box.

#include "bindings/Realm.h"
#include "css/StyleResolver.h"
#include "css/Stylesheets.h"
#include "layout/Layout.h"
#include "text/FontManager.h"

#include <cstdint>
#include <functional>
#include <span>
#include <unordered_map>
#include <optional>
#include <string>

namespace sashfold::bindings {

// The border box of an element in a laid-out tree: its own fragment, else
// the union of the boxes of its text runs (an inline element); nullopt
// when it has neither (display: none, or not laid out) and for a
// display: contents element, which has no box whatever its runs say.
// The boxes of several elements found in one walk of the fragments, as
// find_element_box finds each; an element with none is left out.
std::unordered_map<dom::Element const*, LayoutBox> find_element_boxes(layout::Fragment const& root,
    std::span<dom::Element const* const> elements, css::StyleMap const& styles);
std::optional<LayoutBox> find_element_box(layout::Fragment const& root, dom::Element const& element,
    css::StyleMap const& styles);
// The border box of an element's ::before (or ::after) as laid out: the
// fragment drawn in that generated style. nullopt when the element has no
// such box, and for an inline one, which has no box of its own to measure
// (CSSOM §9: its width and height answer their computed values).
std::optional<LayoutBox> find_generated_box(layout::Fragment const& root, dom::Element const& element,
    css::StyleMap const& styles, std::string_view pseudo);
// The boxes of the part of a Text node's data from `from` to `to` (UTF-16
// code units) as laid out: one for each run that draws some of it, as wide
// as that part of the run, as tall as its font's ascent and descent — what
// Range.getClientRects() gives for text.
// The place in a laid-out page's text nearest a point of it (LayoutOracle::caret_at).
std::optional<std::pair<dom::Node*, std::uint32_t>> find_caret(layout::Fragment const& root, float x, float y, dom::Node const* within = nullptr);
std::vector<LayoutBox> find_text_boxes(layout::Fragment const& root, dom::Node const& text, std::uint32_t from, std::uint32_t to);
// The element's own fragment in a laid-out tree, or null.
layout::Fragment const* find_element_fragment(layout::Fragment const& root, dom::Element const& element);
// What element_scroll answers for a box (in its own px): a box that scrolls,
// where it stands among `offsets` and its scroll range; any other, how far
// its descendants reach past its padding box.
ElementScroll scroll_of_box(layout::Fragment const& box, layout::ScrollOffsets const* offsets);

// What each object and embed of the realm's document represents, as the realm
// has decided it so far, for layout and for the pictures an object or an embed
// shows. An element the realm has not decided yet is left out.
layout::EmbeddedStates embedded_states(Realm& realm);

class LayoutOracle {
public:
    // `fetch` fetches the document's stylesheets and `font_fetch` its fonts,
    // each under the page's say on that kind of request; with no font
    // fetcher given the fonts come the way the sheets do.
    LayoutOracle(dom::Document& document, net::Url const& base, css::SheetFetcher fetch, css::MediaContext media,
        css::SheetFetcher font_fetch = {});
    // The realm whose mutation count says when the answers are stale.
    void set_realm(Realm* realm) { m_realm = realm; }
    // The document's Content Security Policy, whose say on inline styles
    // the answers here honour as the render does.
    void set_policy(net::ContentSecurityPolicy* policy) { m_policy = policy; }
    // Puts layout_box, computed_style and with_fonts on the hooks, answering
    // from here.
    void install(HostHooks& hooks);
    // A frame's answers (Realm.cpp). Its window goes on to another document;
    // its viewport is its container's box, which the page may resize; and the
    // fonts the process lays out with are the page's, put back after each
    // layout here rather than left as this document's.
    void retarget(dom::Document& document, net::Url const& base);
    void set_viewport(float width, float height);
    css::MediaContext const& media() const { return m_media; }
    void keep_page_fonts(bool keep) { m_keep_page_fonts = keep; }

    std::optional<LayoutBox> box(dom::Element const& element);
    std::vector<LayoutBox> text_boxes(dom::Node const& text, std::uint32_t from, std::uint32_t to);
    css::ComputedStyle const* style(dom::Element const& element);
    // One of its pseudo-elements' (css::resolve_pseudo_style).
    std::optional<css::ComputedStyle> pseudo_style(dom::Element const& element, std::string_view pseudo);
    std::optional<LayoutBox> pseudo_box(dom::Element const& element, std::string_view pseudo);
    // The element uppermost at a page point (elementFromPoint).
    dom::Element const* element_at(float x, float y);
    // The place in the document's text nearest a point of the viewport, as
    // a press there puts the caret: in the run under it, else at the near
    // end of the nearest run on its line, else at the end of the last line
    // above. `within`: only the text inside that element counts. Nothing
    // when no text is laid out there.
    std::optional<std::pair<dom::Node*, std::uint32_t>> caret_at(float x, float y, dom::Node const* within = nullptr);
    // A box that scrolls, as a script moves it: the offsets are kept here,
    // held within the box's reach as laid out now.
    std::optional<ElementScroll> element_scroll(dom::Element const& element);
    void scroll_element(dom::Element const& element, float x, float y);
    // Where the scripts have left every box they moved: what a host that
    // draws the page once the scripts are done puts on its own layout.
    layout::ScrollOffsets const& scrolls() const { return m_scrolls; }
    // How many boxes its layouts hold for the next one (a test's).
    std::size_t kept_boxes() const { return m_layout_cache.boxes(); }
    // The document's own scroll, as a script moves it (window.scrollTo and
    // the like): held within what the page as laid out now
    // can reach. What is fixed stays with the viewport and what sticks is
    // stuck again where the viewport then stands, so a script that
    // measures either after scrolling measures what a window would show.
    layout::ScrollOffset page_scroll();
    void scroll_page(float x, float y);
    // Brings styles and layout up to date with the tree.
    void ensure();
    // Reads the document's sheets again if the elements carrying them
    // changed, which posts the load or error event of each stylesheet link
    // and style element newly heard of (HTML §4.2.6, §4.6.7); true when
    // any was posted. A host with no window of its own calls this between
    // tasks: a page may be waiting on one of those events and ask for no
    // style or box meanwhile.
    bool announce_sheets();
    // Runs `use` with the document's own fonts in the process's font
    // manager, put back afterwards as a layout here does.
    void with_fonts(std::function<void()> const& use);

private:
    // The sheets, and the fonts they bring, parsed again when the elements
    // carrying them have changed.
    void sheets_up_to_date();
    // Which sheet each stylesheet link and style element was last heard
    // of with: its load or error event is posted when that changes.
    std::unordered_map<dom::Element const*, std::string> m_sheets_heard;
    bool m_sheets_announced = false;
    dom::Document* m_document;
    net::Url m_base;
    bool m_keep_page_fonts = false;
    css::SheetFetcher m_fetch;
    css::SheetFetcher m_font_fetch;
    css::MediaContext m_media;
    Realm* m_realm = nullptr;
    net::ContentSecurityPolicy* m_policy = nullptr;
    bool m_computed = false;
    // A scroll moved something the layout placed boxes by
    // (layout::LayoutResult::scroll_placed): it is laid out again.
    bool m_scroll_stale = false;
    std::uint64_t m_mutations = 0;
    // The realm's count of style-only changes (its animations') at the same
    // time: what tells a frame's animation step from a change to the tree.
    std::uint64_t m_style_mutations = 0;
    // The boxes its layouts keep from one to the next (layout::LayoutCache).
    layout::LayoutCache m_layout_cache;
    // The sheets parsed and compiled once per set of stylesheet elements:
    // a script that reads a box after every write to the tree must not
    // pay for a re-parse each time, only for the cascade and the layout.
    std::string m_sheet_signature;
    std::optional<css::StyleSet> m_style_set;
    std::vector<text::PageFont> m_fonts; // the document's own, from its sheets
    // Each of them fetched when a layout here first needs it, through the
    // fetcher above for as long as this lives.
    css::FontsOnDemand m_fonts_on_demand;
    css::StyleMap m_styles;
    css::StyleRecord m_style_record; // what the next update needs to compute only what changed
    layout::LayoutResult m_layout;
    layout::ScrollOffsets m_scrolls;
    layout::ScrollOffsets m_scrolls_applied; // what of them is on `m_layout`
    layout::ScrollOffset m_page_scroll; // as last asked for
    layout::ScrollOffset m_page_applied; // what `m_layout` carries of it
    // Puts the page's scroll on `m_layout`, held within its reach.
    void settle_page_scroll();
};

}
