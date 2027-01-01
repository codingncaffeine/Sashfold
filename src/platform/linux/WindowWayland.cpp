#include "platform/Window.h"

// The Wayland window: the wire client in Wayland.cpp carries the requests
// and events; this file knows the interfaces. wl_shm buffers in a memfd
// carry the frame (the pixels are ours; the compositor only composites
// them), xdg-shell places the toplevel, xdg-decoration asks the compositor
// for its own title bar (KDE, sway and friends draw one; a compositor that
// insists on client-side decorations gets a bare surface for now), the
// seat's pointer and keyboard become WindowEvents with the keymap parsed
// in Xkb.cpp, cursor-shape-v1 names the cursor instead of us loading a
// cursor theme, toplevel-icon-v1 hands over the brand icon, and the data
// device carries the clipboard. Opcodes and enum values are read off the
// protocol XML files, named here exactly as the protocol names them.

#include "gpu/raster/VulkanPagePainter.h"
#include "gpu/vulkan/Compositor.h"
#include "gpu/vulkan/TakenPicture.h"
#include "platform/linux/Wayland.h"
#include "platform/linux/WindowWayland.h"
#include "platform/linux/Xkb.h"
#include "platform/Presence.h"
#include "platform/Touch.h"

#include <algorithm>
#include <cerrno>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <map>
#include <optional>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

#include <fcntl.h>
#include <poll.h>
#include <sys/mman.h>
#include <sys/types.h>
#include <unistd.h>

namespace sashfold::platform {

namespace {

using wayland::Connection;
using wayland::Message;
using wayland::Request;

// --- Protocol vocabulary ----------------------------------------------------

namespace wl_display {
    constexpr std::uint16_t get_registry = 1;
}
namespace wl_registry {
    constexpr std::uint16_t bind = 0;
    constexpr std::uint16_t event_global = 0;
}
namespace wl_compositor {
    constexpr std::uint16_t create_surface = 0;
}
namespace wl_shm {
    constexpr std::uint16_t create_pool = 0;
    constexpr std::uint32_t format_argb8888 = 0;
    constexpr std::uint32_t format_xrgb8888 = 1;
}
namespace wl_shm_pool {
    constexpr std::uint16_t create_buffer = 0;
    constexpr std::uint16_t destroy = 1;
}
namespace wl_buffer {
    constexpr std::uint16_t destroy = 0;
    constexpr std::uint16_t event_release = 0;
}
namespace wl_surface {
    constexpr std::uint16_t destroy = 0;
    constexpr std::uint16_t attach = 1;
    constexpr std::uint16_t damage = 2;
    constexpr std::uint16_t frame = 3;
    constexpr std::uint16_t commit = 6;
    constexpr std::uint16_t set_buffer_scale = 8; // since 3
    constexpr std::uint16_t damage_buffer = 9; // since 4
    constexpr std::uint16_t event_enter = 0;
    constexpr std::uint16_t event_leave = 1;
    constexpr std::uint16_t event_preferred_buffer_scale = 2; // since 6
}
namespace wl_output {
    constexpr std::uint16_t event_scale = 3; // since 2
}
// linux-dmabuf-v1: buffers whose memory is the GPU's own, named by a file
// descriptor, and from version 4 what the compositor says of the formats
// and layouts it takes and the device it draws with.
namespace zwp_linux_dmabuf_v1 {
    constexpr std::uint16_t create_params = 1;
    constexpr std::uint16_t get_default_feedback = 2; // since 4
    constexpr std::uint16_t event_modifier = 1; // since 3, not sent from 4
}
namespace zwp_linux_buffer_params_v1 {
    constexpr std::uint16_t destroy = 0;
    constexpr std::uint16_t add = 1;
    constexpr std::uint16_t create_immed = 3; // since 2
}
namespace zwp_linux_dmabuf_feedback_v1 {
    constexpr std::uint16_t destroy = 0;
    constexpr std::uint16_t event_done = 0;
    constexpr std::uint16_t event_format_table = 1;
    constexpr std::uint16_t event_main_device = 2;
    constexpr std::uint16_t event_tranche_formats = 5;
}
namespace wp_viewporter {
    constexpr std::uint16_t get_viewport = 1;
}
namespace wp_viewport {
    constexpr std::uint16_t destroy = 0;
    constexpr std::uint16_t set_destination = 2;
}
namespace wp_fractional_scale_manager_v1 {
    constexpr std::uint16_t get_fractional_scale = 1;
}
namespace wp_fractional_scale_v1 {
    constexpr std::uint16_t destroy = 0;
    constexpr std::uint16_t event_preferred_scale = 0; // the scale, times 120
}
namespace wl_seat {
    constexpr std::uint16_t get_pointer = 0;
    constexpr std::uint16_t get_keyboard = 1;
    constexpr std::uint16_t get_touch = 2;
    constexpr std::uint16_t event_capabilities = 0;
    constexpr std::uint32_t capability_pointer = 1;
    constexpr std::uint32_t capability_keyboard = 2;
    constexpr std::uint32_t capability_touch = 4;
}
namespace wl_touch {
    constexpr std::uint16_t event_down = 0;
    constexpr std::uint16_t event_up = 1;
    constexpr std::uint16_t event_motion = 2;
    constexpr std::uint16_t event_cancel = 4;
}
namespace ext_idle_notifier_v1 {
    constexpr std::uint16_t get_idle_notification = 1;
    constexpr std::uint16_t get_input_idle_notification = 2; // version 2: a video playing makes no difference to it
}
namespace ext_idle_notification_v1 {
    constexpr std::uint16_t event_idled = 0;
    constexpr std::uint16_t event_resumed = 1;
}
namespace zwp_text_input_manager_v3 {
    constexpr std::uint16_t get_text_input = 1;
}
namespace zwp_text_input_v3 {
    constexpr std::uint16_t destroy = 0;
    constexpr std::uint16_t enable = 1;
    constexpr std::uint16_t disable = 2;
    constexpr std::uint16_t set_content_type = 5;
    constexpr std::uint16_t set_cursor_rectangle = 6;
    constexpr std::uint16_t commit = 7;
    constexpr std::uint16_t event_enter = 0;
    constexpr std::uint16_t event_leave = 1;
    constexpr std::uint16_t event_preedit_string = 2;
    constexpr std::uint16_t event_commit_string = 3;
    constexpr std::uint16_t event_delete_surrounding_text = 4;
    constexpr std::uint16_t event_done = 5;
    constexpr std::uint32_t content_hint_none = 0;
    constexpr std::uint32_t content_purpose_normal = 0;
}
namespace wl_pointer {
    constexpr std::uint16_t set_cursor = 0;
    constexpr std::uint16_t event_enter = 0;
    constexpr std::uint16_t event_leave = 1;
    constexpr std::uint16_t event_motion = 2;
    constexpr std::uint16_t event_button = 3;
    constexpr std::uint16_t event_axis = 4;
    constexpr std::uint16_t event_frame = 5;
    constexpr std::uint16_t event_axis_discrete = 8;
    constexpr std::uint16_t event_axis_value120 = 9;
    constexpr std::uint32_t axis_vertical_scroll = 0;
    constexpr std::uint32_t button_state_pressed = 1;
    constexpr std::uint32_t btn_left = 0x110; // linux/input-event-codes.h
    constexpr std::uint32_t btn_right = 0x111;
    constexpr std::uint32_t btn_middle = 0x112;
}
namespace wl_keyboard {
    constexpr std::uint16_t event_keymap = 0;
    constexpr std::uint16_t event_enter = 1;
    constexpr std::uint16_t event_leave = 2;
    constexpr std::uint16_t event_key = 3;
    constexpr std::uint16_t event_modifiers = 4;
    constexpr std::uint16_t event_repeat_info = 5;
    constexpr std::uint32_t keymap_format_xkb_v1 = 1;
    constexpr std::uint32_t key_state_pressed = 1;
}
namespace wl_data_device_manager {
    constexpr std::uint16_t create_data_source = 0;
    constexpr std::uint16_t get_data_device = 1;
}
namespace wl_data_device {
    constexpr std::uint16_t start_drag = 0;
    constexpr std::uint16_t set_selection = 1;
    constexpr std::uint16_t event_data_offer = 0;
    constexpr std::uint16_t event_enter = 1;
    constexpr std::uint16_t event_leave = 2;
    constexpr std::uint16_t event_motion = 3;
    constexpr std::uint16_t event_drop = 4;
    constexpr std::uint16_t event_selection = 5;
}
namespace wl_data_offer {
    constexpr std::uint16_t accept = 0;
    constexpr std::uint16_t receive = 1;
    constexpr std::uint16_t destroy = 2;
    constexpr std::uint16_t finish = 3;
    constexpr std::uint16_t set_actions = 4;
    constexpr std::uint16_t event_offer = 0;
    constexpr std::uint32_t action_none = 0;
    constexpr std::uint32_t action_copy = 1;
    constexpr std::uint32_t action_move = 2;
}
namespace wl_data_source {
    constexpr std::uint16_t offer = 0;
    constexpr std::uint16_t destroy = 1;
    constexpr std::uint16_t set_actions = 2;
    constexpr std::uint16_t event_send = 1;
    constexpr std::uint16_t event_cancelled = 2;
    constexpr std::uint16_t event_dnd_finished = 4;
    constexpr std::uint16_t event_action = 5;
}
namespace xdg_wm_base {
    constexpr std::uint16_t get_xdg_surface = 2;
    constexpr std::uint16_t pong = 3;
    constexpr std::uint16_t event_ping = 0;
}
namespace xdg_surface {
    constexpr std::uint16_t destroy = 0;
    constexpr std::uint16_t get_toplevel = 1;
    constexpr std::uint16_t ack_configure = 4;
    constexpr std::uint16_t event_configure = 0;
}
namespace xdg_toplevel {
    constexpr std::uint16_t destroy = 0;
    constexpr std::uint16_t set_title = 2;
    constexpr std::uint16_t set_app_id = 3;
    constexpr std::uint16_t move = 5;
    constexpr std::uint16_t resize = 6;
    constexpr std::uint16_t set_min_size = 8;
    constexpr std::uint16_t set_maximized = 9;
    constexpr std::uint16_t unset_maximized = 10;
    constexpr std::uint16_t set_fullscreen = 11;
    constexpr std::uint16_t unset_fullscreen = 12;
    constexpr std::uint16_t set_minimized = 13;
    constexpr std::uint16_t event_configure = 0;
    constexpr std::uint16_t event_close = 1;
    constexpr std::uint16_t event_configure_bounds = 2; // since 4
    constexpr std::uint32_t state_maximized = 1;
    constexpr std::uint32_t state_fullscreen = 2;
    constexpr std::uint32_t state_activated = 4;
    constexpr std::uint32_t state_tiled_left = 5; // since version 2, as are the three after it
    constexpr std::uint32_t state_tiled_bottom = 8;
    constexpr std::uint32_t state_suspended = 9; // since version 6: nothing of the window is shown
    constexpr std::uint32_t edge_top = 1;
    constexpr std::uint32_t edge_bottom = 2;
    constexpr std::uint32_t edge_left = 4;
    constexpr std::uint32_t edge_right = 8;
}
namespace zxdg_decoration_manager_v1 {
    constexpr std::uint16_t get_toplevel_decoration = 1;
}
namespace zxdg_toplevel_decoration_v1 {
    constexpr std::uint16_t set_mode = 1;
    constexpr std::uint16_t event_configure = 0;
    constexpr std::uint32_t mode_client_side = 1;
    constexpr std::uint32_t mode_server_side = 2;
}
namespace wp_cursor_shape_manager_v1 {
    constexpr std::uint16_t get_pointer = 1;
}
namespace wp_cursor_shape_device_v1 {
    constexpr std::uint16_t set_shape = 1;
    // The protocol's shapes are CSS's cursor keywords, numbered from 1 in
    // this order.
    constexpr std::uint32_t shape_default = 1;
    constexpr std::uint32_t shape_context_menu = 2;
    constexpr std::uint32_t shape_help = 3;
    constexpr std::uint32_t shape_pointer = 4;
    constexpr std::uint32_t shape_progress = 5;
    constexpr std::uint32_t shape_wait = 6;
    constexpr std::uint32_t shape_cell = 7;
    constexpr std::uint32_t shape_crosshair = 8;
    constexpr std::uint32_t shape_text = 9;
    constexpr std::uint32_t shape_vertical_text = 10;
    constexpr std::uint32_t shape_alias = 11;
    constexpr std::uint32_t shape_copy = 12;
    constexpr std::uint32_t shape_move = 13;
    constexpr std::uint32_t shape_no_drop = 14;
    constexpr std::uint32_t shape_not_allowed = 15;
    constexpr std::uint32_t shape_grab = 16;
    constexpr std::uint32_t shape_grabbing = 17;
    constexpr std::uint32_t shape_e_resize = 18;
    constexpr std::uint32_t shape_n_resize = 19;
    constexpr std::uint32_t shape_ne_resize = 20;
    constexpr std::uint32_t shape_nw_resize = 21;
    constexpr std::uint32_t shape_s_resize = 22;
    constexpr std::uint32_t shape_se_resize = 23;
    constexpr std::uint32_t shape_sw_resize = 24;
    constexpr std::uint32_t shape_w_resize = 25;
    constexpr std::uint32_t shape_ew_resize = 26;
    constexpr std::uint32_t shape_ns_resize = 27;
    constexpr std::uint32_t shape_nesw_resize = 28;
    constexpr std::uint32_t shape_nwse_resize = 29;
    constexpr std::uint32_t shape_col_resize = 30;
    constexpr std::uint32_t shape_row_resize = 31;
    constexpr std::uint32_t shape_all_scroll = 32;
    constexpr std::uint32_t shape_zoom_in = 33;
    constexpr std::uint32_t shape_zoom_out = 34;
}
namespace xdg_activation_v1 {
    constexpr std::uint16_t get_activation_token = 1;
    constexpr std::uint16_t activate = 2;
}
namespace xdg_activation_token_v1 {
    constexpr std::uint16_t set_surface = 2;
    constexpr std::uint16_t commit = 3;
    constexpr std::uint16_t destroy = 4;
    constexpr std::uint16_t event_done = 0;
}
namespace xdg_toplevel_icon_manager_v1 {
    constexpr std::uint16_t create_icon = 1;
    constexpr std::uint16_t set_icon = 2;
    constexpr std::uint16_t event_icon_size = 0;
}
namespace xdg_toplevel_icon_v1 {
    constexpr std::uint16_t destroy = 0;
    constexpr std::uint16_t set_name = 1;
    constexpr std::uint16_t add_buffer = 2;
}

constexpr char const* app_id = "sashfold"; // matches sashfold.desktop: the icon and name the shell shows
constexpr int icon_fallback_sizes[] = { 16, 32, 48, 64, 128, 256 };

bool debug_enabled()
{
    static bool const enabled = [] {
        char const* value = std::getenv("SASHFOLD_WAYLAND_DEBUG");
        return value && *value && *value != '0';
    }();
    return enabled;
}

template<typename... Args>
void debug(char const* format, Args... args)
{
    if (debug_enabled()) {
        std::fprintf(stderr, "wayland: ");
        if constexpr (sizeof...(Args) == 0)
            std::fputs(format, stderr); // a line with nothing to format is printed as it is
        else
            std::fprintf(stderr, format, args...);
        std::fputc('\n', stderr);
    }
}

void* const mmap_failed = reinterpret_cast<void*>(static_cast<std::intptr_t>(-1));

// A memfd the compositor maps too.
struct SharedMemory {
    int fd = -1;
    std::uint8_t* map = nullptr;
    std::size_t size = 0;

