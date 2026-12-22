#include "platform/Window.h"

#include "gpu/metal/Compositor.h"
#include "gpu/raster/GpuPagePainter.h"
#include "platform/macos/Objc.h"

// The AppKit window, spoken through the Objective-C runtime: an NSWindow
// whose content view is a class made here at start, its events turned into
// WindowEvents, the loop's sleep a wait on the application's event queue,
// and the frame put together from its layers by the GPU, through Metal
// (gpu/metal/Compositor.h), into the view's layer — or, where the GPU does
// not draw it, handed to the layer as an image (the pixels are ours; Core
// Animation only shows them). AppKit, Core Graphics, Metal and the runtime
// are OS interfaces under the pledge.

#include <mach-o/dyld.h>

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <optional>
#include <string>
#include <utility>
#include <vector>

namespace sashfold::platform {

class WindowAppKit;

namespace {

using namespace objc;

// AppKit's constants, by their values (its headers are Objective-C).
constexpr unsigned long style_titled = 1u << 0;
constexpr unsigned long style_closable = 1u << 1;
constexpr unsigned long style_miniaturizable = 1u << 2;
constexpr unsigned long style_resizable = 1u << 3;
constexpr unsigned long style_fullscreen = 1u << 14;
constexpr unsigned long flag_shift = 1u << 17;
constexpr unsigned long flag_control = 1u << 18;
constexpr unsigned long flag_option = 1u << 19;
constexpr unsigned long flag_command = 1u << 20;
constexpr unsigned long event_application_defined = 15;
constexpr unsigned long drag_copy = 1;
constexpr unsigned long drag_link = 2;
constexpr unsigned long drag_move = 16;
constexpr long not_found = 0x7fffffffffffffffL; // NSNotFound

struct Range {
    unsigned long location;
    unsigned long length;
};

WindowAppKit* g_window = nullptr;
id g_application = nullptr;

// Whether the program runs from inside an application bundle, whose icon
// and name the system already has.
bool in_bundle()
{
    char path[4096];
    std::uint32_t size = sizeof path;
    if (_NSGetExecutablePath(path, &size) != 0)
        return false;
    return std::strstr(path, ".app/Contents/MacOS/") != nullptr;
}

CGImageRef image_of(Bitmap const& bitmap, CGColorSpaceRef space)
{
    std::vector<std::uint8_t> const& pixels = bitmap.pixels();
    if (bitmap.width() <= 0 || bitmap.height() <= 0 || pixels.empty())
        return nullptr;
    CFDataRef const data = CFDataCreate(nullptr, pixels.data(), static_cast<CFIndex>(pixels.size()));
    if (!data)
        return nullptr;
    CGDataProviderRef const provider = CGDataProviderCreateWithCFData(data);
    CFRelease(data);
    if (!provider)
        return nullptr;
    auto const width = static_cast<std::size_t>(bitmap.width());
    auto const height = static_cast<std::size_t>(bitmap.height());
    CGImageRef const image = CGImageCreate(width, height, 8, 32, width * 4, space,
        static_cast<CGBitmapInfo>(kCGImageAlphaNoneSkipLast), provider, nullptr, false, kCGRenderingIntentDefault);
    CGDataProviderRelease(provider);
    return image;
}

// The key a key code names on an ANSI keyboard: what a chord's letter falls
// back to when the layout gives the key no ASCII character of its own.
char32_t ansi_letter(unsigned short code)
{
    static constexpr char const table[] = {
        'A', 'S', 'D', 'F', 'H', 'G', 'Z', 'X', 'C', 'V', 0, 'B', 'Q', 'W', 'E', 'R',
        'Y', 'T', '1', '2', '3', '4', '6', '5', '=', '9', '7', '-', '8', '0', ']', 'O',
        'U', '[', 'I', 'P', 0, 'L', 'J', '\'', 'K', ';', '\\', ',', '/', 'N', 'M', '.',
        0, 0, '`'
    };
    return code < sizeof table ? static_cast<char32_t>(table[code]) : 0;
}

Key named_key(unsigned short code)
{
    switch (code) {
    case 0x24:
    case 0x4C: return Key::Enter;
    case 0x35: return Key::Escape;
    case 0x33: return Key::Backspace;
    case 0x75: return Key::Delete;
    case 0x30: return Key::Tab;
    case 0x31: return Key::Space;
    case 0x7B: return Key::Left;
    case 0x7C: return Key::Right;
    case 0x7E: return Key::Up;
    case 0x7D: return Key::Down;
    case 0x73: return Key::Home;
    case 0x77: return Key::End;
    case 0x74: return Key::PageUp;
    case 0x79: return Key::PageDown;
    case 0x60: return Key::F5;
    case 0x6D: return Key::F10;
    case 0x6F: return Key::F12;
    case 0x6E: return Key::Menu;
    default: break;
    }
    return Key::None;
}

// The first code point of an NSString; 0 for none.
char32_t first_code_point(id string)
{
    if (!string || Msg<unsigned long()>::call(string, "length") == 0)
        return 0;
    unsigned const first = Msg<unsigned short(unsigned long)>::call(string, "characterAtIndex:", 0);
    if (first >= 0xD800 && first <= 0xDBFF && Msg<unsigned long()>::call(string, "length") > 1) {
        unsigned const second = Msg<unsigned short(unsigned long)>::call(string, "characterAtIndex:", 1);
        if (second >= 0xDC00 && second <= 0xDFFF)
            return 0x10000 + ((first - 0xD800) << 10) + (second - 0xDC00);
    }
    return first;
}

std::vector<char32_t> code_points_of(std::string const& utf8)
{
    std::vector<char32_t> out;
    for (std::size_t i = 0; i < utf8.size();) {
        auto const lead = static_cast<unsigned char>(utf8[i]);
        int const more = lead < 0x80 ? 0 : lead < 0xE0 ? 1 : lead < 0xF0 ? 2 : 3;
        char32_t value = more == 0 ? lead : lead & (0x3Fu >> more);
        ++i;
        for (int k = 0; k < more && i < utf8.size(); ++k, ++i)
            value = (value << 6) | (static_cast<unsigned char>(utf8[i]) & 0x3Fu);
        out.push_back(value);
    }
    return out;
}

// What an input method hands over: an NSString, or an attributed one.
std::string text_of(id string)
{
    if (string && Msg<BOOL(SEL)>::call(string, "respondsToSelector:", sel("string")))
        string = Msg<id()>::call(string, "string");
    return utf8(string);
}

} // namespace

class WindowAppKit final : public Window {
public:
    static std::unique_ptr<Window> open(std::string const& title, WindowPlacement const& placement, Bitmap const* icon);

    ~WindowAppKit() override
    {
        Pool const pool;
        if (m_window) {
            Msg<void(id)>::call(m_window, "setDelegate:", nullptr);
            Msg<void(id)>::call(m_window, "orderOut:", nullptr);
            Msg<void()>::call(m_window, "close");
        }
        let_painter_go();
        if (m_gpu && m_target)
            m_gpu->destroy_target(m_target);
        m_gpu.reset();
        release(m_last_mouse);
        release(m_drag_pasteboard);
        release(m_view);
        release(m_delegate);
        release(m_layer);
        for (id& cursor : m_cursors)
            release(cursor);
        if (m_space)
            CGColorSpaceRelease(m_space);
        g_window = nullptr;
    }

    bool poll(WindowEvent& event) override
    {
        pump(0);
        if (m_events.empty())
            return false;
        event = std::move(m_events.front());
        m_events.pop_front();
        return true;
    }

    void wait(int timeout_ms) override
    {
        if (!m_events.empty())
            return;
        pump(timeout_ms);
    }

