#include "ui/PageImages.h"

#include "paint/PictureColor.h"
#include "css/ShapeOutside.h"

#include "ui/PdfViewer.h"

#include "core/Bmp.h"
#include "core/Gif.h"
#include "core/Jpeg.h"
#include "core/Webp.h"
#include "core/Png.h"
#include "dom/Dom.h"
#include "html/DocumentBase.h"
#include "svg/Svg.h"
#include "ui/SourceSet.h"

#include <map>
#include <string>

namespace sashfold::ui {

namespace {

constexpr std::size_t max_background_images = 64;
// (A file's size: an animated picture of some length is tens of megabytes,
// and what a picture may cost once decoded is bounded apart from this, by
// its pixels and by the page's budget below.)
constexpr std::size_t max_image_bytes = 64u * 1024u * 1024u;
// A PDF viewer's page picture comes uncompressed from the browser itself,
// up to the viewer's 2^24 pixels.
constexpr std::size_t max_pdf_page_bytes = 72u * 1024u * 1024u;
// What a page's decoded pictures may come to; past it the rest are left to
// their alt text rather than the machine's memory.
constexpr std::size_t max_page_decoded_bytes = 256u * 1024u * 1024u;

// A fetched picture's bitmap: the one decoded from these bytes on a
// loader's thread when there is one, else decoded here.
std::shared_ptr<Bitmap const> decode_fetched(std::vector<std::uint8_t> const& bytes, std::string const& key,
    PictureDecodes const* decodes, float* density)
{
    if (decodes) {
        if (std::optional<PictureDecodes::Decoded> found = decodes->find(key, bytes)) {
            if (density)
                *density = 1;
            return std::move(found->image);
        }
    }
    if (std::optional<Bitmap> decoded = decode_image_bytes(bytes, 0, density))
        return std::make_shared<Bitmap const>(std::move(*decoded));
    return nullptr;
}

// The bytes as a picture that moves, entered under its address; null when
// they are a still picture, or nobody plays them.
MovingPicture* take_moving(MovingPictures* moving, std::string const& key, std::vector<std::uint8_t> const& bytes)
{
    if (!moving)
        return nullptr;
    // Playing already — an element shows it and now a style names it, or
    // the other way about: the one picture, at the frame it has come to.
    if (auto const playing = moving->find(key); playing != moving->end())
        return &playing->second;
    if (!AnimatedImage::may_move(bytes))
        return nullptr;
    std::optional<AnimatedImage> opened = AnimatedImage::open(bytes);
    if (!opened)
        return nullptr;
    MovingPicture entry { std::make_shared<PlayingPicture>(std::move(*opened)), nullptr };
    entry.shown = entry.playing->frame();
    return &moving->insert_or_assign(key, std::move(entry)).first->second;
}

struct Collector {
    net::Url const* base;
    css::MediaContext const& media;
    ImageFetcher const& fetch;
    layout::ImageMap& out;
    layout::EmbeddedStates const* embedded;
    ImagePass const& pass;
    std::map<std::string, std::shared_ptr<Bitmap const>> by_url; // one fetch per URL
    std::map<std::string, float> by_url_density; // the factor an SVG was drawn at
    std::size_t fetched = 0;
    std::size_t decoded_bytes = 0;
    net::Url const* page = nullptr; // the document's own URL: its origin

    void visit(dom::Node const& node)
    {
        if (node.is_element()) {
            auto const& element = static_cast<dom::Element const&>(node);
            if (element.is_html("img"))
                consider(element);
            else if (element.is_svg("image"))
                consider_svg_image(element);
            else if (element.is_html("object") || element.is_html("embed"))
                consider_embedded(element);
            else if (element.is_html("video"))
                consider_poster(element);
            // The pictures of a shadow tree are the page's too.
            if (dom::ShadowRoot const* const shadow = element.shadow_root())
                visit(*shadow);
        }
        for (dom::Node const* child : node.children())
            visit(*child);
    }

    void consider(dom::Element const& element)
    {
        // The source the standard's selection names for this viewport: a
        // <picture> parent's applicable <source>, else srcset and src.
        std::optional<ImageSource> const source = select_image_source(element, base, media);
        if (!source)
            return;
        take(element, source->url, source->density);
    }

    // The picture an <image> inside an inline <svg> names by its href (or
    // the older xlink:href): fetched with the page's pictures and handed to
    // the SVG renderer by its element. One written as a `data:` URL is the
    // renderer's own to decode.
    void consider_svg_image(dom::Element const& element)
    {
        for (dom::Attr const& attribute : element.attributes()) {
            if (attribute.local_name != "href" || attribute.value.empty() || attribute.value.starts_with("data:"))
                continue;
            if (std::optional<net::Url> const url = net::parse_url(attribute.value, base))
                take(element, *url, 1);
            return;
        }
    }