    bool create(std::size_t bytes)
    {
        fd = memfd_create("sashfold-frame", MFD_CLOEXEC | MFD_ALLOW_SEALING);
        if (fd < 0)
            return false;
        if (ftruncate(fd, static_cast<off_t>(bytes)) != 0) {
            release();
            return false;
        }
        fcntl(fd, F_ADD_SEALS, F_SEAL_SHRINK | F_SEAL_SEAL); // a pool the compositor can trust not to shrink
        void* const mapped = mmap(nullptr, bytes, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
        if (mapped == mmap_failed) {
            release();
            return false;
        }
        map = static_cast<std::uint8_t*>(mapped);
        size = bytes;
        return true;
    }

    void release()
    {
        if (map)
            munmap(map, size);
        if (fd >= 0)
            ::close(fd);
        map = nullptr;
        size = 0;
        fd = -1;
    }
};

Key named_key(std::uint32_t keysym)
{
    switch (keysym) {
    case 0xff0d: // Return
    case 0xff8d: // KP_Enter
        return Key::Enter;
    case 0xff1b: return Key::Escape;
    case 0xff08: return Key::Backspace;
    case 0xffff: // Delete
    case 0xff9f: // KP_Delete
        return Key::Delete;
    case 0xff09: // Tab
    case 0xfe20: // ISO_Left_Tab, what Shift+Tab produces
        return Key::Tab;
    case 0x0020: // space
    case 0xff80: // KP_Space
        return Key::Space;
    case 0xff51: case 0xff96: return Key::Left;
    case 0xff52: case 0xff97: return Key::Up;
    case 0xff53: case 0xff98: return Key::Right;
    case 0xff54: case 0xff99: return Key::Down;
    case 0xff50: case 0xff95: return Key::Home;
    case 0xff57: case 0xff9c: return Key::End;
    case 0xff55: case 0xff9a: return Key::PageUp;
    case 0xff56: case 0xff9b: return Key::PageDown;
    case 0xffc1: return Key::F4;
    case 0xffc2: return Key::F5;
    case 0xffc7: return Key::F10;
    case 0xffc9: return Key::F12;
    case 0xff67: return Key::Menu;
    default: return Key::None;
    }
}

// The letter a shortcut is named by: the key's unshifted symbol when that
// is a Latin letter or digit (Ctrl+L on any layout that has an L).
char32_t shortcut_letter(std::uint32_t keysym)
{
    if (keysym >= 'a' && keysym <= 'z')
        return static_cast<char32_t>(keysym - 'a' + 'A');
    // The rest of printable ASCII (the punctuation keys: '=', '-', '[', '/'):
    // Latin-1 keysyms are their code points.
    if (keysym > 0x20 && keysym < 0x7F)
        return static_cast<char32_t>(keysym);
    // The keypad's plus, minus and digits name the chords the main keys'
    // do: Ctrl with them zooms, or goes to a tab.
    if (keysym == 0xffab) // KP_Add
        return U'+';
    if (keysym == 0xffad) // KP_Subtract
        return U'-';
    if (keysym >= 0xffb0 && keysym <= 0xffb9) // KP_0 .. KP_9
        return U'0' + static_cast<char32_t>(keysym - 0xffb0);
    return 0;
}

// The icon squared and box-filtered to `size`, premultiplied ARGB8888 as
// wl_shm wants it (bytes B, G, R, A on a little-endian machine).
std::vector<std::uint8_t> scaled_icon(Bitmap const& icon, int size)
{
    std::vector<std::uint8_t> out(static_cast<std::size_t>(size) * static_cast<std::size_t>(size) * 4, 0);
    int const side = std::max(icon.width(), icon.height());
    if (side <= 0 || size <= 0)
        return out;
    int const offset_x = (side - icon.width()) / 2;
    int const offset_y = (side - icon.height()) / 2;
    PixelView const src = icon.pixels();
    for (int y = 0; y < size; ++y) {
        int const sy0 = y * side / size;
        int const sy1 = std::max(sy0 + 1, (y + 1) * side / size);
        for (int x = 0; x < size; ++x) {
            int const sx0 = x * side / size;
            int const sx1 = std::max(sx0 + 1, (x + 1) * side / size);
            std::uint64_t r = 0, g = 0, b = 0, a = 0, count = 0;
            for (int sy = sy0; sy < sy1; ++sy) {
                for (int sx = sx0; sx < sx1; ++sx) {
                    ++count;
                    int const ix = sx - offset_x;
                    int const iy = sy - offset_y;
                    if (ix < 0 || iy < 0 || ix >= icon.width() || iy >= icon.height())
                        continue; // the padding: transparent
                    std::size_t const at = (static_cast<std::size_t>(iy) * static_cast<std::size_t>(icon.width())
                                               + static_cast<std::size_t>(ix))
                        * 4;
                    std::uint64_t const alpha = src[at + 3];
                    r += src[at + 0] * alpha;
                    g += src[at + 1] * alpha;
                    b += src[at + 2] * alpha;
                    a += alpha * 255;
                }
            }
            std::uint64_t const divisor = count * 255;
            std::size_t const at = (static_cast<std::size_t>(y) * static_cast<std::size_t>(size)
                                       + static_cast<std::size_t>(x))
                * 4;
            out[at + 0] = static_cast<std::uint8_t>(b / divisor);
            out[at + 1] = static_cast<std::uint8_t>(g / divisor);
            out[at + 2] = static_cast<std::uint8_t>(r / divisor);
            out[at + 3] = static_cast<std::uint8_t>(a / divisor);
        }
    }
    return out;
}

} // namespace

class WaylandWindow final : public Window {
public:
    static std::unique_ptr<Window> open(std::string const& title, WindowPlacement const& placement, Bitmap const* icon);
    ~WaylandWindow() override;

    bool poll(WindowEvent& event) override;
    void wait(int timeout_ms) override;
    void wake() override { m_connection->wake(); }
    void present(Bitmap const& frame) override;
    void present_changed(Bitmap const& frame, Rect changed) override;
    bool presents_layers() const override { return m_gpu != nullptr; }
    bool present_layers(gpu::FramePlan const& plan) override;
    bool read_presented(Bitmap& into) override;
    std::optional<LayersAccount> layers_account() const override;
    void set_title(std::string const& title) override;
    void set_cursor(Cursor cursor) override;
    void set_text_input(std::optional<Rect> const& caret) override;
    bool wants_client_decorations() const override { return m_client_decorations; }
    void begin_move() override;
    void begin_resize(WindowEdge edge) override;
    void minimize() override;
    void toggle_maximize() override;
    void set_fullscreen(bool fullscreen) override;
    void activate(std::string const& token) override;
    // The buffer's size: the logical size the compositor configured, at the
    // display's scale.
    int width() const override { return m_buffer_width; }
    int height() const override { return m_buffer_height; }
    float scale() const override { return static_cast<float>(m_scale); }
    std::optional<WindowPlacement> placement() const override;

    bool write_clipboard(ClipboardContent const& content);
    std::optional<ClipboardContent> read_clipboard();
    bool start_clipboard_read(std::shared_ptr<ClipboardRead> const& read, std::function<void()> wake);
    bool start_drag(DragOut const& drag) override;
    bool clipboard_offers_content();
    std::optional<std::string> receive_offer(std::string const& mime);

private:
    struct Global {
        std::uint32_t name = 0;
        std::uint32_t version = 0;
    };
    struct FrameBuffer {
        SharedMemory memory;
        std::uint32_t pool = 0;
        std::uint32_t buffer = 0;
        int width = 0;
        int height = 0;
        bool busy = false; // attached, and the compositor has not released it
        Rect stale; // what has changed since it was last written
    };

    WaylandWindow(std::unique_ptr<Connection> connection, WindowPlacement const& placement);
    bool setup(std::string const& title, Bitmap const* icon, std::string& error);
    std::uint32_t bind(std::string const& interface, std::uint32_t version);
    void send(Request& request) { m_connection->send(request); }
    void pump(int timeout_ms);
    void fail();
    void push(WindowEvent const& event) { m_events.push_back(event); }

    void listen_seat();
    void listen_pointer();
    void listen_keyboard();
    void listen_touch();
    void listen_data_device();
    void answer_drag(DragAction action, std::string const& format) override;
    std::optional<std::string> drag_data(std::string const& format) override;
    void finish_drag(bool dropped) override;
    std::optional<std::string> receive_from(std::uint32_t offer, std::string const& chosen);
    void listen_text_input();
    void sync_text_input();
    void apply_text_input_done();
    void listen_surface();
    void bind_outputs();
    void output_scale_changed();
    void apply_scale(double scale);
    void size_changed();
    void upload_icon(Bitmap const& icon);
    bool ensure_frame_buffer(FrameBuffer& frame, int width, int height);
    void release_frame_buffer(FrameBuffer& frame);
    void apply_cursor();
    void emit_key(std::uint32_t keycode);
    void repeat_keys();
    void push_wheel();
    void destroy_offer(std::uint32_t id);

    std::unique_ptr<Connection> m_connection;
    std::map<std::string, Global> m_globals;
    std::uint32_t m_registry = 0;
    std::uint32_t m_compositor = 0;
    std::uint32_t m_compositor_version = 0;
    std::uint32_t m_shm = 0;
    std::uint32_t m_wm_base = 0;
    std::uint32_t m_seat = 0;
    std::uint32_t m_decoration_manager = 0;
    std::uint32_t m_cursor_shape_manager = 0;
    std::uint32_t m_icon_manager = 0;
    std::uint32_t m_activation = 0; // xdg_activation_v1, where the compositor has it
    std::uint32_t m_data_device_manager = 0;
    std::uint32_t m_surface = 0;
    std::uint32_t m_xdg_surface = 0;
    std::uint32_t m_toplevel = 0;
    std::uint32_t m_decoration = 0;
    std::uint32_t m_pointer = 0;
    std::uint32_t m_keyboard = 0;
    std::uint32_t m_touch = 0;
    TouchGestures m_fingers; // a touchscreen's fingers, as pointer and scroll events
    std::uint32_t m_cursor_device = 0;
    // The input method (text-input-v3): enabled while the shell has a
    // caret to compose at, told where that caret is; what the method sends
    // is gathered and applied at its `done`.
    std::uint32_t m_text_input_manager = 0;
    std::uint32_t m_text_input = 0;
    bool m_text_input_entered = false; // the method's focus is on this surface
    bool m_text_input_enabled = false;
    std::optional<Rect> m_text_caret; // buffer pixels
    std::uint32_t m_text_input_serial = 0; // commits sent, which `done` echoes
    std::string m_pending_preedit;
    bool m_pending_preedit_set = false;
    std::string m_pending_commit;
    std::uint32_t m_data_device = 0;
    // A drag over the window: its offer, the serial of its enter, where it
    // is, and whether it was dropped (its offer then kept for the reading).
    std::uint32_t m_drag_offer = 0;
    std::uint32_t m_drag_serial = 0;
    int m_drag_x = 0;
    int m_drag_y = 0;
    bool m_drag_dropped = false;
    std::uint32_t m_viewporter = 0;
    std::uint32_t m_viewport = 0;
    std::uint32_t m_fractional_scale_manager = 0;
    std::uint32_t m_fractional_scale = 0;
    std::vector<std::uint32_t> m_output_names; // every wl_output the registry announced
    std::map<std::uint32_t, int> m_output_scales; // by bound object: the output's whole-number scale
    std::uint32_t m_entered_output = 0; // the output the surface was last told it is on

    // The logical size the compositor configured, in surface units, and the
    // display's scale: the buffer is the one times the other, and every
    // pointer position is scaled the same way before the shell sees it.
    // With the viewporter the buffer may be any size and the surface stays
    // at the logical one (a fractional scale needs that); without it the
    // whole-number scale goes on the surface and the buffer is that many
    // times the logical size.
    int m_width;
    int m_height;
    // The size the window last had while neither maximized, fullscreen nor
    // tiled, in surface units: what it goes back to when the compositor
    // leaves the size to it (a configure of 0 x 0), and what the next start
    // opens it at.
    int m_normal_width;
    int m_normal_height;
    double m_scale = 1;
    int m_buffer_width;
    int m_buffer_height;
    int m_buffer_scale = 1; // the whole-number scale on the surface, without a viewport
    int m_pending_width = 0;
    int m_pending_height = 0;
    bool m_configured = false;
    bool m_closed = false;
    // The frame: the compositor's through xdg-decoration where it offers
    // one and agrees to draw it, else the shell's.
    bool m_client_decorations = false;
    bool m_maximized = false; // from the toplevel's configure states
    bool m_fullscreen = false; // likewise
    bool m_tiled = false; // likewise: against an edge of the screen, or snapped to a half of it
    bool m_suspended = false; // likewise: nothing of the window is shown
    // Likewise; begun as the shell begins, in front, so that the first
    // configure that says otherwise is a change and is told.
    bool m_activated = true;
    // Whether the window was maximized when last not fullscreen: what the
    // next start opens it as. Begun as the start asked.
    bool m_placed_maximized = false;
    std::deque<WindowEvent> m_events;

    FrameBuffer m_frames[2];
    bool m_frame_callback_pending = false;

    // Frames drawn by the GPU from layers and handed to the compositor as
    // dmabufs: the compositor on the GPU, the layouts the display server
    // takes for the frame's format, and the buffers a frame is drawn into
    // in turn — one more than the two a display server holds at a time.
    struct LayersFrame {
        gpu::vulkan::Compositor::Target* target = nullptr;
        std::uint32_t buffer = 0;
        int width = 0;
        int height = 0;
        bool busy = false;
    };
    void setup_layers();
    void wait_for_frame_callback();
    void commit_buffer(std::uint32_t buffer, int width, int height, std::optional<Rect> changed = std::nullopt);
    bool ensure_layers_frame(LayersFrame& frame, int width, int height);
    void release_layers_frame(LayersFrame& frame);
    void stop_layers(std::string const& why);
    std::uint32_t m_dmabuf = 0;
    std::vector<std::uint64_t> m_dmabuf_modifiers;
    std::unique_ptr<gpu::vulkan::Compositor> m_gpu;
    std::shared_ptr<gpu::raster::PagePainter> m_page_painter; // offered to the pages while m_gpu is there
    std::shared_ptr<gpu::raster::PixelFetcher> m_pixel_fetcher; // reads back what the pages leave on the GPU, likewise
    void withdraw_page_painter();
    LayersFrame m_layers_frames[3];
    LayersFrame* m_layers_shown = nullptr;
    SharedMemory m_icon_memory;
    std::vector<std::uint32_t> m_icon_buffers;
    std::vector<int> m_icon_sizes;