    void wake() override
    {
        // An event of the application's own, put on its queue: the one way
        // into nextEvent's sleep from another thread.
        Pool const pool;
        id const event = Msg<id(unsigned long, CGPoint, unsigned long, double, long, id, short, long, long)>::call(cls("NSEvent"),
            "otherEventWithType:location:modifierFlags:timestamp:windowNumber:context:subtype:data1:data2:",
            event_application_defined, CGPoint { 0, 0 }, 0, 0.0, 0, nullptr, 0, 0, 0);
        if (event)
            Msg<void(id, BOOL)>::call(g_application, "postEvent:atStart:", event, NO);
    }

    void present(Bitmap const& frame) override
    {
        Pool const pool;
        if (m_gpu)
            stop_layers("the frame came as a picture");
        CGImageRef const image = image_of(frame, m_space);
        if (!image)
            return;
        // Without a transaction of its own the layer would fade each frame
        // into the next.
        id const transaction = cls("CATransaction");
        Msg<void()>::call(transaction, "begin");
        Msg<void(BOOL)>::call(transaction, "setDisableActions:", YES);
        Msg<void(id)>::call(m_layer, "setContents:", as_id(image));
        Msg<void()>::call(transaction, "commit");
        Msg<void()>::call(transaction, "flush");
        CGImageRelease(image);
    }

    bool presents_layers() const override { return m_gpu != nullptr; }

    bool present_layers(gpu::FramePlan const& plan) override
    {
        if (!m_gpu)
            return false;
        if (plan.width <= 0 || plan.height <= 0)
            return true;
        Pool const pool;
        if (!m_target || m_target_width != plan.width || m_target_height != plan.height) {
            if (m_target)
                m_gpu->destroy_target(m_target);
            m_target = m_gpu->make_target(plan.width, plan.height);
            m_target_width = plan.width;
            m_target_height = plan.height;
            // The layer's pictures are the frame's size; between a resize
            // and the next frame the layer scales what it has.
            Msg<void(CGSize)>::call(m_layer, "setDrawableSize:", CGSize { static_cast<double>(plan.width), static_cast<double>(plan.height) });
        }
        if (!m_target || !m_gpu->render(plan, *m_target)) {
            stop_layers(m_gpu->error());
            return false;
        }
        m_drawn = true;
        id const drawable = Msg<id()>::call(m_layer, "nextDrawable");
        if (!drawable)
            return true; // nothing to show it on this turn (the window is not on a screen): the frame is drawn, and read_presented has it
        if (!m_gpu->show(*m_target, drawable)) {
            stop_layers(m_gpu->error());
            return false;
        }
        return true;
    }

    bool read_presented(Bitmap& into) override { return m_gpu && m_target && m_drawn && m_gpu->read_back(*m_target, into); }

    std::optional<LayersAccount> layers_account() const override
    {
        if (!m_gpu)
            return std::nullopt;
        gpu::metal::Compositor::Counts const& counts = m_gpu->counts();
        LayersAccount account;
        account.device = m_gpu->device().name();
        account.frames = counts.frames;
        account.uploads = counts.uploads;
        account.uploaded_bytes = counts.uploaded_bytes;
        account.texture_bytes = counts.texture_bytes;
        account.shared_frames = counts.shared_frames;
        account.drawn_there = counts.drawn_there;
        account.render_ms = counts.render_ms;
        return account;
    }

    void set_title(std::string const& title) override
    {
        Pool const pool;
        Msg<void(id)>::call(m_window, "setTitle:", string(title));
    }

    void set_cursor(Cursor cursor) override
    {
        if (cursor == m_cursor)
            return;
        m_cursor = cursor;
        Pool const pool;
        Msg<void(id)>::call(m_window, "invalidateCursorRectsForView:", m_view);
        if (m_inside)
            Msg<void()>::call(cursor_object(), "set");
    }

    int width() const override { return m_width; }
    int height() const override { return m_height; }
    float scale() const override { return m_scale; }

    std::optional<WindowPlacement> placement() const override
    {
        Pool const pool;
        if (!m_window)
            return std::nullopt;
        bool const fullscreen = (Msg<unsigned long()>::call(m_window, "styleMask") & style_fullscreen) != 0;
        bool const zoomed = !fullscreen && Msg<BOOL()>::call(m_window, "isZoomed");
        // While zoomed or over the whole screen the frame is not the one to
        // come back to: the last one that was neither is.
        CGRect const frame = (fullscreen || zoomed) && m_normal_frame.size.width > 0 ? m_normal_frame : rect<>(m_window, "frame");
        CGRect const content = rect<CGRect>(m_window, "contentRectForFrameRect:", frame);
        if (content.size.width <= 0 || content.size.height <= 0)
            return std::nullopt;
        WindowPlacement placement;
        placement.width = static_cast<int>(std::lround(content.size.width));
        placement.height = static_cast<int>(std::lround(content.size.height));
        placement.maximized = zoomed;
        // Top-left, from the main display's top-left: AppKit counts up from
        // that display's bottom.
        placement.has_position = true;
        placement.x = static_cast<int>(std::lround(frame.origin.x));
        placement.y = static_cast<int>(std::lround(main_display_height() - (frame.origin.y + frame.size.height)));
        return placement;
    }

    void set_text_input(std::optional<Rect> const& caret) override
    {
        bool const was = m_text_input.has_value();
        m_text_input = caret;
        if (was && !caret && !m_marked.empty()) {
            // The field is gone: what was being composed goes with it.
            Pool const pool;
            m_marked.clear();
            if (id const context = Msg<id()>::call(m_view, "inputContext"))
                Msg<void()>::call(context, "discardMarkedText");
        }
    }

    void minimize() override
    {
        Pool const pool;
        Msg<void(id)>::call(m_window, "miniaturize:", nullptr);
    }

    void toggle_maximize() override
    {
        Pool const pool;
        Msg<void(id)>::call(m_window, "zoom:", nullptr);
    }

    void set_fullscreen(bool fullscreen) override
    {
        Pool const pool;
        bool const is = (Msg<unsigned long()>::call(m_window, "styleMask") & style_fullscreen) != 0;
        if (is != fullscreen)
            Msg<void(id)>::call(m_window, "toggleFullScreen:", nullptr);
    }

    void activate(std::string const&) override
    {
        Pool const pool;
        if (Msg<BOOL()>::call(m_window, "isMiniaturized"))
            Msg<void(id)>::call(m_window, "deminiaturize:", nullptr);
        Msg<void(BOOL)>::call(g_application, "activateIgnoringOtherApps:", YES);
        Msg<void(id)>::call(m_window, "makeKeyAndOrderFront:", nullptr);
    }

    bool start_drag(DragOut const& drag) override
    {
        Pool const pool;
        if (!m_last_mouse || drag.data.empty())
            return false;
        id const item = Msg<id()>::call(Msg<id()>::call(Msg<id()>::call(cls("NSPasteboardItem"), "alloc"), "init"), "autorelease");
        bool any = false;
        for (auto const& [format, value] : drag.data) {
            CFStringRef type = nullptr;
            std::string data = value;
            if (format == "text/plain")
                type = CFSTR("public.utf8-plain-text");
            else if (format == "text/html")
                type = CFSTR("public.html");
            else if (format == "text/uri-list") {
                type = CFSTR("public.url");
                data = value.substr(0, value.find_first_of("\r\n"));
            }
            if (!type || data.empty())
                continue;
            any = Msg<BOOL(id, id)>::call(item, "setString:forType:", string(data), as_id(type)) || any;
        }
        if (!any)
            return false;
        id const dragging = Msg<id()>::call(Msg<id(id)>::call(Msg<id()>::call(cls("NSDraggingItem"), "alloc"), "initWithPasteboardWriter:", item), "autorelease");
        CGPoint const at = Msg<CGPoint(CGPoint, id)>::call(m_view, "convertPoint:fromView:", Msg<CGPoint()>::call(m_last_mouse, "locationInWindow"), nullptr);
        Msg<void(CGRect, id)>::call(dragging, "setDraggingFrame:contents:", CGRect { { at.x - 8, at.y - 8 }, { 16, 16 } }, nullptr);
        m_drag_out_copy = drag.copy;
        m_drag_out_move = drag.move;
        id const items = Msg<id(id)>::call(cls("NSArray"), "arrayWithObject:", dragging);
        return Msg<id(id, id, id)>::call(m_view, "beginDraggingSessionWithItems:event:source:", items, m_last_mouse, m_view) != nullptr;
    }

