#pragma once

// The window seam: open a window, pump its input into events, present a
// Bitmap into it. Win32 on Windows, Wayland spoken directly over its socket
// on Linux; AppKit through the Objective-C runtime is not written yet, so
// create() returns null on macOS and every headless mode keeps working —
// the shell itself never sees an OS type.

#include "core/Bitmap.h"
#include "gpu/FramePlan.h"
#include "platform/Input.h"

#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace sashfold::platform {

struct WindowEvent {
    enum class Kind {
        None,
        Close,
        Resize,
        Scale,
        MouseMove,
        MouseDown,
        MouseUp,
        Wheel,
        Scroll,
        KeyDown,
        Text,
        Preedit,
        Commit,
        Active,
        Visible,
        // A drag from another program (or from this window, once it has
        // left it): over the window with the formats it offers, moved, gone
        // again, or let go here. The window answers what a drop would do
        // (answer_drag) and, after a drop, reads what it carries.
        DragEnter,
        DragMove,
        DragLeave,
        DragDrop,
        // A drag of the page's that left the window for another program
        // (start_drag) is over: what that program did with it (drag_result).
        DragOutEnded,
    };
    Kind kind = Kind::None;
    int x = 0; // mouse position, client pixels
    int y = 0;
    int width = 0; // Resize: the new client size, device pixels
    int height = 0;
    float scale = 1; // Scale: the display's device pixels per CSS px, from now on
    int button = 0; // 1 left, 2 middle, 3 right
    Modifiers modifiers; // MouseDown, Wheel: the keys held as the button went down or the wheel rolled
    int wheel = 0; // notches; positive rolls away from the user
    // Scroll: the content under (x, y) moves by this many device pixels —
    // positive scroll_y brings what is below into view, as a wheel rolled
    // toward the user does — from a finger or a touchpad, not a wheel.
    int scroll_x = 0;
    int scroll_y = 0;
    KeyEvent key; // KeyDown
    char32_t text = 0; // Text: one code point of typed text
    // Preedit: an input method's composing text (UTF-8), to show at the
    // caret until it is committed as Text or replaced; empty clears it.
    std::string preedit;
    // Commit: what an input method committed (UTF-8), whole — a composition
    // ends with all of it at once, as the method gave it.
    std::string commit;
    // Active: whether the window is now the one in front, the one the
    // keyboard goes to. A window is taken to be until an event says not.
    bool active = true;
    // DragEnter: the formats (MIME types) the drag offers.
    std::vector<std::string> drag_formats;
    // DragOutEnded: "copy", "move", or "none" (refused, or let go nowhere).
    std::string drag_result;
    // Visible: whether any of the window can be seen — not minimized, not
    // wholly covered, not on another desktop — as far as the system says. A
    // window is taken to be until an event says not.
    bool visible = true;
};

// Of each run of pointer moves in a batch of events, the last alone is kept:
// it says where the pointer is, and the ones before it said only where it
// had been. A pointer can report a thousand times a second, and each report
// acted on asks the page what is under it; every browser hands its pages one
// move a frame for the same reason. A run ends at anything that happens AT
// the pointer or to the keyboard — a button, a wheel, a key — so that what
// is pressed is pressed where the pointer then was; a size, a scale and the
// window's coming to the front or leaving sight do not end one.
void keep_last_pointer_moves(std::vector<WindowEvent>& events);

// An edge or corner of the window, for a resize the reader starts by
// dragging the frame the shell draws.
enum class WindowEdge {
    Top,
    Bottom,
    Left,
    Right,
    TopLeft,
    TopRight,
    BottomLeft,
    BottomRight,
};

// Where and how the window stood, to open it the same way at the next start,
// as Firefox and Chrome both do. The size is the client's, in CSS px, as it
// last was while neither maximized, fullscreen nor tiled: what unmaximizing
// gives back. The position is the frame's top-left corner in the system's
// own coordinates, kept only where the system lets a window place itself —
// Windows; a Wayland compositor places every window itself.
struct WindowPlacement {
    int width = 1100;
    int height = 760;
    bool maximized = false;
    bool has_position = false;
    int x = 0;
    int y = 0;
};

// The placement as the profile's window.json holds it, and read back: null
// for text that is not one, or one no screen could show (a size under the
// window's least or past any display's, a position past any desktop's).
std::string placement_json(WindowPlacement const& placement);
std::optional<WindowPlacement> placement_from_json(std::string_view text);

class Window {
public:
    // Null when this OS has no window backend yet, or the display cannot
    // be reached (the reason goes to stderr). The window opens at the
    // placement's size, maximized if it says so and where it says where the
    // system allows; a display too small for it gets it smaller, and a
    // position no display shows any more is left to the system. `icon` is
    // the window's own icon where the OS takes one from the client; null
    // leaves it to the OS.
    static std::unique_ptr<Window> create(std::string const& title, WindowPlacement const& placement,
        Bitmap const* icon = nullptr);
    virtual ~Window() = default;

