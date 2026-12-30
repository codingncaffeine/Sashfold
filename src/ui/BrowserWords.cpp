#include "ui/BrowserImpl.h"

namespace sashfold::ui {

namespace shell_parts {

std::vector<std::string>& chrome_font_families()
{
    static std::vector<std::string> families;
    return families;
}

std::mutex& chrome_font_mutex()
{
    static std::mutex mutex;
    return mutex;
}

void set_chrome_font_family(std::string_view list)
{
    std::lock_guard<std::mutex> const lock(chrome_font_mutex());
    std::vector<std::string>& families = chrome_font_families();
    families.clear();
    std::size_t at = 0;
    while (at <= list.size()) {
        std::size_t const comma = std::min(list.find(',', at), list.size());
        std::string_view name = list.substr(at, comma - at);
        while (!name.empty() && (name.front() == ' ' || name.front() == '"' || name.front() == '\''))
            name.remove_prefix(1);
        while (!name.empty() && (name.back() == ' ' || name.back() == '"' || name.back() == '\''))
            name.remove_suffix(1);
        if (!name.empty())
            families.emplace_back(name);
        at = comma + 1;
    }
}

text::FontStack const& chrome_fonts(bool bold)
{
    text::FontRequest request;
    {
        std::lock_guard<std::mutex> const lock(chrome_font_mutex());
        request.families = chrome_font_families();
    }
    if (request.families.empty())
        request.families = { "system-ui", "sans-serif" };
    request.weight = bold ? 700 : 400;
    request.page_fonts = false;
    return text::FontManager::instance().resolve(request);
}

float text_width(std::u32string_view text, float size)
{
    text::FontStack const& fonts = chrome_fonts();
    struct Measured {
        text::FontStack const* fonts = nullptr;
        float size = 0;
        std::u32string text;
        float width = 0;
    };
    thread_local std::array<Measured, 64> remembered;
    Measured& kept = remembered[std::hash<std::u32string_view> {}(text) % remembered.size()];
    if (kept.fonts == &fonts && kept.size == size && kept.text == text)
        return kept.width;
    float const width = fonts.measure(text, size);
    kept.fonts = &fonts;
    kept.size = size;
    kept.text.assign(text);
    kept.width = width;
    return width;
}

float text_width_to(std::u32string_view text, std::size_t count, float size)
{
    return text_width(text.substr(0, std::min(count, text.size())), size);
}

text::FaceMetrics run_metrics(layout::TextRun const& run)
{
    float const size = run.style->font_size;
    if (run.fonts)
        return run.fonts->primary().metrics(size);
    return text::FaceMetrics { size * font_ascent_ratio, size * font_descent_ratio, 0 };
}

float prefix_width(layout::TextRun const& run, std::size_t count)
{
    std::u32string_view const text(run.text);
    std::u32string_view const prefix = text.substr(0, std::min(count, text.size()));
    float const size = run.style->font_size;
    // A run set in more than the built-in face: where its character `count`
    // begins as shaped and drawn (a cluster's room shared out among its
    // characters), the spacing in it.
    if (run.fonts && (run.shaped || !run.fonts->builtin_alone()))
        return layout::run_character_stops(run)[prefix.size()];
    // A run with no faces of its own is the built-in face's, not the chrome's.
    float width = run.fonts ? run.fonts->measure(prefix, size) : text::SashfoldMono::measure(prefix, size);
    // And the spacing the layout and the painter step after each letter and
    // word separator: a find band or a selection covers the drawn letters.
    css::ComputedStyle const& style = *run.style;
    if (style.letter_spacing != 0 || style.word_spacing != 0) {
        width += style.letter_spacing * static_cast<float>(prefix.size());
        if (style.word_spacing != 0)
            width += style.word_spacing * static_cast<float>(std::count(prefix.begin(), prefix.end(), U' '));
    }
    return width;
}

void draw_text(Bitmap& target, std::u32string_view text, float x, float baseline, float size,
    Color color, bool bold)
{
    text::FontStack const& fonts = chrome_fonts(bold);
    text::TextShaping shaping;
    shaping.size = size;
    shaping.paragraph = true;
    std::shared_ptr<text::ShapedText const> const shaped = fonts.shape(text, shaping);
    for (text::PlacedGlyph const& glyph : shaped->glyphs) {
        glyph.face->draw_glyph(target, glyph.glyph, x + glyph.x_offset, baseline + glyph.y_offset, size, color,
            bold && !glyph.face->is_bold(), false);
        x += glyph.advance;
        x += glyph.word_space;
    }
}

float centered_baseline(Rect const& rect, float size)
{
    text::FaceMetrics const metrics = chrome_fonts().primary().metrics(size);
    return static_cast<float>(rect.y)
        + (static_cast<float>(rect.height) - metrics.ascent - metrics.descent) / 2.0f + metrics.ascent;
}

std::u32string ellipsize(std::u32string text, float max_width, float size)
{
    if (max_width <= 0)
        return {};
    if (text_width(text, size) <= max_width)
        return text;
    float const room = max_width - text_width(std::u32string_view(&glyph_ellipsis, 1), size);
    if (room < 0)
        return {};
    // The longest beginning that leaves the ellipsis its room.
    std::size_t low = 0;
    std::size_t high = text.size();
    while (low < high) {
        std::size_t const middle = (low + high + 1) / 2;
        if (text_width_to(text, middle, size) <= room)
            low = middle;
        else
            high = middle - 1;
    }
    text.resize(low);
    text.push_back(glyph_ellipsis);
    return text;
}

std::string collapse_whitespace(std::string_view text)
{
    std::string out;
    bool pending_space = false;
    for (char const c : text) {
        bool const space = c == ' ' || c == '\t' || c == '\n' || c == '\r' || c == '\f';
        if (space) {
            pending_space = !out.empty();
            continue;
        }
        if (pending_space) {
            out += ' ';
            pending_space = false;
        }
        out += c;
    }
    return out;
}

std::string find_title(dom::Node const& node)
{
    if (node.is_element()) {
        auto const& element = static_cast<dom::Element const&>(node);
        if (element.is_html("title")) {
            std::string text;
            for (dom::Node const* child : element.children()) {
                if (child->is_text())
                    text += static_cast<dom::Text const*>(child)->data;
            }
            return collapse_whitespace(text);
        }
    }
    for (dom::Node const* child : node.children()) {
        std::string const title = find_title(*child);
        if (!title.empty())
            return title;
    }
    return {};
}

std::string find_icon_href(dom::Node const& node)
{
    std::string found;
    if (node.is_element()) {
        auto const& element = static_cast<dom::Element const&>(node);
        if (element.is_html("link")) {
            dom::Attr const* const rel = element.find_attribute("rel");
            dom::Attr const* const href = element.find_attribute("href");
            if (rel != nullptr && href != nullptr && !href->value.empty()) {
                std::string token;
                bool is_icon = false;
                for (char const c : rel->value + " ") {
                    if (c == ' ' || c == '\t' || c == '\n' || c == '\r' || c == '\f') {
                        if (ascii_ci_equals(token, "icon"))
                            is_icon = true;
                        token.clear();
                    } else {
                        token += c;
                    }
                }
                if (is_icon)
                    return href->value;
            }
        }
    }
    for (dom::Node const* child : node.children()) {
        std::string const href = find_icon_href(*child);
        if (!href.empty())
            found = href;
    }
    return found;
}

dom::Element const* find_anchor_target(dom::Node const& node, std::string_view id)
{
    if (node.is_element()) {
        auto const& element = static_cast<dom::Element const&>(node);
        if (dom::Attr const* const attribute = element.find_attribute("id");
            attribute && attribute->value == id)
            return &element;
        if (element.is_html("a")) {
            if (dom::Attr const* const name = element.find_attribute("name");
                name && name->value == id)
                return &element;
        }
    }
    for (dom::Node const* child : node.children()) {
        if (dom::Element const* const found = find_anchor_target(*child, id))
            return found;
    }
    return nullptr;
}

bool starts_with_ci(std::string_view text, std::string_view prefix)
{
    return text.size() >= prefix.size() && ascii_ci_equals(text.substr(0, prefix.size()), prefix);
}

bool is_web_scheme(std::string const& scheme)
{
    return scheme == "http" || scheme == "https";
}

bool is_navigable_scheme(std::string const& scheme)
{
    return is_web_scheme(scheme) || scheme == "file" || scheme == "data" || scheme == "about"
        || scheme == "view-source" || scheme == "reader" || scheme == "chrome-extension" || scheme == "moz-extension";
}

std::string referrer_for(net::Url const* from, net::Url const& to)
{
    return default_referrer(from, to);
}

std::size_t previous_code_point(std::string const& text, std::size_t at)
{
    if (at == 0)
        return 0;
    --at;
    while (at > 0 && (static_cast<unsigned char>(text[at]) & 0xC0) == 0x80)
        --at;
    return at;
}

std::size_t next_code_point(std::string const& text, std::size_t at)
{
    if (at >= text.size())
        return text.size();
    ++at;
    while (at < text.size() && (static_cast<unsigned char>(text[at]) & 0xC0) == 0x80)
        ++at;
    return at;
}

bool same_url(std::optional<net::Url> const& a, std::optional<net::Url> const& b)
{
    if (!a || !b)
        return !a && !b;
    return a->serialize() == b->serialize();
}

std::string host_of(net::Url const& url)
{
    return url.has_host() && !url.host.empty() ? url.serialize_host() : url.serialize();
}

bool is_about_blank(net::Url const& url)
{
    return url.scheme == "about" && url.serialize_path() == "blank";
}

bool is_about_newtab(net::Url const& url)
{
    return url.scheme == "about" && url.serialize_path() == "newtab";
}

Color mix(Color a, Color b, float amount)
{
    auto const channel = [amount](std::uint8_t x, std::uint8_t y) {
        return static_cast<std::uint8_t>(std::lround(x + (static_cast<float>(y) - x) * amount));
    };
    return Color::rgb(channel(a.r, b.r), channel(a.g, b.g), channel(a.b, b.b));
}

WallTime local_now()
{
    std::time_t const now = std::time(nullptr);
    std::tm local {};
#ifdef _WIN32
    localtime_s(&local, &now);
#else
    localtime_r(&now, &local);
#endif
    return WallTime { local.tm_year + 1900, local.tm_mon + 1, local.tm_mday, local.tm_wday, local.tm_hour,
        local.tm_min, local.tm_sec };
}

WallTime local_of(std::int64_t moment)
{
    std::time_t const at = static_cast<std::time_t>(moment);
    std::tm local {};
#ifdef _WIN32
    localtime_s(&local, &at);
#else
    localtime_r(&at, &local);
#endif
    return WallTime { local.tm_year + 1900, local.tm_mon + 1, local.tm_mday, local.tm_wday, local.tm_hour,
        local.tm_min, local.tm_sec };
}

std::string trim(std::string const& text)
{
    std::size_t start = 0;
    while (start < text.size() && (text[start] == ' ' || text[start] == '\t'))
        ++start;
    std::size_t end = text.size();
    while (end > start && (text[end - 1] == ' ' || text[end - 1] == '\t'))
        --end;
    return text.substr(start, end - start);
}

std::string_view bytes_view(std::vector<std::uint8_t> const& bytes)
{
    return std::string_view(reinterpret_cast<char const*>(bytes.data()), bytes.size());
}

}

float chrome_text_width(std::u32string_view text, float size) { return text_width(text, size); }
void chrome_draw_text(Bitmap& target, std::u32string_view text, float x, float baseline, float size, Color color, bool bold)
{
    draw_text(target, text, x, baseline, size, color, bold);
}
float chrome_centered_baseline(Rect const& rect, float size) { return centered_baseline(rect, size); }
std::u32string chrome_ellipsize(std::u32string text, float max_width, float size) { return ellipsize(std::move(text), max_width, size); }

}
