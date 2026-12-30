#include "platform/Window.h"
#include "platform/win32/ClipboardWin32.h"

#include "gpu/raster/VulkanPagePainter.h"
#include "gpu/vulkan/Compositor.h"
#include "gpu/vulkan/Swapchain.h"

// The Win32 window: RegisterClass/CreateWindow, a PeekMessage
// pump translated into WindowEvents, MsgWaitForMultipleObjectsEx to sleep,
// and the frame blitted with SetDIBitsToDevice (the pixels are ours; GDI only
// copies them). user32 and gdi32 are OS interfaces under the pledge, as are
// ole32 and shell32 for drops from other programs.

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <ole2.h>
#include <shellapi.h>
#include <shlobj.h>
#include <imm.h>

#include <algorithm>
#include <atomic>
#include <cctype>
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

namespace {

wchar_t const* const window_class_name = L"SashfoldWindow";

// The Windows SDK's MAKEINTRESOURCE and SRCCOPY macros carry old-style casts
// our warnings forbid, so the few constants we need are spelled out.
LPCWSTR resource_id(unsigned id)
{
    return reinterpret_cast<LPCWSTR>(static_cast<ULONG_PTR>(static_cast<WORD>(id)));
}
constexpr unsigned idc_arrow = 32512;
constexpr unsigned idc_ibeam = 32513;
constexpr unsigned idc_hand = 32649;
constexpr unsigned idc_sizenwse = 32642;
constexpr unsigned idc_sizenesw = 32643;
constexpr unsigned idc_sizewe = 32644;
constexpr unsigned idc_sizens = 32645;
constexpr DWORD rop_source_copy = 0x00CC0020;
constexpr UINT wm_dpi_changed = 0x02E0; // WM_DPICHANGED: the high word of wparam is the new DPI

std::wstring to_wide(std::string const& utf8)
{
    if (utf8.empty())
        return {};
    int const count = MultiByteToWideChar(CP_UTF8, 0, utf8.data(), static_cast<int>(utf8.size()),
        nullptr, 0);
    if (count <= 0)
        return {};
    std::wstring wide(static_cast<std::size_t>(count), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, utf8.data(), static_cast<int>(utf8.size()), wide.data(),
        count);
    return wide;
}

std::string from_wide(std::wstring const& wide)
{
    if (wide.empty())
        return {};
    int const count = WideCharToMultiByte(CP_UTF8, 0, wide.data(), static_cast<int>(wide.size()), nullptr, 0, nullptr, nullptr);
    if (count <= 0)
        return {};
    std::string utf8(static_cast<std::size_t>(count), '\0');
    WideCharToMultiByte(CP_UTF8, 0, wide.data(), static_cast<int>(wide.size()), utf8.data(), count, nullptr, nullptr);
    return utf8;
}

// A composition string of the input method's (GCS_COMPSTR, GCS_RESULTSTR).
std::wstring composition_string(HIMC context, DWORD which)
{
    LONG const bytes = ImmGetCompositionStringW(context, which, nullptr, 0);
    if (bytes <= 0)
        return {};
    std::wstring text(static_cast<std::size_t>(bytes) / sizeof(wchar_t), L'\0');
    ImmGetCompositionStringW(context, which, text.data(), static_cast<DWORD>(bytes));
    return text;
}

int low_signed(LPARAM value)
{
    return static_cast<int>(static_cast<short>(static_cast<unsigned>(value) & 0xFFFFu));
}

int high_signed(LPARAM value)
{
    return static_cast<int>(static_cast<short>((static_cast<unsigned>(value) >> 16) & 0xFFFFu));
}

// The frame's edges around a client area at `dpi`, as the rectangle that
// holds an empty client at the origin: AdjustWindowRectExForDpi from Windows
// 10 1607 on (looked up by name, as the other DPI entry points are), the
// system DPI's edges before it.
RECT frame_edges(DWORD style, UINT dpi)
{
    using AdjustForDpi = BOOL(WINAPI*)(LPRECT, DWORD, BOOL, DWORD, UINT);
    HMODULE const user32 = GetModuleHandleW(L"user32.dll");
    auto const adjust = user32 ? reinterpret_cast<AdjustForDpi>(reinterpret_cast<void*>(GetProcAddress(user32, "AdjustWindowRectExForDpi"))) : nullptr;
    RECT edges { 0, 0, 0, 0 };
    if (adjust)
        adjust(&edges, style, FALSE, 0, dpi);
    else
        AdjustWindowRect(&edges, style, FALSE);
    return edges;
}

constexpr DWORD window_style = WS_OVERLAPPEDWINDOW;

KeyEvent key_event_from(WPARAM virtual_key)
{
    KeyEvent event;
    event.ctrl = (GetKeyState(VK_CONTROL) & 0x8000) != 0;
    event.shift = (GetKeyState(VK_SHIFT) & 0x8000) != 0;
    event.alt = (GetKeyState(VK_MENU) & 0x8000) != 0;
    switch (virtual_key) {
    case VK_RETURN: event.key = Key::Enter; break;
    case VK_ESCAPE: event.key = Key::Escape; break;
    case VK_BACK: event.key = Key::Backspace; break;
    case VK_DELETE: event.key = Key::Delete; break;
    case VK_TAB: event.key = Key::Tab; break;
    case VK_SPACE: event.key = Key::Space; break;
    case VK_LEFT: event.key = Key::Left; break;
    case VK_RIGHT: event.key = Key::Right; break;
    case VK_UP: event.key = Key::Up; break;
    case VK_DOWN: event.key = Key::Down; break;
    case VK_HOME: event.key = Key::Home; break;
    case VK_END: event.key = Key::End; break;
    case VK_PRIOR: event.key = Key::PageUp; break;
    case VK_NEXT: event.key = Key::PageDown; break;
    case VK_F4:
        // (With Alt it is the system's: the window closes.)
        if (GetKeyState(VK_MENU) >= 0)
            event.key = Key::F4;
        break;
    case VK_F5: event.key = Key::F5; break;
    case VK_F10: event.key = Key::F10; break;
    case VK_F12: event.key = Key::F12; break;
    case VK_APPS: event.key = Key::Menu; break;
    default:
        if ((virtual_key >= 'A' && virtual_key <= 'Z') || (virtual_key >= '0' && virtual_key <= '9')) {
            event.key = Key::Letter;
            event.letter = static_cast<char32_t>(virtual_key);
        } else if (UINT const unshifted = MapVirtualKeyW(static_cast<UINT>(virtual_key), MAPVK_VK_TO_CHAR) & 0x7FFFu;
                   unshifted > 0x20 && unshifted < 0x7F) {
            // A punctuation key (VK_OEM_*): the character it gives unshifted
            // in this layout ('=' for VK_OEM_PLUS on a US keyboard).
            event.key = Key::Letter;
            event.letter = static_cast<char32_t>(unshifted);
        }
        break;
    }
    return event;
}

} // namespace