    // Non-blocking: dequeues one event; false when none is pending.
    virtual bool poll(WindowEvent& event) = 0;
    // Blocks until input arrives or the timeout (ms; negative = forever).
    virtual void wait(int timeout_ms) = 0;
    // Ends a wait() in progress, or the next one, from any thread: what a
    // thread that has something for the window's loop calls. Waking a window
    // that is not waiting costs one early return.
    virtual void wake() = 0;
    // Shows the frame. It normally matches the client size for a 1:1 blit;
    // between a resize and the next paint it is scaled.
    virtual void present(Bitmap const& frame) = 0;
    // The same, where only what lies in `changed` differs from the frame
    // presented before it: a window that can leaves the rest as it is.
    virtual void present_changed(Bitmap const& frame, Rect changed)
    {
        static_cast<void>(changed);
        present(frame);
    }
    // Whether the window draws a frame from its layers itself, on the GPU
    // (gpu/FramePlan.h): asked before each frame, as a GPU that fails
    // leaves the window presenting pictures as before.
    virtual bool presents_layers() const { return false; }
    // Shows the plan, which is the client's size. False when the GPU would
    // not draw it: nothing was shown, and the window presents no layers
    // from then on.
    virtual bool present_layers(gpu::FramePlan const& plan)
    {
        static_cast<void>(plan);
        return false;
    }
    // The frame last shown from layers, read back from the GPU: what the
    // reader was shown, for a run that keeps its frames.
    virtual bool read_presented(Bitmap& into)
    {
        static_cast<void>(into);
        return false;
    }
    // What draws the layers and what it has done; nothing where none does.
    struct LayersAccount {
        std::string device;
        std::uint64_t frames = 0;
        std::uint64_t uploads = 0; // pictures, or parts of one, sent to the GPU
        std::uint64_t uploaded_bytes = 0;
        std::uint64_t texture_bytes = 0; // held on the GPU now
        std::uint64_t drawn_there = 0; // pages' bands drawn from where the GPU painted them
        std::uint64_t shared_frames = 0; // video frames drawn from where their decoder left them on the GPU
        double render_ms = 0; // the window's thread's time in the compositor
    };
    virtual std::optional<LayersAccount> layers_account() const { return std::nullopt; }
    virtual void set_title(std::string const& title) = 0;
    virtual void set_cursor(Cursor cursor) = 0;
    // The client size, in device pixels: what a frame is presented at.
    virtual int width() const = 0;
    virtual int height() const = 0;
    // Device pixels per CSS px on the display the window is on; a change
    // arrives as a Scale event followed by the Resize it implies.
    virtual float scale() const { return 1.0f; }
    // Where and how the window stands now, for the next start to open it
    // so; null where the backend cannot say.
    virtual std::optional<WindowPlacement> placement() const { return std::nullopt; }
    // Where text is being typed, in client pixels — the caret's box in the
    // focused field — or nothing when no field has focus: what an input
    // method is told, so it can compose beside the caret. The shell says so
    // whenever it changes.
    virtual void set_text_input(std::optional<Rect> const& caret) { static_cast<void>(caret); }

    // Whether the frame — title bar, its buttons, the resize edges — is the
    // shell's to draw, because the system draws none (a compositor without
    // server-side decorations). The requests below are what the shell's
    // frame asks of the window; the OS handles them where it draws the
    // frame itself, so they do nothing there.
    virtual bool wants_client_decorations() const { return false; }
    virtual void begin_move() { }
    virtual void begin_resize(WindowEdge edge) { static_cast<void>(edge); }
    virtual void minimize() { }
    virtual void toggle_maximize() { }
    // The window over the whole screen, with nothing of the system's
    // around it, at a page's asking (the Fullscreen API) — and back.
    virtual void set_fullscreen(bool fullscreen) { static_cast<void>(fullscreen); }
    // Comes to the front, as far as the system lets it: `token` is the
    // leave another program handed over for it (the notification service's
    // xdg-activation token, on Wayland). With none the window asks for one
    // of its own, which a compositor may answer by only marking it as
    // wanting attention — focus is not a program's to take on its own word.
    virtual void activate(std::string const& token) { static_cast<void>(token); }
    // A drag of the page's out of the window, to whatever program the reader
    // lets it go over: the data it carries by format (a page's names:
    // text/plain, text/html, text/uri-list), and what it lets be done with
    // it. Its end comes as a DragOutEnded event. False where the window
    // cannot hand one over (then the page's drag ends as cancelled).
    struct DragOut {
        std::vector<std::pair<std::string, std::string>> data;
        bool copy = true;
        bool move = false;
    };
    virtual bool start_drag(DragOut const& drag) { static_cast<void>(drag); return false; }
    // A drag over the window from elsewhere: what a drop here would do —
    // nothing (refused), a copy, a move or a link — and the format it would
    // be taken in. Said again whenever it changes.
    enum class DragAction { None, Copy, Move, Link };
    virtual void answer_drag(DragAction action, std::string const& format)
    {
        static_cast<void>(action);
        static_cast<void>(format);
    }
    // One format of the drag over the window (while it is over it, or just
    // after its drop): its bytes, from the program it comes from; nothing
    // when it cannot be read.
    virtual std::optional<std::string> drag_data(std::string const& format)
    {
        static_cast<void>(format);
        return std::nullopt;
    }
    // The drag is over: `dropped` when its drop here was taken, which the
    // program it came from then finishes (a move deletes its original).
    virtual void finish_drag(bool dropped) { static_cast<void>(dropped); }
};

}