    // An object's or an embed's picture: what its data or its src names, once
    // the realm of its document has decided that it shows that as an image.
    void consider_embedded(dom::Element const& element)
    {
        // A page with no realm decided nothing: what is named is asked for,
        // and is the element's picture when it reads as one.
        if (embedded) {
            auto const state = embedded->find(&element);
            if (state == embedded->end() || state->second != layout::Embedded::Image)
                return;
        }
        dom::Attr const* const given = element.find_attribute(element.is_html("object") ? "data" : "src");
        if (!given || given->value.empty())
            return;
        if (std::optional<net::Url> const url = net::parse_url(given->value, base))
            take(element, *url, 1);
    }

    // A video's poster (HTML §4.8.8): the picture shown in its place until
    // it has a frame of its own to show.
    void consider_poster(dom::Element const& element)
    {
        dom::Attr const* const given = element.find_attribute("poster");
        if (!given || given->value.empty())
            return;
        if (std::optional<net::Url> const url = net::parse_url(given->value, base)) {
            take(element, *url, 1);
            if (auto const taken = out.find(&element); taken != out.end())
                taken->second.poster = true;
        }
    }

    void take(dom::Element const& element, net::Url const& url, float source_density)
    {
        if (pass.known && pass.known->contains(&element))
            return; // had already, or tried already
        std::string const key = url.serialize(true);
        // A picture's density to the layout is its pixels per device px:
        // the source's pixels per CSS px, over the device's scale.
        float const scale = media.device_scale > 0 ? media.device_scale : 1.0f;
        // Another origin's picture (a data: or blob: URL is the page's own).
        bool const foreign = page && url.scheme != "data" && url.scheme != "blob"
            && (url.scheme != page->scheme || url.host != page->host || url.port != page->port);
        if (auto const it = by_url.find(key); it != by_url.end()) {
            out.emplace(&element, layout::PageImage { it->second, source_density * by_url_density[key] / scale, foreign });
            return;
        }
        // A picture that moves and is playing already: the frame it shows.
        if (pass.moving) {
            if (auto const playing = pass.moving->find(key); playing != pass.moving->end()) {
                by_url.emplace(key, playing->second.shown);
                by_url_density[key] = 1;
                out.emplace(&element, layout::PageImage { playing->second.shown, source_density / scale, foreign });
                return;
            }
        }
        if (pass.budget > 0 && fetched >= pass.budget) {
            if (pass.more)
                *pass.more = true; // left for a later pass
            return;
        }
        if (pass.arrived && !pass.arrived(url)) {
            if (pass.more)
                *pass.more = true; // on its way: taken by the pass after it has come
            return;
        }
        std::shared_ptr<Bitmap const> image;
        float drawn_at = 1; // an SVG drawn larger than its size reports the factor
        if (fetch && decoded_bytes < max_page_decoded_bytes) {
            ++fetched;
            if (std::optional<std::vector<std::uint8_t>> bytes = fetch(url);
                bytes && bytes->size() <= (url.scheme == k_pdf_scheme ? max_pdf_page_bytes : max_image_bytes)) {
                if (MovingPicture const* const playing = take_moving(pass.moving, key, *bytes))
                    image = playing->shown;
                else
                    image = decode_fetched(*bytes, key, pass.decodes, &drawn_at);
                if (image)
                    decoded_bytes += static_cast<std::size_t>(image->width()) * static_cast<std::size_t>(image->height()) * 4u;
            }
        }
        by_url.emplace(key, image);
        by_url_density[key] = drawn_at;
        // Entered either way: a picture that could not be had is known as
        // one, and no pass asks for it again.
        out.emplace(&element, layout::PageImage { std::move(image), source_density * drawn_at / scale, foreign });
    }
};

} // namespace

Bitmap frame_of(AnimatedImage const& animation)
{
    Bitmap frame = animation.canvas();
    // The file's color profile is its frames' too (a GIF has none).
    if (!looks_like_gif(animation.bytes()))
        apply_embedded_color(frame, animation.bytes());
    return frame;
}

PlayingPicture::PlayingPicture(AnimatedImage animation)
    : m_animation(std::move(animation))
    , m_width(m_animation.width())
    , m_height(m_animation.height())
    , m_always_opaque(m_animation.always_opaque())
{
    take_frame_locked();
}

// The canvas as it stands becomes the frame shown: a picture of its own,
// numbered one on.
void PlayingPicture::take_frame_locked()
{
    auto shown = std::make_shared<media::ShownPicture>();
    shown->serial = m_shown ? m_shown->serial + 1 : 1;
    shown->width = m_width;
    shown->height = m_height;
    shown->bitmap = frame_of(m_animation);
    shown->bitmap.natural.see_through = !m_always_opaque;
    m_shown = std::move(shown);
}

std::shared_ptr<Bitmap const> PlayingPicture::frame() const
{
    std::lock_guard const lock(m_mutex);
    return std::shared_ptr<Bitmap const>(m_shown, &m_shown->bitmap);
}

bool PlayingPicture::finished() const
{
    std::lock_guard const lock(m_mutex);
    return m_animation.finished();
}

void PlayingPicture::count_into(std::shared_ptr<std::atomic<std::uint64_t>> counter)
{
    std::lock_guard const lock(m_mutex);
    m_counter = std::move(counter);
}

bool PlayingPicture::step_locked(double now)
{
    if (m_animation.finished())
        return false;
    // While the host says nobody is looking the clock stands: it starts
    // again at the first look after.
    if (m_gate && !m_gate->load()) {
        m_next_at = -1;
        return false;
    }
    if (m_next_at < 0) {
        m_next_at = now + m_animation.delay_ms(); // its clock starts when it is seen
        return false;
    }
    if (now < m_next_at)
        return false;
    int steps = 0;
    while (now >= m_next_at && steps < 8 && m_animation.advance()) {
        m_next_at += m_animation.delay_ms();
        ++steps;
    }
    if (now >= m_next_at)
        m_next_at = now + m_animation.delay_ms();
    if (steps == 0)
        return false;
    take_frame_locked();
    if (m_counter)
        ++*m_counter;
    return true;
}

bool PlayingPicture::step(double now)
{
    std::lock_guard const lock(m_mutex);
    return !m_clock && step_locked(now);
}

void PlayingPicture::pause()
{
    std::lock_guard const lock(m_mutex);
    m_next_at = -1;
}

std::optional<double> PlayingPicture::due_at() const
{
    std::lock_guard const lock(m_mutex);
    if (m_clock || m_next_at < 0 || m_animation.finished())
        return std::nullopt;
    return m_next_at;
}

void PlayingPicture::watch(std::shared_ptr<std::atomic<bool> const> gate)
{
    std::lock_guard const lock(m_mutex);
    m_gate = std::move(gate);
}

void PlayingPicture::play_apart(std::function<double()> clock, bool seen)
{
    std::function<void()> waker;
    {
        std::lock_guard const lock(m_mutex);
        bool const was_apart = static_cast<bool>(m_clock);
        bool const apart = static_cast<bool>(clock);
        if (was_apart == apart && m_seen == (apart && seen))
            return;
        // Another side plays it from here, or it came into sight or went
        // out of it: the frame it has is shown for its whole time again.
        m_clock = std::move(clock);
        m_seen = apart && seen;
        m_next_at = -1;
        waker = m_waker;
    }
    if (waker)
        waker(); // whoever shows it apart looks again
}

bool PlayingPicture::plays_apart() const
{
    std::lock_guard const lock(m_mutex);
    return static_cast<bool>(m_clock);
}

std::shared_ptr<media::ShownPicture const> PlayingPicture::show()
{
    std::lock_guard const lock(m_mutex);
    // (The clock is read before the host is asked: a clock that jumps
    // after the host said nobody is looking is then never played by.)
    if (m_clock && m_seen)
        step_locked(m_clock());
    return m_shown;
}

std::optional<std::chrono::nanoseconds> PlayingPicture::next_picture_in() const
{
    std::lock_guard const lock(m_mutex);
    if (!m_clock || !m_seen || m_animation.finished() || (m_gate && !m_gate->load()))
        return std::nullopt;
    // (Before its first look the clock has not started: looked at at once.)
    double const wait_ms = m_next_at < 0 ? 0.0 : std::max(0.0, m_next_at - m_clock());
    return std::chrono::nanoseconds(static_cast<std::int64_t>(wait_ms * 1'000'000.0));
}

void PlayingPicture::set_waker(std::function<void()> waker)
{
    std::lock_guard const lock(m_mutex);
    m_waker = std::move(waker);
}

std::string PlayingPicture::standing() const
{
    std::lock_guard const lock(m_mutex);
    return "a moving picture " + std::to_string(m_width) + "x" + std::to_string(m_height) + ", frame " + std::to_string(m_animation.frame_index())
        + " of " + std::to_string(m_animation.frame_count()) + (m_seen ? "" : ", not seen");
}

std::optional<Bitmap> decode_image_bytes(std::vector<std::uint8_t> const& bytes, int icon_size, float* density)
{
    if (density)
        *density = 1;
    // The bytes say what they are; the transport's claim does not. A
    // picture whose file embeds a color profile is shown by it.
    auto const by_its_profile = [&bytes](std::optional<Bitmap> decoded) {
        if (decoded)
            apply_embedded_color(*decoded, bytes);
        return decoded;
    };
    if (looks_like_png(bytes))
        return by_its_profile(decode_png(bytes));
    if (looks_like_gif(bytes))
        return decode_gif(bytes);
    if (looks_like_jpeg(bytes))
        return by_its_profile(decode_jpeg(bytes));
    if (looks_like_webp(bytes))
        return by_its_profile(decode_webp(bytes));
    if (looks_like_bmp(bytes))
        return decode_bmp(bytes);
    if (looks_like_ico(bytes))
        return decode_ico(bytes, icon_size);
    // A vector picture: drawn at its own size — or, for a page's picture,
    // larger, with the factor reported as its density — and scaled like
    // any other from there.
    if (svg::looks_like_svg(bytes))
        return svg::decode_svg(bytes, 16u << 20, density);
    return std::nullopt;
}

layout::ImageMap collect_images(dom::Document const& document, net::Url const* base,
    ImageFetcher const& fetch, css::MediaContext const& media, layout::EmbeddedStates const* embedded, ImagePass const& pass)
{
    layout::ImageMap images;
    // `base` is the document's own URL; a picture is named against the
    // document base URL, which a base element moves (HTML §2.4.3).
    std::optional<net::Url> const named_against
        = base ? std::optional<net::Url>(html::document_base_url(document, *base)) : std::nullopt;
    Collector collector { named_against ? &*named_against : nullptr, media, fetch, images, embedded, pass, {}, {}, 0, 0 };
    collector.page = base;
    collector.visit(document);
    return images;
}

layout::BackgroundImages collect_background_images(css::StyleMap const& styles, ImageFetcher const& fetch,
    layout::BackgroundImages const* known, PictureDecodes const* decodes, net::Url const* page,
    std::vector<dom::Element const*> const* only, MovingPictures* moving)
{
    layout::BackgroundImages out;
    std::size_t fetched = 0;
    auto const take = [&](css::BackgroundImage const& image) {
        if (image.url.empty() || image.url.starts_with('#') || out.contains(image.url)
            || (known && known->contains(image.url)))
            return;
        std::shared_ptr<Bitmap const> bitmap;
        std::optional<net::Url> const url = net::parse_url(image.url);
        if (url && fetched < max_background_images && fetch) {
            ++fetched;
            if (std::optional<std::vector<std::uint8_t>> bytes = fetch(*url);
                bytes && bytes->size() <= max_image_bytes) {
                // A vector picture is drawn larger than its own size, for the
                // detail a box showing it bigger owes it; the bitmap carries
                // that density, and the painter sizes by it.
                float density = 1;
                if (url->fragment && !url->fragment->empty() && svg::looks_like_svg(*bytes)) {
                    // An SVG picture named with a fragment is framed by the
                    // <view> it names (SVG 2 §8.3).
                    if (std::optional<Bitmap> framed = svg::decode_svg(*bytes, 16u << 20, &density, *url->fragment))
                        bitmap = std::make_shared<Bitmap const>(std::move(*framed));
                } else if (MovingPicture const* const playing = take_moving(moving, image.url, *bytes)) {
                    bitmap = playing->shown;
                } else {
                    bitmap = decode_fetched(*bytes, url->serialize(true), decodes, &density);
                }
            }
        }
        // Another origin's picture: turned for good (the turn is no longer
        // on record, so nothing takes it back).
        if (bitmap && bitmap->natural.orientation > 1 && page && url->scheme != "data" && url->scheme != "blob"
            && (url->scheme != page->scheme || url->host != page->host || url->port != page->port)) {
            Bitmap turned = *bitmap;
            turned.natural.orientation = 1;
            bitmap = std::make_shared<Bitmap const>(std::move(turned));
        }
        out.emplace(image.url, std::move(bitmap));
    };
    // Background pictures and mask pictures alike (css-masking-1 §6.2: a
    // mask image is fetched as a background image is).
    auto const consider = [&](css::ComputedStyle const& style) {
        if (style.background_images) {
            for (css::BackgroundImage const& image : *style.background_images)
                take(image);
        }
        if (style.border_image)
            take(style.border_image->source);
        if (style.shape_outside)
            take(style.shape_outside->image);
        if (style.mask) {
            for (css::BackgroundImage const& image : style.mask->images)
                take(image);
        }
        // A list item's marker picture (css-lists-3 §3.1), fetched as a
        // background is.
        if (style.list_style_image && style.display == css::Display::ListItem)
            take(*style.list_style_image);
    };
    auto const consider_all = [&](css::ComputedStyle const& style) {
        consider(style);
        if (style.generated) {
            if (style.generated->before)
                consider(style.generated->before->style);
            if (style.generated->after)
                consider(style.generated->after->style);
        }
    };
    if (only) {
        for (dom::Element const* const element : *only) {
            if (auto const found = styles.find(element); found != styles.end())
                consider_all(found->second);
        }
        return out;
    }
    for (auto const& [element, style] : styles)
        consider_all(style);
    return out;
}

}
