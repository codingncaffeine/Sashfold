#include "ext/Resources.h"

#include <array>

namespace sashfold::ext {

namespace {

std::string lowered(std::string_view text)
{
    std::string out(text);
    for (char& c : out) {
        if (c >= 'A' && c <= 'Z')
            c = static_cast<char>(c - 'A' + 'a');
    }
    return out;
}

struct TypeOfName {
    std::string_view extension;
    std::string_view type;
};

constexpr std::array<TypeOfName, 33> types { {
    { "html", "text/html; charset=utf-8" },
    { "htm", "text/html; charset=utf-8" },
    { "xhtml", "application/xhtml+xml" },
    { "js", "text/javascript; charset=utf-8" },
    { "mjs", "text/javascript; charset=utf-8" },
    { "css", "text/css; charset=utf-8" },
    { "json", "application/json" },
    { "map", "application/json" },
    { "txt", "text/plain; charset=utf-8" },
    { "md", "text/plain; charset=utf-8" },
    { "xml", "text/xml" },
    { "svg", "image/svg+xml" },
    { "png", "image/png" },
    { "jpg", "image/jpeg" },
    { "jpeg", "image/jpeg" },
    { "gif", "image/gif" },
    { "webp", "image/webp" },
    { "avif", "image/avif" },
    { "bmp", "image/bmp" },
    { "ico", "image/x-icon" },
    { "woff", "font/woff" },
    { "woff2", "font/woff2" },
    { "ttf", "font/ttf" },
    { "otf", "font/otf" },
    { "wasm", "application/wasm" },
    { "mp3", "audio/mpeg" },
    { "ogg", "audio/ogg" },
    { "opus", "audio/ogg" },
    { "wav", "audio/wav" },
    { "mp4", "video/mp4" },
    { "webm", "video/webm" },
    { "pdf", "application/pdf" },
    { "csv", "text/csv; charset=utf-8" },
} };

void say(std::string* refusal, std::string text)
{
    if (refusal)
        *refusal = std::move(text);
}

std::string html_attribute(std::string_view text)
{
    std::string out;
    for (char const c : text) {
        if (c == '&')
            out += "&amp;";
        else if (c == '"')
            out += "&quot;";
        else if (c == '<')
            out += "&lt;";
        else
            out.push_back(c);
    }
    return out;
}

}

bool is_extension_scheme(std::string_view scheme)
{
    return scheme == "chrome-extension" || scheme == "moz-extension";
}

std::string percent_decoded(std::string_view text)
{
    auto const digit = [](char c) {
        return c >= '0' && c <= '9' ? c - '0' : c >= 'a' && c <= 'f' ? c - 'a' + 10 : c >= 'A' && c <= 'F' ? c - 'A' + 10 : -1;
    };
    std::string out;
    for (std::size_t i = 0; i < text.size(); ++i) {
        if (text[i] == '%' && i + 2 < text.size() && digit(text[i + 1]) >= 0 && digit(text[i + 2]) >= 0) {
            out.push_back(static_cast<char>(digit(text[i + 1]) * 16 + digit(text[i + 2])));
            i += 2;
        } else {
            out.push_back(text[i]);
        }
    }
    return out;
}

std::string content_type_of(std::string_view path)
{
    std::size_t const slash = path.rfind('/');
    std::string_view const name = slash == std::string_view::npos ? path : path.substr(slash + 1);
    std::size_t const dot = name.rfind('.');
    if (dot == std::string_view::npos)
        return "application/octet-stream";
    std::string const extension = lowered(name.substr(dot + 1));
    for (TypeOfName const& known : types) {
        if (known.extension == extension)
            return std::string(known.type);
    }
    return "application/octet-stream";
}

bool web_accessible(Loaded const& extension, std::string_view path, net::Url const& requester)
{
    std::optional<std::string> const plain = normalize_package_path(path, true);
    if (!plain)
        return false;
    for (AccessibleResources const& entry : extension.manifest.web_accessible_resources) {
        bool listed = false;
        for (std::string const& glob : entry.resources) {
            if (glob_matches(glob, *plain)) {
                listed = true;
                break;
            }
        }
        if (!listed)
            continue;
        if (entry.everywhere)
            return true;
        for (MatchPattern const& pattern : entry.matches) {
            if (pattern.matches_origin(requester))
                return true;
        }
        if (is_extension_scheme(requester.scheme)) {
            for (std::string const& id : entry.extension_ids) {
                if (id == "*" || id == requester.host)
                    return true;
            }
        }
    }
    return false;
}

std::string background_path(Manifest const& manifest)
{
    if (!manifest.background.page.empty())
        return manifest.background.page;
    return manifest.background.present() ? std::string(generated_background_page) : std::string();
}

std::string background_page_for(Manifest const& manifest, Flavor flavor)
{
    std::string page = "<!DOCTYPE html>\n<meta charset=\"utf-8\">\n<title>Background</title>\n<body>\n";
    std::vector<std::string> scripts = manifest.background.scripts;
    if (!manifest.background.service_worker.empty() && (scripts.empty() || flavor == Flavor::Chrome))
        scripts = { manifest.background.service_worker };
    for (std::string const& script : scripts) {
        page += "<script " + std::string(manifest.background.module ? "type=\"module\" " : "") + "src=\"/" + html_attribute(script)
            + "\"></script>\n";
    }
    return page;
}

std::optional<Resource> serve(Store const& store, net::Url const& url, net::Url const* requester, std::string* refusal)
{
    if (!is_extension_scheme(url.scheme)) {
        say(refusal, "not an extension's address");
        return std::nullopt;
    }
    std::optional<Installed> const entry = store.find_host(url.host);
    // An address of the other store's scheme is no address of this one.
    if (!entry || entry->scheme() != url.scheme) {
        say(refusal, "no extension is installed at that address");
        return std::nullopt;
    }
    if (!entry->enabled) {
        say(refusal, entry->name + " is turned off");
        return std::nullopt;
    }
    std::shared_ptr<Loaded const> const loaded = store.open(entry->id);
    if (!loaded) {
        say(refusal, entry->name + " could not be read");
        return std::nullopt;
    }
    std::optional<std::string> const plain = normalize_package_path(percent_decoded(url.serialize_path()), true);
    if (!plain) {
        say(refusal, "that address names no file of " + entry->name);
        return std::nullopt;
    }
    bool const own = requester != nullptr && requester->scheme == url.scheme && requester->host == url.host;
    if (requester != nullptr && !own && !web_accessible(*loaded, *plain, *requester)) {
        say(refusal, entry->name + " does not offer that file to other pages");
        return std::nullopt;
    }

    Resource resource;
    resource.content_type = content_type_of(*plain);
    if (*plain == generated_background_page && loaded->manifest.background.present() && loaded->manifest.background.page.empty()) {
        // A page of the browser's making: only the extension itself, or the
        // browser, has any use for it.
        if (requester != nullptr && !own) {
            say(refusal, entry->name + " does not offer that file to other pages");
            return std::nullopt;
        }
        std::string const page = background_page_for(loaded->manifest, entry->flavor);
        resource.body.assign(page.begin(), page.end());
    } else {
        std::optional<std::vector<std::uint8_t>> bytes = loaded->package.read(*plain, std::size_t { 64 } << 20, true);
        if (!bytes) {
            say(refusal, entry->name + " has no file " + *plain);
            return std::nullopt;
        }
        resource.body = std::move(*bytes);
    }
    if (resource.content_type.starts_with("text/css")) {
        std::string const text = loaded->messages.localize(std::string_view(reinterpret_cast<char const*>(resource.body.data()), resource.body.size()));
        resource.body.assign(text.begin(), text.end());
    }
    if (resource.content_type.starts_with("text/html") || resource.content_type.starts_with("application/xhtml"))
        resource.policy = loaded->manifest.effective_pages_policy();
    return resource;
}

}