    void answer_drag(DragAction action, std::string const&) override { m_drag_answer = action; }

    std::optional<std::string> drag_data(std::string const& format) override
    {
        Pool const pool;
        if (!m_drag_pasteboard)
            return std::nullopt;
        if (format == "text/uri-list") {
            id const items = Msg<id()>::call(m_drag_pasteboard, "pasteboardItems");
            unsigned long const count = items ? Msg<unsigned long()>::call(items, "count") : 0;
            std::string list;
            for (unsigned long i = 0; i < count; ++i) {
                id const item = Msg<id(unsigned long)>::call(items, "objectAtIndex:", i);
                id const text = Msg<id(id)>::call(item, "stringForType:", as_id(CFSTR("public.file-url")));
                if (!text)
                    continue;
                // A file is handed over by reference (file:///.file/id=…);
                // its path is what a page is given.
                id url = Msg<id(id)>::call(cls("NSURL"), "URLWithString:", text);
                if (id const by_path = url ? Msg<id()>::call(url, "filePathURL") : nullptr)
                    url = by_path;
                std::string const uri = utf8(url ? Msg<id()>::call(url, "absoluteString") : text);
                if (!uri.empty())
                    list += uri + "\r\n";
            }
            if (list.empty())
                return std::nullopt;
            return list;
        }
        if (format == "text/plain;charset=utf-8") {
            id const text = Msg<id(id)>::call(m_drag_pasteboard, "stringForType:", as_id(CFSTR("public.utf8-plain-text")));
            if (!text)
                return std::nullopt;
            return utf8(text);
        }
        return std::nullopt;
    }

    void finish_drag(bool) override
    {
        release(m_drag_pasteboard);
        m_drag_answer = DragAction::None;
    }

    // What the classes made in register_classes() call.

    void push(WindowEvent event) { m_events.push_back(std::move(event)); }

    Modifiers modifiers_of(unsigned long flags) const
    {
        Modifiers held;
        held.ctrl = (flags & (flag_command | flag_control)) != 0;
        held.shift = (flags & flag_shift) != 0;
        held.alt = (flags & flag_option) != 0;
        return held;
    }

    void mouse(id event, WindowEvent::Kind kind, int button)
    {
        CGPoint const at = Msg<CGPoint(CGPoint, id)>::call(m_view, "convertPoint:fromView:", Msg<CGPoint()>::call(event, "locationInWindow"), nullptr);
        unsigned long const flags = Msg<unsigned long()>::call(event, "modifierFlags");
        // Control and the one button is the other button, as everywhere on
        // this system; its release is whichever its press was.
        if (button == 1 && kind == WindowEvent::Kind::MouseDown) {
            m_left_is_right = (flags & flag_control) != 0;
        }
        if (button == 1 && m_left_is_right)
            button = 3;
        if (kind != WindowEvent::Kind::MouseUp && kind != WindowEvent::Kind::Wheel && kind != WindowEvent::Kind::Scroll) {
            release(m_last_mouse);
            m_last_mouse = Msg<id()>::call(event, "retain");
        }
        WindowEvent out;
        out.kind = kind;
        out.x = static_cast<int>(std::floor(at.x * static_cast<double>(m_scale)));
        out.y = static_cast<int>(std::floor(at.y * static_cast<double>(m_scale)));
        out.button = button;
        out.modifiers = modifiers_of(flags);
        if (button == 3)
            out.modifiers.ctrl = (flags & flag_command) != 0;
        push(std::move(out));
    }

    void scroll(id event)
    {
        CGPoint const at = Msg<CGPoint(CGPoint, id)>::call(m_view, "convertPoint:fromView:", Msg<CGPoint()>::call(event, "locationInWindow"), nullptr);
        double const dx = Msg<double()>::call(event, "scrollingDeltaX");
        double const dy = Msg<double()>::call(event, "scrollingDeltaY");
        WindowEvent out;
        out.x = static_cast<int>(std::floor(at.x * static_cast<double>(m_scale)));
        out.y = static_cast<int>(std::floor(at.y * static_cast<double>(m_scale)));
        out.modifiers = modifiers_of(Msg<unsigned long()>::call(event, "modifierFlags"));
        if (Msg<BOOL()>::call(event, "hasPreciseScrollingDeltas")) {
            // A touchpad or a finger: points, kept to the fraction.
            m_scroll_x -= dx * static_cast<double>(m_scale);
            m_scroll_y -= dy * static_cast<double>(m_scale);
            out.kind = WindowEvent::Kind::Scroll;
            out.scroll_x = static_cast<int>(std::trunc(m_scroll_x));
            out.scroll_y = static_cast<int>(std::trunc(m_scroll_y));
            m_scroll_x -= out.scroll_x;
            m_scroll_y -= out.scroll_y;
            if (out.scroll_x != 0 || out.scroll_y != 0)
                push(std::move(out));
            return;
        }
        // A wheel: lines, which the system has already sped up; each event
        // is a notch at least.
        if (dy != 0) {
            int notches = static_cast<int>(std::lround(dy));
            if (notches == 0)
                notches = dy > 0 ? 1 : -1;
            WindowEvent wheel = out;
            wheel.kind = WindowEvent::Kind::Wheel;
            wheel.wheel = notches;
            push(std::move(wheel));
        }
        if (dx != 0) {
            out.kind = WindowEvent::Kind::Scroll;
            out.scroll_x = static_cast<int>(std::lround(-dx * 40.0 * static_cast<double>(m_scale)));
            if (out.scroll_x != 0)
                push(std::move(out));
        }
    }

    KeyEvent key_of(id event) const
    {
        KeyEvent key;
        unsigned long const flags = Msg<unsigned long()>::call(event, "modifierFlags");
        key.ctrl = (flags & (flag_command | flag_control)) != 0;
        key.shift = (flags & flag_shift) != 0;
        key.alt = (flags & flag_option) != 0;
        unsigned short const code = Msg<unsigned short()>::call(event, "keyCode");
        key.key = named_key(code);
        if (key.key != Key::None)
            return key;
        // The character the key gives with nothing held, in this layout.
        char32_t letter = first_code_point(Msg<id(unsigned long)>::call(event, "charactersByApplyingModifiers:", 0));
        if (letter >= 'a' && letter <= 'z')
            letter -= 'a' - 'A';
        if (letter <= 0x20 || letter >= 0x7F)
            letter = ansi_letter(code);
        if (letter != 0) {
            key.key = Key::Letter;
            key.letter = letter;
            char32_t const produced = first_code_point(Msg<id()>::call(event, "characters"));
            key.produced = produced >= 0x20 && produced != 0x7F && !(produced >= 0xF700 && produced <= 0xF8FF) ? produced : 0;
        }
        return key;
    }