// A drag of the page's out to another program (OLE's DoDragDrop): what it
// carries as clipboard formats — text as CF_UNICODETEXT, markup as "HTML
// Format", a link as UniformResourceLocatorW — each handed over as a global
// block when the target asks; and the source's answers, which follow the
// left button and Escape. Each a COM object freed by its own Release.
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wnon-virtual-dtor"
class DragData final : public IDataObject {
public:
    struct Format {
        UINT id = 0;
        std::vector<std::uint8_t> bytes;
    };
    explicit DragData(std::vector<Format> formats)
        : m_formats(std::move(formats))
    {
    }
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID id, void** out) override
    {
        if (id == IID_IUnknown || id == IID_IDataObject) {
            *out = static_cast<IDataObject*>(this);
            AddRef();
            return S_OK;
        }
        *out = nullptr;
        return E_NOINTERFACE;
    }
    ULONG STDMETHODCALLTYPE AddRef() override { return ++m_references; }
    ULONG STDMETHODCALLTYPE Release() override
    {
        ULONG const left = --m_references;
        if (left == 0)
            delete this;
        return left;
    }
    HRESULT STDMETHODCALLTYPE GetData(FORMATETC* wanted, STGMEDIUM* medium) override
    {
        Format const* const format = find(wanted);
        if (!format)
            return DV_E_FORMATETC;
        HGLOBAL const block = GlobalAlloc(GMEM_MOVEABLE, format->bytes.size());
        if (!block)
            return E_OUTOFMEMORY;
        if (void* const memory = GlobalLock(block)) {
            std::memcpy(memory, format->bytes.data(), format->bytes.size());
            GlobalUnlock(block);
        }
        medium->tymed = TYMED_HGLOBAL;
        medium->hGlobal = block;
        medium->pUnkForRelease = nullptr;
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE GetDataHere(FORMATETC*, STGMEDIUM*) override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE QueryGetData(FORMATETC* wanted) override { return find(wanted) ? S_OK : DV_E_FORMATETC; }
    HRESULT STDMETHODCALLTYPE GetCanonicalFormatEtc(FORMATETC*, FORMATETC* out) override
    {
        if (out)
            out->ptd = nullptr;
        return DATA_S_SAMEFORMATETC;
    }
    HRESULT STDMETHODCALLTYPE SetData(FORMATETC*, STGMEDIUM*, BOOL) override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE EnumFormatEtc(DWORD direction, IEnumFORMATETC** out) override
    {
        if (direction != DATADIR_GET)
            return E_NOTIMPL;
        std::vector<FORMATETC> list;
        for (Format const& format : m_formats)
            list.push_back(FORMATETC { static_cast<CLIPFORMAT>(format.id), nullptr, DVASPECT_CONTENT, -1, TYMED_HGLOBAL });
        return SHCreateStdEnumFmtEtc(static_cast<UINT>(list.size()), list.data(), out);
    }
    HRESULT STDMETHODCALLTYPE DAdvise(FORMATETC*, DWORD, IAdviseSink*, DWORD*) override { return OLE_E_ADVISENOTSUPPORTED; }
    HRESULT STDMETHODCALLTYPE DUnadvise(DWORD) override { return OLE_E_ADVISENOTSUPPORTED; }
    HRESULT STDMETHODCALLTYPE EnumDAdvise(IEnumSTATDATA**) override { return OLE_E_ADVISENOTSUPPORTED; }

private:
    Format const* find(FORMATETC const* wanted) const
    {
        if (!wanted || !(wanted->tymed & TYMED_HGLOBAL) || wanted->dwAspect != DVASPECT_CONTENT)
            return nullptr;
        for (Format const& format : m_formats) {
            if (format.id == wanted->cfFormat)
                return &format;
        }
        return nullptr;
    }
    std::atomic<ULONG> m_references { 1 };
    std::vector<Format> m_formats;
};

class DragSource final : public IDropSource {
public:
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID id, void** out) override
    {
        if (id == IID_IUnknown || id == IID_IDropSource) {
            *out = static_cast<IDropSource*>(this);
            AddRef();
            return S_OK;
        }
        *out = nullptr;
        return E_NOINTERFACE;
    }
    ULONG STDMETHODCALLTYPE AddRef() override { return ++m_references; }
    ULONG STDMETHODCALLTYPE Release() override
    {
        ULONG const left = --m_references;
        if (left == 0)
            delete this;
        return left;
    }
    HRESULT STDMETHODCALLTYPE QueryContinueDrag(BOOL escape, DWORD keys) override
    {
        if (escape)
            return DRAGDROP_S_CANCEL;
        if (!(keys & MK_LBUTTON))
            return DRAGDROP_S_DROP;
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE GiveFeedback(DWORD) override { return DRAGDROP_S_USEDEFAULTCURSORS; }

private:
    std::atomic<ULONG> m_references { 1 };
};
#pragma GCC diagnostic pop

class WindowWin32;

// The window as an OLE drop target: a drag from another program (Explorer's
// files, a page's text from another browser) over it is the window's drag
// events; what it carries is read while OLE holds it out, and a drop's
// formats are read before Drop returns, since the object goes with it.
// A COM object is freed by its own Release, never through its interface's
// destructor, which COM declares non-virtual on purpose.
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wnon-virtual-dtor"
class DropTarget final : public IDropTarget {
public:
    explicit DropTarget(WindowWin32& window)
        : m_window(window)
    {
    }
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID id, void** out) override
    {
        if (id == IID_IUnknown || id == IID_IDropTarget) {
            *out = static_cast<IDropTarget*>(this);
            AddRef();
            return S_OK;
        }
        *out = nullptr;
        return E_NOINTERFACE;
    }
    ULONG STDMETHODCALLTYPE AddRef() override { return ++m_references; }
    ULONG STDMETHODCALLTYPE Release() override
    {
        ULONG const left = --m_references;
        if (left == 0)
            delete this;
        return left;
    }
    HRESULT STDMETHODCALLTYPE DragEnter(IDataObject* data, DWORD keys, POINTL point, DWORD* effect) override;
    HRESULT STDMETHODCALLTYPE DragOver(DWORD keys, POINTL point, DWORD* effect) override;
    HRESULT STDMETHODCALLTYPE DragLeave() override;
    HRESULT STDMETHODCALLTYPE Drop(IDataObject* data, DWORD keys, POINTL point, DWORD* effect) override;

