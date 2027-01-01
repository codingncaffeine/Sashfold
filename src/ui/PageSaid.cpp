#include "ui/PageSaid.h"

#include "core/Wire.h"

#include <algorithm>
#include <cmath>
#include <utility>

namespace sashfold::ui::said {

namespace {

// How far from nothing a place in a page may be said to be, and the most of
// anything there may be: near enough that the window's sums cannot run over.
constexpr int farthest = 1 << 28;
constexpr std::size_t most_entries = 65536;
constexpr std::size_t most_parts = 4096;

bool sane(Rect const& rect)
{
    auto const near = [](int value) { return value >= -farthest && value <= farthest; };
    return near(rect.x) && near(rect.y) && rect.width >= 0 && rect.width <= farthest && rect.height >= 0 && rect.height <= farthest;
}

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

// (As bare() leaves it.)
struct Entry {
    HistoryEntry is;
    template<typename Wire> void fields(Wire& wire)
    {
        Address url { is.url };
        Address final_url { is.final_url };
        wire(url, final_url, is.title, is.content_type, is.status, is.from_cache, is.internal, is.error, is.scroll_y, is.unloaded, is.pushed);
    }
};

struct WhereFields {
    Where& is;
    template<typename Wire> void fields(Wire& wire)
    {
        std::vector<Entry> history;
        std::uint64_t index = is.index;
        if constexpr (!Wire::reads) {
            history.reserve(is.history.size());
            for (HistoryEntry const& entry : is.history)
                history.push_back({ bare(entry) });
        }
        wire(history, index, is.navigating, is.load_address, is.loads_heard, is.loads_begun);
        if constexpr (Wire::reads) {
            // (A tab that has shown nothing yet is at 0 of none.)
            if (!wire.good() || history.size() > most_entries || (index != 0 && index >= history.size())) {
                wire.refuse();
                return;
            }
            is.index = static_cast<std::size_t>(index);
            is.history.clear();
            is.history.reserve(history.size());
            for (Entry& entry : history)
                is.history.push_back(std::move(entry.is));
        }
    }
};

struct Part {
    PickerPart is;
    template<typename Wire> void fields(Wire& wire)
    {
        wire.word(is.kind, PickerPart::Kind::Choice);
        wire(is.group, is.name, is.key, is.value, is.box, is.now, is.most, is.focused, is.chosen, is.disabled);
        if constexpr (Wire::reads) {
            if (!sane(is.box) || !std::isfinite(is.most) || (is.now && !std::isfinite(*is.now)))
                wire.refuse();
        }
    }
};

struct Picker {
    PickerTold is;
    template<typename Wire> void fields(Wire& wire)
    {
        std::vector<Part> parts;
        if constexpr (!Wire::reads) {
            for (PickerPart const& part : is.parts)
                parts.push_back({ part });
        }
        wire(is.name, is.box, parts);
        if constexpr (Wire::reads) {
            if (!sane(is.box) || parts.size() > most_parts)
                wire.refuse();
            is.parts.clear();
            for (Part& part : parts)
                is.parts.push_back(std::move(part.is));
        }
    }
};

struct Message {
    FieldMessage is;
    template<typename Wire> void fields(Wire& wire)
    {
        wire(is.text, is.field);
        if constexpr (Wire::reads) {
            if (!sane(is.field))
                wire.refuse();
        }
    }
};

// (A member more, and its name belongs in the list.)
static_assert(sizeof(Profile) == 32 * 8 && sizeof(Browser::EngineAccount) == 20 * 8);
struct Counted {
    Profile& profile;
    Browser::EngineAccount& account;
    template<typename Wire> void fields(Wire& wire)
    {
        wire(profile.restyles, profile.restyled_elements, profile.whole_restyles, profile.relayouts, profile.layouts_kept, profile.paints,
            profile.header_paints, profile.video_paints, profile.video_paint_ms, profile.picture_frames, profile.painted_pixels,
            profile.sheet_collections, profile.sheet_decodes, profile.fonts_asked, profile.commit_ms, profile.sheets_ms, profile.fonts_ms,
            profile.style_compile_ms, profile.images_ms, profile.restyle_ms, profile.relayout_ms, profile.frames_ms, profile.paint_ms,
            profile.scroll_paint_ms, profile.scroll_strip_paints, profile.plane_probes, profile.plane_paints, profile.paints_with_planes,
            profile.view_band_paints, profile.view_band_reuses, profile.band_sign_ms, profile.last_paint_ms);
        wire(account.engine_ms, account.parse_ms, account.bodies_parsed_late, account.late_parse_ms, account.programs_parsed_ahead,
            account.parse_ahead_ms, account.parse_ahead_wait_ms, account.compile_ms, account.gc_ms, account.gc_longest_ms,
            account.collections, account.live_cells, account.live_bytes, account.functions_compiled, account.blocks_compiled_to_machine,
            account.machine_compile_ms, account.vm_ms, account.natives_ms, account.ic_hits, account.ic_misses);
    }
};

struct SaidFields {
    Said& is;
    template<typename Wire> void fields(Wire& wire)
    {
        WhereFields where { is };
        std::optional<Message> message;
        std::optional<Picker> picker;
        if constexpr (!Wire::reads) {
            if (is.field_message)
                message = Message { *is.field_message };
            if (is.picker)
                picker = Picker { *is.picker };
        }
        Counted counted { is.profile, is.account };
        wire(where, is.status, is.icon, is.favicon_key, is.fullscreen, is.recording.camera, is.recording.microphone, is.recording.display);
        wire(is.modal, is.menu_open, is.find_status);
        wire.word(is.window_request, Browser::WindowRequest::ExitFullscreen);
        wire(is.requests, is.wanted_width, is.wanted_height);
        wire.word(is.cursor, platform::Cursor::ZoomOut);
        wire(is.text_input_area, message, picker, counted, is.loading, is.guards_leaving);
        if constexpr (Wire::reads) {
            if ((is.text_input_area && !sane(*is.text_input_area)) || !sane(Rect { 0, 0, is.wanted_width, is.wanted_height })) {
                wire.refuse();
                return;
            }
            if (message)
                is.field_message = std::move(message->is);
            if (picker)
                is.picker = std::move(picker->is);
        }
    }
};

template<typename Fields, typename Value> std::vector<std::uint8_t> written(Value const& value)
{
    WireWriter writer;
    writer(Fields { const_cast<Value&>(value) }); // (writing changes nothing: WireWriter::put)
    return writer.take();
}

template<typename Fields, typename Value> std::optional<Value> read(std::uint8_t const* bytes, std::size_t size)
{
    std::optional<Value> value { std::in_place };
    WireReader reader(bytes, size);
    Fields fields { *value };
    reader(fields);
    if (!reader.whole())
        return std::nullopt;
    return value;
}

}

HistoryEntry bare(HistoryEntry const& entry)
{
    HistoryEntry bare;
    bare.url = entry.url;
    bare.final_url = entry.final_url;
    bare.title = entry.title;
    bare.content_type = entry.content_type;
    bare.status = entry.status;
    bare.from_cache = entry.from_cache;
    bare.internal = entry.internal;
    bare.error = entry.error;
    bare.scroll_y = entry.scroll_y;
    bare.unloaded = entry.unloaded;
    bare.pushed = entry.pushed;
    return bare;
}

bool Where::operator==(Where const& other) const
{
    return index == other.index && navigating == other.navigating && load_address == other.load_address && loads_heard == other.loads_heard
        && loads_begun == other.loads_begun
        && std::equal(history.begin(), history.end(), other.history.begin(), other.history.end(), [](HistoryEntry const& a, HistoryEntry const& b) {
               return a.title == b.title && a.internal == b.internal && a.error == b.error && a.unloaded == b.unloaded
                   && a.url.serialize() == b.url.serialize() && a.final_url.serialize() == b.final_url.serialize();
           });
}

std::vector<std::uint8_t> encode(Where const& where) { return written<WhereFields>(where); }
std::vector<std::uint8_t> encode(Said const& said) { return written<SaidFields>(said); }
std::optional<Where> decode_where(std::uint8_t const* bytes, std::size_t size) { return read<WhereFields, Where>(bytes, size); }
std::optional<Said> decode_said(std::uint8_t const* bytes, std::size_t size) { return read<SaidFields, Said>(bytes, size); }

}