    // A key with Command held, before the menu sees it. The few the system's
    // own menu keeps are left to it.
    bool key_equivalent(id event)
    {
        unsigned long const flags = Msg<unsigned long()>::call(event, "modifierFlags");
        if ((flags & flag_command) == 0)
            return false;
        KeyEvent const key = key_of(event);
        if (key.key == Key::None)
            return false;
        if (key.key == Key::Letter && !key.shift && !key.alt) {
            bool const control = (flags & flag_control) != 0;
            if (!control && (key.letter == 'Q' || key.letter == 'H' || key.letter == 'M'))
                return false;
            if (control && key.letter == 'F')
                return false;
        }
        if (key.key == Key::Letter && key.letter == 'H' && key.alt && !key.shift)
            return false; // Hide Others
        if (key.key == Key::Tab || (key.key == Key::Letter && key.letter == '`'))
            return false; // the system's own switching
        WindowEvent out;
        out.kind = WindowEvent::Kind::KeyDown;
        out.key = key;
        push(std::move(out));
        return true;
    }

    void key_down(id event)
    {
        unsigned long const flags = Msg<unsigned long()>::call(event, "modifierFlags");
        if (m_marked.empty()) {
            WindowEvent out;
            out.kind = WindowEvent::Kind::KeyDown;
            out.key = key_of(event);
            if (out.key.key != Key::None)
                push(std::move(out));
        }
        // What the key types, by way of the input method. Control and
        // Command chords type nothing.
        if ((flags & (flag_command | flag_control)) != 0 && m_marked.empty())
            return;
        id const events = Msg<id(id)>::call(cls("NSArray"), "arrayWithObject:", event);
        Msg<void(id)>::call(m_view, "interpretKeyEvents:", events);
    }

    void insert_text(id what)
    {
        std::string const text = text_of(what);
        if (!m_marked.empty()) {
            m_marked.clear();
            WindowEvent cleared;
            cleared.kind = WindowEvent::Kind::Preedit;
            push(std::move(cleared));
            if (!text.empty()) {
                WindowEvent committed;
                committed.kind = WindowEvent::Kind::Commit;
                committed.commit = text;
                push(std::move(committed));
            }
            return;
        }
        for (char32_t const code_point : code_points_of(text)) {
            if (code_point < 0x20 || code_point == 0x7F || (code_point >= 0xF700 && code_point <= 0xF8FF))
                continue;
            WindowEvent typed;
            typed.kind = WindowEvent::Kind::Text;
            typed.text = code_point;
            push(std::move(typed));
        }
    }

    void set_marked(id what)
    {
        m_marked = text_of(what);
        WindowEvent composing;
        composing.kind = WindowEvent::Kind::Preedit;
        composing.preedit = m_marked;
        push(std::move(composing));
    }

    void unmark()
    {
        if (m_marked.empty())
            return;
        m_marked.clear();
        WindowEvent composing;
        composing.kind = WindowEvent::Kind::Preedit;
        push(std::move(composing));
    }

    bool has_marked() const { return !m_marked.empty(); }

    Range marked_range() const
    {
        if (m_marked.empty())
            return { static_cast<unsigned long>(not_found), 0 };
        Pool const pool;
        return { 0, Msg<unsigned long()>::call(string(m_marked), "length") };
    }

    // Where the caret is, on the screen: where an input method puts its
    // candidates.
    CGRect caret_on_screen() const
    {
        double const s = static_cast<double>(m_scale);
        CGRect in_view { { 0, 0 }, { 1, 16 } };
        if (m_text_input) {
            in_view = CGRect { { static_cast<double>(m_text_input->x) / s, static_cast<double>(m_text_input->y) / s },
                { std::max(1.0, static_cast<double>(m_text_input->width) / s), std::max(1.0, static_cast<double>(m_text_input->height) / s) } };
        }
        CGRect const in_window = rect<CGRect, id>(m_view, "convertRect:toView:", in_view, nullptr);
        return rect<CGRect>(m_window, "convertRectToScreen:", in_window);
    }

    void resized()
    {
        CGRect const bounds = rect<>(m_view, "bounds");
        float const scale = static_cast<float>(Msg<double()>::call(m_window, "backingScaleFactor"));
        if (scale > 0 && scale != m_scale) {
            m_scale = scale;
            WindowEvent scaled;
            scaled.kind = WindowEvent::Kind::Scale;
            scaled.scale = m_scale;
            push(std::move(scaled));
        }
        int const width = static_cast<int>(std::lround(bounds.size.width * static_cast<double>(m_scale)));
        int const height = static_cast<int>(std::lround(bounds.size.height * static_cast<double>(m_scale)));
        bool const plain = (Msg<unsigned long()>::call(m_window, "styleMask") & style_fullscreen) == 0 && !Msg<BOOL()>::call(m_window, "isZoomed");
        if (plain)
            m_normal_frame = rect<>(m_window, "frame");
        if (width == m_width && height == m_height)
            return;
        m_width = width;
        m_height = height;
        WindowEvent event;
        event.kind = WindowEvent::Kind::Resize;
        event.width = width;
        event.height = height;
        // A drag of the frame sizes the window many times before the loop
        // looks: the last size is the one that matters.
        if (!m_events.empty() && m_events.back().kind == WindowEvent::Kind::Resize)
            m_events.back() = std::move(event);
        else
            push(std::move(event));
    }

    void moved()
    {
        bool const plain = (Msg<unsigned long()>::call(m_window, "styleMask") & style_fullscreen) == 0 && !Msg<BOOL()>::call(m_window, "isZoomed");
        if (plain)
            m_normal_frame = rect<>(m_window, "frame");
    }

    void active(bool is)
    {
        WindowEvent event;
        event.kind = WindowEvent::Kind::Active;
        event.active = is;
        push(std::move(event));
    }

    void visible_changed()
    {
        bool const seen = (Msg<unsigned long()>::call(m_window, "occlusionState") & 2u) != 0 && !Msg<BOOL()>::call(m_window, "isMiniaturized");
        if (seen == m_visible)
            return;
        m_visible = seen;
        WindowEvent event;
        event.kind = WindowEvent::Kind::Visible;
        event.visible = seen;
        push(std::move(event));
    }

    void close_asked()
    {
        WindowEvent event;
        event.kind = WindowEvent::Kind::Close;
        push(std::move(event));
    }

    void pointer_inside(bool inside)
    {
        m_inside = inside;
        if (inside)
            Msg<void()>::call(cursor_object(), "set");
    }

    unsigned long drag_over(id info, WindowEvent::Kind kind)
    {
        CGPoint const at = Msg<CGPoint(CGPoint, id)>::call(m_view, "convertPoint:fromView:", Msg<CGPoint()>::call(info, "draggingLocation"), nullptr);
        WindowEvent event;
        event.kind = kind;
        event.x = static_cast<int>(std::floor(at.x * static_cast<double>(m_scale)));
        event.y = static_cast<int>(std::floor(at.y * static_cast<double>(m_scale)));
        if (kind == WindowEvent::Kind::DragEnter || kind == WindowEvent::Kind::DragDrop) {
            release(m_drag_pasteboard);
            m_drag_pasteboard = Msg<id()>::call(Msg<id()>::call(info, "draggingPasteboard"), "retain");
        }
        if (kind == WindowEvent::Kind::DragEnter) {
            m_drag_answer = DragAction::None;
            id const types = Msg<id()>::call(m_drag_pasteboard, "types");
            if (types && Msg<BOOL(id)>::call(types, "containsObject:", as_id(CFSTR("public.file-url"))))
                event.drag_formats.push_back("text/uri-list");
            if (types && Msg<BOOL(id)>::call(types, "containsObject:", as_id(CFSTR("public.utf8-plain-text"))))
                event.drag_formats.push_back("text/plain;charset=utf-8");
        }
        push(std::move(event));
        switch (m_drag_answer) {
        case DragAction::Copy: return drag_copy;
        case DragAction::Move: return drag_move;
        case DragAction::Link: return drag_link;
        case DragAction::None: break;
        }
        // Not answered yet: the shell answers when it has seen the event,
        // and the system asks again as the drag moves.
        return kind == WindowEvent::Kind::DragEnter && !event_formats_empty() ? drag_copy : 0;
    }