private:
    WindowWin32& m_window;
    ULONG m_references = 1;
};
#pragma GCC diagnostic pop

namespace {

// A path as a file: URI (file:///C:/dir/a%20b.txt).
std::string file_uri_of(std::wstring const& path)
{
    std::string utf8;
    int const length = WideCharToMultiByte(CP_UTF8, 0, path.c_str(), -1, nullptr, 0, nullptr, nullptr);
    if (length > 1) {
        utf8.resize(static_cast<std::size_t>(length - 1));
        WideCharToMultiByte(CP_UTF8, 0, path.c_str(), -1, utf8.data(), length, nullptr, nullptr);
    }
    std::string out = "file:///";
    for (unsigned char const c : utf8) {
        if (c == '\\')
            out += '/';
        else if (std::isalnum(c) || c == '/' || c == ':' || c == '-' || c == '.' || c == '_' || c == '~')
            out += static_cast<char>(c);
        else {
            char buffer[4];
            std::snprintf(buffer, sizeof buffer, "%%%02X", c);
            out += buffer;
        }
    }
    return out;
}

// One of the formats pages know, read from a data object: the files as a URI
// list, the text as UTF-8.
std::optional<std::string> read_data_object(IDataObject* data, std::string const& format)
{
    if (!data)
        return std::nullopt;
    if (format == "text/uri-list") {
        FORMATETC wanted { CF_HDROP, nullptr, DVASPECT_CONTENT, -1, TYMED_HGLOBAL };
        STGMEDIUM medium {};
        if (FAILED(data->GetData(&wanted, &medium)))
            return std::nullopt;
        std::string list;
        if (auto* const drop = static_cast<HDROP>(GlobalLock(medium.hGlobal))) {
            UINT const count = DragQueryFileW(drop, 0xFFFFFFFF, nullptr, 0);
            for (UINT i = 0; i < count; ++i) {
                UINT const length = DragQueryFileW(drop, i, nullptr, 0);
                std::wstring path(length, L'\0');
                DragQueryFileW(drop, i, path.data(), length + 1);
                list += file_uri_of(path) + "\r\n";
            }
            GlobalUnlock(medium.hGlobal);
        }
        ReleaseStgMedium(&medium);
        return list;
    }
    if (format == "text/plain;charset=utf-8") {
        FORMATETC wanted { CF_UNICODETEXT, nullptr, DVASPECT_CONTENT, -1, TYMED_HGLOBAL };
        STGMEDIUM medium {};
        if (FAILED(data->GetData(&wanted, &medium)))
            return std::nullopt;
        std::string text;
        if (auto const* const wide = static_cast<wchar_t const*>(GlobalLock(medium.hGlobal))) {
            int const length = WideCharToMultiByte(CP_UTF8, 0, wide, -1, nullptr, 0, nullptr, nullptr);
            if (length > 1) {
                text.resize(static_cast<std::size_t>(length - 1));
                WideCharToMultiByte(CP_UTF8, 0, wide, -1, text.data(), length, nullptr, nullptr);
            }
            GlobalUnlock(medium.hGlobal);
        }
        ReleaseStgMedium(&medium);
        return text;
    }
    return std::nullopt;
}

// The formats a data object offers, as the shell names them.
std::vector<std::string> formats_of(IDataObject* data)
{
    std::vector<std::string> formats;
    FORMATETC files { CF_HDROP, nullptr, DVASPECT_CONTENT, -1, TYMED_HGLOBAL };
    if (data->QueryGetData(&files) == S_OK)
        formats.push_back("text/uri-list");
    FORMATETC text { CF_UNICODETEXT, nullptr, DVASPECT_CONTENT, -1, TYMED_HGLOBAL };
    if (data->QueryGetData(&text) == S_OK)
        formats.push_back("text/plain;charset=utf-8");
    return formats;
}

DWORD effect_of(Window::DragAction action)
{
    switch (action) {
    case Window::DragAction::Copy: return DROPEFFECT_COPY;
    case Window::DragAction::Move: return DROPEFFECT_MOVE;
    case Window::DragAction::Link: return DROPEFFECT_LINK;
    case Window::DragAction::None: break;
    }
    return DROPEFFECT_NONE;
}

} // namespace

class WindowWin32 final : public Window {
    friend class DropTarget;

public:
    static std::unique_ptr<Window> open(std::string const& title, WindowPlacement const& placement);

    ~WindowWin32() override
    {
        if (m_drop_target) {
            RevokeDragDrop(m_hwnd);
            m_drop_target->Release();
        }
        if (m_dragged)
            m_dragged->Release();
        let_gpu_go(); // its surface is the window's
        if (m_hwnd) {
            SetWindowLongPtrW(m_hwnd, GWLP_USERDATA, 0);
            DestroyWindow(m_hwnd);
        }
    }

    bool poll(WindowEvent& event) override
    {
        MSG message;
        while (PeekMessageW(&message, nullptr, 0, 0, PM_REMOVE)) {
            TranslateMessage(&message);
            DispatchMessageW(&message);
        }
        if (m_events.empty())
            return false;
        event = m_events.front();
        m_events.pop_front();
        return true;
    }

    void wait(int timeout_ms) override
    {
        if (!m_events.empty())
            return;
        MsgWaitForMultipleObjectsEx(0, nullptr,
            timeout_ms < 0 ? INFINITE : static_cast<DWORD>(timeout_ms), QS_ALLINPUT,
            MWMO_INPUTAVAILABLE);
    }

    void wake() override
    {
        // A posted message, which any thread may post, ends the wait above.
        if (m_hwnd)
            PostMessageW(m_hwnd, WM_NULL, 0, 0);
    }

    void present(Bitmap const& frame) override
    {
        m_frame_width = frame.width();
        m_frame_height = frame.height();
        std::vector<std::uint8_t> const& rgba = frame.pixels();
        m_bgra.resize(rgba.size());
        for (std::size_t i = 0; i + 3 < rgba.size(); i += 4) {
            m_bgra[i + 0] = rgba[i + 2];
            m_bgra[i + 1] = rgba[i + 1];
            m_bgra[i + 2] = rgba[i + 0];
            m_bgra[i + 3] = 255;
        }
        InvalidateRect(m_hwnd, nullptr, FALSE);
        UpdateWindow(m_hwnd);
    }

    bool presents_layers() const override { return m_gpu != nullptr; }