    // Pointer
    int m_pointer_x = 0;
    int m_pointer_y = 0;
    std::uint32_t m_pointer_enter_serial = 0;
    bool m_pointer_inside = false;
    Cursor m_cursor = Cursor::Arrow;
    double m_axis_value = 0;
    int m_axis_discrete = 0;
    int m_axis_value120 = 0;
    int m_wheel_remainder120 = 0;
    double m_wheel_remainder = 0;

    // Keyboard
    std::optional<xkb::Keymap> m_keymap;
    std::uint32_t m_alt_mask = xkb::mod1_mask;
    std::uint32_t m_mods = 0;
    std::uint32_t m_group = 0;
    bool m_keyboard_focus = false;
    int m_repeat_rate = 25;
    int m_repeat_delay_ms = 600;
    std::uint32_t m_repeat_keycode = 0;
    std::chrono::steady_clock::time_point m_repeat_due;
    std::uint32_t m_input_serial = 0; // the latest key or button: what set_selection wants

    // Clipboard
    std::uint32_t m_data_source = 0;
    ClipboardContent m_clipboard;
    bool m_selection_is_ours = false;
    std::uint32_t m_selection_offer = 0;
    std::map<std::uint32_t, std::vector<std::string>> m_offers; // id -> mime types
};

namespace {
WaylandWindow* g_window = nullptr;
}

WaylandWindow* wayland_window()
{
    return g_window;
}

bool wayland_write_clipboard(WaylandWindow& window, ClipboardContent const& content)
{
    return window.write_clipboard(content);
}

bool wayland_start_clipboard_read(WaylandWindow& window, std::shared_ptr<ClipboardRead> const& read, std::function<void()> wake)
{
    return window.start_clipboard_read(read, std::move(wake));
}

bool wayland_clipboard_offers_content(WaylandWindow& window)
{
    return window.clipboard_offers_content();
}

std::optional<ClipboardContent> wayland_read_clipboard(WaylandWindow& window)
{
    return window.read_clipboard();
}

// --- Setup ------------------------------------------------------------------

WaylandWindow::WaylandWindow(std::unique_ptr<Connection> connection, WindowPlacement const& placement)
    : m_connection(std::move(connection))
    , m_width(placement.width)
    , m_height(placement.height)
    , m_normal_width(placement.width)
    , m_normal_height(placement.height)
    , m_buffer_width(placement.width)
    , m_buffer_height(placement.height)
    , m_placed_maximized(placement.maximized)
{
}

WaylandWindow::~WaylandWindow()
{
    if (g_window == this)
        g_window = nullptr;
    for (FrameBuffer& frame : m_frames)
        release_frame_buffer(frame);
    for (LayersFrame& frame : m_layers_frames)
        release_layers_frame(frame);
    withdraw_page_painter();
    m_gpu.reset();
    m_icon_memory.release();
    if (!m_connection->failed()) {
        if (m_text_input) {
            Request destroy(m_text_input, zwp_text_input_v3::destroy);
            send(destroy);
        }
        if (m_fractional_scale) {
            Request destroy(m_fractional_scale, wp_fractional_scale_v1::destroy);
            send(destroy);
        }
        if (m_viewport) {
            Request destroy(m_viewport, wp_viewport::destroy);
            send(destroy);
        }
        if (m_toplevel) {
            Request destroy(m_toplevel, xdg_toplevel::destroy);
            send(destroy);
        }
        if (m_xdg_surface) {
            Request destroy(m_xdg_surface, xdg_surface::destroy);
            send(destroy);
        }
        if (m_surface) {
            Request destroy(m_surface, wl_surface::destroy);
            send(destroy);
        }
        m_connection->flush();
    }
}

std::unique_ptr<Window> WaylandWindow::open(std::string const& title, WindowPlacement const& placement, Bitmap const* icon)
{
    std::string error;
    std::unique_ptr<Connection> connection = Connection::connect(error);
    if (!connection) {
        std::fprintf(stderr, "sashfold: no Wayland display: %s\n", error.c_str());
        return nullptr;
    }
    std::unique_ptr<WaylandWindow> window(new WaylandWindow(std::move(connection), placement));
    if (!window->setup(title, icon, error)) {
        std::fprintf(stderr, "sashfold: cannot open a Wayland window: %s\n", error.c_str());
        return nullptr;
    }
    g_window = window.get();
    return window;
}

std::uint32_t WaylandWindow::bind(std::string const& interface, std::uint32_t version)
{
    auto const found = m_globals.find(interface);
    if (found == m_globals.end())
        return 0;
    std::uint32_t const chosen = std::min(version, found->second.version);
    std::uint32_t const id = m_connection->allocate_id();
    Request request(m_registry, wl_registry::bind);
    request.uint(found->second.name).string(interface).uint(chosen).new_id(id);
    send(request);
    debug("bound %s version %u as object %u", interface.c_str(), chosen, id);
    return id;
}

bool WaylandWindow::setup(std::string const& title, Bitmap const* icon, std::string& error)
{
    m_registry = m_connection->allocate_id();
    m_connection->listen(m_registry, [this](std::uint16_t opcode, Message& message) {
        if (opcode == wl_registry::event_global) {
            std::uint32_t const name = message.uint();
            std::string const interface = message.string();
            std::uint32_t const version = message.uint();
            if (!m_globals.contains(interface)) // the first of a kind is ours
                m_globals[interface] = { name, version };
            if (interface == "wl_output" && version >= 2)
                m_output_names.push_back(name); // every output: the window may land on any
        }
    });
    Request get_registry(Connection::display_id, wl_display::get_registry);
    get_registry.new_id(m_registry);
    send(get_registry);
    if (!m_connection->roundtrip()) {
        error = m_connection->error();
        return false;
    }

    m_compositor = bind("wl_compositor", 6);
    m_compositor_version = std::min(6u, m_globals["wl_compositor"].version);
    m_shm = bind("wl_shm", 1);
    m_wm_base = bind("xdg_wm_base", 6);
    for (auto const& [required, id] : { std::pair("wl_compositor", m_compositor), std::pair("wl_shm", m_shm),
             std::pair("xdg_wm_base", m_wm_base) }) {
        if (id == 0) {
            error = std::string("the compositor does not offer ") + required;
            return false;
        }
    }
    m_connection->listen(m_wm_base, [this](std::uint16_t opcode, Message& message) {
        if (opcode == xdg_wm_base::event_ping) {
            Request pong(m_wm_base, xdg_wm_base::pong);
            pong.uint(message.uint());
            send(pong);
        }
    });
    m_seat = bind("wl_seat", 9);
    if (m_seat)
        listen_seat();
    m_text_input_manager = bind("zwp_text_input_manager_v3", 1);
    if (m_text_input_manager && m_seat) {
        m_text_input = m_connection->allocate_id();
        Request get_text_input(m_text_input_manager, zwp_text_input_manager_v3::get_text_input);
        get_text_input.new_id(m_text_input).object(m_seat);
        send(get_text_input);
        listen_text_input();
    }
    // Whether anyone is at the computer (platform/Presence.h): told when it
    // has gone unused for fifteen seconds, and when it is used again.
    if (std::uint32_t const notifier = m_seat ? bind("ext_idle_notifier_v1", 2) : 0) {
        constexpr std::uint32_t after_ms = 15000;
        bool const by_input = m_globals["ext_idle_notifier_v1"].version >= 2;
        std::uint32_t const notification = m_connection->allocate_id();
        m_connection->listen(notification, [](std::uint16_t opcode, Message&) {
            if (opcode == ext_idle_notification_v1::event_idled)
                set_unused(after_ms);
            else if (opcode == ext_idle_notification_v1::event_resumed)
                set_unused(0);
        });
        Request get_notification(notifier, by_input ? ext_idle_notifier_v1::get_input_idle_notification : ext_idle_notifier_v1::get_idle_notification);
        get_notification.new_id(notification).uint(after_ms).object(m_seat);
        send(get_notification);
    }
    // The frame is the shell's own, as Firefox's and Chrome's is: the window's
    // buttons sit on the tab strip, and a theme's frame — its color, its
    // picture — reaches the top edge of the window. A title bar the
    // compositor draws is one no theme of ours can dress. The compositor's
    // is asked for only when the reader says so: SASHFOLD_WAYLAND_CSD=0,
    // until the settings page has the switch both of those browsers have.
    char const* const frame_asked = std::getenv("SASHFOLD_WAYLAND_CSD");
    bool const system_title_bar = frame_asked && *frame_asked == '0';
    m_decoration_manager = system_title_bar ? bind("zxdg_decoration_manager_v1", 1) : 0;
    m_cursor_shape_manager = bind("wp_cursor_shape_manager_v1", 1);
    m_data_device_manager = bind("wl_data_device_manager", 3);
    if (m_data_device_manager && m_seat)
        listen_data_device();
    m_activation = bind("xdg_activation_v1", 1);
    m_icon_manager = bind("xdg_toplevel_icon_manager_v1", 1);
    if (m_icon_manager) {
        m_connection->listen(m_icon_manager, [this](std::uint16_t opcode, Message& message) {
            if (opcode == xdg_toplevel_icon_manager_v1::event_icon_size)
                m_icon_sizes.push_back(message.int_());
        });
    }
    // The display's scale: fractional-scale-v1 with the viewporter names it
    // exactly (1.5 on a laptop panel, say); a compositor without them but
    // with wl_compositor 6 says a whole number through the surface; older
    // ones leave the window at 1.
    m_viewporter = bind("wp_viewporter", 1);
    m_fractional_scale_manager = m_viewporter ? bind("wp_fractional_scale_manager_v1", 1) : 0;
    bind_outputs();

    m_surface = m_connection->allocate_id();
    Request create_surface(m_compositor, wl_compositor::create_surface);
    create_surface.new_id(m_surface);
    send(create_surface);
    listen_surface();
    if (m_viewporter) {
        m_viewport = m_connection->allocate_id();
        Request get_viewport(m_viewporter, wp_viewporter::get_viewport);
        get_viewport.new_id(m_viewport).object(m_surface);
        send(get_viewport);
    }
    if (m_fractional_scale_manager) {
        m_fractional_scale = m_connection->allocate_id();
        Request get_scale(m_fractional_scale_manager, wp_fractional_scale_manager_v1::get_fractional_scale);
        get_scale.new_id(m_fractional_scale).object(m_surface);
        send(get_scale);
        m_connection->listen(m_fractional_scale, [this](std::uint16_t opcode, Message& message) {
            if (opcode == wp_fractional_scale_v1::event_preferred_scale)
                apply_scale(static_cast<double>(message.uint()) / 120.0);
        });
    }

    m_xdg_surface = m_connection->allocate_id();
    Request get_xdg_surface(m_wm_base, xdg_wm_base::get_xdg_surface);
    get_xdg_surface.new_id(m_xdg_surface).object(m_surface);
    send(get_xdg_surface);
    m_connection->listen(m_xdg_surface, [this](std::uint16_t opcode, Message& message) {
        if (opcode != xdg_surface::event_configure)
            return;
        std::uint32_t const serial = message.uint();
        Request ack(m_xdg_surface, xdg_surface::ack_configure);
        ack.uint(serial);
        send(ack);
        bool const free = !m_maximized && !m_fullscreen && !m_tiled;
        // A size of 0 x 0 leaves it to the window: one that comes back from
        // maximized, fullscreen or tiled takes the size it had before — or,
        // opened maximized, the one it was given to open at.
        if (m_pending_width <= 0 && m_pending_height <= 0 && free) {
            m_pending_width = m_normal_width;
            m_pending_height = m_normal_height;
        }
        if (m_pending_width > 0 && m_pending_height > 0
            && (m_pending_width != m_width || m_pending_height != m_height)) {
            m_width = m_pending_width;
            m_height = m_pending_height;
            size_changed();
        }
        if (free) {
            m_normal_width = m_width;
            m_normal_height = m_height;
        }
        if (!m_fullscreen)
            m_placed_maximized = m_maximized;
        m_pending_width = 0;
        m_pending_height = 0;
        debug("configure serial %u: %d x %d at scale %.3f (buffer %d x %d)", serial, m_width, m_height, m_scale,
            m_buffer_width, m_buffer_height);
        m_configured = true;
    });

    m_toplevel = m_connection->allocate_id();
    Request get_toplevel(m_xdg_surface, xdg_surface::get_toplevel);
    get_toplevel.new_id(m_toplevel);
    send(get_toplevel);
    m_connection->listen(m_toplevel, [this](std::uint16_t opcode, Message& message) {
        switch (opcode) {
        case xdg_toplevel::event_configure: {
            m_pending_width = message.int_();
            m_pending_height = message.int_();
            // The states: whether the window is maximized is what the
            // shell's own maximize button toggles against, and whether it
            // is the one in front is what the shell draws its frame by.
            std::span<std::uint8_t const> const states = message.array();
            bool maximized = false;
            bool fullscreen = false;
            bool tiled = false;
            bool activated = false;
            bool suspended = false;
            for (std::size_t i = 0; i + 4 <= states.size(); i += 4) {
                std::uint32_t const state = static_cast<std::uint32_t>(states[i]) | (static_cast<std::uint32_t>(states[i + 1]) << 8)
                    | (static_cast<std::uint32_t>(states[i + 2]) << 16) | (static_cast<std::uint32_t>(states[i + 3]) << 24);
                if (state == xdg_toplevel::state_maximized)
                    maximized = true;
                if (state == xdg_toplevel::state_fullscreen)
                    fullscreen = true;
                if (state >= xdg_toplevel::state_tiled_left && state <= xdg_toplevel::state_tiled_bottom)
                    tiled = true;
                if (state == xdg_toplevel::state_activated)
                    activated = true;
                if (state == xdg_toplevel::state_suspended)
                    suspended = true;
            }
            m_maximized = maximized;
            m_fullscreen = fullscreen;
            m_tiled = tiled;
            if (activated != m_activated) {
                m_activated = activated;
                debug("window %s", activated ? "activated" : "deactivated");
                WindowEvent event;
                event.kind = WindowEvent::Kind::Active;
                event.active = activated;
                push(event);
            }
            // Minimized, wholly covered or on another desktop, the compositor
            // says the window is suspended: what only moves to be looked at
            // — a theme's pictures — stops until it is shown again.
            if (suspended != m_suspended) {
                m_suspended = suspended;
                debug("window %s", suspended ? "suspended" : "shown again");
                WindowEvent event;
                event.kind = WindowEvent::Kind::Visible;
                event.visible = !suspended;
                push(event);
            }
            break;
        }
        case xdg_toplevel::event_close: {
            WindowEvent event;
            event.kind = WindowEvent::Kind::Close;
            push(event);
            break;
        }
        case xdg_toplevel::event_configure_bounds: {
            int const bound_width = message.int_();
            int const bound_height = message.int_();
            if (!m_configured && bound_width > 0 && bound_height > 0
                && (bound_width < m_width || bound_height < m_height)) {
                m_width = std::min(m_width, bound_width);
                m_height = std::min(m_height, bound_height);
                m_normal_width = m_width; // a size remembered from a larger display, made to fit this one
                m_normal_height = m_height;
                size_changed(); // the buffer and the viewport follow the smaller window
            }
            break;
        }
        default:
            break;
        }
    });
    set_title(title);
    Request set_app_id(m_toplevel, xdg_toplevel::set_app_id);
    set_app_id.string(app_id);
    send(set_app_id);
    Request set_min_size(m_toplevel, xdg_toplevel::set_min_size);
    set_min_size.int_(320).int_(240);
    send(set_min_size);

    // The frame: the compositor's where it offers xdg-decoration and agrees
    // to draw it; the shell's on a compositor without the protocol (GNOME),
    // or one that answers client-side.
    m_client_decorations = m_decoration_manager == 0;
    if (m_decoration_manager) {
        m_decoration = m_connection->allocate_id();
        Request get_decoration(m_decoration_manager, zxdg_decoration_manager_v1::get_toplevel_decoration);
        get_decoration.new_id(m_decoration).object(m_toplevel);
        send(get_decoration);
        m_connection->listen(m_decoration, [this](std::uint16_t opcode, Message& message) {
            if (opcode != zxdg_toplevel_decoration_v1::event_configure)
                return;
            std::uint32_t const mode = message.uint();
            m_client_decorations = mode == zxdg_toplevel_decoration_v1::mode_client_side;
            debug("decoration mode %u (2 = the compositor's, 1 = the shell's)", mode);
        });
        Request set_mode(m_decoration, zxdg_toplevel_decoration_v1::set_mode);
        set_mode.uint(zxdg_toplevel_decoration_v1::mode_server_side);
        send(set_mode);
    }

    // The seat's capabilities and the icon sizes arrive in this roundtrip.
    if (!m_connection->roundtrip()) {
        error = m_connection->error();
        return false;
    }
    if (m_icon_manager && icon)
        upload_icon(*icon);

    // Opened maximized, as the window was when the last run ended: asked
    // before the first commit, so that the first configure is the
    // maximized size and no frame is ever shown at the other.
    if (m_placed_maximized) {
        Request maximize(m_toplevel, xdg_toplevel::set_maximized);
        send(maximize);
    }

    // The initial commit carries no buffer; the compositor answers with the
    // first configure, and only then may a frame be attached.
    Request commit(m_surface, wl_surface::commit);
    send(commit);
    auto const deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
    while (!m_configured && !m_connection->failed() && std::chrono::steady_clock::now() < deadline)
        m_connection->dispatch(100);
    if (m_connection->failed()) {
        error = m_connection->error();
        return false;
    }
    if (!m_configured) {
        error = "the compositor never configured the window";
        return false;
    }
    setup_layers();
    return true;
}

// The surface's own events: a whole-number preferred scale (wl_compositor
// 6) stands in when the fractional protocol is not offered, and the output
// the surface enters is the last resort, its own scale.
void WaylandWindow::listen_surface()
{
    m_connection->listen(m_surface, [this](std::uint16_t opcode, Message& message) {
        if (opcode == wl_surface::event_preferred_buffer_scale) {
            int const preferred = message.int_();
            debug("the compositor prefers buffer scale %d", preferred);
            if (!m_fractional_scale)
                apply_scale(static_cast<double>(preferred));
        } else if (opcode == wl_surface::event_enter) {
            m_entered_output = message.object();
            auto const known = m_output_scales.find(m_entered_output);
            debug("entered output %u (scale %d)", m_entered_output, known == m_output_scales.end() ? 0 : known->second);
            output_scale_changed();
        } else if (opcode == wl_surface::event_leave) {
            if (message.object() == m_entered_output)
                m_entered_output = 0;
        }
    });
}

// Every output the registry announced, bound for its scale event: what
// the window is scaled by when the compositor offers neither the
// fractional protocol nor a preferred buffer scale, and what the debug
// log says about the display either way.
void WaylandWindow::bind_outputs()
{
    for (std::uint32_t const name : m_output_names) {
        std::uint32_t const id = m_connection->allocate_id();
        Request request(m_registry, wl_registry::bind);
        request.uint(name).string("wl_output").uint(2).new_id(id);
        send(request);
        m_output_scales[id] = 1;
        m_connection->listen(id, [this, id](std::uint16_t opcode, Message& message) {
            if (opcode != wl_output::event_scale)
                return;
            m_output_scales[id] = message.int_();
            debug("output %u has scale %d", id, m_output_scales[id]);
            if (m_entered_output == id)
                output_scale_changed();
        });
    }
}

void WaylandWindow::output_scale_changed()
{
    if (m_fractional_scale || m_compositor_version >= 6)
        return; // a better source speaks for the display
    auto const known = m_output_scales.find(m_entered_output);
    if (known != m_output_scales.end() && known->second >= 1)
        apply_scale(static_cast<double>(known->second));
}

// The display's scale from here on: the buffer follows the logical size
// at it, the shell hears the new scale and then the new size.
void WaylandWindow::apply_scale(double scale)
{
    if (!(scale > 0) || scale > 8 || scale == m_scale)
        return;
    m_scale = scale;
    debug("scale %.3f", m_scale);
    m_fingers.set_slop(static_cast<int>(std::lround(10 * m_scale)));
    WindowEvent event;
    event.kind = WindowEvent::Kind::Scale;
    event.scale = static_cast<float>(m_scale);
    push(event);
    size_changed();
}

// The logical size or the scale changed: the buffer size follows, the
// surface is told how the buffer maps onto it, and the shell hears the
// size the next frame must have.
void WaylandWindow::size_changed()
{
    if (m_viewport) {
        m_buffer_width = std::max(1, static_cast<int>(std::lround(m_width * m_scale)));
        m_buffer_height = std::max(1, static_cast<int>(std::lround(m_height * m_scale)));
        Request destination(m_viewport, wp_viewport::set_destination);
        destination.int_(m_width).int_(m_height);
        send(destination);
    } else {
        int const whole = std::clamp(static_cast<int>(std::lround(m_scale)), 1, 8);
        if (whole != m_buffer_scale && m_compositor_version >= 3) {
            m_buffer_scale = whole;
            Request set_scale(m_surface, wl_surface::set_buffer_scale);
            set_scale.int_(whole);
            send(set_scale);
        }
        m_buffer_width = m_width * m_buffer_scale;
        m_buffer_height = m_height * m_buffer_scale;
    }
    WindowEvent event;
    event.kind = WindowEvent::Kind::Resize;
    event.width = m_buffer_width;
    event.height = m_buffer_height;
    push(event);
}

void WaylandWindow::listen_seat()
{
    m_connection->listen(m_seat, [this](std::uint16_t opcode, Message& message) {
        if (opcode != wl_seat::event_capabilities)
            return;
        std::uint32_t const capabilities = message.uint();
        if ((capabilities & wl_seat::capability_pointer) && !m_pointer) {
            m_pointer = m_connection->allocate_id();
            Request get_pointer(m_seat, wl_seat::get_pointer);
            get_pointer.new_id(m_pointer);
            send(get_pointer);
            listen_pointer();
            if (m_cursor_shape_manager) {
                m_cursor_device = m_connection->allocate_id();
                Request get_device(m_cursor_shape_manager, wp_cursor_shape_manager_v1::get_pointer);
                get_device.new_id(m_cursor_device).object(m_pointer);
                send(get_device);
            }
        }
        if ((capabilities & wl_seat::capability_keyboard) && !m_keyboard) {
            m_keyboard = m_connection->allocate_id();
            Request get_keyboard(m_seat, wl_seat::get_keyboard);
            get_keyboard.new_id(m_keyboard);
            send(get_keyboard);
            listen_keyboard();
        }
        if ((capabilities & wl_seat::capability_touch) && !m_touch) {
            m_touch = m_connection->allocate_id();
            Request get_touch(m_seat, wl_seat::get_touch);
            get_touch.new_id(m_touch);
            send(get_touch);
            listen_touch();
        }
    });
}

// A touchscreen: each finger's position in surface units, scaled to buffer
// pixels and told to the gesture reader, whose events go out at the frame.
void WaylandWindow::listen_touch()
{
    m_fingers.set_slop(static_cast<int>(std::lround(10 * m_scale)));
    m_connection->listen(m_touch, [this](std::uint16_t opcode, Message& message) {
        std::vector<WindowEvent> out;
        switch (opcode) {
        case wl_touch::event_down: {
            m_input_serial = message.uint();
            message.uint(); // time
            message.object(); // the surface: ours, the only one
            int const id = message.int_();
            int const x = static_cast<int>(std::floor(message.fixed() * m_scale));
            int const y = static_cast<int>(std::floor(message.fixed() * m_scale));
            m_fingers.down(id, x, y, out);
            break;
        }
        case wl_touch::event_up: {
            m_input_serial = message.uint();
            message.uint(); // time
            m_fingers.up(message.int_(), out);
            break;
        }
        case wl_touch::event_motion: {
            message.uint(); // time
            int const id = message.int_();
            int const x = static_cast<int>(std::floor(message.fixed() * m_scale));
            int const y = static_cast<int>(std::floor(message.fixed() * m_scale));
            m_fingers.motion(id, x, y, out);
            break;
        }
        case wl_touch::event_cancel:
            m_fingers.cancel(out);
            break;
        default:
            break; // frame, shape, orientation
        }
        for (WindowEvent const& event : out)
            push(event);
    });
}

// The input method, text-input-v3: while the shell has a caret to compose
// at, the method is enabled and told where the caret is; what it sends —
// composing text, text to commit — is gathered and applied at its `done`.
// Surrounding text is never offered, so a request to delete some has
// nothing to refer to and is read past.
void WaylandWindow::listen_text_input()
{
    m_connection->listen(m_text_input, [this](std::uint16_t opcode, Message& message) {
        switch (opcode) {
        case zwp_text_input_v3::event_enter:
            message.object(); // the surface: ours
            m_text_input_entered = true;
            m_text_input_enabled = false;
            debug("text input: the input method is here");
            sync_text_input();
            break;
        case zwp_text_input_v3::event_leave:
            message.object();
            m_text_input_entered = false;
            m_text_input_enabled = false;
            debug("text input: the input method left");
            break;
        case zwp_text_input_v3::event_preedit_string:
            m_pending_preedit = message.string();
            message.int_(); // cursor_begin
            message.int_(); // cursor_end
            m_pending_preedit_set = true;
            break;
        case zwp_text_input_v3::event_commit_string:
            m_pending_commit = message.string();
            break;
        case zwp_text_input_v3::event_delete_surrounding_text:
            message.uint(); // before
            message.uint(); // after: nothing was offered to delete
            break;
        case zwp_text_input_v3::event_done: {
            std::uint32_t const serial = message.uint();
            debug("text input: done %u (commit %zu bytes, preedit %s)", serial, m_pending_commit.size(),
                m_pending_preedit_set ? "set" : "unchanged");
            apply_text_input_done();
            break;
        }
        default:
            break;
        }
    });
}

// The method's answer, in the order the protocol names: the text to
// commit becomes typed text, then the composing text is shown (or, when
// the method sent none, cleared, since a commit ends a composition).
void WaylandWindow::apply_text_input_done()
{
    if (!m_pending_commit.empty()) {
        // The committed text whole, without the control characters a
        // method has no business sending as text.
        std::string text;
        std::size_t i = 0;
        std::string const& given = m_pending_commit;
        while (i < given.size()) {
            unsigned char const lead = static_cast<unsigned char>(given[i]);
            std::size_t const length = lead < 0x80 ? 1 : (lead >> 5) == 0x6 ? 2 : (lead >> 4) == 0xe ? 3 : (lead >> 3) == 0x1e ? 4 : 1;
            if (!(length == 1 && (lead < 0x20 || lead == 0x7f)))
                text.append(given, i, std::min(length, given.size() - i));
            i += length;
        }
        if (!text.empty()) {
            WindowEvent committed;
            committed.kind = WindowEvent::Kind::Commit;
            committed.commit = std::move(text);
            push(committed);
        }
    }
    if (m_pending_preedit_set || !m_pending_commit.empty()) {
        WindowEvent composing;
        composing.kind = WindowEvent::Kind::Preedit;
        composing.preedit = m_pending_preedit_set ? m_pending_preedit : std::string();
        push(composing);
    }
    m_pending_commit.clear();
    m_pending_preedit.clear();
    m_pending_preedit_set = false;
}

// Tells the method whether there is a caret and where: enabled with its
// content type and rectangle when a field has focus, disabled when none
// has; every change is one commit, whose serial `done` echoes.
void WaylandWindow::sync_text_input()
{
    if (!m_text_input || !m_text_input_entered)
        return;
    if (m_text_caret) {
        if (!m_text_input_enabled) {
            Request enable(m_text_input, zwp_text_input_v3::enable);
            send(enable);
            Request content(m_text_input, zwp_text_input_v3::set_content_type);
            content.uint(zwp_text_input_v3::content_hint_none).uint(zwp_text_input_v3::content_purpose_normal);
            send(content);
            m_text_input_enabled = true;
        }
        // Buffer pixels to surface units.
        double const s = m_scale > 0 ? m_scale : 1;
        Request rectangle(m_text_input, zwp_text_input_v3::set_cursor_rectangle);
        rectangle.int_(static_cast<std::int32_t>(std::lround(m_text_caret->x / s)))
            .int_(static_cast<std::int32_t>(std::lround(m_text_caret->y / s)))
            .int_(std::max(1, static_cast<int>(std::lround(m_text_caret->width / s))))
            .int_(std::max(1, static_cast<int>(std::lround(m_text_caret->height / s))));
        send(rectangle);
    } else {
        if (!m_text_input_enabled)
            return;
        Request disable(m_text_input, zwp_text_input_v3::disable);
        send(disable);
        m_text_input_enabled = false;
    }
    Request commit(m_text_input, zwp_text_input_v3::commit);
    send(commit);
    ++m_text_input_serial;
    m_connection->flush();
}

void WaylandWindow::set_text_input(std::optional<Rect> const& caret)
{
    if (caret == m_text_caret)
        return;
    m_text_caret = caret;
    sync_text_input();
}

// The frame's requests, each on the serial of the press that made it: the
// compositor moves or resizes the window along with the pointer from here.
void WaylandWindow::begin_move()
{
    if (!m_toplevel || !m_seat || m_input_serial == 0)
        return;
    debug("move on serial %u", m_input_serial);
    Request move(m_toplevel, xdg_toplevel::move);
    move.object(m_seat).uint(m_input_serial);
    send(move);
    m_connection->flush();
}

void WaylandWindow::begin_resize(WindowEdge edge)
{
    if (!m_toplevel || !m_seat || m_input_serial == 0)
        return;
    std::uint32_t edges = 0;
    switch (edge) {
    case WindowEdge::Top: edges = xdg_toplevel::edge_top; break;
    case WindowEdge::Bottom: edges = xdg_toplevel::edge_bottom; break;
    case WindowEdge::Left: edges = xdg_toplevel::edge_left; break;
    case WindowEdge::Right: edges = xdg_toplevel::edge_right; break;
    case WindowEdge::TopLeft: edges = xdg_toplevel::edge_top | xdg_toplevel::edge_left; break;
    case WindowEdge::TopRight: edges = xdg_toplevel::edge_top | xdg_toplevel::edge_right; break;
    case WindowEdge::BottomLeft: edges = xdg_toplevel::edge_bottom | xdg_toplevel::edge_left; break;
    case WindowEdge::BottomRight: edges = xdg_toplevel::edge_bottom | xdg_toplevel::edge_right; break;
    }
    debug("resize edges %u on serial %u", edges, m_input_serial);
    Request resize(m_toplevel, xdg_toplevel::resize);
    resize.object(m_seat).uint(m_input_serial).uint(edges);
    send(resize);
    m_connection->flush();
}

void WaylandWindow::minimize()
{
    if (!m_toplevel)
        return;
    debug("minimize");
    Request request(m_toplevel, xdg_toplevel::set_minimized);
    send(request);
    m_connection->flush();
}

// xdg-activation-v1: the token goes with the surface to the compositor,
// which decides. With none, one is asked for in the window's own name.
void WaylandWindow::activate(std::string const& token)
{
    if (!m_activation || !m_surface)
        return;
    if (!token.empty()) {
        debug("activate with a token handed over");
        Request activate(m_activation, xdg_activation_v1::activate);
        activate.string(token).object(m_surface);
        send(activate);
        m_connection->flush();
        return;
    }
    std::uint32_t const asked = m_connection->allocate_id();
    Request get(m_activation, xdg_activation_v1::get_activation_token);
    get.new_id(asked);
    send(get);
    Request set_surface(asked, xdg_activation_token_v1::set_surface);
    set_surface.object(m_surface);
    send(set_surface);
    m_connection->listen(asked, [this, asked](std::uint16_t opcode, Message& message) {
        if (opcode != xdg_activation_token_v1::event_done)
            return;
        std::string const own = message.string();
        Request destroy(asked, xdg_activation_token_v1::destroy);
        send(destroy);
        m_connection->forget(asked);
        if (own.empty() || !m_surface)
            return;
        debug("activate with a token of the window's own");
        Request activate(m_activation, xdg_activation_v1::activate);
        activate.string(own).object(m_surface);
        send(activate);
        m_connection->flush();
    });
    Request commit(asked, xdg_activation_token_v1::commit);
    send(commit);
    m_connection->flush();
}

std::optional<WindowPlacement> WaylandWindow::placement() const
{
    WindowPlacement placement;
    placement.width = m_normal_width;
    placement.height = m_normal_height;
    placement.maximized = m_placed_maximized;
    return placement;
}

void WaylandWindow::toggle_maximize()
{
    if (!m_toplevel)
        return;
    debug("%s", m_maximized ? "unmaximize" : "maximize");
    Request request(m_toplevel, m_maximized ? xdg_toplevel::unset_maximized : xdg_toplevel::set_maximized);
    send(request);
    m_connection->flush();
}

void WaylandWindow::set_fullscreen(bool fullscreen)
{
    if (!m_toplevel)
        return;
    debug("%s", fullscreen ? "fullscreen" : "leave fullscreen");
    Request request(m_toplevel, fullscreen ? xdg_toplevel::set_fullscreen : xdg_toplevel::unset_fullscreen);
    if (fullscreen)
        request.object(0); // no output named: the compositor picks the one the window is on
    send(request);
    m_connection->flush();
}

void WaylandWindow::listen_pointer()
{
    m_connection->listen(m_pointer, [this](std::uint16_t opcode, Message& message) {
        switch (opcode) {
        case wl_pointer::event_enter: {
            m_pointer_enter_serial = message.uint();
            message.object();
            m_pointer_x = static_cast<int>(std::floor(message.fixed() * m_scale));
            m_pointer_y = static_cast<int>(std::floor(message.fixed() * m_scale));
            m_pointer_inside = true;
            apply_cursor();
            WindowEvent event;
            event.kind = WindowEvent::Kind::MouseMove;
            event.x = m_pointer_x;
            event.y = m_pointer_y;
            push(event);
            break;
        }
        case wl_pointer::event_leave:
            m_pointer_inside = false;
            break;
        case wl_pointer::event_motion: {
            message.uint(); // time
            // Surface units to buffer pixels: the shell's coordinates.
            m_pointer_x = static_cast<int>(std::floor(message.fixed() * m_scale));
            m_pointer_y = static_cast<int>(std::floor(message.fixed() * m_scale));
            WindowEvent event;
            event.kind = WindowEvent::Kind::MouseMove;
            event.x = m_pointer_x;
            event.y = m_pointer_y;
            push(event);
            break;
        }
        case wl_pointer::event_button: {
            m_input_serial = message.uint();
            message.uint(); // time
            std::uint32_t const button = message.uint();
            std::uint32_t const state = message.uint();
            int number = 0;
            if (button == wl_pointer::btn_left)
                number = 1;
            else if (button == wl_pointer::btn_middle)
                number = 2;
            else if (button == wl_pointer::btn_right)
                number = 3;
            if (number == 0)
                break;
            WindowEvent event;
            event.kind = state == wl_pointer::button_state_pressed ? WindowEvent::Kind::MouseDown
                                                                   : WindowEvent::Kind::MouseUp;
            event.x = m_pointer_x;
            event.y = m_pointer_y;
            event.button = number;
            event.modifiers.ctrl = (m_mods & xkb::control_mask) != 0;
            event.modifiers.shift = (m_mods & xkb::shift_mask) != 0;
            event.modifiers.alt = (m_mods & m_alt_mask) != 0;
            push(event);
            break;
        }
        case wl_pointer::event_axis: {
            message.uint(); // time
            std::uint32_t const axis = message.uint();
            double const value = message.fixed();
            if (axis == wl_pointer::axis_vertical_scroll)
                m_axis_value += value;
            break;
        }
        case wl_pointer::event_axis_discrete: {
            std::uint32_t const axis = message.uint();
            std::int32_t const discrete = message.int_();
            if (axis == wl_pointer::axis_vertical_scroll)
                m_axis_discrete += discrete;
            break;
        }
        case wl_pointer::event_axis_value120: {
            std::uint32_t const axis = message.uint();
            std::int32_t const value120 = message.int_();
            if (axis == wl_pointer::axis_vertical_scroll)
                m_axis_value120 += value120;
            break;
        }
        case wl_pointer::event_frame:
            push_wheel();
            break;
        default:
            break; // axis_source, axis_stop, axis_relative_direction
        }
    });
}

// A wheel notch is 120 in value120 terms, one in discrete terms and 15
// surface units on a continuous axis. Wayland's positive is toward the
// bottom of the page; the shell's positive rolls away from the user.
void WaylandWindow::push_wheel()
{
    int notches = 0;
    if (m_axis_value120 != 0) {
        m_wheel_remainder120 += m_axis_value120;
        notches = m_wheel_remainder120 / 120;
        m_wheel_remainder120 -= notches * 120;
    } else if (m_axis_discrete != 0) {
        notches = m_axis_discrete;
    } else if (m_axis_value != 0) {
        m_wheel_remainder += m_axis_value / 15.0;
        notches = static_cast<int>(m_wheel_remainder);
        m_wheel_remainder -= notches;
    }
    m_axis_value = 0;
    m_axis_discrete = 0;
    m_axis_value120 = 0;
    if (notches == 0)
        return;
    WindowEvent event;
    event.kind = WindowEvent::Kind::Wheel;
    event.x = m_pointer_x;
    event.y = m_pointer_y;
    event.wheel = -notches;
    event.modifiers.ctrl = (m_mods & xkb::control_mask) != 0;
    event.modifiers.shift = (m_mods & xkb::shift_mask) != 0;
    event.modifiers.alt = (m_mods & m_alt_mask) != 0;
    push(event);
}

void WaylandWindow::listen_keyboard()
{
    m_connection->listen(
        m_keyboard,
        [this](std::uint16_t opcode, Message& message) {
            switch (opcode) {
            case wl_keyboard::event_keymap: {
                std::uint32_t const format = message.uint();
                int const fd = message.fd();
                std::uint32_t const size = message.uint();
                if (fd < 0)
                    break;
                debug("keymap: format %u, %u bytes", format, size);
                if (format == wl_keyboard::keymap_format_xkb_v1 && size > 0) {
                    void* const mapped = mmap(nullptr, size, PROT_READ, MAP_PRIVATE, fd, 0);
                    if (mapped != mmap_failed) {
                        char const* const text = static_cast<char const*>(mapped);
                        std::string_view const keymap_text(text, strnlen(text, size));
                        m_keymap = xkb::Keymap::parse(keymap_text);
                        if (debug_enabled()) {
                            // The instrument for a keymap the parser refuses: the text itself.
                            char const* runtime = std::getenv("XDG_RUNTIME_DIR");
                            std::string const path = std::string(runtime ? runtime : "/tmp") + "/sashfold-keymap.xkb";
                            if (FILE* dump = std::fopen(path.c_str(), "wb")) {
                                std::fwrite(keymap_text.data(), 1, keymap_text.size(), dump);
                                std::fclose(dump);
                                debug("keymap: text written to %s (parsed: %s)", path.c_str(), m_keymap ? "yes" : "NO");
                            }
                        }
                        munmap(mapped, size);
                    } else {
                        debug("keymap: mmap failed: %s", std::strerror(errno));
                    }
                }
                ::close(fd);
                if (m_keymap) {
                    m_alt_mask = xkb::mod1_mask | m_keymap->modifier_mask("Alt");
                    debug("keymap: %zu keys, %zu types, alt mask 0x%x", m_keymap->key_count(),
                        m_keymap->type_count(), m_alt_mask);
                } else {
                    std::fprintf(stderr, "sashfold: the compositor's keymap could not be read; keys will not type\n");
                }
                break;
            }
            case wl_keyboard::event_enter:
                m_input_serial = message.uint();
                m_keyboard_focus = true;
                break;
            case wl_keyboard::event_leave:
                m_keyboard_focus = false;
                m_repeat_keycode = 0;
                break;
            case wl_keyboard::event_key: {
                m_input_serial = message.uint();
                message.uint(); // time
                std::uint32_t const keycode = message.uint() + 8; // evdev to xkb
                std::uint32_t const state = message.uint();
                if (state == wl_keyboard::key_state_pressed) {
                    emit_key(keycode);
                } else if (keycode == m_repeat_keycode) {
                    m_repeat_keycode = 0;
                }
                break;
            }
            case wl_keyboard::event_modifiers: {
                message.uint(); // serial
                std::uint32_t const depressed = message.uint();
                std::uint32_t const latched = message.uint();
                std::uint32_t const locked = message.uint();
                m_group = message.uint();
                m_mods = depressed | latched | locked;
                break;
            }
            case wl_keyboard::event_repeat_info:
                m_repeat_rate = message.int_();
                m_repeat_delay_ms = message.int_();
                break;
            default:
                break;
            }
        },
        { wl_keyboard::event_keymap });
}

void WaylandWindow::emit_key(std::uint32_t keycode)
{
    if (!m_keymap)
        return;
    std::uint32_t const keysym = m_keymap->keysym(keycode, m_mods, m_group);
    WindowEvent key_event;
    key_event.kind = WindowEvent::Kind::KeyDown;
    key_event.key.ctrl = (m_mods & xkb::control_mask) != 0;
    key_event.key.shift = (m_mods & xkb::shift_mask) != 0;
    key_event.key.alt = (m_mods & m_alt_mask) != 0;
    key_event.key.key = named_key(keysym);
    if (key_event.key.key == Key::None) {
        char32_t letter = shortcut_letter(m_keymap->keysym(keycode, 0, m_group));
        if (letter == 0)
            letter = shortcut_letter(m_keymap->keysym(keycode, 0, 0)); // the Latin group of a Cyrillic layout
        if (letter == 0 && keysym >= 0xff80 && keysym <= 0xffbd) // KP_Space .. KP_Equal
            letter = shortcut_letter(keysym); // a keypad digit, which is one only with Num Lock on
        if (letter != 0) {
            key_event.key.key = Key::Letter;
            key_event.key.letter = letter;
            key_event.key.produced = xkb::keysym_code_point(keysym);
        }
    }
    bool produced = false;
    if (key_event.key.key != Key::None) {
        push(key_event);
        produced = true;
    }
    char32_t const code_point = xkb::keysym_code_point(keysym);
    if (code_point >= 0x20 && code_point != 0x7f && !key_event.key.ctrl && !key_event.key.alt) {
        WindowEvent text;
        text.kind = WindowEvent::Kind::Text;
        text.text = code_point;
        push(text);
        produced = true;
    }
    debug("key %u -> keysym 0x%x, mods 0x%x, group %u%s", keycode, keysym, m_mods, m_group,
        produced ? "" : " (nothing for the shell)");
    if (m_repeat_keycode != keycode) {
        // A held key repeats after the delay, at the rate: the compositor
        // tells both, the client does the repeating.
        if (produced && !xkb::keysym_is_modifier(keysym) && m_repeat_rate > 0) {
            m_repeat_keycode = keycode;
            m_repeat_due = std::chrono::steady_clock::now() + std::chrono::milliseconds(m_repeat_delay_ms);
        } else {
            m_repeat_keycode = 0;
        }
    }
}

void WaylandWindow::repeat_keys()
{
    if (m_repeat_keycode == 0 || !m_keyboard_focus || m_repeat_rate <= 0)
        return;
    auto const now = std::chrono::steady_clock::now();
    if (now < m_repeat_due)
        return;
    std::uint32_t const keycode = m_repeat_keycode;
    emit_key(keycode);
    auto const interval = std::chrono::milliseconds(std::max(1, 1000 / m_repeat_rate));
    m_repeat_due += interval;
    if (m_repeat_due < now) // a long block: one repeat, then back on the clock
        m_repeat_due = now + interval;
}

void WaylandWindow::listen_data_device()
{
    m_data_device = m_connection->allocate_id();
    Request get_device(m_data_device_manager, wl_data_device_manager::get_data_device);
    get_device.new_id(m_data_device).object(m_seat);
    send(get_device);
    m_connection->listen(m_data_device, [this](std::uint16_t opcode, Message& message) {
        switch (opcode) {
        case wl_data_device::event_data_offer: {
            std::uint32_t const id = message.new_id();
            m_offers[id] = {};
            m_connection->listen(id, [this, id](std::uint16_t offer_opcode, Message& offer_message) {
                if (offer_opcode == wl_data_offer::event_offer)
                    m_offers[id].push_back(offer_message.string());
            });
            break;
        }
        case wl_data_device::event_enter: {
            // A drag over the window: its offer kept until it leaves or is
            // dropped, refused until the shell says what a drop would do.
            std::uint32_t const serial = message.uint();
            message.object(); // surface
            m_drag_x = static_cast<int>(std::floor(message.fixed() * m_scale));
            m_drag_y = static_cast<int>(std::floor(message.fixed() * m_scale));
            std::uint32_t const id = message.object();
            if (m_drag_offer && m_drag_offer != id)
                destroy_offer(m_drag_offer);
            m_drag_offer = id;
            m_drag_serial = serial;
            m_drag_dropped = false;
            if (!id)
                break;
            WindowEvent event;
            event.kind = WindowEvent::Kind::DragEnter;
            event.x = m_drag_x;
            event.y = m_drag_y;
            event.drag_formats = m_offers[id];
            push(event);
            break;
        }
        case wl_data_device::event_leave: {
            if (m_drag_offer && !m_drag_dropped)
                destroy_offer(m_drag_offer);
            if (!m_drag_dropped)
                m_drag_offer = 0;
            WindowEvent event;
            event.kind = WindowEvent::Kind::DragLeave;
            push(event);
            break;
        }
        case wl_data_device::event_motion: {
            message.uint(); // time
            m_drag_x = static_cast<int>(std::floor(message.fixed() * m_scale));
            m_drag_y = static_cast<int>(std::floor(message.fixed() * m_scale));
            WindowEvent event;
            event.kind = WindowEvent::Kind::DragMove;
            event.x = m_drag_x;
            event.y = m_drag_y;
            push(event);
            break;
        }
        case wl_data_device::event_drop: {
            m_drag_dropped = true;
            WindowEvent event;
            event.kind = WindowEvent::Kind::DragDrop;
            event.x = m_drag_x;
            event.y = m_drag_y;
            push(event);
            break;
        }
        case wl_data_device::event_selection: {
            std::uint32_t const id = message.object();
            if (m_selection_offer && m_selection_offer != id)
                destroy_offer(m_selection_offer);
            m_selection_offer = id;
            break;
        }
        default:
            break;
        }
    });
}

void WaylandWindow::destroy_offer(std::uint32_t id)
{
    Request destroy(id, wl_data_offer::destroy);
    send(destroy);
    m_connection->forget(id);
    m_offers.erase(id);
    if (m_selection_offer == id)
        m_selection_offer = 0;
}

bool WaylandWindow::write_clipboard(ClipboardContent const& content)
{
    if (!m_data_device || m_input_serial == 0 || m_connection->failed())
        return false;
    if (m_data_source) {
        Request destroy(m_data_source, wl_data_source::destroy);
        send(destroy);
        m_connection->forget(m_data_source);
    }
    m_data_source = m_connection->allocate_id();
    Request create(m_data_device_manager, wl_data_device_manager::create_data_source);
    create.new_id(m_data_source);
    send(create);
    std::uint32_t const source = m_data_source;
    m_connection->listen(
        source,
        [this, source](std::uint16_t opcode, Message& message) {
            if (opcode == wl_data_source::event_send) {
                std::string const mime = message.string();
                int const fd = message.fd();
                if (fd < 0)
                    return;
                std::string const& body = mime == "text/html" ? m_clipboard.html : m_clipboard.text;
                fcntl(fd, F_SETFL, fcntl(fd, F_GETFL) | O_NONBLOCK);
                std::size_t written = 0;
                while (written < body.size()) {
                    ssize_t const count = ::write(fd, body.data() + written, body.size() - written);
                    if (count > 0) {
                        written += static_cast<std::size_t>(count);
                        continue;
                    }
                    if (count < 0 && (errno == EAGAIN || errno == EINTR)) {
                        pollfd waiter { fd, POLLOUT, 0 };
                        if (::poll(&waiter, 1, 1000) <= 0)
                            break; // a reader that stalled: give up on it
                        continue;
                    }
                    break;
                }
                ::close(fd);
            } else if (opcode == wl_data_source::event_cancelled) {
                Request destroy(source, wl_data_source::destroy);
                send(destroy);
                m_connection->forget(source);
                if (m_data_source == source) {
                    m_data_source = 0;
                    m_selection_is_ours = false;
                }
            }
        },
        { wl_data_source::event_send });
    // The markup first, as Chrome and Firefox order it: a rich editor
    // elsewhere takes the first format it knows.
    if (!content.html.empty()) {
        Request offer(m_data_source, wl_data_source::offer);
        offer.string("text/html");
        send(offer);
    }
    for (char const* mime : { "text/plain;charset=utf-8", "text/plain", "UTF8_STRING", "TEXT", "STRING" }) {
        Request offer(m_data_source, wl_data_source::offer);
        offer.string(mime);
        send(offer);
    }
    Request set_selection(m_data_device, wl_data_device::set_selection);
    set_selection.object(m_data_source).uint(m_input_serial);
    send(set_selection);
    m_clipboard = content;
    m_selection_is_ours = true;
    return m_connection->flush();
}

std::optional<ClipboardContent> WaylandWindow::read_clipboard()
{
    if (m_selection_is_ours)
        return m_clipboard;
    if (!m_selection_offer || m_connection->failed())
        return std::nullopt;
    std::vector<std::string> const mimes = m_offers[m_selection_offer];
    auto const offered = [&](std::string_view wanted) { return std::find(mimes.begin(), mimes.end(), wanted) != mimes.end(); };
    std::string chosen;
    for (char const* wanted : { "text/plain;charset=utf-8", "UTF8_STRING", "text/plain", "TEXT", "STRING" }) {
        if (offered(wanted)) {
            chosen = wanted;
            break;
        }
    }
    ClipboardContent content;
    if (offered("text/html")) {
        if (std::optional<std::string> html = receive_offer("text/html"))
            content.html = std::move(*html);
    }
    if (!chosen.empty()) {
        std::optional<std::string> text = receive_offer(chosen);
        if (!text && content.html.empty())
            return std::nullopt;
        if (text)
            content.text = std::move(*text);
    } else if (content.html.empty()) {
        return std::nullopt;
    }
    return content;
}

// The text format an offer is read in: the first of these it offers.
namespace {

std::string text_format_of(std::vector<std::string> const& mimes)
{
    for (char const* wanted : { "text/plain;charset=utf-8", "UTF8_STRING", "text/plain", "TEXT", "STRING" }) {
        if (std::find(mimes.begin(), mimes.end(), wanted) != mimes.end())
            return wanted;
    }
    return {};
}

// The pipes a read's formats come through, read together on a thread of
// their own until each has ended or the time is up; then the answer.
void read_pipes_for(std::shared_ptr<ClipboardRead> read, std::function<void()> wake, std::vector<std::pair<std::string, int>> pipes)
{
    std::vector<std::string> bodies(pipes.size());
    std::vector<bool> open(pipes.size(), true);
    auto const deadline = std::chrono::steady_clock::now() + std::chrono::seconds(3);
    for (;;) {
        std::vector<pollfd> waiting;
        std::vector<std::size_t> which;
        for (std::size_t i = 0; i < pipes.size(); ++i) {
            if (open[i]) {
                waiting.push_back(pollfd { pipes[i].second, POLLIN, 0 });
                which.push_back(i);
            }
        }
        auto const now = std::chrono::steady_clock::now();
        if (waiting.empty() || now >= deadline)
            break;
        int const remaining = static_cast<int>(std::chrono::duration_cast<std::chrono::milliseconds>(deadline - now).count());
        int const ready = ::poll(waiting.data(), static_cast<nfds_t>(waiting.size()), remaining);
        if (ready < 0 && errno == EINTR)
            continue;
        if (ready <= 0)
            break;
        for (std::size_t k = 0; k < waiting.size(); ++k) {
            if (waiting[k].revents == 0)
                continue;
            std::size_t const i = which[k];
            char chunk[65536];
            ssize_t const count = ::read(pipes[i].second, chunk, sizeof chunk);
            if (count < 0 && errno == EINTR)
                continue;
            if (count <= 0 || bodies[i].size() + static_cast<std::size_t>(count) > largest_clipboard_picture) {
                open[i] = false;
                continue;
            }
            bodies[i].append(chunk, static_cast<std::size_t>(count));
        }
    }
    ClipboardContent content;
    bool any = false;
    for (std::size_t i = 0; i < pipes.size(); ++i) {
        ::close(pipes[i].second);
        std::string const& mime = pipes[i].first;
        if (bodies[i].empty())
            continue;
        any = true;
        if (mime == "text/html")
            content.html = std::move(bodies[i]);
        else if (mime == "image/png")
            content.png.assign(bodies[i].begin(), bodies[i].end());
        else
            content.text = std::move(bodies[i]);
    }
    read->finish(any ? std::optional<ClipboardContent>(std::move(content)) : std::nullopt);
    if (wake)
        wake();
}

}

// The selection read without waiting: each format asked for through a pipe
// now, the pipes read on a thread, the answer handed over when they end.
bool WaylandWindow::start_clipboard_read(std::shared_ptr<ClipboardRead> const& read, std::function<void()> wake)
{
    if (m_selection_is_ours) {
        read->finish(m_clipboard);
        return true;
    }
    if (!m_selection_offer || m_connection->failed()) {
        read->finish(std::nullopt);
        return true;
    }
    std::vector<std::string> const mimes = m_offers[m_selection_offer];
    auto const offered = [&](std::string_view wanted) { return std::find(mimes.begin(), mimes.end(), wanted) != mimes.end(); };
    std::vector<std::string> formats;
    if (std::string const text = text_format_of(mimes); !text.empty())
        formats.push_back(text);
    if (offered("text/html"))
        formats.push_back("text/html");
    if (offered("image/png"))
        formats.push_back("image/png");
    std::vector<std::pair<std::string, int>> pipes;
    for (std::string const& format : formats) {
        int ends[2];
        if (pipe2(ends, O_CLOEXEC) != 0)
            continue;
        Request receive(m_selection_offer, wl_data_offer::receive);
        receive.string(format).fd(ends[1]);
        send(receive);
        ::close(ends[1]);
        pipes.emplace_back(format, ends[0]);
    }
    m_connection->flush();
    if (pipes.empty()) {
        read->finish(std::nullopt);
        return true;
    }
    std::thread(read_pipes_for, read, std::move(wake), std::move(pipes)).detach();
    return true;
}

// The page's drag handed to the compositor (wl_data_device.start_drag, from
// the press that began it): a source offering the drag's formats under the
// names other programs read, each written through the pipe a reader opens,
// on a thread of its own; the end — dropped and finished, or cancelled —
// is a DragOutEnded event with the action the reader's target chose.
bool WaylandWindow::start_drag(DragOut const& drag)
{
    if (!m_data_device || !m_data_device_manager || m_input_serial == 0 || !m_surface || m_connection->failed() || drag.data.empty())
        return false;
    std::uint32_t const source = m_connection->allocate_id();
    Request create(m_data_device_manager, wl_data_device_manager::create_data_source);
    create.new_id(source);
    send(create);
    // What each offered name is written from.
    auto offered = std::make_shared<std::vector<std::pair<std::string, std::string>>>();
    for (auto const& [format, value] : drag.data) {
        if (format == "text/plain") {
            for (char const* mime : { "text/plain;charset=utf-8", "text/plain", "UTF8_STRING", "TEXT", "STRING" })
                offered->emplace_back(mime, value);
        } else {
            offered->emplace_back(format, value);
        }
    }
    auto action = std::make_shared<std::uint32_t>(0);
    m_connection->listen(
        source,
        [this, source, offered, action](std::uint16_t opcode, Message& message) {
            if (opcode == wl_data_source::event_send) {
                std::string const mime = message.string();
                int const fd = message.fd();
                if (fd < 0)
                    return;
                std::string body;
                for (auto const& [name, value] : *offered) {
                    if (name == mime)
                        body = value;
                }
                std::thread([fd, body = std::move(body)] {
                    std::size_t written = 0;
                    while (written < body.size()) {
                        ssize_t const count = ::write(fd, body.data() + written, body.size() - written);
                        if (count < 0 && errno == EINTR)
                            continue;
                        if (count <= 0)
                            break;
                        written += static_cast<std::size_t>(count);
                    }
                    ::close(fd);
                }).detach();
                return;
            }
            if (opcode == wl_data_source::event_action) {
                *action = message.uint();
                return;
            }
            if (opcode != wl_data_source::event_cancelled && opcode != wl_data_source::event_dnd_finished)
                return;
            WindowEvent ended;
            ended.kind = WindowEvent::Kind::DragOutEnded;
            ended.drag_result = opcode == wl_data_source::event_cancelled ? "none"
                : *action == wl_data_offer::action_move                  ? "move"
                : *action == wl_data_offer::action_copy                  ? "copy"
                                                                         : "none";
            push(ended);
            Request destroy(source, wl_data_source::destroy);
            send(destroy);
            m_connection->forget(source);
            m_connection->flush();
        },
        { wl_data_source::event_send });
    for (auto const& [name, value] : *offered) {
        Request offer(source, wl_data_source::offer);
        offer.string(name);
        send(offer);
    }
    Request actions(source, wl_data_source::set_actions);
    actions.uint((drag.copy ? wl_data_offer::action_copy : 0u) | (drag.move ? wl_data_offer::action_move : 0u));
    send(actions);
    Request start(m_data_device, wl_data_device::start_drag);
    start.object(source).object(m_surface).object(0).uint(m_input_serial);
    send(start);
    m_connection->flush();
    debug("drag out: %zu formats", offered->size());
    return true;
}

bool WaylandWindow::clipboard_offers_content()
{
    if (m_selection_is_ours)
        return !m_clipboard.text.empty() || !m_clipboard.html.empty() || !m_clipboard.png.empty();
    if (!m_selection_offer)
        return false;
    std::vector<std::string> const& mimes = m_offers[m_selection_offer];
    return !text_format_of(mimes).empty() || std::find(mimes.begin(), mimes.end(), "text/html") != mimes.end()
        || std::find(mimes.begin(), mimes.end(), "image/png") != mimes.end();
}

void WaylandWindow::answer_drag(DragAction action, std::string const& format)
{
    if (!m_drag_offer || m_connection->failed())
        return;
    Request accept(m_drag_offer, wl_data_offer::accept);
    accept.uint(m_drag_serial);
    if (action == DragAction::None || format.empty())
        accept.null_string();
    else
        accept.string(format);
    send(accept);
    // A link is taken as a copy: Wayland has no link action.
    std::uint32_t const wanted = action == DragAction::Move ? wl_data_offer::action_move
        : action == DragAction::None                      ? wl_data_offer::action_none
                                                          : wl_data_offer::action_copy;
    Request actions(m_drag_offer, wl_data_offer::set_actions);
    actions.uint(wanted == wl_data_offer::action_none ? 0 : (wl_data_offer::action_copy | wl_data_offer::action_move)).uint(wanted);
    send(actions);
    m_connection->flush();
}

std::optional<std::string> WaylandWindow::drag_data(std::string const& format)
{
    if (!m_drag_offer || m_connection->failed())
        return std::nullopt;
    return receive_from(m_drag_offer, format);
}

void WaylandWindow::finish_drag(bool dropped)
{
    if (!m_drag_offer)
        return;
    if (dropped && m_drag_dropped) {
        Request finish(m_drag_offer, wl_data_offer::finish);
        send(finish);
    }
    destroy_offer(m_drag_offer);
    m_drag_offer = 0;
    m_drag_dropped = false;
    m_connection->flush();
}

// One format of the selection's offer, read through a pipe from its owner.
std::optional<std::string> WaylandWindow::receive_offer(std::string const& chosen)
{
    return receive_from(m_selection_offer, chosen);
}

// One format of an offer, read through a pipe from the program offering it.
std::optional<std::string> WaylandWindow::receive_from(std::uint32_t offer, std::string const& chosen)
{
    int pipe_fds[2];
    if (pipe2(pipe_fds, O_CLOEXEC) != 0)
        return std::nullopt;
    Request receive(offer, wl_data_offer::receive);
    receive.string(chosen).fd(pipe_fds[1]);
    send(receive);
    ::close(pipe_fds[1]);
    m_connection->roundtrip(); // the owner has the request now
    std::string text;
    auto const deadline = std::chrono::steady_clock::now() + std::chrono::seconds(3);
    for (;;) {
        auto const now = std::chrono::steady_clock::now();
        if (now >= deadline)
            break;
        int const remaining = static_cast<int>(
            std::chrono::duration_cast<std::chrono::milliseconds>(deadline - now).count());
        pollfd waiter { pipe_fds[0], POLLIN, 0 };
        if (::poll(&waiter, 1, remaining) <= 0)
            break;
        char chunk[4096];
        ssize_t const count = ::read(pipe_fds[0], chunk, sizeof chunk);
        if (count < 0 && errno == EINTR)
            continue;
        if (count <= 0)
            break;
        text.append(chunk, static_cast<std::size_t>(count));
    }
    ::close(pipe_fds[0]);
    return text;
}

// --- Buffers ----------------------------------------------------------------

bool WaylandWindow::ensure_frame_buffer(FrameBuffer& frame, int width, int height)
{
    if (frame.buffer && frame.width == width && frame.height == height)
        return true;
    release_frame_buffer(frame);
    std::size_t const stride = static_cast<std::size_t>(width) * 4;
    std::size_t const size = stride * static_cast<std::size_t>(height);
    if (!frame.memory.create(size))
        return false;
    frame.pool = m_connection->allocate_id();
    Request create_pool(m_shm, wl_shm::create_pool);
    create_pool.new_id(frame.pool).fd(frame.memory.fd).int_(static_cast<std::int32_t>(size));
    send(create_pool);
    frame.buffer = m_connection->allocate_id();
    Request create_buffer(frame.pool, wl_shm_pool::create_buffer);
    create_buffer.new_id(frame.buffer)
        .int_(0)
        .int_(width)
        .int_(height)
        .int_(static_cast<std::int32_t>(stride))
        .uint(wl_shm::format_xrgb8888);
    send(create_buffer);
    FrameBuffer* const slot = &frame;
    m_connection->listen(frame.buffer, [slot](std::uint16_t opcode, Message&) {
        if (opcode == wl_buffer::event_release)
            slot->busy = false;
    });
    frame.width = width;
    frame.height = height;
    frame.stale = Rect { 0, 0, width, height };
    frame.busy = false;
    return true;
}

void WaylandWindow::release_frame_buffer(FrameBuffer& frame)
{
    if (frame.buffer) {
        Request destroy(frame.buffer, wl_buffer::destroy);
        send(destroy);
        m_connection->forget(frame.buffer);
        frame.buffer = 0;
    }
    if (frame.pool) {
        Request destroy(frame.pool, wl_shm_pool::destroy);
        send(destroy);
        m_connection->forget(frame.pool);
        frame.pool = 0;
    }
    frame.memory.release();
    frame.width = 0;
    frame.height = 0;
    frame.busy = false;
}

void WaylandWindow::upload_icon(Bitmap const& icon)
{
    std::vector<int> sizes = m_icon_sizes;
    if (sizes.empty())
        sizes.assign(std::begin(icon_fallback_sizes), std::end(icon_fallback_sizes));
    std::sort(sizes.begin(), sizes.end());
    sizes.erase(std::unique(sizes.begin(), sizes.end()), sizes.end());
    std::size_t total = 0;
    for (int const size : sizes)
        total += static_cast<std::size_t>(size) * static_cast<std::size_t>(size) * 4;
    if (total == 0 || !m_icon_memory.create(total))
        return;
    std::uint32_t const pool = m_connection->allocate_id();
    Request create_pool(m_shm, wl_shm::create_pool);
    create_pool.new_id(pool).fd(m_icon_memory.fd).int_(static_cast<std::int32_t>(total));
    send(create_pool);
    std::uint32_t const icon_object = m_connection->allocate_id();
    Request create_icon(m_icon_manager, xdg_toplevel_icon_manager_v1::create_icon);
    create_icon.new_id(icon_object);
    send(create_icon);
    Request set_name(icon_object, xdg_toplevel_icon_v1::set_name);
    set_name.string(app_id); // the installed theme icon, when there is one
    send(set_name);
    std::size_t offset = 0;
    for (int const size : sizes) {
        std::vector<std::uint8_t> const pixels = scaled_icon(icon, size);
        std::memcpy(m_icon_memory.map + offset, pixels.data(), pixels.size());
        std::uint32_t const buffer = m_connection->allocate_id();
        Request create_buffer(pool, wl_shm_pool::create_buffer);
        create_buffer.new_id(buffer)
            .int_(static_cast<std::int32_t>(offset))
            .int_(size)
            .int_(size)
            .int_(size * 4)
            .uint(wl_shm::format_argb8888);
        send(create_buffer);
        Request add_buffer(icon_object, xdg_toplevel_icon_v1::add_buffer);
        add_buffer.object(buffer).int_(1);
        send(add_buffer);
        m_icon_buffers.push_back(buffer); // kept for the window's life: the icon holds them
        offset += pixels.size();
    }
    Request set_icon(m_icon_manager, xdg_toplevel_icon_manager_v1::set_icon);
    set_icon.object(m_toplevel).object(icon_object);
    send(set_icon);
    Request destroy_icon(icon_object, xdg_toplevel_icon_v1::destroy);
    send(destroy_icon);
    Request destroy_pool(pool, wl_shm_pool::destroy);
    send(destroy_pool); // the buffers keep the pool's pages alive
    debug("icon: %zu sizes uploaded (%d .. %d)", sizes.size(), sizes.front(), sizes.back());
}

// --- The Window interface ---------------------------------------------------

void WaylandWindow::pump(int timeout_ms)
{
    int const dispatched = m_connection->dispatch(timeout_ms);
    if (dispatched < 0)
        fail();
    else if (dispatched > 0)
        debug("dispatched %d events (waited up to %d ms)", dispatched, timeout_ms);
    repeat_keys();
}

void WaylandWindow::fail()
{
    if (m_closed)
        return;
    m_closed = true;
    std::fprintf(stderr, "sashfold: %s\n", m_connection->error().c_str());
    WindowEvent event;
    event.kind = WindowEvent::Kind::Close;
    push(event);
}

bool WaylandWindow::poll(WindowEvent& event)
{
    if (!m_closed)
        pump(0);
    if (m_events.empty())
        return false;
    event = m_events.front();
    m_events.pop_front();
    return true;
}

void WaylandWindow::wait(int timeout_ms)
{
    if (!m_events.empty() || m_closed)
        return;
    int timeout = timeout_ms;
    if (m_repeat_keycode && m_keyboard_focus) {
        auto const now = std::chrono::steady_clock::now();
        int const until_repeat = m_repeat_due <= now
            ? 0
            : static_cast<int>(std::chrono::duration_cast<std::chrono::milliseconds>(m_repeat_due - now).count()) + 1;
        timeout = timeout < 0 ? until_repeat : std::min(timeout, until_repeat);
    }
    pump(timeout);
}

void WaylandWindow::present(Bitmap const& frame)
{
    present_changed(frame, Rect { 0, 0, frame.width(), frame.height() });
}

void WaylandWindow::present_changed(Bitmap const& frame, Rect changed)
{
    if (m_closed || frame.width() <= 0 || frame.height() <= 0)
        return;
    debug("present %d x %d", frame.width(), frame.height());
    wait_for_frame_callback();
    // (The buffers take turns: each has missed what the others were given.)
    int const from_x = std::clamp(changed.x, 0, frame.width());
    int const from_y = std::clamp(changed.y, 0, frame.height());
    changed = Rect { from_x, from_y, std::clamp(changed.right(), from_x, frame.width()) - from_x, std::clamp(changed.bottom(), from_y, frame.height()) - from_y };
    for (FrameBuffer& one : m_frames) {
        if (one.stale.is_empty()) {
            one.stale = changed;
        } else if (!changed.is_empty()) {
            int const x = std::min(one.stale.x, changed.x);
            int const y = std::min(one.stale.y, changed.y);
            one.stale = Rect { x, y, std::max(one.stale.right(), changed.right()) - x, std::max(one.stale.bottom(), changed.bottom()) - y };
        }
    }
    FrameBuffer* chosen = nullptr;
    for (auto attempt = 0; attempt < 20 && !chosen && !m_closed; ++attempt) {
        for (FrameBuffer& candidate : m_frames) {
            if (!candidate.busy) {
                chosen = &candidate;
                break;
            }
        }
        if (!chosen)
            pump(5); // both attached: the compositor releases one soon
    }
    if (!chosen)
        chosen = &m_frames[0]; // a compositor that stopped releasing: draw anyway
    if (!ensure_frame_buffer(*chosen, frame.width(), frame.height()))
        return;
    PixelView const rgba = frame.pixels();
    std::uint8_t* const out = chosen->memory.map;
    Rect const part = std::exchange(chosen->stale, Rect {});
    for (int y = part.y; y < part.bottom(); ++y) {
        std::size_t const row = static_cast<std::size_t>(y) * static_cast<std::size_t>(frame.width());
        std::size_t const end = (row + static_cast<std::size_t>(part.right())) * 4;
        for (std::size_t i = (row + static_cast<std::size_t>(part.x)) * 4; i < end; i += 4) {
            out[i + 0] = rgba[i + 2];
            out[i + 1] = rgba[i + 1];
            out[i + 2] = rgba[i + 0];
            out[i + 3] = 0xff;
        }
    }
    commit_buffer(chosen->buffer, frame.width(), frame.height(), changed);
    chosen->busy = true;
    if (!m_connection->flush())
        fail();
}

// One frame per display refresh: the callback of the last commit says the
// compositor has shown it. A window nobody can see gets no callbacks, so a
// short cap keeps the shell responsive there too.
void WaylandWindow::wait_for_frame_callback()
{
    auto const deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(50);
    while (m_frame_callback_pending && !m_closed && std::chrono::steady_clock::now() < deadline)
        pump(5);
}

// The buffer attached as the surface's next picture, all of it new unless it
// is said what changed, with a
// callback asked for when it has been shown.
void WaylandWindow::commit_buffer(std::uint32_t buffer, int width, int height, std::optional<Rect> changed)
{
    Request attach(m_surface, wl_surface::attach);
    attach.object(buffer).int_(0).int_(0);
    send(attach);
    if (m_compositor_version >= 4) {
        Request damage(m_surface, wl_surface::damage_buffer);
        Rect const part = changed.value_or(Rect { 0, 0, width, height });
        damage.int_(part.x).int_(part.y).int_(part.width).int_(part.height);
        send(damage);
    } else {
        // Surface coordinates: the whole surface, whatever the buffer's size.
        Request damage(m_surface, wl_surface::damage);
        damage.int_(0).int_(0).int_(m_width).int_(m_height);
        send(damage);
    }
    std::uint32_t const callback = m_connection->allocate_id();
    Request frame_request(m_surface, wl_surface::frame);
    frame_request.new_id(callback);
    send(frame_request);
    m_frame_callback_pending = true;
    m_connection->listen(callback, [this, callback](std::uint16_t, Message&) {
        m_frame_callback_pending = false;
        m_connection->forget(callback);
    });
    Request commit(m_surface, wl_surface::commit);
    send(commit);
}

// --- Frames drawn by the GPU from layers ------------------------------------

// What the display server takes: from version 4 of the protocol it says so
// in a table it hands over with the device it draws with; before that, in
// an event for each format and layout.
void WaylandWindow::setup_layers()
{
    char const* const asked = std::getenv("SASHFOLD_GPU");
    std::string const mode = asked ? asked : "";
    if (mode == "0" || mode == "off")
        return;
    constexpr std::uint32_t format = gpu::vulkan::drm_format_xrgb8888;
    std::optional<std::uint64_t> display_device;
    auto const found = m_globals.find("zwp_linux_dmabuf_v1");
    if (found == m_globals.end() || found->second.version < 3) {
        debug("no linux-dmabuf of version 3 or later: frames stay in shared memory");
        return;
    }
    m_dmabuf = bind("zwp_linux_dmabuf_v1", 4);
    if (found->second.version >= 4) {
        struct Feedback {
            std::vector<std::pair<std::uint32_t, std::uint64_t>> table;
            std::vector<std::uint64_t> modifiers;
            std::optional<std::uint64_t> device;
            bool done = false;
        };
        auto const feedback = std::make_shared<Feedback>();
        std::uint32_t const object = m_connection->allocate_id();
        Request get(m_dmabuf, zwp_linux_dmabuf_v1::get_default_feedback);
        get.new_id(object);
        send(get);
        m_connection->listen(object, [feedback](std::uint16_t opcode, Message& message) {
            if (opcode == zwp_linux_dmabuf_feedback_v1::event_format_table) {
                // Entries of sixteen bytes: the format, four unused, the
                // layout's modifier.
                int const fd = message.fd();
                std::uint32_t const size = message.uint();
                if (fd < 0)
                    return;
                void* const map = size >= 16 ? mmap(nullptr, size, PROT_READ, MAP_PRIVATE, fd, 0) : MAP_FAILED;
                if (map != MAP_FAILED) {
                    feedback->table.clear();
                    for (std::uint32_t at = 0; at + 16 <= size; at += 16) {
                        std::uint32_t entry_format = 0;
                        std::uint64_t modifier = 0;
                        std::memcpy(&entry_format, static_cast<std::uint8_t const*>(map) + at, 4);
                        std::memcpy(&modifier, static_cast<std::uint8_t const*>(map) + at + 8, 8);
                        feedback->table.emplace_back(entry_format, modifier);
                    }
                    munmap(map, size);
                }
                close(fd);
            } else if (opcode == zwp_linux_dmabuf_feedback_v1::event_main_device) {
                std::span<std::uint8_t const> const bytes = message.array();
                if (bytes.size() == sizeof(dev_t)) {
                    dev_t device = 0;
                    std::memcpy(&device, bytes.data(), sizeof device);
                    feedback->device = static_cast<std::uint64_t>(device);
                }
            } else if (opcode == zwp_linux_dmabuf_feedback_v1::event_tranche_formats) {
                std::span<std::uint8_t const> const bytes = message.array();
                for (std::size_t at = 0; at + 2 <= bytes.size(); at += 2) {
                    std::uint16_t index = 0;
                    std::memcpy(&index, bytes.data() + at, 2);
                    if (index < feedback->table.size() && feedback->table[index].first == format)
                        feedback->modifiers.push_back(feedback->table[index].second);
                }
            } else if (opcode == zwp_linux_dmabuf_feedback_v1::event_done) {
                feedback->done = true;
            }
        }, { zwp_linux_dmabuf_feedback_v1::event_format_table });
        for (int tries = 0; tries < 4 && !feedback->done && !m_connection->failed(); ++tries)
            m_connection->roundtrip();
        Request destroy(object, zwp_linux_dmabuf_feedback_v1::destroy);
        send(destroy);
        m_connection->forget(object);
        m_dmabuf_modifiers = feedback->modifiers;
        display_device = feedback->device;
    } else {
        auto const modifiers = std::make_shared<std::vector<std::uint64_t>>();
        m_connection->listen(m_dmabuf, [modifiers](std::uint16_t opcode, Message& message) {
            if (opcode != zwp_linux_dmabuf_v1::event_modifier)
                return;
            std::uint32_t const entry_format = message.uint();
            std::uint64_t const high = message.uint();
            std::uint64_t const low = message.uint();
            if (entry_format == format)
                modifiers->push_back((high << 32) | low);
        });
        m_connection->roundtrip();
        m_dmabuf_modifiers = *modifiers;
    }
    std::sort(m_dmabuf_modifiers.begin(), m_dmabuf_modifiers.end());
    m_dmabuf_modifiers.erase(std::unique(m_dmabuf_modifiers.begin(), m_dmabuf_modifiers.end()), m_dmabuf_modifiers.end());
    if (m_dmabuf_modifiers.empty()) {
        debug("the display server names no layout for the frame's format: frames stay in shared memory");
        return;
    }
    gpu::vulkan::DeviceWish wish;
    wish.exports = true;
    wish.display_device = display_device;
    wish.software_too = mode == "software";
    std::string error;
    std::unique_ptr<gpu::vulkan::Device> device = gpu::vulkan::Device::open(wish, error);
    std::unique_ptr<gpu::vulkan::Compositor> compositor = device ? gpu::vulkan::Compositor::create(std::move(device), error) : nullptr;
    if (compositor) {
        std::vector<std::uint64_t> const ours = compositor->exportable_modifiers();
        bool const shared = std::any_of(ours.begin(), ours.end(),
            [this](std::uint64_t one) { return std::binary_search(m_dmabuf_modifiers.begin(), m_dmabuf_modifiers.end(), one); });
        if (!shared) {
            error = compositor->device().name() + " and the display server share no layout";
            compositor.reset();
        }
    }
    if (!compositor) {
        debug("no compositor on the GPU (%s): frames stay in shared memory", error.c_str());
        return;
    }
    debug("frames are drawn by %s", compositor->device().name().c_str());
    m_gpu = std::move(compositor);
    m_pixel_fetcher = gpu::vulkan::make_pixel_fetcher(m_gpu->shared_device());
    gpu::raster::set_pixel_fetcher(m_pixel_fetcher);
    // Pages are painted there too, by their own threads (SASHFOLD_GPU_PAINT=0:
    // by the processor, and sent; =apart: on a device of the pages' own, as a
    // page in a process of its own does).
    char const* const painted = std::getenv("SASHFOLD_GPU_PAINT");
    if (!(painted && painted[0] == '0')) {
        if (painted && std::string_view(painted) == "apart") {
            std::shared_ptr<gpu::vulkan::Device const> const apart = gpu::vulkan::Device::open(wish, error);
            if (apart && m_gpu->device().identity() && apart->identity() == m_gpu->device().identity()) {
                m_page_painter = gpu::raster::make_page_painter_apart(apart, error);
            }
            debug("pages are painted on a device of their own: %s", m_page_painter ? "yes" : "no");
        }
        if (!m_page_painter)
            m_page_painter = gpu::raster::make_vulkan_page_painter(m_gpu->shared_device());
        gpu::raster::set_page_painter(m_page_painter);
    }
    // A video decoded by the same GPU stays on it: its frames are taken
    // where the decoder left them (SASHFOLD_VIDEO_SHARED=0: by way of the
    // processor, as from any other decoder).
    char const* const shared = std::getenv("SASHFOLD_VIDEO_SHARED");
    if (!(shared && shared[0] == '0') && m_gpu->take_shared_pictures())
        debug("video frames decoded by the same GPU are taken where they are");
}

void WaylandWindow::withdraw_page_painter()
{
    if (m_page_painter && gpu::raster::page_painter() == m_page_painter)
        gpu::raster::set_page_painter(nullptr);
    if (m_pixel_fetcher && gpu::raster::pixel_fetcher() == m_pixel_fetcher)
        gpu::raster::set_pixel_fetcher(nullptr);
    m_pixel_fetcher.reset();
    m_page_painter.reset();
}

bool WaylandWindow::ensure_layers_frame(LayersFrame& frame, int width, int height)
{
    if (frame.target && frame.width == width && frame.height == height)
        return true;
    release_layers_frame(frame);
    gpu::vulkan::Compositor::Exported exported;
    frame.target = m_gpu->make_exported_target(width, height, m_dmabuf_modifiers, exported);
    if (!frame.target)
        return false;
    std::uint32_t const params = m_connection->allocate_id();
    Request create_params(m_dmabuf, zwp_linux_dmabuf_v1::create_params);
    create_params.new_id(params);
    send(create_params);
    for (std::size_t plane = 0; plane < exported.planes.size(); ++plane) {
        Request add(params, zwp_linux_buffer_params_v1::add);
        add.fd(exported.descriptor)
            .uint(static_cast<std::uint32_t>(plane))
            .uint(exported.planes[plane].offset)
            .uint(exported.planes[plane].stride)
            .uint(static_cast<std::uint32_t>(exported.modifier >> 32))
            .uint(static_cast<std::uint32_t>(exported.modifier & 0xffffffffu));
        send(add);
    }
    frame.buffer = m_connection->allocate_id();
    Request create(params, zwp_linux_buffer_params_v1::create_immed);
    create.new_id(frame.buffer).int_(width).int_(height).uint(gpu::vulkan::drm_format_xrgb8888).uint(0);
    send(create);
    Request destroy(params, zwp_linux_buffer_params_v1::destroy);
    send(destroy);
    m_connection->forget(params);
    LayersFrame* const slot = &frame;
    m_connection->listen(frame.buffer, [slot](std::uint16_t opcode, Message&) {
        if (opcode == wl_buffer::event_release)
            slot->busy = false;
    });
    // The descriptor travels with the requests: ours is closed once they
    // have left.
    bool const sent = m_connection->flush();
    close(exported.descriptor);
    frame.width = width;
    frame.height = height;
    frame.busy = false;
    return sent;
}

void WaylandWindow::release_layers_frame(LayersFrame& frame)
{
    if (m_layers_shown == &frame)
        m_layers_shown = nullptr;
    if (frame.buffer) {
        if (!m_connection->failed()) {
            Request destroy(frame.buffer, wl_buffer::destroy);
            send(destroy);
        }
        m_connection->forget(frame.buffer);
    }
    if (frame.target && m_gpu)
        m_gpu->destroy_target(frame.target);
    frame = LayersFrame {};
}

// The GPU would not: the window presents pictures from shared memory from
// here on, as it did before it had a GPU.
void WaylandWindow::stop_layers(std::string const& why)
{
    std::fprintf(stderr, "sashfold: the GPU stopped drawing the window (%s); it is drawn in software from here on\n", why.c_str());
    for (LayersFrame& frame : m_layers_frames)
        release_layers_frame(frame);
    withdraw_page_painter();
    m_gpu.reset();
}

bool WaylandWindow::present_layers(gpu::FramePlan const& plan)
{
    if (!m_gpu)
        return false;
    if (m_closed || plan.width <= 0 || plan.height <= 0)
        return true;
    debug("present %d x %d from %zu layers", plan.width, plan.height, plan.layers.size());
    wait_for_frame_callback();
    LayersFrame* chosen = nullptr;
    for (auto attempt = 0; attempt < 20 && !chosen && !m_closed; ++attempt) {
        for (LayersFrame& candidate : m_layers_frames) {
            if (!candidate.busy) {
                chosen = &candidate;
                break;
            }
        }
        if (!chosen)
            pump(5); // all attached: the compositor releases one soon
    }
    if (!chosen) {
        // A compositor that stopped releasing: the one not shown last.
        chosen = m_layers_shown == &m_layers_frames[0] ? &m_layers_frames[1] : &m_layers_frames[0];
    }
    if (!ensure_layers_frame(*chosen, plan.width, plan.height) || !m_gpu->render(plan, *chosen->target)) {
        stop_layers(m_gpu->error());
        return false;
    }
    commit_buffer(chosen->buffer, plan.width, plan.height);
    chosen->busy = true;
    m_layers_shown = chosen;
    if (!m_connection->flush())
        fail();
    return true;
}

bool WaylandWindow::read_presented(Bitmap& into)
{
    return m_gpu && m_layers_shown && m_layers_shown->target && m_gpu->read_back(*m_layers_shown->target, into);
}

std::optional<Window::LayersAccount> WaylandWindow::layers_account() const
{
    if (!m_gpu)
        return std::nullopt;
    gpu::vulkan::Compositor::Counts const& counts = m_gpu->counts();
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

void WaylandWindow::set_title(std::string const& title)
{
    Request request(m_toplevel, xdg_toplevel::set_title);
    request.string(title);
    send(request);
    m_connection->flush();
}

void WaylandWindow::set_cursor(Cursor cursor)
{
    if (cursor == m_cursor)
        return;
    m_cursor = cursor;
    if (m_pointer_inside) {
        apply_cursor();
        m_connection->flush();
    }
}

void WaylandWindow::apply_cursor()
{
    if (!m_cursor_device || !m_pointer_inside)
        return;
    std::uint32_t shape = wp_cursor_shape_device_v1::shape_default;
    switch (m_cursor) {
    case Cursor::Hand: shape = wp_cursor_shape_device_v1::shape_pointer; break;
    case Cursor::Text: shape = wp_cursor_shape_device_v1::shape_text; break;
    case Cursor::ResizeVertical: shape = wp_cursor_shape_device_v1::shape_ns_resize; break;
    case Cursor::ResizeHorizontal: shape = wp_cursor_shape_device_v1::shape_ew_resize; break;
    case Cursor::ResizeDiagonalDown: shape = wp_cursor_shape_device_v1::shape_nwse_resize; break;
    case Cursor::ResizeDiagonalUp: shape = wp_cursor_shape_device_v1::shape_nesw_resize; break;
    case Cursor::DragCopy: shape = wp_cursor_shape_device_v1::shape_copy; break;
    case Cursor::DragMove: shape = wp_cursor_shape_device_v1::shape_move; break;
    case Cursor::DragLink: shape = wp_cursor_shape_device_v1::shape_alias; break;
    case Cursor::NoDrop: shape = wp_cursor_shape_device_v1::shape_no_drop; break;
    case Cursor::ContextMenu: shape = wp_cursor_shape_device_v1::shape_context_menu; break;
    case Cursor::Help: shape = wp_cursor_shape_device_v1::shape_help; break;
    case Cursor::Progress: shape = wp_cursor_shape_device_v1::shape_progress; break;
    case Cursor::Wait: shape = wp_cursor_shape_device_v1::shape_wait; break;
    case Cursor::Cell: shape = wp_cursor_shape_device_v1::shape_cell; break;
    case Cursor::Crosshair: shape = wp_cursor_shape_device_v1::shape_crosshair; break;
    case Cursor::VerticalText: shape = wp_cursor_shape_device_v1::shape_vertical_text; break;
    case Cursor::NotAllowed: shape = wp_cursor_shape_device_v1::shape_not_allowed; break;
    case Cursor::Grab: shape = wp_cursor_shape_device_v1::shape_grab; break;
    case Cursor::Grabbing: shape = wp_cursor_shape_device_v1::shape_grabbing; break;
    case Cursor::ResizeEast: shape = wp_cursor_shape_device_v1::shape_e_resize; break;
    case Cursor::ResizeNorth: shape = wp_cursor_shape_device_v1::shape_n_resize; break;
    case Cursor::ResizeNorthEast: shape = wp_cursor_shape_device_v1::shape_ne_resize; break;
    case Cursor::ResizeNorthWest: shape = wp_cursor_shape_device_v1::shape_nw_resize; break;
    case Cursor::ResizeSouth: shape = wp_cursor_shape_device_v1::shape_s_resize; break;
    case Cursor::ResizeSouthEast: shape = wp_cursor_shape_device_v1::shape_se_resize; break;
    case Cursor::ResizeSouthWest: shape = wp_cursor_shape_device_v1::shape_sw_resize; break;
    case Cursor::ResizeWest: shape = wp_cursor_shape_device_v1::shape_w_resize; break;
    case Cursor::ResizeColumn: shape = wp_cursor_shape_device_v1::shape_col_resize; break;
    case Cursor::ResizeRow: shape = wp_cursor_shape_device_v1::shape_row_resize; break;
    case Cursor::AllScroll: shape = wp_cursor_shape_device_v1::shape_all_scroll; break;
    case Cursor::ZoomIn: shape = wp_cursor_shape_device_v1::shape_zoom_in; break;
    case Cursor::ZoomOut: shape = wp_cursor_shape_device_v1::shape_zoom_out; break;
    case Cursor::None: {
        // No shape names "nothing": the pointer is given no surface at all
        // (wl_pointer.set_cursor with a null surface hides it).
        Request hide(m_pointer, wl_pointer::set_cursor);
        hide.uint(m_pointer_enter_serial).object(0).uint(0).uint(0);
        send(hide);
        return;
    }
    case Cursor::Arrow: break;
    }
    Request set_shape(m_cursor_device, wp_cursor_shape_device_v1::set_shape);
    set_shape.uint(m_pointer_enter_serial).uint(shape);
    send(set_shape);
}

std::unique_ptr<Window> Window::create(std::string const& title, WindowPlacement const& placement, Bitmap const* icon)
{
    return WaylandWindow::open(title, placement, icon);
}

}