    void drag_left()
    {
        WindowEvent event;
        event.kind = WindowEvent::Kind::DragLeave;
        push(std::move(event));
    }

    unsigned long drag_out_mask() const { return (m_drag_out_copy ? drag_copy : 0) | (m_drag_out_move ? drag_move : 0); }

    void drag_out_ended(unsigned long operation)
    {
        WindowEvent event;
        event.kind = WindowEvent::Kind::DragOutEnded;
        event.drag_result = (operation & drag_move) != 0 ? "move" : (operation & (drag_copy | drag_link | 4u)) != 0 ? "copy" : "none";
        push(std::move(event));
    }

    id cursor_object()
    {
        auto const index = static_cast<std::size_t>(m_cursor);
        if (m_cursors.size() <= index)
            m_cursors.resize(index + 1, nullptr);
        if (!m_cursors[index])
            m_cursors[index] = Msg<id()>::call(make_cursor(m_cursor), "retain");
        return m_cursors[index];
    }

private:
    WindowAppKit() = default;

    static void release(id& object)
    {
        if (object)
            Msg<void()>::call(object, "release");
        object = nullptr;
    }

    bool event_formats_empty() const
    {
        if (!m_drag_pasteboard)
            return true;
        id const types = Msg<id()>::call(m_drag_pasteboard, "types");
        return !types
            || (!Msg<BOOL(id)>::call(types, "containsObject:", as_id(CFSTR("public.file-url")))
                && !Msg<BOOL(id)>::call(types, "containsObject:", as_id(CFSTR("public.utf8-plain-text"))));
    }

    // The GPU, unless SASHFOLD_GPU=0 says not: the compositor, and the layer
    // of Metal's it shows its frames in. False leaves the window to be
    // handed pictures.
    bool open_gpu()
    {
        if (char const* const asked = std::getenv("SASHFOLD_GPU"); asked && asked[0] == '0' && asked[1] == '\0')
            return false;
        std::string error;
        std::unique_ptr<gpu::metal::Device> device = gpu::metal::Device::open(error);
        std::unique_ptr<gpu::metal::Compositor> compositor = device ? gpu::metal::Compositor::create(std::move(device), error) : nullptr;
        id const layer = compositor ? Msg<id()>::call(Msg<id()>::call(cls("CAMetalLayer"), "alloc"), "init") : nullptr;
        if (!layer) {
            std::fprintf(stderr, "sashfold: the GPU does not draw the window: %s\n", error.empty() ? "no layer of Metal's" : error.c_str());
            return false;
        }
        Msg<void(id)>::call(layer, "setDevice:", compositor->device().device());
        Msg<void(unsigned long)>::call(layer, "setPixelFormat:", 80); // blue first, as the compositor's targets are
        Msg<void(BOOL)>::call(layer, "setFramebufferOnly:", NO); // a frame is copied into it
        Msg<void(CGColorSpaceRef)>::call(layer, "setColorspace:", m_space);
        Msg<void(BOOL)>::call(layer, "setOpaque:", YES);
        m_layer = layer;
        m_gpu = std::move(compositor);
        std::fprintf(stderr, "sashfold: the window is drawn by %s\n", m_gpu->device().name().c_str());
        // Pages are drawn on the same device, by their own threads, unless
        // SASHFOLD_GPU_PAINT=0 says the processor paints them.
        char const* const painted = std::getenv("SASHFOLD_GPU_PAINT");
        if (!(painted && painted[0] == '0')) {
            m_page_painter = gpu::raster::make_page_painter(m_gpu->shared_device());
            gpu::raster::set_page_painter(m_page_painter);
        }
        return true;
    }

    void let_painter_go()
    {
        if (m_page_painter && gpu::raster::page_painter() == m_page_painter)
            gpu::raster::set_page_painter(nullptr);
        m_page_painter.reset();
    }

    // The GPU stops drawing the window: a plain layer takes the Metal one's
    // place, and frames come as pictures from here on.
    void stop_layers(std::string const& why)
    {
        std::fprintf(stderr, "sashfold: the GPU stopped drawing the window (%s); it is drawn in software from here on\n", why.c_str());
        let_painter_go();
        if (m_gpu && m_target)
            m_gpu->destroy_target(m_target);
        m_target = nullptr;
        m_drawn = false;
        m_gpu.reset();
        release(m_layer);
        m_layer = Msg<id()>::call(Msg<id()>::call(cls("CALayer"), "alloc"), "init");
        Msg<void(BOOL)>::call(m_layer, "setOpaque:", YES);
        Msg<void(id)>::call(m_view, "setLayer:", m_layer);
    }

    static double main_display_height()
    {
        id const screens = Msg<id()>::call(cls("NSScreen"), "screens");
        if (!screens || Msg<unsigned long()>::call(screens, "count") == 0)
            return 0;
        return rect<>(Msg<id(unsigned long)>::call(screens, "objectAtIndex:", 0), "frame").size.height;
    }

    static id named_cursor(char const* name)
    {
        id const type = cls("NSCursor");
        if (!Msg<BOOL(SEL)>::call(type, "respondsToSelector:", sel(name)))
            return nullptr;
        return Msg<id()>::call(type, name);
    }

    static id make_cursor(Cursor cursor)
    {
        char const* name = "arrowCursor";
        char const* newer = nullptr; // one a later system has, tried first
        switch (cursor) {
        case Cursor::Hand: name = "pointingHandCursor"; break;
        case Cursor::Text: name = "IBeamCursor"; break;
        case Cursor::VerticalText: name = "IBeamCursorForVerticalLayout"; break;
        case Cursor::ResizeVertical:
        case Cursor::ResizeNorth:
        case Cursor::ResizeSouth:
        case Cursor::ResizeRow: name = "resizeUpDownCursor"; break;
        case Cursor::ResizeHorizontal:
        case Cursor::ResizeEast:
        case Cursor::ResizeWest:
        case Cursor::ResizeColumn: name = "resizeLeftRightCursor"; break;
        case Cursor::ResizeDiagonalDown:
        case Cursor::ResizeNorthWest:
        case Cursor::ResizeSouthEast:
            newer = "_windowResizeNorthWestSouthEastCursor";
            name = "crosshairCursor";
            break;
        case Cursor::ResizeDiagonalUp:
        case Cursor::ResizeNorthEast:
        case Cursor::ResizeSouthWest:
            newer = "_windowResizeNorthEastSouthWestCursor";
            name = "crosshairCursor";
            break;
        case Cursor::DragCopy: name = "dragCopyCursor"; break;
        case Cursor::DragLink: name = "dragLinkCursor"; break;
        case Cursor::DragMove:
        case Cursor::Grabbing: name = "closedHandCursor"; break;
        case Cursor::Grab:
        case Cursor::AllScroll: name = "openHandCursor"; break;
        case Cursor::NoDrop:
        case Cursor::NotAllowed: name = "operationNotAllowedCursor"; break;
        case Cursor::ContextMenu: name = "contextualMenuCursor"; break;
        case Cursor::Cell:
        case Cursor::Crosshair: name = "crosshairCursor"; break;
        case Cursor::ZoomIn:
            newer = "zoomInCursor";
            break;
        case Cursor::ZoomOut:
            newer = "zoomOutCursor";
            break;
        case Cursor::None: {
            // An image with nothing in it.
            id const image = Msg<id()>::call(Msg<id(CGSize)>::call(Msg<id()>::call(cls("NSImage"), "alloc"), "initWithSize:", CGSize { 1, 1 }), "autorelease");
            return Msg<id()>::call(Msg<id(id, CGPoint)>::call(Msg<id()>::call(cls("NSCursor"), "alloc"), "initWithImage:hotSpot:", image, CGPoint { 0, 0 }), "autorelease");
        }
        case Cursor::Help:
        case Cursor::Progress:
        case Cursor::Wait:
        case Cursor::Arrow: break;
        }
        if (newer) {
            if (id const found = named_cursor(newer))
                return found;
        }
        if (id const found = named_cursor(name))
            return found;
        return Msg<id()>::call(cls("NSCursor"), "arrowCursor");
    }