    bool present_layers(gpu::FramePlan const& plan) override
    {
        if (!m_gpu)
            return false;
        if (plan.width <= 0 || plan.height <= 0)
            return true;
        if (!m_target || m_target_width != plan.width || m_target_height != plan.height) {
            if (m_target)
                m_gpu->destroy_target(m_target);
            m_target = m_gpu->make_target(plan.width, plan.height);
            m_target_width = plan.width;
            m_target_height = plan.height;
        }
        if (!m_target || !m_gpu->render(plan, *m_target)) {
            stop_layers(m_gpu->error());
            return false;
        }
        m_drawn = true;
        return show_target();
    }

    bool read_presented(Bitmap& into) override { return m_gpu && m_target && m_drawn && m_gpu->read_back(*m_target, into); }

    std::optional<LayersAccount> layers_account() const override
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

    void set_title(std::string const& title) override
    {
        SetWindowTextW(m_hwnd, to_wide(title).c_str());
    }

    void set_cursor(Cursor cursor) override
    {
        if (cursor == m_cursor)
            return;
        m_cursor = cursor;
        SetCursor(cursor_handle());
    }

    int width() const override { return m_width; }
    int height() const override { return m_height; }
    // Brought back from the taskbar and to the front. Windows lets a
    // program take the foreground while the shell has handed it the right
    // (a toast pressed does); otherwise it only flashes the taskbar button.
    // A field with the focus has the input method; anywhere else it is off,
    // as Chrome turns it off where nothing can be typed.
    void set_text_input(std::optional<Rect> const& caret) override
    {
        bool const was = m_text_input.has_value();
        m_text_input = caret;
        if (!m_hwnd)
            return;
        if (caret.has_value() != was)
            ImmAssociateContextEx(m_hwnd, nullptr, caret ? IACE_DEFAULT : 0);
        if (caret)
            place_input_method();
    }

    // The page's drag to another program: OLE's own loop, which keeps this
    // window's messages going while the reader drags, and says at the end
    // what was done.
    bool start_drag(DragOut const& drag) override
    {
        if (!m_ole || drag.data.empty())
            return false;
        std::vector<DragData::Format> formats;
        for (auto const& [format, value] : drag.data) {
            if (format == "text/plain") {
                std::wstring const wide = to_wide(value);
                DragData::Format text { CF_UNICODETEXT, {} };
                auto const* const bytes = reinterpret_cast<std::uint8_t const*>(wide.c_str());
                text.bytes.assign(bytes, bytes + (wide.size() + 1) * sizeof(wchar_t));
                formats.push_back(std::move(text));
            } else if (format == "text/html") {
                if (UINT const id = RegisterClipboardFormatW(L"HTML Format")) {
                    std::string const data = windows_cf_html(value);
                    formats.push_back({ id, std::vector<std::uint8_t>(data.begin(), data.end()) });
                    formats.back().bytes.push_back(0);
                }
            } else if (format == "text/uri-list") {
                // The first address of the list, as a link dragged from Chrome carries it.
                std::string const first = value.substr(0, value.find_first_of("\r\n"));
                if (UINT const id = RegisterClipboardFormatW(L"UniformResourceLocatorW"); id && !first.empty()) {
                    std::wstring const wide = to_wide(first);
                    auto const* const bytes = reinterpret_cast<std::uint8_t const*>(wide.c_str());
                    formats.push_back({ id, std::vector<std::uint8_t>(bytes, bytes + (wide.size() + 1) * sizeof(wchar_t)) });
                }
            }
        }
        if (formats.empty())
            return false;
        auto* const data = new DragData(std::move(formats));
        auto* const source = new DragSource();
        DWORD const allowed = (drag.copy ? DROPEFFECT_COPY : 0) | (drag.move ? DROPEFFECT_MOVE : 0);
        DWORD effect = DROPEFFECT_NONE;
        HRESULT const result = DoDragDrop(data, source, allowed, &effect);
        data->Release();
        source->Release();
        WindowEvent ended;
        ended.kind = WindowEvent::Kind::DragOutEnded;
        ended.drag_result = result != DRAGDROP_S_DROP ? "none" : (effect & DROPEFFECT_MOVE) ? "move" : (effect & DROPEFFECT_COPY) ? "copy" : "none";
        push(ended);
        return true;
    }

    void activate(std::string const&) override
    {
        if (!m_hwnd)
            return;
        if (IsIconic(m_hwnd))
            ShowWindow(m_hwnd, SW_RESTORE);
        if (!SetForegroundWindow(m_hwnd)) {
            FLASHWINFO flash {};
            flash.cbSize = sizeof flash;
            flash.hwnd = m_hwnd;
            flash.dwFlags = FLASHW_TRAY | FLASHW_TIMERNOFG;
            FlashWindowEx(&flash);
        }
    }
    float scale() const override { return m_scale; }

    // The system keeps where the window stands when neither maximized nor
    // minimized, whichever it is now: its frame in workspace coordinates,
    // the client being that less the frame's edges at the window's DPI.
    std::optional<WindowPlacement> placement() const override
    {
        WINDOWPLACEMENT held {};
        held.length = sizeof held;
        if (!m_hwnd || !GetWindowPlacement(m_hwnd, &held))
            return std::nullopt;
        UINT const dpi = static_cast<UINT>(std::lround(m_scale * 96.0f));
        RECT const edges = frame_edges(window_style, dpi);
        RECT const& frame = held.rcNormalPosition;
        int const client_width = (frame.right - frame.left) - (edges.right - edges.left);
        int const client_height = (frame.bottom - frame.top) - (edges.bottom - edges.top);
        if (client_width <= 0 || client_height <= 0)
            return std::nullopt;
        WindowPlacement placement;
        placement.width = MulDiv(client_width, 96, static_cast<int>(dpi));
        placement.height = MulDiv(client_height, 96, static_cast<int>(dpi));
        placement.maximized = held.showCmd == SW_SHOWMAXIMIZED
            || (held.showCmd == SW_SHOWMINIMIZED && (held.flags & WPF_RESTORETOMAXIMIZED) != 0);
        placement.has_position = true;
        placement.x = frame.left;
        placement.y = frame.top;
        return placement;
    }

private:
    WindowWin32() = default;

    static LRESULT CALLBACK window_procedure(HWND hwnd, UINT message, WPARAM wparam, LPARAM lparam)
    {
        auto* const self = reinterpret_cast<WindowWin32*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
        if (!self)
            return DefWindowProcW(hwnd, message, wparam, lparam);
        return self->handle(message, wparam, lparam);
    }

