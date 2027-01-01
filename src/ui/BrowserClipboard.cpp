#include "ui/BrowserImpl.h"

namespace sashfold::ui {

void Browser::Impl::press_page(int x, int y, int button, platform::Modifiers const& modifiers)
{
    auto const [px, py] = to_page(x, y);
    page_buttons |= 1 << button;
    if (button == 3 && page_threads) {
        // The page's menu may offer to paste: what there is to paste
        // comes with the press.
        tell_front(news::PointerPressed { px, py, button, held_keys(modifiers), platform::clipboard_offers_content() });
        return;
    }
    tell_front(news::PointerPressed { px, py, button, held_keys(modifiers), std::nullopt });
}

bool Browser::Impl::clipboard_has_something() const
{
    if (engine_self && engine_self->threaded)
        return clipboard_offered;
    return platform::clipboard_offers_content();
}

void Browser::Impl::with_clipboard(std::function<void(std::optional<platform::ClipboardContent>)> then)
{
    {
        std::lock_guard const lock(wake_sink->mutex);
        wake_sink->wake = wake_window;
    }
    std::shared_ptr<platform::ClipboardRead> read = platform::start_clipboard_read([sink = wake_sink] {
        std::lock_guard const lock(sink->mutex);
        if (sink->wake)
            sink->wake();
    });
    deferred.push_back({ std::move(read), std::move(then) });
    hear_clipboard();
}

bool Browser::Impl::hear_clipboard()
{
    bool ran = false;
    while (!deferred.empty() && (!deferred.front().read || deferred.front().read->done())) {
        Deferred next = std::move(deferred.front());
        deferred.pop_front();
        next.then(next.read ? next.read->take() : std::nullopt);
        ran = true;
    }
    return ran;
}

void Browser::Impl::key_into_page(std::size_t tab, KeyEvent const& key)
{
    with_clipboard([this, tab, key](std::optional<platform::ClipboardContent> clip) {
        if (tab >= tabs.size())
            return;
        news::KeyPressed told = key_told(key);
        told.pastes = true;
        told.clipboard = clipboard_shown(clip);
        tell_page(tabs[tab], told);
    });
}

void Browser::Impl::paste_into_page(std::size_t tab)
{
    with_clipboard([this, tab](std::optional<platform::ClipboardContent> clip) {
        if (tab >= tabs.size())
            return;
        tell_page(tabs[tab], news::Paste { true, clipboard_shown(clip) });
    });
}

std::optional<platform::ClipboardContent> Browser::Impl::read_clipboard_content() const
{
    if (engine_self && engine_self->threaded)
        return clipboard_told;
    return platform::read_clipboard();
}

std::optional<std::string> Browser::Impl::read_clipboard() const
{
    std::optional<platform::ClipboardContent> content = read_clipboard_content();
    if (!content)
        return std::nullopt;
    return std::move(content->text);
}

void Browser::Impl::write_clipboard_content(platform::ClipboardContent const& content)
{
    ++clipboard_writes;
    if (engine_self && engine_self->threaded) {
        clipboard_told = content;
        ask_shell(asks::WriteClipboard { content.text, content.html, content.png });
        return;
    }
    platform::write_clipboard(content);
}

bool Browser::Impl::page_took_clipboard(Tab& tab, std::string_view type, platform::ClipboardContent const* pasted)
{
    // The document the focus is in hears it: a frame's editor's own.
    std::optional<EditingFocus> const editing = editing_focus(tab);
    bindings::Realm* const realm = editing ? editing->realm : tab.realm.get();
    if (!realm)
        return false;
    script_started = std::chrono::steady_clock::now();
    bindings::Realm::ClipboardItems items;
    if (pasted)
        items = { pasted->text, pasted->html, pasted->png };
    bindings::Realm::ClipboardOutcome const outcome = realm->clipboard_event(type, pasted ? &items : nullptr);
    if (outcome.items)
        write_clipboard_content(platform::ClipboardContent { outcome.items->text, outcome.items->html, {} });
    if (outcome.cancelled) {
        ensure_fresh(tab);
        dirty.mark();
    }
    return outcome.cancelled;
}

platform::ClipboardContent Browser::Impl::page_selection_content(Tab& tab)
{
    platform::ClipboardContent content { selected_text(tab), {} };
    std::optional<EditingFocus> const editing = editing_focus(tab);
    bindings::Realm* const realm = editing ? editing->realm : tab.selection_frame ? nullptr : tab.realm.get();
    if (realm && !content.text.empty()) {
        push_selection(tab);
        content.html = realm->selection_markup();
    }
    return content;
}

void Browser::Impl::key_to_page(KeyEvent const& key)
{

    // (The key that asks for the page's menu, or to paste, brings what
    // is on the clipboard with it.)
    bool const may_paste = key.key == Key::Menu || (key.key == Key::F10 && key.shift)
        || (key.ctrl && key.key == Key::Letter && key.letter == U'V');
    if (may_paste && page_threads) {
        if (key.key == Key::Letter) {
            // Ctrl+V: what is on the clipboard, read first, comes with it.
            with_clipboard([this, key](std::optional<platform::ClipboardContent> clip) {
                news::KeyPressed told = key_told(key);
                told.pastes = true;
                told.clipboard = clipboard_shown(clip);
                tell_front_now(told);
            });
            return;
        }
        // A menu's key: whether there is anything to paste.
        news::KeyPressed told = key_told(key);
        told.can_paste = platform::clipboard_offers_content();
        tell_front(told);
        return;
    }
    tell_front(key_told(key));
}

std::string Browser::Impl::ascii_lowercase(std::string_view text)
{
    std::string out(text);
    for (char& c : out)
        c = static_cast<char>(to_ascii_lowercase(static_cast<unsigned char>(c)));
    return out;
}

}
