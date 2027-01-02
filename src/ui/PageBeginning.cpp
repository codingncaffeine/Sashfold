#include "ui/PageBeginning.h"

#include "core/Wire.h"
#include "ui/HistoryWire.h"
#include "ui/PdfViewer.h"

#include <algorithm>
#include <cmath>
#include <utility>

namespace sashfold::ui::begin {

namespace {

struct HeaderFields {
    std::string name;
    std::string value;
    template<typename Wire> void fields(Wire& wire) { wire(name, value); }
};

// A PDF in the viewer: its file, and what it is called.
struct Pdf {
    std::vector<std::uint8_t> bytes;
    std::string name;
    template<typename Wire> void fields(Wire& wire) { wire(bytes, name); }
};

// An entry with all of its page that bytes can say. (Its step in the tab's
// history and the PDFs of its frames are had again as the page is shown.)
struct WholeEntry {
    HistoryEntry is;
    template<typename Wire> void fields(Wire& wire)
    {
        wire::BareEntry bare;
        std::vector<HeaderFields> headers;
        std::optional<Pdf> pdf;
        if constexpr (!Wire::reads) {
            bare.is = std::move(is);
            for (net::Header const& one : bare.is.cross_origin_headers)
                headers.push_back({ one.name, one.value });
            if (bare.is.pdf) {
                pdf = Pdf { pdf_bytes_to_save(*bare.is.pdf), bare.is.pdf->file_name };
                bare.is.bytes.clear(); // the viewer's page, made again
            }
        }
        HistoryEntry& of = bare.is;
        wire(bare, of.bytes, of.csp_headers, of.csp_report_only_headers, headers, of.refresh_header, of.sent_by, of.sent_by_opaque, of.referrer);
        wire(of.certificate_token, of.certificate_host, of.certificate_sha256, of.plain_http_token, of.plain_http_url, pdf);
        if constexpr (Wire::reads) {
            if (!wire.good())
                return;
            for (HeaderFields& one : headers)
                of.cross_origin_headers.push_back({ std::move(one.name), std::move(one.value) });
            if (pdf) {
                of.pdf = open_pdf(std::move(pdf->bytes), of.final_url, std::move(pdf->name));
                std::string const viewer = pdf_viewer_page(*of.pdf);
                of.bytes.assign(viewer.begin(), viewer.end());
            }
            is = std::move(of);
        }
    }
};

// An entry that came without its page has the one that was kept for it, and
// else is fetched again when it is shown.
void put_page_back(HistoryEntry& entry, std::vector<asks::GoElsewhere::Kept> const& pages)
{
    if (entry.page == 0 || !entry.bytes.empty() || entry.unloaded)
        return;
    auto const kept = std::find_if(pages.begin(), pages.end(), [&](asks::GoElsewhere::Kept const& one) { return one.page == entry.page; });
    WholeEntry whole;
    if (kept != pages.end()) {
        WireReader reader(kept->entry.data(), kept->entry.size());
        reader(whole);
        if (!reader.whole())
            whole = {};
    }
    if (whole.is.final_url.serialize() != entry.final_url.serialize() || whole.is.bytes.empty()) {
        entry.unloaded = true;
        return;
    }
    whole.is.title = std::move(entry.title);
    whole.is.scroll_y = entry.scroll_y;
    entry = std::move(whole.is);
}

struct PageFields {
    Page& is;
    template<typename Wire> void fields(Wire& wire)
    {
        std::vector<WholeEntry> history;
        std::uint64_t index = is.index;
        if constexpr (!Wire::reads) {
            history.reserve(is.history.size());
            for (HistoryEntry const& entry : is.history)
                history.push_back({ entry });
        }
        wire(is.theme, is.rect, is.scale, is.container, history, index, is.scroll_y, is.icon, is.favicon_key, is.id, is.side, is.panel,
            is.offscreen, is.flow, is.panel_room, is.blank, is.shown);
        wire(is.window_active, is.window_visible, is.video_layers, is.in_layers, is.script_heap_limit, is.downloads_directory,
            is.notifications_available, is.containers, is.caret, is.spelling, is.settings, is.devtools_open, is.devtools_height, is.find_open,
            is.find_query, is.zoom_levels, is.default_zoom, is.session, is.loads_heard, is.loads_begun, is.pages, is.framed);
        if constexpr (Wire::reads) {
            if (!wire.good() || (index != 0 && index >= history.size()) || (is.blank && history.empty()) || !std::isfinite(is.scale) || is.scale <= 0) {
                wire.refuse();
                return;
            }
            is.index = static_cast<std::size_t>(index);
            is.history.reserve(history.size());
            for (WholeEntry& entry : history) {
                is.history.push_back(std::move(entry.is));
                put_page_back(is.history.back(), is.pages);
            }
            is.pages.clear();
        }
    }
};

}

std::vector<std::uint8_t> encode(Page const& page)
{
    WireWriter writer;
    writer(PageFields { const_cast<Page&>(page) }); // (writing changes nothing: WireWriter::put)
    return writer.take();
}

std::vector<std::uint8_t> encode_entry(HistoryEntry const& entry)
{
    WireWriter writer;
    writer(WholeEntry { entry });
    return writer.take();
}

std::vector<std::uint8_t> encode(OwnPages const& own)
{
    WireWriter writer;
    writer(own);
    return writer.take();
}

std::optional<Page> decode_page(std::uint8_t const* bytes, std::size_t size)
{
    std::optional<Page> page { std::in_place };
    WireReader reader(bytes, size);
    PageFields fields { *page };
    reader(fields);
    if (!reader.whole())
        return std::nullopt;
    return page;
}

std::optional<OwnPages> decode_own_pages(std::uint8_t const* bytes, std::size_t size)
{
    std::optional<OwnPages> own { std::in_place };
    WireReader reader(bytes, size);
    reader(*own);
    if (!reader.whole())
        return std::nullopt;
    return own;
}

}