    HCURSOR cursor_handle() const
    {
        switch (m_cursor) {
        case Cursor::Hand: return LoadCursorW(nullptr, resource_id(idc_hand));
        case Cursor::Text: return LoadCursorW(nullptr, resource_id(idc_ibeam));
        case Cursor::ResizeVertical: return LoadCursorW(nullptr, resource_id(idc_sizens));
        case Cursor::ResizeHorizontal: return LoadCursorW(nullptr, resource_id(idc_sizewe));
        case Cursor::ResizeDiagonalDown: return LoadCursorW(nullptr, resource_id(idc_sizenwse));
        case Cursor::ResizeDiagonalUp: return LoadCursorW(nullptr, resource_id(idc_sizenesw));
        case Cursor::NoDrop:
        case Cursor::NotAllowed: return LoadCursorW(nullptr, resource_id(32648)); // IDC_NO
        // The system's own set has these of the shapes a page may name; the
        // rest show the arrow, as they do in every browser's fallback.
        case Cursor::None: return nullptr; // SetCursor(nullptr) draws none
        case Cursor::Help: return LoadCursorW(nullptr, resource_id(32651)); // IDC_HELP
        case Cursor::Progress: return LoadCursorW(nullptr, resource_id(32650)); // IDC_APPSTARTING
        case Cursor::Wait: return LoadCursorW(nullptr, resource_id(32514)); // IDC_WAIT
        case Cursor::Cell:
        case Cursor::Crosshair: return LoadCursorW(nullptr, resource_id(32515)); // IDC_CROSS
        case Cursor::VerticalText: return LoadCursorW(nullptr, resource_id(idc_ibeam));
        case Cursor::DragMove:
        case Cursor::AllScroll: return LoadCursorW(nullptr, resource_id(32646)); // IDC_SIZEALL
        case Cursor::Grab:
        case Cursor::Grabbing: return LoadCursorW(nullptr, resource_id(idc_hand));
        case Cursor::ResizeEast:
        case Cursor::ResizeWest:
        case Cursor::ResizeColumn: return LoadCursorW(nullptr, resource_id(idc_sizewe));
        case Cursor::ResizeNorth:
        case Cursor::ResizeSouth:
        case Cursor::ResizeRow: return LoadCursorW(nullptr, resource_id(idc_sizens));
        case Cursor::ResizeNorthEast:
        case Cursor::ResizeSouthWest: return LoadCursorW(nullptr, resource_id(idc_sizenesw));
        case Cursor::ResizeNorthWest:
        case Cursor::ResizeSouthEast: return LoadCursorW(nullptr, resource_id(idc_sizenwse));
        case Cursor::ContextMenu:
        case Cursor::ZoomIn:
        case Cursor::ZoomOut:
        case Cursor::DragCopy:
        case Cursor::DragLink:
        case Cursor::Arrow: break;
        }
        return LoadCursorW(nullptr, resource_id(idc_arrow));
    }

    void push(WindowEvent event) { m_events.push_back(event); }

    void push_mouse(WindowEvent::Kind kind, LPARAM lparam, int button = 0)
    {
        WindowEvent event;
        event.kind = kind;
        event.x = low_signed(lparam);
        event.y = high_signed(lparam);
        event.button = button;
        event.modifiers.ctrl = (GetKeyState(VK_CONTROL) & 0x8000) != 0;
        event.modifiers.shift = (GetKeyState(VK_SHIFT) & 0x8000) != 0;
        event.modifiers.alt = (GetKeyState(VK_MENU) & 0x8000) != 0;
        push(event);
    }

    // The window drawn by the GPU, through Vulkan. Asked for by
    // SASHFOLD_GPU=1 alone (or =software, where a CPU's Vulkan will do)
    // until it has been seen on Windows' own drivers; anything that is
    // missing leaves the frames to GDI.
    void open_gpu(HINSTANCE instance)
    {
        char const* const asked = std::getenv("SASHFOLD_GPU");
        std::string const mode = asked ? asked : "";
        if (mode != "1" && mode != "software")
            return;
        gpu::vulkan::DeviceWish wish;
        wish.window_system = "VK_KHR_win32_surface";
        wish.software_too = mode == "software";
        std::string error;
        std::unique_ptr<gpu::vulkan::Device> device = gpu::vulkan::Device::open(wish, error);
        std::unique_ptr<gpu::vulkan::Compositor> compositor = device ? gpu::vulkan::Compositor::create(std::move(device), error) : nullptr;
        if (compositor) {
            std::shared_ptr<gpu::vulkan::Device const> const on = compositor->shared_device();
            // VkWin32SurfaceCreateInfoKHR, which names this system's types.
            struct SurfaceInfo {
                std::int32_t type;
                void const* next;
                std::uint32_t flags;
                HINSTANCE instance;
                HWND window;
            } const info { 1000009000, nullptr, 0, instance, m_hwnd };
            using CreateSurface = std::int32_t (*)(gpu::vk::VkInstance, SurfaceInfo const*, void const*, gpu::vk::VkSurfaceKHR*);
            auto const create_surface = reinterpret_cast<CreateSurface>(on->vk().get_instance_proc_addr(on->instance(), "vkCreateWin32SurfaceKHR"));
            gpu::vk::VkSurfaceKHR surface = 0;
            if (create_surface && create_surface(on->instance(), &info, nullptr, &surface) == gpu::vk::success)
                m_swapchain = gpu::vulkan::Swapchain::create(on, surface, error);
            else
                error = "no surface for the window";
        }
        if (!m_swapchain) {
            std::fprintf(stderr, "sashfold: the GPU does not draw the window: %s\n", error.c_str());
            return;
        }
        m_gpu = std::move(compositor);
        std::fprintf(stderr, "sashfold: the window is drawn by %s\n", m_gpu->device().name().c_str());
        char const* const painted = std::getenv("SASHFOLD_GPU_PAINT");
        if (!(painted && painted[0] == '0')) {
            m_page_painter = gpu::raster::make_vulkan_page_painter(m_gpu->shared_device());
            gpu::raster::set_page_painter(m_page_painter);
        }
    }

    bool show_target()
    {
        if (m_swapchain->show(gpu::vulkan::Compositor::image_of(*m_target), m_target_width, m_target_height) == gpu::vulkan::Swapchain::Shown::Failed) {
            stop_layers(m_swapchain->error());
            return false;
        }
        return true;
    }

    void stop_layers(std::string const& why)
    {
        std::fprintf(stderr, "sashfold: the GPU stopped drawing the window (%s); it is drawn in software from here on\n", why.c_str());
        let_gpu_go();
    }

    void let_gpu_go()
    {
        if (m_page_painter && gpu::raster::page_painter() == m_page_painter)
            gpu::raster::set_page_painter(nullptr);
        m_page_painter.reset();
        m_swapchain.reset();
        if (m_gpu && m_target)
            m_gpu->destroy_target(m_target);
        m_target = nullptr;
        m_drawn = false;
        m_gpu.reset();
    }