    // Takes events off the application's queue and hands them on, which is
    // what calls the view's and the delegate's methods: all that are there,
    // after waiting up to `timeout_ms` (negative: until one comes) for the
    // first.
    void pump(int timeout_ms)
    {
        Pool const pool;
        id until = nullptr;
        if (timeout_ms < 0)
            until = Msg<id()>::call(cls("NSDate"), "distantFuture");
        else if (timeout_ms > 0)
            until = Msg<id(double)>::call(cls("NSDate"), "dateWithTimeIntervalSinceNow:", static_cast<double>(timeout_ms) / 1000.0);
        for (;;) {
            id const event = Msg<id(unsigned long, id, id, BOOL)>::call(g_application, "nextEventMatchingMask:untilDate:inMode:dequeue:",
                ~0ul, until, as_id(kCFRunLoopDefaultMode), YES);
            if (!event)
                break;
            until = nullptr; // the rest only if they are already there
            if (Msg<unsigned long()>::call(event, "type") == event_application_defined)
                continue; // a wake(): returning is all it asks
            Msg<void(id)>::call(g_application, "sendEvent:", event);
        }
    }

    id m_window = nullptr;
    id m_view = nullptr;
    id m_layer = nullptr;
    id m_delegate = nullptr;
    CGColorSpaceRef m_space = nullptr;
    std::unique_ptr<gpu::metal::Compositor> m_gpu;
    std::shared_ptr<gpu::raster::PagePainter> m_page_painter;
    gpu::metal::Compositor::Target* m_target = nullptr;
    int m_target_width = 0;
    int m_target_height = 0;
    bool m_drawn = false;
    std::deque<WindowEvent> m_events;
    int m_width = 0;
    int m_height = 0;
    float m_scale = 1;
    bool m_visible = true;
    bool m_inside = false;
    bool m_left_is_right = false;
    Cursor m_cursor = Cursor::Arrow;
    std::vector<id> m_cursors;
    double m_scroll_x = 0;
    double m_scroll_y = 0;
    std::optional<Rect> m_text_input;
    std::string m_marked;
    CGRect m_normal_frame { { 0, 0 }, { 0, 0 } };
    id m_last_mouse = nullptr;
    id m_drag_pasteboard = nullptr;
    DragAction m_drag_answer = DragAction::None;
    bool m_drag_out_copy = true;
    bool m_drag_out_move = false;
};

namespace {

// The view's methods. Each is a C function the runtime calls with the
// receiver and the selector first.
BOOL view_yes(id, SEL) { return YES; }
BOOL view_accepts_first_mouse(id, SEL, id) { return YES; }
void view_mouse_down(id, SEL, id event) { if (g_window) g_window->mouse(event, WindowEvent::Kind::MouseDown, 1); }
void view_mouse_up(id, SEL, id event) { if (g_window) g_window->mouse(event, WindowEvent::Kind::MouseUp, 1); }
void view_right_down(id, SEL, id event) { if (g_window) g_window->mouse(event, WindowEvent::Kind::MouseDown, 3); }
void view_right_up(id, SEL, id event) { if (g_window) g_window->mouse(event, WindowEvent::Kind::MouseUp, 3); }
void view_other_down(id, SEL, id event) { if (g_window) g_window->mouse(event, WindowEvent::Kind::MouseDown, 2); }
void view_other_up(id, SEL, id event) { if (g_window) g_window->mouse(event, WindowEvent::Kind::MouseUp, 2); }
void view_mouse_moved(id, SEL, id event) { if (g_window) g_window->mouse(event, WindowEvent::Kind::MouseMove, 0); }
void view_mouse_entered(id, SEL, id) { if (g_window) g_window->pointer_inside(true); }
void view_mouse_exited(id, SEL, id) { if (g_window) g_window->pointer_inside(false); }
void view_scroll(id, SEL, id event) { if (g_window) g_window->scroll(event); }
void view_key_down(id, SEL, id event) { if (g_window) g_window->key_down(event); }
void view_ignore(id, SEL, id) { }
BOOL view_key_equivalent(id, SEL, id event) { return g_window && g_window->key_equivalent(event) ? YES : NO; }
void view_reset_cursor_rects(id self, SEL)
{
    if (g_window)
        Msg<void(CGRect, id)>::call(self, "addCursorRect:cursor:", rect<>(self, "bounds"), g_window->cursor_object());
}
// NSTextInputClient.
void view_insert_text(id, SEL, id text, Range) { if (g_window) g_window->insert_text(text); }
void view_set_marked(id, SEL, id text, Range, Range) { if (g_window) g_window->set_marked(text); }
void view_unmark(id, SEL) { if (g_window) g_window->unmark(); }
BOOL view_has_marked(id, SEL) { return g_window && g_window->has_marked() ? YES : NO; }
Range view_marked_range(id, SEL) { return g_window ? g_window->marked_range() : Range { static_cast<unsigned long>(not_found), 0 }; }
Range view_selected_range(id, SEL) { return Range { 0, 0 }; }
id view_attributed_substring(id, SEL, Range, Range*) { return nullptr; }
id view_valid_attributes(id, SEL) { return Msg<id()>::call(cls("NSArray"), "array"); }
CGRect view_first_rect(id, SEL, Range, Range*) { return g_window ? g_window->caret_on_screen() : CGRect { { 0, 0 }, { 0, 0 } }; }
unsigned long view_character_index(id, SEL, CGPoint) { return static_cast<unsigned long>(not_found); }
void view_do_command(id, SEL, SEL) { } // the key went to the shell as a key already
// A drag from elsewhere, over the view.
unsigned long view_dragging_entered(id, SEL, id info) { return g_window ? g_window->drag_over(info, WindowEvent::Kind::DragEnter) : 0; }
unsigned long view_dragging_updated(id, SEL, id info) { return g_window ? g_window->drag_over(info, WindowEvent::Kind::DragMove) : 0; }
void view_dragging_exited(id, SEL, id) { if (g_window) g_window->drag_left(); }
BOOL view_perform_drag(id, SEL, id info)
{
    if (g_window)
        g_window->drag_over(info, WindowEvent::Kind::DragDrop);
    return YES;
}
// A drag of the page's, out of the view.
unsigned long view_source_mask(id, SEL, id, long) { return g_window ? g_window->drag_out_mask() : 0; }
void view_drag_ended(id, SEL, id, CGPoint, unsigned long operation) { if (g_window) g_window->drag_out_ended(operation); }

// The delegate's: the window's, the application's, and the menu's target.
BOOL delegate_should_close(id, SEL, id)
{
    if (g_window)
        g_window->close_asked();
    return NO; // the shell decides; the destructor closes
}
void delegate_resized(id, SEL, id) { if (g_window) g_window->resized(); }
void delegate_moved(id, SEL, id) { if (g_window) g_window->moved(); }
void delegate_became_key(id, SEL, id) { if (g_window) g_window->active(true); }
void delegate_resigned_key(id, SEL, id) { if (g_window) g_window->active(false); }
void delegate_visibility(id, SEL, id) { if (g_window) g_window->visible_changed(); }
void delegate_quit(id, SEL, id) { if (g_window) g_window->close_asked(); }
unsigned long delegate_should_terminate(id, SEL, id)
{
    if (g_window)
        g_window->close_asked();
    return 0; // NSTerminateCancel: the loop ends the program, with its profile written
}
BOOL delegate_reopen(id, SEL, id, BOOL)
{
    if (g_window)
        g_window->activate({});
    return NO;
}

Class view_class()
{
    static Class made = nullptr;
    if (made)
        return made;
    made = objc_allocateClassPair(objc_getClass("NSView"), "SashfoldView", 0);
    add_method(made, "isFlipped", view_yes, "c@:");
    add_method(made, "acceptsFirstResponder", view_yes, "c@:");
    add_method(made, "isOpaque", view_yes, "c@:");
    add_method(made, "acceptsFirstMouse:", view_accepts_first_mouse, "c@:@");
    add_method(made, "mouseDown:", view_mouse_down, "v@:@");
    add_method(made, "mouseUp:", view_mouse_up, "v@:@");
    add_method(made, "rightMouseDown:", view_right_down, "v@:@");
    add_method(made, "rightMouseUp:", view_right_up, "v@:@");
    add_method(made, "otherMouseDown:", view_other_down, "v@:@");
    add_method(made, "otherMouseUp:", view_other_up, "v@:@");
    add_method(made, "mouseMoved:", view_mouse_moved, "v@:@");
    add_method(made, "mouseDragged:", view_mouse_moved, "v@:@");
    add_method(made, "rightMouseDragged:", view_mouse_moved, "v@:@");
    add_method(made, "otherMouseDragged:", view_mouse_moved, "v@:@");
    add_method(made, "mouseEntered:", view_mouse_entered, "v@:@");
    add_method(made, "mouseExited:", view_mouse_exited, "v@:@");
    add_method(made, "scrollWheel:", view_scroll, "v@:@");
    add_method(made, "keyDown:", view_key_down, "v@:@");
    add_method(made, "keyUp:", view_ignore, "v@:@");
    add_method(made, "performKeyEquivalent:", view_key_equivalent, "c@:@");
    add_method(made, "resetCursorRects", view_reset_cursor_rects, "v@:");
    add_method(made, "insertText:replacementRange:", view_insert_text, "v@:@{_NSRange=QQ}");
    add_method(made, "setMarkedText:selectedRange:replacementRange:", view_set_marked, "v@:@{_NSRange=QQ}{_NSRange=QQ}");
    add_method(made, "unmarkText", view_unmark, "v@:");
    add_method(made, "hasMarkedText", view_has_marked, "c@:");
    add_method(made, "markedRange", view_marked_range, "{_NSRange=QQ}@:");
    add_method(made, "selectedRange", view_selected_range, "{_NSRange=QQ}@:");
    add_method(made, "attributedSubstringForProposedRange:actualRange:", view_attributed_substring, "@@:{_NSRange=QQ}^{_NSRange=QQ}");
    add_method(made, "validAttributesForMarkedText", view_valid_attributes, "@@:");
    add_method(made, "firstRectForCharacterRange:actualRange:", view_first_rect, "{CGRect={CGPoint=dd}{CGSize=dd}}@:{_NSRange=QQ}^{_NSRange=QQ}");
    add_method(made, "characterIndexForPoint:", view_character_index, "Q@:{CGPoint=dd}");
    add_method(made, "doCommandBySelector:", view_do_command, "v@::");
    add_method(made, "draggingEntered:", view_dragging_entered, "Q@:@");
    add_method(made, "draggingUpdated:", view_dragging_updated, "Q@:@");
    add_method(made, "draggingExited:", view_dragging_exited, "v@:@");
    add_method(made, "performDragOperation:", view_perform_drag, "c@:@");
    add_method(made, "draggingSession:sourceOperationMaskForDraggingContext:", view_source_mask, "Q@:@q");
    add_method(made, "draggingSession:endedAtPoint:operation:", view_drag_ended, "v@:@{CGPoint=dd}Q");
    if (Protocol* const protocol = objc_getProtocol("NSTextInputClient"))
        class_addProtocol(made, protocol);
    if (Protocol* const protocol = objc_getProtocol("NSDraggingSource"))
        class_addProtocol(made, protocol);
    objc_registerClassPair(made);
    return made;
}

Class delegate_class()
{
    static Class made = nullptr;
    if (made)
        return made;
    made = objc_allocateClassPair(objc_getClass("NSObject"), "SashfoldDelegate", 0);
    add_method(made, "windowShouldClose:", delegate_should_close, "c@:@");
    add_method(made, "windowDidResize:", delegate_resized, "v@:@");
    add_method(made, "windowDidMove:", delegate_moved, "v@:@");
    add_method(made, "windowDidChangeBackingProperties:", delegate_resized, "v@:@");
    add_method(made, "windowDidBecomeKey:", delegate_became_key, "v@:@");
    add_method(made, "windowDidResignKey:", delegate_resigned_key, "v@:@");
    add_method(made, "windowDidChangeOcclusionState:", delegate_visibility, "v@:@");
    add_method(made, "windowDidMiniaturize:", delegate_visibility, "v@:@");
    add_method(made, "windowDidDeminiaturize:", delegate_visibility, "v@:@");
    add_method(made, "sashfoldQuit:", delegate_quit, "v@:@");
    add_method(made, "applicationShouldTerminate:", delegate_should_terminate, "Q@:@");
    add_method(made, "applicationShouldHandleReopen:hasVisibleWindows:", delegate_reopen, "c@:@c");
    objc_registerClassPair(made);
    return made;
}

id menu_item(id menu, char const* title, char const* action, char const* key, id target = nullptr, unsigned long modifiers = flag_command)
{
    id const item = Msg<id(id, SEL, id)>::call(menu, "addItemWithTitle:action:keyEquivalent:", string(title), action ? sel(action) : nullptr, string(key));
    if (target)
        Msg<void(id)>::call(item, "setTarget:", target);
    Msg<void(unsigned long)>::call(item, "setKeyEquivalentModifierMask:", modifiers);
    return item;
}

id new_menu(char const* title)
{
    return Msg<id()>::call(Msg<id(id)>::call(Msg<id()>::call(cls("NSMenu"), "alloc"), "initWithTitle:", string(title)), "autorelease");
}

// The menu bar: what the system expects every program to have and nothing
// more, since the shell draws its own.
void make_menus(id delegate)
{
    id const bar = new_menu("");
    id const application_item = Msg<id(id, SEL, id)>::call(bar, "addItemWithTitle:action:keyEquivalent:", string(""), nullptr, string(""));
    id const application_menu = new_menu("Sashfold");
    menu_item(application_menu, "Hide Sashfold", "hide:", "h");
    menu_item(application_menu, "Hide Others", "hideOtherApplications:", "h", nullptr, flag_command | flag_option);
    menu_item(application_menu, "Show All", "unhideAllApplications:", "");
    Msg<void(id)>::call(application_menu, "addItem:", Msg<id()>::call(cls("NSMenuItem"), "separatorItem"));
    menu_item(application_menu, "Quit Sashfold", "sashfoldQuit:", "q", delegate);
    Msg<void(id)>::call(application_item, "setSubmenu:", application_menu);

    id const window_item = Msg<id(id, SEL, id)>::call(bar, "addItemWithTitle:action:keyEquivalent:", string("Window"), nullptr, string(""));
    id const window_menu = new_menu("Window");
    menu_item(window_menu, "Minimize", "performMiniaturize:", "m");
    menu_item(window_menu, "Zoom", "performZoom:", "");
    menu_item(window_menu, "Enter Full Screen", "toggleFullScreen:", "f", nullptr, flag_command | flag_control);
    Msg<void(id)>::call(window_item, "setSubmenu:", window_menu);

    Msg<void(id)>::call(g_application, "setMainMenu:", bar);
    Msg<void(id)>::call(g_application, "setWindowsMenu:", window_menu);
}

} // namespace

std::unique_ptr<Window> WindowAppKit::open(std::string const& title, WindowPlacement const& placement, Bitmap const* icon)
{
    if (g_window) {
        std::fprintf(stderr, "sashfold: the window is already open\n");
        return nullptr;
    }
    Pool const pool;
    g_application = Msg<id()>::call(cls("NSApplication"), "sharedApplication");
    if (!g_application) {
        std::fprintf(stderr, "sashfold: AppKit gave no application\n");
        return nullptr;
    }
    // A program started from a terminal is an application like any other:
    // in the Dock, with a menu bar, able to come to the front.
    Msg<BOOL(long)>::call(g_application, "setActivationPolicy:", 0);
    Msg<void(BOOL)>::call(cls("NSWindow"), "setAllowsAutomaticWindowTabbing:", NO);

    std::unique_ptr<WindowAppKit> self(new WindowAppKit());
    self->m_space = CGColorSpaceCreateWithName(kCGColorSpaceSRGB);
    self->m_delegate = Msg<id()>::call(Msg<id()>::call(reinterpret_cast<id>(delegate_class()), "alloc"), "init");
    Msg<void(id)>::call(g_application, "setDelegate:", self->m_delegate);
    make_menus(self->m_delegate);
    if (icon && !in_bundle()) {
        if (CGImageRef const image = image_of(*icon, self->m_space)) {
            // The icon's alpha is its shape.
            CGImageRef const shaped = CGImageCreate(CGImageGetWidth(image), CGImageGetHeight(image), 8, 32, CGImageGetBytesPerRow(image), self->m_space,
                static_cast<CGBitmapInfo>(kCGImageAlphaLast), CGImageGetDataProvider(image), nullptr, true, kCGRenderingIntentDefault);
            id const picture = Msg<id(CGImageRef, CGSize)>::call(Msg<id()>::call(cls("NSImage"), "alloc"), "initWithCGImage:size:", shaped ? shaped : image, CGSize { 0, 0 });
            Msg<void(id)>::call(g_application, "setApplicationIconImage:", picture);
            Msg<void()>::call(picture, "release");
            if (shaped)
                CGImageRelease(shaped);
            CGImageRelease(image);
        }
    }

    // The size asked for, no larger than the screen has room for.
    id const screen = Msg<id()>::call(cls("NSScreen"), "mainScreen");
    CGRect const room = screen ? rect<>(screen, "visibleFrame") : CGRect { { 0, 0 }, { 1440, 900 } };
    unsigned long const style = style_titled | style_closable | style_miniaturizable | style_resizable;
    CGRect content { { 0, 0 }, { static_cast<double>(placement.width), static_cast<double>(placement.height) } };
    CGRect const frame_for = rect<CGRect, unsigned long>(cls("NSWindow"), "frameRectForContentRect:styleMask:", content, style);
    double const chrome_height = frame_for.size.height - content.size.height;
    content.size.width = std::min(content.size.width, room.size.width);
    content.size.height = std::min(content.size.height, room.size.height - chrome_height);

    self->m_window = Msg<id(CGRect, unsigned long, unsigned long, BOOL)>::call(Msg<id()>::call(cls("NSWindow"), "alloc"),
        "initWithContentRect:styleMask:backing:defer:", content, style, 2, NO);
    if (!self->m_window) {
        std::fprintf(stderr, "sashfold: AppKit opened no window\n");
        return nullptr;
    }
    id const window = self->m_window;
    Msg<void(BOOL)>::call(window, "setReleasedWhenClosed:", NO);
    Msg<void(id)>::call(window, "setTitle:", string(title));
    Msg<void(CGSize)>::call(window, "setContentMinSize:", CGSize { 320, 240 });
    Msg<void(unsigned long)>::call(window, "setCollectionBehavior:", 1u << 7); // may go over the whole screen
    Msg<void(id)>::call(window, "setDelegate:", self->m_delegate);

    // The view hosts a layer of its own: AppKit draws nothing into it, and
    // each frame is the layer's contents.
    self->m_view = Msg<id(CGRect)>::call(Msg<id()>::call(reinterpret_cast<id>(view_class()), "alloc"), "initWithFrame:", content);
    if (!self->open_gpu()) {
        self->m_layer = Msg<id()>::call(Msg<id()>::call(cls("CALayer"), "alloc"), "init");
        Msg<void(BOOL)>::call(self->m_layer, "setOpaque:", YES);
    }
    Msg<void(id)>::call(self->m_view, "setLayer:", self->m_layer);
    Msg<void(BOOL)>::call(self->m_view, "setWantsLayer:", YES);
    Msg<void(id)>::call(window, "setContentView:", self->m_view);
    Msg<BOOL(id)>::call(window, "makeFirstResponder:", self->m_view);

    // Pointer moves with no button held, and its coming and going.
    id const tracking = Msg<id(CGRect, unsigned long, id, id)>::call(Msg<id()>::call(cls("NSTrackingArea"), "alloc"),
        "initWithRect:options:owner:userInfo:", CGRect { { 0, 0 }, { 0, 0 } }, 0x01u | 0x02u | 0x80u | 0x200u, self->m_view, nullptr);
    Msg<void(id)>::call(self->m_view, "addTrackingArea:", tracking);
    Msg<void()>::call(tracking, "release");

    CFStringRef const dragged[] = { CFSTR("public.file-url"), CFSTR("public.utf8-plain-text") };
    CFArrayRef const types = CFArrayCreate(nullptr, reinterpret_cast<void const**>(const_cast<CFStringRef*>(dragged)), 2, &kCFTypeArrayCallBacks);
    Msg<void(id)>::call(self->m_view, "registerForDraggedTypes:", as_id(types));
    CFRelease(types);

    if (placement.has_position) {
        // Where it was, if a display still shows that place.
        CGPoint const top_left { static_cast<double>(placement.x), main_display_height() - static_cast<double>(placement.y) };
        bool shown = false;
        id const screens = Msg<id()>::call(cls("NSScreen"), "screens");
        unsigned long const count = screens ? Msg<unsigned long()>::call(screens, "count") : 0;
        for (unsigned long i = 0; i < count && !shown; ++i) {
            CGRect const on = rect<>(Msg<id(unsigned long)>::call(screens, "objectAtIndex:", i), "visibleFrame");
            shown = top_left.x + 80 > on.origin.x && top_left.x + 80 < on.origin.x + on.size.width
                && top_left.y - 20 > on.origin.y && top_left.y <= on.origin.y + on.size.height + 1;
        }
        if (shown)
            Msg<void(CGPoint)>::call(window, "setFrameTopLeftPoint:", top_left);
        else
            Msg<void()>::call(window, "center");
    } else {
        Msg<void()>::call(window, "center");
    }

    g_window = self.get();
    self->m_scale = static_cast<float>(Msg<double()>::call(window, "backingScaleFactor"));
    if (!(self->m_scale > 0))
        self->m_scale = 1;
    CGRect const bounds = rect<>(self->m_view, "bounds");
    self->m_width = static_cast<int>(std::lround(bounds.size.width * static_cast<double>(self->m_scale)));
    self->m_height = static_cast<int>(std::lround(bounds.size.height * static_cast<double>(self->m_scale)));
    self->m_normal_frame = rect<>(window, "frame");

    Msg<void()>::call(g_application, "finishLaunching");
    Msg<void(id)>::call(window, "makeKeyAndOrderFront:", nullptr);
    Msg<void(BOOL)>::call(g_application, "activateIgnoringOtherApps:", YES);
    if (placement.maximized)
        Msg<void(id)>::call(window, "zoom:", nullptr);
    return self;
}

std::unique_ptr<Window> Window::create(std::string const& title, WindowPlacement const& placement, Bitmap const* icon)
{
    return WindowAppKit::open(title, placement, icon);
}

}
