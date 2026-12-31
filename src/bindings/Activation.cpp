#include "bindings/Internal.h"

#include <string>

// Tracking user activation (HTML §6.4): each window knows when the reader
// last acted on it. Sticky activation says they have; transient activation,
// that they did a moment ago and nothing has used it up yet, which is what a
// page needs to open a window or show a picker.

namespace sashfold::bindings {

namespace {

// How long an act lasts, as in every engine.
constexpr double activation_lasts_ms = 5000;

Realm::Internals& page_of(Realm::Internals& in)
{
    Realm::Internals* at = &in;
    while (at->parent_realm != nullptr)
        at = &at->parent_realm->main_world();
    return *at;
}

template<typename Visit>
void for_descendants(Realm::Internals& window, Visit const& visit)
{
    for (ChildFrame const& listed : window.child_frames) {
        if (!listed.realm)
            continue;
        visit(listed.realm->internals());
        for_descendants(listed.realm->internals(), visit);
    }
}

// The reader is acting on the window, or its host says so.
bool acted_lately(Realm::Internals& window)
{
    if (window.activated_at && window.now() < *window.activated_at + activation_lasts_ms)
        return true;
    return window.parent_realm == nullptr && window.hooks.user_activation && window.hooks.user_activation();
}

}

bool has_transient_activation(Realm::Internals& in)
{
    Realm::Internals& window = in.main_world();
    return acted_lately(window) || !page_of(window).hooks.user_activation;
}

bool has_sticky_activation(Realm::Internals& in)
{
    Realm::Internals& window = in.main_world();
    return window.has_been_active || window.hooks.activated_before || acted_lately(window) || !page_of(window).hooks.user_activation;
}

bool is_capturing(Realm::Internals const& in) { return in.capture_use.camera || in.capture_use.microphone; }

void notify_activation(Realm::Internals& in)
{
    // The window, those it is inside, and those of its own origin inside it.
    Realm::Internals& window = in.main_world();
    double const now = window.now();
    auto const acted = [now](Realm::Internals& one) {
        one.has_been_active = true;
        one.activated_at = now;
    };
    for (Realm::Internals* at = &window; at != nullptr; at = at->parent_realm ? &at->parent_realm->main_world() : nullptr)
        acted(*at);
    Origin const origin = document_origin(window);
    for_descendants(window, [&](Realm::Internals& inside) {
        if (same_origin(document_origin(inside), origin))
            acted(inside);
    });
}

void consume_activation(Realm::Internals& in)
{
    // Every window of the page's: one act opens one window, whichever frame
    // asks for it.
    Realm::Internals& page = page_of(in.main_world());
    page.activated_at.reset();
    for_descendants(page, [](Realm::Internals& inside) { inside.activated_at.reset(); });
}

bool inside_another_origin(Realm::Internals& in)
{
    Realm::Internals& window = in.main_world();
    return !same_origin(document_origin(window), document_origin(page_of(window)));
}

void Realm::reader_acted() { notify_activation(*m_internals); }

bool Realm::has_been_active() const { return m_internals->has_been_active || m_internals->hooks.activated_before; }

void install_user_activation(Realm::Internals& in, js::Object& navigator)
{
    // navigator.userActivation (§6.4.4).
    js::Object* const prototype = define_interface(in, "UserActivation", nullptr);
    define_getter(in, *prototype, "hasBeenActive", [](js::Interpreter& interp, js::Value const&, Args) -> Native {
        Realm::Internals& window = internals_of(interp).main_world();
        return js::Value::boolean(window.has_been_active || window.hooks.activated_before || acted_lately(window));
    });
    define_getter(in, *prototype, "isActive", [](js::Interpreter& interp, js::Value const&, Args) -> Native {
        return js::Value::boolean(acted_lately(internals_of(interp).main_world()));
    });
    define_getter(in, navigator, "userActivation", [](js::Interpreter& interp, js::Value const&, Args) -> Native {
        Realm::Internals& internals = internals_of(interp);
        return js::Value::object(same_object(internals, "navigator.userActivation", [&] {
            return interp.heap().allocate<PlainPlatformObject>(internals.prototype("UserActivation"), internals.realm_record);
        }));
    });
}

}