    void paint()
    {
        // The window drawn by the GPU: what was shown is shown again.
        if (m_gpu && m_drawn) {
            ValidateRect(m_hwnd, nullptr);
            show_target();
            return;
        }
        PAINTSTRUCT ps;
        HDC const dc = BeginPaint(m_hwnd, &ps);
        if (dc && !m_bgra.empty() && m_frame_width > 0 && m_frame_height > 0) {
            BITMAPINFO info {};
            info.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
            info.bmiHeader.biWidth = m_frame_width;
            info.bmiHeader.biHeight = -m_frame_height; // top-down
            info.bmiHeader.biPlanes = 1;
            info.bmiHeader.biBitCount = 32;
            info.bmiHeader.biCompression = BI_RGB;
            if (m_frame_width == m_width && m_frame_height == m_height) {
                SetDIBitsToDevice(dc, 0, 0, static_cast<DWORD>(m_frame_width),
                    static_cast<DWORD>(m_frame_height), 0, 0, 0,
                    static_cast<UINT>(m_frame_height), m_bgra.data(), &info, DIB_RGB_COLORS);
            } else {
                StretchDIBits(dc, 0, 0, m_width, m_height, 0, 0, m_frame_width, m_frame_height,
                    m_bgra.data(), &info, DIB_RGB_COLORS, rop_source_copy);
            }
        }
        EndPaint(m_hwnd, &ps);
    }

    LRESULT handle(UINT message, WPARAM wparam, LPARAM lparam)
    {
        switch (message) {
        case WM_CLOSE: {
            WindowEvent event;
            event.kind = WindowEvent::Kind::Close;
            push(event);
            return 0; // the shell decides; the destructor destroys
        }
        case WM_SIZE: {
            // Minimized, nothing of the window is shown: what only moves to be
            // looked at stops until it is restored.
            bool const minimized = wparam == SIZE_MINIMIZED;
            if (minimized != m_minimized) {
                m_minimized = minimized;
                WindowEvent shown;
                shown.kind = WindowEvent::Kind::Visible;
                shown.visible = !minimized;
                push(shown);
            }
            if (minimized)
                return 0; // and its size is no size to lay a page out for
            m_width = static_cast<int>(static_cast<unsigned>(lparam) & 0xFFFFu);
            m_height = static_cast<int>((static_cast<unsigned>(lparam) >> 16) & 0xFFFFu);
            WindowEvent event;
            event.kind = WindowEvent::Kind::Resize;
            event.width = m_width;
            event.height = m_height;
            push(event);
            return 0;
        }
        case wm_dpi_changed: {
            // The window moved to a display of another scale: the system
            // suggests the rectangle that keeps its size on screen; taking
            // it brings the WM_SIZE with the new client size.
            UINT const dpi = static_cast<UINT>(wparam) >> 16;
            if (dpi > 0)
                m_scale = static_cast<float>(dpi) / 96.0f;
            WindowEvent event;
            event.kind = WindowEvent::Kind::Scale;
            event.scale = m_scale;
            push(event);
            if (RECT const* const suggested = reinterpret_cast<RECT const*>(lparam)) {
                SetWindowPos(m_hwnd, nullptr, suggested->left, suggested->top, suggested->right - suggested->left,
                    suggested->bottom - suggested->top, SWP_NOZORDER | SWP_NOACTIVATE);
            }
            return 0;
        }
        case WM_ACTIVATE: {
            // Whether the window is the one in front, for the shell to
            // draw its frame by; the system's own handling — the keyboard
            // focus it gives an activated window — still follows.
            WindowEvent event;
            event.kind = WindowEvent::Kind::Active;
            event.active = (static_cast<unsigned>(wparam) & 0xFFFFu) != WA_INACTIVE;
            push(event);
            break;
        }
        case WM_PAINT:
            paint();
            return 0;
        case WM_ERASEBKGND:
            return 1;
        case WM_SETCURSOR:
            if ((static_cast<unsigned>(lparam) & 0xFFFFu) == HTCLIENT) {
                SetCursor(cursor_handle());
                return 1;
            }
            break;
        case WM_MOUSEMOVE:
            push_mouse(WindowEvent::Kind::MouseMove, lparam);
            return 0;
        case WM_LBUTTONDOWN:
        case WM_MBUTTONDOWN:
        case WM_RBUTTONDOWN:
            SetCapture(m_hwnd);
            push_mouse(WindowEvent::Kind::MouseDown, lparam,
                message == WM_LBUTTONDOWN ? 1 : message == WM_MBUTTONDOWN ? 2 : 3);
            return 0;
        case WM_LBUTTONUP:
        case WM_MBUTTONUP:
        case WM_RBUTTONUP:
            ReleaseCapture();
            push_mouse(WindowEvent::Kind::MouseUp, lparam,
                message == WM_LBUTTONUP ? 1 : message == WM_MBUTTONUP ? 2 : 3);
            return 0;
        case WM_MOUSEWHEEL: {
            int const delta = static_cast<int>(
                static_cast<short>((static_cast<unsigned>(wparam) >> 16) & 0xFFFFu));
            m_wheel_remainder += delta;
            int const notches = m_wheel_remainder / WHEEL_DELTA;
            m_wheel_remainder -= notches * WHEEL_DELTA;
            if (notches != 0) {
                POINT point { low_signed(lparam), high_signed(lparam) };
                ScreenToClient(m_hwnd, &point);
                WindowEvent event;
                event.kind = WindowEvent::Kind::Wheel;
                event.x = point.x;
                event.y = point.y;
                event.wheel = notches;
                event.modifiers.ctrl = (GetKeyState(VK_CONTROL) & 0x8000) != 0;
                event.modifiers.shift = (GetKeyState(VK_SHIFT) & 0x8000) != 0;
                event.modifiers.alt = (GetKeyState(VK_MENU) & 0x8000) != 0;
                push(event);
            }
            return 0;
        }
        case WM_KEYDOWN:
        case WM_SYSKEYDOWN: {
            WindowEvent event;
            event.kind = WindowEvent::Kind::KeyDown;
            event.key = key_event_from(wparam);
            if (event.key.key != Key::None) {
                push(event);
                if (message == WM_SYSKEYDOWN)
                    return 0; // Alt+Left and friends: no menu-bar behavior
            }
            break;
        }
        case WM_SYSCHAR:
            return 0; // no Alt-menu beeps
        // An input method composing (IMM32): drawn by the page in its own
        // run, so the system's composition window is not shown; what it
        // composes is a Preedit, what it settles on one Commit — never the
        // characters one by one (DefWindowProc would turn the result into
        // WM_CHARs).
        case WM_IME_STARTCOMPOSITION:
            place_input_method();
            return 0;
        case WM_IME_COMPOSITION: {
            HIMC const context = ImmGetContext(m_hwnd);
            if (!context)
                break;
            if (lparam & GCS_RESULTSTR) {
                WindowEvent committed;
                committed.kind = WindowEvent::Kind::Commit;
                committed.commit = from_wide(composition_string(context, GCS_RESULTSTR));
                if (!committed.commit.empty())
                    push(committed);
            }
            WindowEvent composing;
            composing.kind = WindowEvent::Kind::Preedit;
            if (lparam & GCS_COMPSTR)
                composing.preedit = from_wide(composition_string(context, GCS_COMPSTR));
            push(composing);
            ImmReleaseContext(m_hwnd, context);
            return 0;
        }
        case WM_IME_ENDCOMPOSITION: {
            WindowEvent composing;
            composing.kind = WindowEvent::Kind::Preedit;
            push(composing);
            return 0;
        }
        case WM_IME_SETCONTEXT:
            // The composition window is ours to draw; the candidates stay the system's.
            return DefWindowProcW(m_hwnd, message, wparam, lparam & ~static_cast<LPARAM>(ISC_SHOWUICOMPOSITIONWINDOW));
        case WM_CHAR: {
            wchar_t const unit = static_cast<wchar_t>(wparam);
            char32_t code_point = 0;
            if (unit >= 0xD800 && unit <= 0xDBFF) {
                m_high_surrogate = unit;
                return 0;
            }
            if (unit >= 0xDC00 && unit <= 0xDFFF) {
                if (m_high_surrogate == 0)
                    return 0;
                code_point = 0x10000
                    + ((static_cast<char32_t>(m_high_surrogate) - 0xD800) << 10)
                    + (static_cast<char32_t>(unit) - 0xDC00);
                m_high_surrogate = 0;
            } else {
                code_point = unit;
            }
            if (code_point >= 0x20 && code_point != 0x7F) {
                WindowEvent event;
                event.kind = WindowEvent::Kind::Text;
                event.text = code_point;
                push(event);
            }
            return 0;
        }
        default:
            break;
        }
        return DefWindowProcW(m_hwnd, message, wparam, lparam);
    }

public:
    void answer_drag(DragAction action, std::string const&) override { m_drag_effect = effect_of(action); }
    std::optional<std::string> drag_data(std::string const& format) override
    {
        if (m_dragged)
            return read_data_object(m_dragged, format);
        for (auto const& [kept, value] : m_dropped) {
            if (kept == format)
                return value;
        }
        return std::nullopt;
    }
    void finish_drag(bool) override { m_dropped.clear(); }

private:
    // A point OLE gives (screen pixels) in the client's.
    POINT client_point(POINTL point) const
    {
        POINT at { point.x, point.y };
        ScreenToClient(m_hwnd, &at);
        return at;
    }

    DropTarget* m_drop_target = nullptr;
    bool m_ole = false; // OLE is on this thread: drags in and out
    IDataObject* m_dragged = nullptr; // held between DragEnter and DragLeave or Drop
    std::vector<std::pair<std::string, std::string>> m_dropped; // a drop's formats, read in Drop
    DWORD m_drag_effect = DROPEFFECT_NONE;
    HWND m_hwnd = nullptr;
    int m_width = 0;
    int m_height = 0;
    bool m_minimized = false;
    float m_scale = 1; // the display's DPI over 96
    std::deque<WindowEvent> m_events;
    std::vector<std::uint8_t> m_bgra;
    int m_frame_width = 0;
    // The GPU that draws the window (open_gpu), the target its frames are put
    // together in, and the window's own pictures they are copied to.
    std::unique_ptr<gpu::vulkan::Compositor> m_gpu;
    std::unique_ptr<gpu::vulkan::Swapchain> m_swapchain;
    std::shared_ptr<gpu::raster::PagePainter> m_page_painter;
    gpu::vulkan::Compositor::Target* m_target = nullptr;
    int m_target_width = 0;
    int m_target_height = 0;
    bool m_drawn = false; // the target holds a frame
    int m_frame_height = 0;
    Cursor m_cursor = Cursor::Arrow;
    int m_wheel_remainder = 0;
    wchar_t m_high_surrogate = 0;
    // Where text is typed (set_text_input), for the input method's windows;
    // nothing while no field has the focus.
    std::optional<Rect> m_text_input;

    // The candidates beside the caret, below it unless the screen says
    // otherwise, as every program places them.
    void place_input_method()
    {
        if (!m_text_input)
            return;
        HIMC const context = ImmGetContext(m_hwnd);
        if (!context)
            return;
        COMPOSITIONFORM composition {};
        composition.dwStyle = CFS_POINT;
        composition.ptCurrentPos = POINT { m_text_input->x, m_text_input->y };
        ImmSetCompositionWindow(context, &composition);
        CANDIDATEFORM candidates {};
        candidates.dwIndex = 0;
        candidates.dwStyle = CFS_EXCLUDE;
        candidates.ptCurrentPos = POINT { m_text_input->x, m_text_input->y + m_text_input->height };
        candidates.rcArea = RECT { m_text_input->x, m_text_input->y, m_text_input->x + std::max(1, m_text_input->width),
            m_text_input->y + m_text_input->height };
        ImmSetCandidateWindow(context, &candidates);
        ImmReleaseContext(m_hwnd, context);
    }
};

std::unique_ptr<Window> WindowWin32::open(std::string const& title, WindowPlacement const& placement)
{
    static bool registered = false;
    HINSTANCE const instance = GetModuleHandleW(nullptr);
    if (!registered) {
        WNDCLASSEXW window_class {};
        window_class.cbSize = sizeof(WNDCLASSEXW);
        window_class.lpfnWndProc = window_procedure;
        window_class.hInstance = instance;
        window_class.hCursor = nullptr; // WM_SETCURSOR applies ours
        window_class.hbrBackground = nullptr; // we paint every pixel
        window_class.lpszClassName = window_class_name;
        if (!RegisterClassExW(&window_class))
            return nullptr;
        registered = true;
    }

    // Per-monitor DPI awareness, asked for through the user32 entry points
    // that exist from Windows 10 1703 on (looked up by name so an older
    // system still opens the window, at scale 1 and scaled by the system):
    // the client sizes and every coordinate are then device pixels, and a
    // move between displays brings a WM_DPICHANGED.
    HMODULE const user32 = GetModuleHandleW(L"user32.dll");
    using SetAwareness = BOOL(WINAPI*)(HANDLE);
    using DpiForSystem = UINT(WINAPI*)();
    using DpiForWindow = UINT(WINAPI*)(HWND);
    auto const set_awareness = user32 ? reinterpret_cast<SetAwareness>(reinterpret_cast<void*>(GetProcAddress(user32, "SetProcessDpiAwarenessContext"))) : nullptr;
    auto const dpi_for_system = user32 ? reinterpret_cast<DpiForSystem>(reinterpret_cast<void*>(GetProcAddress(user32, "GetDpiForSystem"))) : nullptr;
    auto const dpi_for_window = user32 ? reinterpret_cast<DpiForWindow>(reinterpret_cast<void*>(GetProcAddress(user32, "GetDpiForWindow"))) : nullptr;
    if (set_awareness)
        set_awareness(reinterpret_cast<HANDLE>(static_cast<std::intptr_t>(-4))); // DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2
    UINT const system_dpi = dpi_for_system ? dpi_for_system() : 96;
    // The size asked for is in CSS px; the window opens at it on this display,
    // made to fit the desktop's work area where it does not.
    int const width = MulDiv(placement.width, static_cast<int>(system_dpi), 96);
    int const height = MulDiv(placement.height, static_cast<int>(system_dpi), 96);

    RECT frame { 0, 0, width, height };
    DWORD const style = window_style;
    AdjustWindowRect(&frame, style, FALSE);
    int outer_width = frame.right - frame.left;
    int outer_height = frame.bottom - frame.top;
    RECT work {};
    if (SystemParametersInfoW(SPI_GETWORKAREA, 0, &work, 0)) {
        outer_width = std::min(outer_width, static_cast<int>(work.right - work.left));
        outer_height = std::min(outer_height, static_cast<int>(work.bottom - work.top));
    }
    int const screen_width = GetSystemMetrics(SM_CXSCREEN);
    int const screen_height = GetSystemMetrics(SM_CYSCREEN);
    int const x = std::max(0, (screen_width - outer_width) / 2);
    int const y = std::max(0, (screen_height - outer_height) / 2);

    std::unique_ptr<WindowWin32> window(new WindowWin32());
    window->m_width = outer_width - (frame.right - frame.left - width);
    window->m_height = outer_height - (frame.bottom - frame.top - height);
    HWND const hwnd = CreateWindowExW(0, window_class_name, to_wide(title).c_str(), style, x, y,
        outer_width, outer_height, nullptr, nullptr, instance, nullptr);
    if (!hwnd)
        return nullptr;
    window->m_hwnd = hwnd;
    if (dpi_for_window) {
        UINT const dpi = dpi_for_window(hwnd);
        if (dpi > 0)
            window->m_scale = static_cast<float>(dpi) / 96.0f;
    }
    SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(window.get()));
    // Drags from other programs: OLE on this thread, the window a drop target.
    // The input method is off until a field takes the focus (set_text_input).
    ImmAssociateContextEx(hwnd, nullptr, 0);
    if (SUCCEEDED(OleInitialize(nullptr))) {
        window->m_ole = true;
        window->m_drop_target = new DropTarget(*window);
        if (FAILED(RegisterDragDrop(hwnd, window->m_drop_target))) {
            window->m_drop_target->Release();
            window->m_drop_target = nullptr;
        }
    }
    // Shown where the last run left it and as it was — maximized or not —
    // as Chrome does, through the placement the system keeps: the place
    // only while some display still shows it (one unplugged since leaves
    // the window centred on this one), never minimized.
    WINDOWPLACEMENT shown {};
    shown.length = sizeof shown;
    GetWindowPlacement(hwnd, &shown);
    if (placement.has_position) {
        RECT const at { placement.x, placement.y, placement.x + outer_width, placement.y + outer_height };
        if (MonitorFromRect(&at, MONITOR_DEFAULTTONULL))
            shown.rcNormalPosition = at;
    }
    shown.flags = 0;
    shown.showCmd = placement.maximized ? SW_SHOWMAXIMIZED : SW_SHOWNORMAL;
    SetWindowPlacement(hwnd, &shown);
    UpdateWindow(hwnd);
    // The WM_SIZE of creation went to DefWindowProc (our procedure attaches
    // after CreateWindow); the shell paints its first frame unprompted.
    window->open_gpu(instance);
    return window;
}

HRESULT STDMETHODCALLTYPE DropTarget::DragEnter(IDataObject* data, DWORD, POINTL point, DWORD* effect)
{
    if (m_window.m_dragged)
        m_window.m_dragged->Release();
    m_window.m_dragged = data;
    if (data)
        data->AddRef();
    m_window.m_dropped.clear();
    m_window.m_drag_effect = DROPEFFECT_NONE;
    POINT const at = m_window.client_point(point);
    WindowEvent event;
    event.kind = WindowEvent::Kind::DragEnter;
    event.x = at.x;
    event.y = at.y;
    if (data)
        event.drag_formats = formats_of(data);
    m_window.push(event);
    *effect = m_window.m_drag_effect;
    return S_OK;
}

HRESULT STDMETHODCALLTYPE DropTarget::DragOver(DWORD, POINTL point, DWORD* effect)
{
    POINT const at = m_window.client_point(point);
    WindowEvent event;
    event.kind = WindowEvent::Kind::DragMove;
    event.x = at.x;
    event.y = at.y;
    m_window.push(event);
    *effect = m_window.m_drag_effect;
    return S_OK;
}

HRESULT STDMETHODCALLTYPE DropTarget::DragLeave()
{
    if (m_window.m_dragged) {
        m_window.m_dragged->Release();
        m_window.m_dragged = nullptr;
    }
    WindowEvent event;
    event.kind = WindowEvent::Kind::DragLeave;
    m_window.push(event);
    return S_OK;
}

HRESULT STDMETHODCALLTYPE DropTarget::Drop(IDataObject* data, DWORD, POINTL point, DWORD* effect)
{
    // The object goes when Drop returns: what it carries is read now.
    m_window.m_dropped.clear();
    if (data) {
        for (std::string const& format : formats_of(data)) {
            if (std::optional<std::string> value = read_data_object(data, format))
                m_window.m_dropped.emplace_back(format, std::move(*value));
        }
    }
    if (m_window.m_dragged) {
        m_window.m_dragged->Release();
        m_window.m_dragged = nullptr;
    }
    POINT const at = m_window.client_point(point);
    WindowEvent event;
    event.kind = WindowEvent::Kind::DragDrop;
    event.x = at.x;
    event.y = at.y;
    m_window.push(event);
    *effect = m_window.m_drag_effect;
    return S_OK;
}

std::unique_ptr<Window> Window::create(std::string const& title, WindowPlacement const& placement, Bitmap const*)
{
    // The icon comes from the executable's resources on Windows.
    return WindowWin32::open(title, placement);
}

}
