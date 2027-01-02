// The extension library below the runtime: match patterns, the manifest
// model, packages in their three forms and the message catalogs — against
// one sample extension kept as a folder, an .xpi and a .crx signed with a
// key made for it (tests/fixtures/extensions).

#include "ext/Manifest.h"
#include "ext/MatchPattern.h"
#include "ext/Messages.h"
#include "ext/Mirror.h"
#include "ext/Names.h"
#include "ext/Omnibox.h"
#include "core/Json.h"
#include "core/Timeline.h"
#include "ext/Api.h"
#include "ext/Package.h"
#include "ext/Permissions.h"
#include "ext/Resources.h"
#include "ext/Store.h"
#include "ext/Stores.h"
#include "ext/XpiSignature.h"
#include "Test.h"

#include <algorithm>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <string>
#include <thread>

using namespace sashfold;
using namespace sashfold::ext;

static std::vector<std::uint8_t> file_bytes(std::string const& path)
{
    std::ifstream file(path, std::ios::binary);
    return std::vector<std::uint8_t>(std::istreambuf_iterator<char>(file), std::istreambuf_iterator<char>());
}

static bool pattern_matches(std::string_view pattern, std::string_view url)
{
    std::optional<MatchPattern> const parsed = MatchPattern::parse(pattern);
    std::optional<net::Url> const address = net::parse_url(url);
    return parsed && address && parsed->matches(*address);
}

static bool contains(std::vector<std::string> const& list, std::string_view text)
{
    return std::find(list.begin(), list.end(), text) != list.end();
}

// What a page in a process of its own has of the extensions (ext/Mirror.h):
// the same, with the files of their packages asked for.
static void test_mirror(std::string const& fixtures, std::string const& profile)
{
    std::filesystem::remove_all(profile);
    Store store;
    store.set_directory(profile);
    int told = 0;
    std::vector<std::uint8_t> last;
    store.set_listener([&](Store& changed) {
        ++told;
        last = encode(mirror_of(changed));
    });
    std::optional<std::string> const id = store.install(fixtures + "/sample.crx", 1000);
    CHECK(id.has_value());
    CHECK_EQ(told, 1); // once for a change, however many steps it took
    std::optional<Mirror> mirror = decode_mirror(last);
    CHECK(mirror && mirror->extensions.size() == 1);
    if (!id || !mirror || mirror->extensions.size() != 1)
        return;
    CHECK(mirror->extensions[0].entry.path.empty()); // where it lies on the disk is not a page's to know

    // The scripts it registers, and its worlds for user scripts.
    RegisteredScript script;
    script.id = "one";
    script.own_world = true;
    script.world_id = "w";
    script.js = { { false, "a.js" }, { true, "let b;" } };
    script.script.matches = { *MatchPattern::parse("https://*.a.test/*") };
    script.script.run_at = RunAt::DocumentEnd;
    mirror->extensions[0].registered.scripts = { script };
    mirror->extensions[0].registered.worlds["w"] = { true, "script-src 'none'" };
    mirror->testing = true;
    std::vector<std::uint8_t> bytes = encode(*mirror);
    std::optional<Mirror> again = decode_mirror(bytes);
    CHECK(again && encode(*again) == bytes);
    std::vector<std::uint8_t> cut = bytes;
    cut.pop_back();
    CHECK(!decode_mirror(cut));

    std::vector<std::string> asked;
    Store page;
    auto const file = [&](Installed const& whose, std::string const& path) -> std::optional<std::vector<std::uint8_t>> {
        asked.push_back(path);
        std::shared_ptr<Loaded const> const its = store.open(whose.id);
        return its ? its->package.read(path) : std::nullopt;
    };
    if (again)
        page.mirror(std::move(*again), file);
    CHECK(page.testing());
    std::shared_ptr<Loaded const> const here = page.open(*id);
    std::shared_ptr<Loaded const> const there = store.open(*id);
    CHECK(here && there && here->manifest.version == there->manifest.version && here->entry.host == there->entry.host);
    CHECK(here && there && here->manifest.content_scripts.size() == there->manifest.content_scripts.size());
    CHECK(here && there && here->package.read_text("scripts/content.js") == there->package.read_text("scripts/content.js"));
    CHECK(here && !here->package.has("no/such.js") && !here->package.read("../outside"));
    CHECK(std::find(asked.begin(), asked.end(), "manifest.json") != asked.end());
    CHECK(std::none_of(asked.begin(), asked.end(), [](std::string const& path) { return path.find("..") != std::string::npos; }));
    CHECK(page.open(*id) == here); // opened once
    std::vector<RegisteredScript> const scripts = page.scripts().of(*id);
    CHECK(scripts.size() == 1 && scripts[0].js.size() == 2 && scripts[0].js[1].code && scripts[0].script.run_at == RunAt::DocumentEnd);
    CHECK(scripts.size() == 1 && scripts[0].applies_to(*net::parse_url("https://b.a.test/x"), true));
    CHECK(page.scripts().user_messaging(*id, "w") && page.scripts().user_policy(*id, "w") == "script-src 'none'");

    // One that is off is not there; and its package is opened anew when it is back.
    store.set_enabled(*id, false);
    CHECK_EQ(told, 2);
    if (std::optional<Mirror> off = decode_mirror(last))
        page.mirror(std::move(*off), file);
    CHECK(!page.find(*id) && !page.open(*id) && page.scripts().of(*id).empty());
    std::error_code error;
    std::filesystem::remove_all(profile, error);
}

int main(int argc, char** argv)
{
    std::string const fixtures = argc > 1 ? argv[1] : "tests/fixtures/extensions";
    // A folder of this test's own to install into, emptied before and after.
    std::string const profile = argc > 2 ? argv[2] : "test-extensions-store";
    // The identity of the key the sample .crx was signed with.
    std::string const sample_id = "degkfnehkilfheoamlbfkpdcbdjcpgbe";

    // --- Globs -----------------------------------------------------------------
    CHECK(glob_matches("*", ""));
    CHECK(glob_matches("*", "anything"));
    CHECK(glob_matches("a*c", "abc"));
    CHECK(glob_matches("a*c", "ac"));
    CHECK(glob_matches("a*b*c", "a-b-b-c"));
    CHECK(!glob_matches("a*c", "abd"));
    CHECK(glob_matches("a?c", "abc"));
    CHECK(!glob_matches("a?c", "ac"));
    CHECK(!glob_matches("a?c", "abc", false)); // a path's `?` is a character
    CHECK(glob_matches("a?c", "a?c", false));
    CHECK(glob_matches("*.png", "icons/16.png"));
    CHECK(!glob_matches("", "x"));
    CHECK(glob_matches("", ""));

    // --- Match patterns --------------------------------------------------------
    CHECK(pattern_matches("<all_urls>", "https://example.org/a"));
    CHECK(pattern_matches("<all_urls>", "file:///home/a.html"));
    CHECK(!pattern_matches("<all_urls>", "about:blank"));
    CHECK(!pattern_matches("<all_urls>", "chrome-extension://abc/popup.html"));
    CHECK(pattern_matches("*://*/*", "http://example.org/"));
    CHECK(pattern_matches("*://*/*", "https://a.b.example.org/x?y=1"));
    CHECK(pattern_matches("*://*/*", "wss://example.org/socket"));
    CHECK(!pattern_matches("*://*/*", "ftp://example.org/"));
    CHECK(!pattern_matches("*://*/*", "file:///a"));
    CHECK(pattern_matches("https://*.example.org/*", "https://example.org/")); // the domain itself
    CHECK(pattern_matches("https://*.example.org/*", "https://www.example.org/a/b"));
    CHECK(pattern_matches("https://*.example.org/*", "https://A.B.Example.ORG/"));
    CHECK(!pattern_matches("https://*.example.org/*", "https://badexample.org/")); // a label, not a suffix
    CHECK(!pattern_matches("https://*.example.org/*", "http://www.example.org/"));
    CHECK(pattern_matches("https://example.org/", "https://example.org/"));
    CHECK(!pattern_matches("https://example.org/", "https://example.org/a"));
    CHECK(!pattern_matches("https://example.org/", "https://www.example.org/"));
    CHECK(pattern_matches("https://example.org/a/*", "https://example.org/a/b?c=d"));
    CHECK(pattern_matches("https://example.org/a", "https://example.org/a?c=d")); // the path alone is enough
    CHECK(pattern_matches("https://example.org/*id=7*", "https://example.org/list?id=7"));
    CHECK(!pattern_matches("https://example.org/*id=7*", "https://example.org/list?id=8"));
    CHECK(pattern_matches("https://example.org/a?b", "https://example.org/a?b"));
    CHECK(!pattern_matches("https://example.org/a?b", "https://example.org/axb"));
    CHECK(pattern_matches("http://example.org:8080/*", "http://example.org:8080/a"));
    CHECK(!pattern_matches("http://example.org:8080/*", "http://example.org/a"));
    CHECK(pattern_matches("http://example.org:80/*", "http://example.org/a")); // the scheme's own port
    CHECK(pattern_matches("http://example.org:*/*", "http://example.org:9/a"));
    CHECK(pattern_matches("http://example.org/*", "http://example.org:8080/a")); // no port named: any
    CHECK(pattern_matches("file:///*", "file:///home/reader/a.html"));
    CHECK(pattern_matches("file:///home/*", "file:///home/reader/a.html"));
    CHECK(!pattern_matches("file:///srv/*", "file:///home/reader/a.html"));
    CHECK(pattern_matches("http://127.0.0.1/*", "http://127.0.0.1/a"));
    CHECK(pattern_matches("http://[::1]/*", "http://[::1]/a"));
    for (std::string_view const bad : { "", "example.org", "https://", "https://example.org", "https://*example.org/*",
             "https://www.*.org/*", "gopher://example.org/*", "https:/example.org/*", "http://example.org:port/*",
             "http://example.org:99999/*", "://example.org/*" })
        CHECK(!MatchPattern::parse(bad).has_value());
    // What is wrong with one that is no pattern.
    for (auto const& [text, words] : std::vector<std::pair<std::string, std::string>> { { "nothing", "Missing scheme separator." },
             { "invalid**match////", "Missing scheme separator." }, { "gopher://a/*", "Invalid scheme." }, { "http://a.com", "Empty path." },
             { "http:///x", "Empty host." }, { "http://a.*.com/", "Invalid host wildcard." }, { "http://a.com:x/", "Invalid port." } }) {
        std::string wrong;
        CHECK(!MatchPattern::parse(text, &wrong).has_value());
        CHECK_EQ(wrong, words);
    }
    CHECK_EQ(percent_decoded("/a%20b%23%2f%zz%4"), std::string("/a b#/%zz%4"));
    {
        std::optional<MatchPattern> const all = MatchPattern::parse("<all_urls>");
        std::optional<MatchPattern> const web = MatchPattern::parse("*://*/*");
        std::optional<MatchPattern> const secure = MatchPattern::parse("https://*/*");
        std::optional<MatchPattern> const one = MatchPattern::parse("https://*.example.org/*");
        CHECK(all && all->covers_all_hosts() && all->is_all_urls());
        CHECK(web && web->covers_all_hosts() && !web->is_all_urls());
        CHECK(secure && secure->covers_all_hosts());
        CHECK(one && !one->covers_all_hosts());
        std::optional<net::Url> const deep = net::parse_url("https://www.example.org/far/down?x=1");
        std::optional<MatchPattern> const narrow = MatchPattern::parse("https://www.example.org/only/here");
        CHECK(deep && narrow && !narrow->matches(*deep) && narrow->matches_origin(*deep));
    }

    // --- Versions --------------------------------------------------------------
    CHECK(compare_versions("1.2.3", "1.2.3") == 0);
    CHECK(compare_versions("1.2", "1.2.0.0") == 0);
    CHECK(compare_versions("1.10", "1.9") > 0);
    CHECK(compare_versions("1.9", "1.10") < 0);
    CHECK(compare_versions("2", "1.99.99") > 0);
    CHECK(compare_versions("1.0b2", "1.0") < 0);
    CHECK(compare_versions("1.0", "1.0b2") > 0);
    CHECK(compare_versions("1.0b1", "1.0b2") < 0);

    // --- Package paths ---------------------------------------------------------
    CHECK_EQ(normalize_package_path("/popup.html").value_or("?"), std::string("popup.html"));
    CHECK_EQ(normalize_package_path("a/./b/../c.js").value_or("?"), std::string("a/c.js"));
    CHECK_EQ(normalize_package_path("a\\b.js").value_or("?"), std::string("a/b.js"));
    CHECK_EQ(normalize_package_path("popup.html?tab=2#top").value_or("?"), std::string("popup.html"));
    CHECK(!normalize_package_path("../outside").has_value());
    CHECK(!normalize_package_path("a/../../outside").has_value());
    CHECK(!normalize_package_path("").has_value());
    CHECK(!normalize_package_path("/").has_value());

    // --- The manifest ----------------------------------------------------------
    for (std::string const form : { "sample", "sample.xpi", "sample.crx" }) {
        std::vector<std::string> problems;
        std::optional<Package> const package = Package::open_path(fixtures + "/" + form, &problems);
        CHECK(package.has_value());
        if (!package)
            continue;
        CHECK(problems.empty());
        if (form == "sample") {
            CHECK(package->container() == Container::Folder);
            CHECK(package->signature() == Signature::None);
            CHECK(package->carried_id().empty());
            CHECK(!package->folder().empty());
        } else if (form == "sample.xpi") {
            CHECK(package->container() == Container::Xpi);
            CHECK(package->signature() == Signature::None); // the sample is not Mozilla-signed
        } else {
            CHECK(package->container() == Container::Crx);
            CHECK(package->signature() == Signature::Verified);
            CHECK_EQ(package->carried_id(), sample_id);
        }
        CHECK(package->has("manifest.json"));
        CHECK(package->has("/icons/16.png"));
        CHECK(package->has("scripts/../popup.html"));
        CHECK(!package->has("missing.js"));
        CHECK(!package->has("../sample.xpi"));
        CHECK(!package->has("icons")); // a folder is no file
        CHECK(!package->read("../sample.xpi").has_value());
        CHECK(package->read("icons/128.png").has_value());
        CHECK(!package->read("icons/128.png", 16).has_value()); // larger than asked for
        std::vector<std::string> const files = package->files();
        CHECK_EQ(files.size(), std::size_t { 15 });
        CHECK(contains(files, "_locales/de/messages.json"));
        CHECK(contains(files, "scripts/content.js"));

        std::optional<std::string> const text = package->read_text("manifest.json");
        CHECK(text.has_value());
        if (!text)
            continue;
        std::optional<Manifest> const manifest = parse_manifest(*text, &problems);
        CHECK(manifest.has_value());
        if (!manifest)
            continue;
        CHECK_EQ(manifest->manifest_version, 3);
        CHECK_EQ(manifest->name, std::string("__MSG_extName__"));
        CHECK_EQ(manifest->short_name, std::string("Notes"));
        CHECK_EQ(manifest->version, std::string("1.4.2"));
        CHECK_EQ(manifest->default_locale, std::string("en"));
        CHECK_EQ(manifest->homepage_url, std::string("https://example.org/notes")); // the "//" in a string stayed
        CHECK_EQ(manifest->icons.size(), std::size_t { 3 });
        CHECK_EQ(pick_icon(manifest->icons, 16), std::string("icons/16.png"));
        CHECK_EQ(pick_icon(manifest->icons, 32), std::string("icons/48.png"));
        CHECK_EQ(pick_icon(manifest->icons, 128), std::string("icons/128.png")); // its leading slash dropped
        CHECK_EQ(pick_icon(manifest->icons, 512), std::string("icons/128.png"));
        CHECK(manifest->action.has_value());
        if (manifest->action) {
            CHECK_EQ(manifest->action->popup, std::string("popup.html"));
            CHECK_EQ(manifest->action->title, std::string("__MSG_buttonTitle__"));
            CHECK_EQ(pick_icon(manifest->action->icons, 24), std::string("icons/48.png"));
        }
        CHECK(!manifest->page_action.has_value());
        CHECK(manifest->background.present());
        CHECK_EQ(manifest->background.service_worker, std::string("scripts/background.js"));
        CHECK_EQ(manifest->background.scripts.size(), std::size_t { 1 });
        CHECK(manifest->background.module);

        // Two of the three content scripts stand; the one without matches
        // and the pattern that is none are said, not kept.
        CHECK_EQ(manifest->content_scripts.size(), std::size_t { 2 });
        CHECK_EQ(problems.size(), std::size_t { 2 });
        if (manifest->content_scripts.size() == 2) {
            ContentScript const& first = manifest->content_scripts[0];
            ContentScript const& second = manifest->content_scripts[1];
            CHECK_EQ(first.matches.size(), std::size_t { 1 });
            CHECK(first.run_at == RunAt::DocumentStart);
            CHECK(first.world == ScriptWorld::Isolated);
            CHECK(first.all_frames);
            CHECK_EQ(first.js.size(), std::size_t { 1 });
            CHECK_EQ(first.css.size(), std::size_t { 1 });
            CHECK(second.run_at == RunAt::DocumentIdle);
            CHECK(second.world == ScriptWorld::Main);
            auto const url = [](std::string_view address) { return *net::parse_url(address); };
            CHECK(first.applies_to(url("https://www.example.org/a"), true));
            CHECK(first.applies_to(url("https://www.example.org/a"), false)); // all_frames
            CHECK(!first.applies_to(url("https://private.example.org/a"), true)); // excluded
            CHECK(!first.applies_to(url("https://www.example.org/a?print=1"), true)); // excluded by glob
            CHECK(!first.applies_to(url("https://example.com/"), true));
            CHECK(second.applies_to(url("https://example.com/"), true));
            CHECK(!second.applies_to(url("https://example.com/"), false)); // top frame only
        }

        CHECK_EQ(manifest->permissions.size(), std::size_t { 3 }); // "storage" said twice, kept once
        CHECK(manifest->has_permission("tabs"));
        CHECK(!manifest->has_permission("cookies"));
        CHECK_EQ(manifest->host_permissions.size(), std::size_t { 1 });
        CHECK_EQ(manifest->optional_host_permissions.size(), std::size_t { 1 });
        CHECK(manifest->has_host_access(*net::parse_url("https://docs.example.org/x")));
        CHECK(!manifest->has_host_access(*net::parse_url("https://example.com/")));
        CHECK_EQ(manifest->options_page, std::string("options.html"));
        CHECK(!manifest->options_in_tab);
        CHECK_EQ(manifest->web_accessible_resources.size(), std::size_t { 1 });
        if (!manifest->web_accessible_resources.empty()) {
            CHECK(!manifest->web_accessible_resources[0].everywhere);
            CHECK_EQ(manifest->web_accessible_resources[0].matches.size(), std::size_t { 1 });
        }
        CHECK_EQ(manifest->effective_pages_policy(), std::string("script-src 'self'; object-src 'none'"));
        CHECK_EQ(manifest->commands.size(), std::size_t { 2 });
        if (manifest->commands.size() == 2) {
            CHECK_EQ(manifest->commands[0].name, std::string("_execute_action"));
#if defined(_WIN32)
            CHECK_EQ(manifest->commands[0].key, std::string("Ctrl+Shift+U"));
#elif defined(__APPLE__)
            CHECK_EQ(manifest->commands[0].key, std::string("Command+Shift+Y"));
#else
            CHECK_EQ(manifest->commands[0].key, std::string("Ctrl+Shift+L"));
#endif
            CHECK_EQ(manifest->commands[1].key, std::string("Alt+N")); // the default, with none for this system
            CHECK_EQ(manifest->commands[1].description, std::string("Start a note"));
        }
        CHECK_EQ(manifest->rule_resources.size(), std::size_t { 1 });
        CHECK_EQ(manifest->gecko_id, std::string("notes@example.org"));
        CHECK_EQ(manifest->gecko_min_version, std::string("121.0"));
        CHECK_EQ(manifest->minimum_chrome_version, std::string("120"));
        CHECK_EQ(manifest->unread_keys.size(), std::size_t { 1 });
        CHECK(contains(manifest->unread_keys, "something_new"));

        // --- The messages ------------------------------------------------------
        Messages const english = Messages::load(*package, manifest->default_locale, "en-US", sample_id);
        CHECK_EQ(english.ui_locale(), std::string("en-US"));
        CHECK_EQ(english.localize(manifest->name), std::string("Sample Notes"));
        CHECK_EQ(english.get("EXTNAME").value_or("?"), std::string("Sample Notes")); // names ignore case
        CHECK(!english.get("missing").has_value());
        CHECK_EQ(english.get("noteCount", { "3", "example.org" }).value_or("?"),
            std::string("3 notes on example.org, costing $0"));
        CHECK_EQ(english.get("noteCount").value_or("?"), std::string(" notes on , costing $0"));
        CHECK_EQ(english.get("@@extension_id").value_or("?"), sample_id);
        CHECK_EQ(english.get("@@ui_locale").value_or("?"), std::string("en_US"));
        CHECK_EQ(english.get("@@bidi_dir").value_or("?"), std::string("ltr"));
        CHECK(!english.get("@@nothing").has_value());
        CHECK_EQ(english.localize("a __MSG_extName__ b __MSG_missing__ c __MSG_ d"), std::string("a Sample Notes b  c __MSG_ d"));
        CHECK_EQ(english.localize(package->read_text("content.css").value_or("")),
            std::string(".sample-note { outline: 1px solid left; }\n"));

        Messages const german = Messages::load(*package, manifest->default_locale, "de_DE.UTF-8", sample_id);
        CHECK_EQ(german.ui_locale(), std::string("de-DE"));
        CHECK_EQ(german.localize(manifest->name), std::string("Beispielnotizen")); // de_DE falls to de
        CHECK_EQ(german.get("onlyEnglish").value_or("?"), std::string("Only in English")); // and de to the default
        Messages const hebrew = Messages::load(*package, manifest->default_locale, "he", sample_id);
        CHECK_EQ(hebrew.get("@@bidi_dir").value_or("?"), std::string("rtl"));
        CHECK_EQ(hebrew.get("@@bidi_start_edge").value_or("?"), std::string("right"));
        CHECK_EQ(hebrew.get("extName").value_or("?"), std::string("Sample Notes"));
    }

    // --- A .crx that was changed after it was signed ---------------------------
    {
        std::vector<std::uint8_t> const crx = file_bytes(fixtures + "/sample.crx");
        CHECK(!crx.empty());
        std::optional<CrxHeader> const header = parse_crx_header(crx);
        CHECK(header.has_value());
        if (header) {
            CHECK_EQ(header->proofs.size(), std::size_t { 2 });
            CHECK(!header->proofs[0].ecdsa && header->proofs[1].ecdsa);
            CHECK_EQ(id_from_public_key(header->proofs[0].public_key), sample_id);
            std::string id;
            CHECK(verify_crx(*header, crx, &id));
            CHECK_EQ(id, sample_id);

            // One byte of the archive changed: both signatures fail.
            std::vector<std::uint8_t> changed = crx;
            changed[changed.size() - 40] ^= 0x01;
            CHECK(!verify_crx(*header, changed));
            std::vector<std::string> problems;
            std::optional<Package> const package = Package::open_archive(changed, "changed.crx", &problems);
            if (package)
                CHECK(package->signature() == Signature::Broken);
            CHECK(!problems.empty());

            // The header naming another key as its own: every signature
            // still holds, and the identity is refused.
            CrxHeader renamed = *header;
            renamed.crx_id[0] ^= 0xFF;
            CHECK(!verify_crx(renamed, crx));
            // Only the second key's proof left: the named key proves nothing.
            CrxHeader one_proof = *header;
            one_proof.proofs.erase(one_proof.proofs.begin());
            CHECK(!verify_crx(one_proof, crx));
            // A proof whose signature is another proof's.
            CrxHeader swapped = *header;
            std::swap(swapped.proofs[0].signature, swapped.proofs[1].signature);
            CHECK(!verify_crx(swapped, crx));
        }
        // A package signed by a key of 1,024 bits, as those first
        // published long ago still are, is its publisher's; a key smaller
        // than that proves nothing.
        std::vector<std::uint8_t> const old_key = file_bytes(fixtures + "/sample-old-key.crx");
        std::optional<CrxHeader> const old_header = parse_crx_header(old_key);
        CHECK(old_header.has_value());
        if (old_header) {
            CHECK_EQ(old_header->proofs.size(), std::size_t { 1 });
            CHECK_EQ(old_header->proofs[0].signature.size(), std::size_t { 128 });
            std::string id;
            CHECK(verify_crx(*old_header, old_key, &id));
            CHECK_EQ(id, std::string("aafjkdhhbgpmojgegmdcolodajeggali"));
            std::vector<std::uint8_t> changed = old_key;
            changed[changed.size() - 40] ^= 0x01;
            CHECK(!verify_crx(*old_header, changed));
        }
        std::vector<std::uint8_t> const weak_key = file_bytes(fixtures + "/sample-weak-key.crx");
        std::optional<CrxHeader> const weak_header = parse_crx_header(weak_key);
        CHECK(weak_header.has_value());
        if (weak_header) {
            CHECK_EQ(weak_header->proofs[0].signature.size(), std::size_t { 64 });
            CHECK(!verify_crx(*weak_header, weak_key));
        }
        // The older format, and bytes that stop short.
        std::vector<std::uint8_t> version_two = crx;
        version_two[4] = 2;
        CHECK(!parse_crx_header(version_two).has_value());
        CHECK(!parse_crx_header(std::span<std::uint8_t const>(crx).first(10)).has_value());
        std::vector<std::uint8_t> long_header = crx;
        long_header[10] = 0xFF; // a header longer than the file
        CHECK(!parse_crx_header(long_header).has_value());
        CHECK(!Package::open_archive({ 'n', 'o', 't', ' ', 'a', ' ', 'z', 'i', 'p' }, "bytes").has_value());
    }

    // --- Identities ------------------------------------------------------------
    {
        std::string const from_folder = id_from_folder("/home/reader/extensions/sample");
        CHECK_EQ(from_folder.size(), std::size_t { 32 });
        CHECK(std::all_of(from_folder.begin(), from_folder.end(), [](char c) { return c >= 'a' && c <= 'p'; }));
        CHECK(from_folder != id_from_folder("/home/reader/extensions/other"));
        CHECK(id_from_manifest_key("not base64 !!").empty());
        // A manifest's key is the same public key in base64: the same identity.
        std::optional<CrxHeader> const header = parse_crx_header(file_bytes(fixtures + "/sample.crx"));
        if (header && !header->proofs.empty()) {
            static constexpr char alphabet[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
            std::vector<std::uint8_t> const& key = header->proofs[0].public_key;
            std::string encoded;
            for (std::size_t i = 0; i < key.size(); i += 3) {
                std::uint32_t const group = static_cast<std::uint32_t>(key[i]) << 16
                    | (i + 1 < key.size() ? static_cast<std::uint32_t>(key[i + 1]) << 8 : 0)
                    | (i + 2 < key.size() ? static_cast<std::uint32_t>(key[i + 2]) : 0);
                encoded.push_back(alphabet[group >> 18 & 63]);
                encoded.push_back(alphabet[group >> 12 & 63]);
                encoded.push_back(i + 1 < key.size() ? alphabet[group >> 6 & 63] : '=');
                encoded.push_back(i + 2 < key.size() ? alphabet[group & 63] : '=');
                if (i % 48 == 45)
                    encoded.push_back('\n'); // a key may be wrapped
            }
            CHECK_EQ(id_from_manifest_key(encoded), sample_id);
        }
    }

    // --- A Manifest V2 manifest, and what is no manifest ------------------------
    {
        std::vector<std::string> problems;
        std::optional<Manifest> const manifest = parse_manifest(R"({
            "manifest_version": 2, "name": "Old Style", "version": "0.9",
            "browser_action": { "default_popup": "/panel.html", "default_icon": "icon.png" },
            "page_action": { "default_title": "Here" },
            "background": { "scripts": ["a.js", "/b.js"], "persistent": false },
            "permissions": ["webRequest", "webRequestBlocking", "<all_urls>", "https://*.example.org/*"],
            "optional_permissions": ["bookmarks", "http://localhost/*"],
            "web_accessible_resources": ["img/*.svg", "/inject.js"],
            "content_security_policy": "script-src 'self' 'unsafe-eval'; object-src 'self'",
            "options_page": "options.html",
            "applications": { "gecko": { "id": "{c0ffee00-1111-2222-3333-444455556666}" } },
            "sidebar_action": { "default_panel": "side.html" },
            "chrome_url_overrides": { "newtab": "tab.html" },
            "omnibox": { "keyword": "old" },
            "update_url": "https://example.org/updates.xml",
            "incognito": "split"
        })", &problems);
        CHECK(manifest.has_value());
        CHECK(problems.empty());
        if (manifest) {
            CHECK_EQ(manifest->manifest_version, 2);
            CHECK(manifest->action.has_value());
            if (manifest->action) {
                CHECK_EQ(manifest->action->popup, std::string("panel.html"));
                CHECK_EQ(pick_icon(manifest->action->icons, 16), std::string("icon.png"));
            }
            CHECK(manifest->page_action.has_value());
            CHECK_EQ(manifest->background.scripts.size(), std::size_t { 2 });
            if (manifest->background.scripts.size() == 2)
                CHECK_EQ(manifest->background.scripts[1], std::string("b.js"));
            CHECK(!manifest->background.persistent);
            CHECK(!manifest->background.module);
            // The hosts among a V2 manifest's permissions are host permissions.
            CHECK_EQ(manifest->permissions.size(), std::size_t { 2 });
            CHECK_EQ(manifest->host_permissions.size(), std::size_t { 2 });
            CHECK_EQ(manifest->optional_permissions.size(), std::size_t { 1 });
            CHECK_EQ(manifest->optional_host_permissions.size(), std::size_t { 1 });
            CHECK(manifest->has_host_access(*net::parse_url("ftp://anywhere.example/")));
            CHECK_EQ(manifest->web_accessible_resources.size(), std::size_t { 1 });
            if (!manifest->web_accessible_resources.empty()) {
                CHECK(manifest->web_accessible_resources[0].everywhere);
                CHECK_EQ(manifest->web_accessible_resources[0].resources.size(), std::size_t { 2 });
                CHECK_EQ(manifest->web_accessible_resources[0].resources[1], std::string("inject.js"));
            }
            CHECK_EQ(manifest->effective_pages_policy(), std::string("script-src 'self' 'unsafe-eval'; object-src 'self'"));
            CHECK_EQ(manifest->options_page, std::string("options.html"));
            CHECK(manifest->options_in_tab);
            CHECK_EQ(manifest->gecko_id, std::string("{c0ffee00-1111-2222-3333-444455556666}"));
            CHECK_EQ(manifest->side_panel, std::string("side.html"));
            // Where a sign-in it starts ends: Chrome's by the id, Firefox's by the id's SHA-1.
            CHECK_EQ(identity_redirect_address("degkfnehkilfheoamlbfkpdcbdjcpgbe", false),
                std::string("https://degkfnehkilfheoamlbfkpdcbdjcpgbe.chromiumapp.org/"));
            CHECK_EQ(identity_redirect_address("margin@fixtures.example", true),
                std::string("https://2f7b0bc415a71b302a38aa266da41c862719d105.extensions.allizom.org/"));
            // A sidebar opens when its extension is installed unless the manifest says not to.
            CHECK(manifest->side_panel_at_install);
            CHECK(manifest->side_panel_title.empty());
            CHECK_EQ(manifest->new_tab_page, std::string("tab.html"));
            CHECK_EQ(manifest->omnibox_keyword, std::string("old"));
            CHECK_EQ(manifest->chrome_update_url, std::string("https://example.org/updates.xml"));
            CHECK_EQ(manifest->incognito, std::string("split"));
            CHECK(manifest->unread_keys.empty());
        }
        Manifest defaults;
        CHECK_EQ(defaults.effective_pages_policy(), std::string("script-src 'self'; object-src 'self'"));
        for (std::string_view const bad : { "", "[]", "{", R"({"name":"A","version":"1"})",
                 R"({"manifest_version":1,"name":"A","version":"1"})", R"({"manifest_version":3,"version":"1"})",
                 R"({"manifest_version":3,"name":"A"})", R"({"manifest_version":4,"name":"A","version":"1"})" }) {
            std::vector<std::string> why;
            CHECK(!parse_manifest(bad, &why).has_value());
            CHECK(!why.empty());
        }
    }

    // --- The store -------------------------------------------------------------
    {
        std::error_code error;
        std::filesystem::remove_all(profile, error);
        Store store;
        std::vector<std::string> problems;
        // Nowhere to keep one yet.
        CHECK(!store.install(fixtures + "/sample.crx", 1000, &problems).has_value());
        CHECK(!problems.empty());
        problems.clear();
        store.set_directory(profile);
        store.set_locale("de-DE");

        std::optional<std::string> const from_crx = store.install(fixtures + "/sample.crx", 1000, &problems);
        CHECK(from_crx.has_value());
        CHECK_EQ(from_crx.value_or("?"), sample_id);
        CHECK_EQ(store.changes(), std::uint64_t { 1 });
        std::optional<Installed> const chrome = store.find(sample_id);
        CHECK(chrome.has_value());
        if (chrome) {
            CHECK(chrome->flavor == Flavor::Chrome);
            CHECK_EQ(chrome->host, sample_id);
            CHECK_EQ(chrome->base_address(), "chrome-extension://" + sample_id + "/");
            CHECK_EQ(chrome->name, std::string("Beispielnotizen")); // in the reader's language
            CHECK_EQ(chrome->description, std::string("Keeps a note for every page.")); // from the default one
            CHECK_EQ(chrome->version, std::string("1.4.2"));
            CHECK(chrome->signature == Signature::Verified);
            CHECK(chrome->enabled);
            CHECK(!chrome->unpacked());
            CHECK_EQ(chrome->installed_at, std::int64_t { 1000 });
            CHECK(std::filesystem::is_regular_file(chrome->path)); // its own copy
            CHECK(chrome->path.starts_with(profile));
            CHECK(chrome->path.ends_with("1.4.2.crx"));
        }

        // The .xpi of the same extension is another one: Firefox's, known by
        // the identity its manifest names, at an origin no site can guess.
        std::optional<std::string> const from_xpi = store.install(fixtures + "/sample.xpi", 2000, &problems);
        CHECK_EQ(from_xpi.value_or("?"), std::string("notes@example.org"));
        std::optional<Installed> const firefox = store.find("notes@example.org");
        CHECK(firefox.has_value());
        std::string firefox_host;
        if (firefox) {
            firefox_host = firefox->host;
            CHECK(firefox->flavor == Flavor::Firefox);
            CHECK_EQ(firefox->host.size(), std::size_t { 36 });
            CHECK(firefox->host != firefox->id);
            CHECK(firefox->base_address().starts_with("moz-extension://"));
            // (The @ is no folder's character; the path is the system's own, with its separators.)
            CHECK_EQ(std::filesystem::path(firefox->path).filename().string(), std::string("1.4.2.xpi"));
            CHECK_EQ(std::filesystem::path(firefox->path).parent_path().filename().string(), std::string("notes_example.org"));
            std::optional<Installed> const by_host = store.find_host(firefox->host);
            CHECK(by_host && by_host->id == "notes@example.org");
        }
        CHECK(!store.find_host("nowhere").has_value());

        // A folder is read where it lies; this one names a Firefox identity.
        std::optional<std::string> const from_folder = store.install(fixtures + "/sample/manifest.json", 3000, &problems);
        CHECK_EQ(from_folder.value_or("?"), std::string("notes@example.org")); // the same identity: it takes its place
        CHECK_EQ(store.list().size(), std::size_t { 2 });
        std::optional<Installed> const replaced = store.find("notes@example.org");
        if (replaced) {
            CHECK(replaced->unpacked());
            CHECK_EQ(replaced->host, firefox_host); // at the origin it had
            CHECK_EQ(replaced->installed_at, std::int64_t { 2000 }); // installed when it first was
            CHECK(std::filesystem::is_directory(replaced->path));
        }
        CHECK_EQ(problems.size(), std::size_t { 6 }); // what each manifest leaves out, said at each install

        // Off, and on again.
        CHECK(store.set_enabled(sample_id, false));
        CHECK(!store.find(sample_id)->enabled);
        std::uint64_t const before = store.changes();
        CHECK(store.set_enabled(sample_id, false)); // already off: nothing changed
        CHECK_EQ(store.changes(), before);
        CHECK(!store.set_enabled("unknown", false));

        // Private tabs: out until let in, and the choice outlives an update.
        CHECK(!store.find(sample_id)->private_allowed);
        CHECK(!store.find(sample_id)->works_in(true)); // it is off, too
        CHECK(store.set_enabled(sample_id, true));
        CHECK(store.find(sample_id)->works_in(false));
        CHECK(!store.find(sample_id)->works_in(true));
        CHECK(store.set_private_allowed(sample_id, true));
        CHECK(store.find(sample_id)->works_in(true));
        CHECK(!store.set_private_allowed("unknown", true));
        // The proxy settings it made are kept with it, and outlive an update too.
        CHECK(store.find(sample_id)->proxy.empty());
        std::string const proxy_value = "{\"mode\":\"fixed_servers\",\"rules\":{\"singleProxy\":{\"host\":\"proxy.test\",\"port\":8080}}}";
        std::uint64_t const before_proxy = store.changes();
        CHECK(store.set_proxy(sample_id, proxy_value));
        CHECK(store.changes() != before_proxy);
        std::uint64_t const after_proxy = store.changes();
        CHECK(store.set_proxy(sample_id, proxy_value)); // the same again: nothing changed
        CHECK_EQ(store.changes(), after_proxy);
        CHECK(!store.set_proxy("unknown", proxy_value));
        CHECK(store.install(fixtures + "/sample.crx", 3500).has_value()); // the same package again
        CHECK(store.find(sample_id)->private_allowed);
        CHECK_EQ(store.find(sample_id)->proxy, proxy_value);
        CHECK(store.set_enabled(sample_id, false));
        CHECK(!store.find(sample_id)->works_in(true));
        CHECK(!store.find(sample_id)->works_in(false));

        // Opened for use.
        std::shared_ptr<Loaded const> const loaded = store.open(sample_id);
        CHECK(loaded != nullptr);
        if (loaded) {
            CHECK_EQ(loaded->manifest.version, std::string("1.4.2"));
            CHECK(loaded->package.has("popup.html"));
            CHECK_EQ(loaded->messages.get("buttonTitle").value_or("?"), std::string("Notizen zu dieser Seite"));
            CHECK_EQ(loaded->messages.get("@@extension_id").value_or("?"), sample_id);
            CHECK(store.open(sample_id) == loaded); // shared while nothing changes
        }
        CHECK(store.open("unknown") == nullptr);

        // The list as the profile keeps it, read back by another store.
        std::string const kept = store.json();
        Store again;
        again.set_directory(profile);
        CHECK(again.restore(kept));
        CHECK_EQ(again.list().size(), std::size_t { 2 });
        CHECK_EQ(again.json(), kept);
        CHECK(!again.find(sample_id)->enabled);
        CHECK(again.find(sample_id)->private_allowed);
        CHECK_EQ(again.find(sample_id)->proxy, proxy_value);
        CHECK(again.find("notes@example.org")->proxy.empty());
        CHECK(!again.find("notes@example.org")->private_allowed);
        CHECK(again.find("notes@example.org")->host == firefox_host);
        CHECK(again.open(sample_id) != nullptr);
        CHECK(!again.restore("not json"));
        CHECK(!again.restore("{}"));
        CHECK_EQ(again.list().size(), std::size_t { 2 }); // what did not read changed nothing
        Store empty;
        CHECK(empty.restore(empty.json()));
        CHECK(empty.list().empty());

        // What is not installed: a package changed after it was signed, a
        // theme, and what is no package.
        std::vector<std::uint8_t> changed = file_bytes(fixtures + "/sample.crx");
        changed[changed.size() - 40] ^= 0x01;
        std::vector<std::string> why;
        CHECK(!store.install_archive(changed, "changed.crx", 4000, &why).has_value());
        CHECK(!why.empty());
        why.clear();
        CHECK(!store.install(fixtures + "/../themes/firefox-sample.xpi", 4000, &why).has_value());
        CHECK(!why.empty());
        why.clear();
        CHECK(!store.install(fixtures + "/missing.xpi", 4000, &why).has_value());
        CHECK(!why.empty());
        CHECK_EQ(store.list().size(), std::size_t { 2 });

        // --- An extension's own origin -------------------------------------------
        CHECK(store.set_enabled(sample_id, true));
        {
            auto const url = [](std::string const& address) { return *net::parse_url(address); };
            std::string const base = "chrome-extension://" + sample_id + "/";
            std::string reason;
            // The reader's own navigation: a page, under the manifest's policy.
            std::optional<Resource> const popup = serve(store, url(base + "popup.html?tab=3#top"), nullptr, &reason);
            CHECK(popup.has_value());
            if (popup) {
                CHECK_EQ(popup->content_type, std::string("text/html; charset=utf-8"));
                CHECK_EQ(popup->policy, std::string("script-src 'self'; object-src 'none'"));
                CHECK(std::string(popup->body.begin(), popup->body.end()).find("<title>Notes</title>") != std::string::npos);
            }
            // Its own pages read everything, a picture and a script included.
            net::Url const own = url(base + "popup.html");
            std::optional<Resource> const script = serve(store, url(base + "scripts/popup.js"), &own, &reason);
            CHECK(script && script->content_type == "text/javascript; charset=utf-8" && script->policy.empty());
            CHECK(serve(store, url(base + "manifest.json"), &own).has_value());
            // A style sheet has its words filled in.
            std::optional<Resource> const sheet = serve(store, url(base + "content.css"), &own);
            CHECK(sheet.has_value());
            if (sheet)
                CHECK_EQ(std::string(sheet->body.begin(), sheet->body.end()), std::string(".sample-note { outline: 1px solid left; }\n"));
            // A page of the web reads what is offered to its site, and nothing else.
            net::Url const listed = url("https://www.example.org/article");
            net::Url const stranger = url("https://example.com/");
            CHECK(serve(store, url(base + "icons/16.png"), &listed).has_value());
            CHECK(!serve(store, url(base + "icons/16.png"), &stranger, &reason).has_value());
            CHECK(reason.find("does not offer") != std::string::npos);
            CHECK(!serve(store, url(base + "popup.html"), &listed).has_value());
            CHECK(!serve(store, url(base + "scripts/popup.js"), &listed).has_value());
            // Another extension is a stranger too.
            net::Url const other = url("chrome-extension://aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa/page.html");
            CHECK(!serve(store, url(base + "popup.html"), &other).has_value());
            // What is not there, what leaves the package, the other store's scheme.
            CHECK(!serve(store, url(base + "missing.html"), nullptr, &reason).has_value());
            CHECK(reason.find("has no file") != std::string::npos);
            CHECK(!serve(store, url(base), nullptr).has_value());
            CHECK(!serve(store, url("moz-extension://" + sample_id + "/popup.html"), nullptr).has_value());
            CHECK(!serve(store, url("chrome-extension://aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa/popup.html"), nullptr, &reason).has_value());
            CHECK(reason.find("no extension is installed") != std::string::npos);
            CHECK(!serve(store, url("https://example.org/popup.html"), nullptr).has_value());
            // The Firefox one answers at its own origin, by the host no site can guess.
            std::optional<Installed> const fox = store.find("notes@example.org");
            if (fox) {
                CHECK(serve(store, url(fox->base_address() + "options.html"), nullptr).has_value());
                CHECK(!serve(store, url("moz-extension://notes@example.org/options.html"), nullptr).has_value());
            }
            // Off: nothing answers, for its own pages either.
            CHECK(store.set_enabled(sample_id, false));
            CHECK(!serve(store, url(base + "popup.html"), nullptr, &reason).has_value());
            CHECK(reason.find("turned off") != std::string::npos);
            CHECK(!serve(store, url(base + "scripts/popup.js"), &own).has_value());
            CHECK(store.set_enabled(sample_id, true));

            CHECK(is_extension_scheme("chrome-extension") && is_extension_scheme("moz-extension") && !is_extension_scheme("https"));
            CHECK_EQ(content_type_of("a/b/font.WOFF2"), std::string("font/woff2"));
            CHECK_EQ(content_type_of("module.wasm"), std::string("application/wasm"));
            CHECK_EQ(content_type_of("a.b/LICENSE"), std::string("application/octet-stream"));
            CHECK_EQ(content_type_of("x.unknown"), std::string("application/octet-stream"));

            // A Manifest V2 list of background scripts gets a page of its own.
            std::optional<Manifest> const old_style = parse_manifest(R"({ "manifest_version": 2, "name": "Old", "version": "1",
                "background": { "scripts": ["a.js", "lib/b\"c.js"] } })");
            CHECK(old_style.has_value());
            if (old_style) {
                std::string const page = background_page_for(*old_style);
                CHECK(page.find("<script src=\"/a.js\"></script>") != std::string::npos);
                CHECK(page.find("src=\"/lib/b&quot;c.js\"") != std::string::npos);
                CHECK(page.find("type=\"module\"") == std::string::npos);
            }
            // The sample has a service worker beside its scripts: both browsers'
            // forms in one manifest, and the generated page is there for it.
            std::optional<Resource> const background = serve(store, url(base + std::string(generated_background_page)), nullptr);
            CHECK(background.has_value());
            if (background)
                CHECK(std::string(background->body.begin(), background->body.end()).find("type=\"module\" src=\"/scripts/background.js\"") != std::string::npos);
            CHECK(!serve(store, url(base + std::string(generated_background_page)), &listed).has_value());
        }
        // --- An extension that asked for unlimited storage is not held to the local area's limit
        {
            Storage held;
            Storage::Replaced gone;
            std::string refusal;
            std::vector<std::pair<std::string, std::string>> const large { { "large", "\"" + std::string(Storage::local_bytes, 'x') + "\"" } };
            CHECK(!held.unlimited_known());
            CHECK(!held.set("local", large, gone, refusal));
            CHECK_EQ(refusal, std::string("QUOTA_BYTES quota exceeded"));
            held.set_unlimited(true);
            CHECK(held.unlimited_known());
            CHECK(held.set("local", large, gone, refusal));
            CHECK(!held.set("session", large, gone, refusal)); // the other areas keep their limits
        }
        // --- The address bar's words ----------------------------------------------
        CHECK_EQ(after_keyword("Look for it", "look").value_or("-"), std::string("for it"));
        CHECK_EQ(after_keyword("look ", "look").value_or("-"), std::string());
        CHECK_EQ(after_keyword("look  a", "look").value_or("-"), std::string(" a"));
        CHECK(!after_keyword("look", "look") && !after_keyword("looks a", "look") && !after_keyword(" a", ""));
        CHECK_EQ(plain_description("a <match>b <dim>c</dim></match><br/> &lt;&#100;&#x65;&gt;").value_or("-"), std::string("a b c <de>"));
        for (char const* const bad : { "<match>a", "a</match>", "<a><b></a></b>", "a & b", "&nope;", "&#0;", "&#;", "a < b", "<>a</>" })
            CHECK(!plain_description(bad));
        CHECK_EQ(default_description("Find %s, %s", "x"), std::string("Find x, %s"));
        CHECK_EQ(default_description("Find %s", ""), std::string("Find <input>"));
        // --- The addresses of a host ----------------------------------------------
        {
            Bus bus;
            Context asker;
            asker.extension = "asker";
            asker.id = bus.join(asker, nullptr);
            Names names(bus);
            names.set_look([](std::string const& host) -> std::optional<platform::HostAddresses> {
                if (host != "xn--bcher-kva.example")
                    return std::nullopt;
                return platform::HostAddresses { "real.tracker.example", { "192.0.2.7", "2001:db8::7" } };
            });
            auto const ask = [&](std::string const& text) {
                ApiAnswer const answer = names.resolve(asker, *JsonValue::parse(text));
                if (answer.pending == 0)
                    return answer.error;
                std::vector<std::string> events;
                for (int i = 0; i < 2000 && events.empty(); ++i) {
                    events = bus.take(asker.id);
                    std::this_thread::sleep_for(std::chrono::milliseconds(events.empty() ? 2 : 0));
                }
                std::string const said = events.empty() ? std::string("(nothing)") : events.front();
                std::string const start = "{\"type\":\"reply\",\"id\":" + std::to_string(answer.pending) + ",";
                return said.starts_with(start) ? said.substr(start.size()) : said;
            };
            CHECK_EQ(ask(R"({"hostname":"bücher.example","flags":["canonical_name"]})"),
                std::string(R"("result":{"addresses":["192.0.2.7","2001:db8::7"],"canonicalName":"real.tracker.example","isTRR":false}})"));
            CHECK_EQ(ask(R"({"hostname":"bücher.example","flags":["disable_ipv6"]})"), std::string(R"("result":{"addresses":["192.0.2.7"],"isTRR":false}})"));
            CHECK_EQ(ask(R"({"hostname":"nowhere.example","flags":[]})"), std::string(R"("error":"NS_ERROR_UNKNOWN_HOST"})"));
            CHECK_EQ(ask(R"({"hostname":""})"), std::string("NS_ERROR_UNKNOWN_HOST"));
        }
        // --- Scripts registered while an extension runs --------------------------
        {
            auto const at = [](std::string const& address) { return *net::parse_url(address); };
            std::optional<std::string> const toolbox = store.install(fixtures + "/toolbox", 4000);
            CHECK(toolbox.has_value());
            Context page;
            page.extension = toolbox.value_or("");
            page.url = "chrome-extension://" + page.extension + "/popup.html";
            std::uint64_t const caller = store.bus().join(page, nullptr);
            auto const call = [&](std::string_view method, std::string_view args) { return answer_call(store, caller, method, args); };
            CHECK(call("scripting.registerContentScripts",
                R"({"scripts":[{"id":"kept","matches":["https://*.example/*"],"js":["late.js"]},{"id":"brief","matches":["<all_urls>"],"css":["popup.css"],"persistAcrossSessions":false,"runAt":"document_start","allFrames":true}]})")
                    .error.empty());
            std::vector<RegisteredScript> now = store.scripts().of(page.extension);
            CHECK_EQ(now.size(), std::size_t { 2 });
            if (now.size() == 2) {
                // Those of one call are in the order of their names.
                CHECK(now[0].id == "brief" && now[1].id == "kept");
                CHECK(now[1].applies_to(at("https://www.example/a"), true));
                CHECK(!now[1].applies_to(at("https://www.example/a"), false)); // a frame, and it did not ask for frames
                CHECK(!now[1].applies_to(at("https://other.test/"), true));
                CHECK(now[1].script.run_at == RunAt::DocumentIdle);
                CHECK(now[0].applies_to(at("https://other.test/"), false));
                CHECK(now[0].script.run_at == RunAt::DocumentStart && !now[0].persist && now[0].js.empty() && now[0].css.size() == 1);
            }
            // What a call gets wrong is said, and nothing of that call is kept.
            CHECK_EQ(call("scripting.registerContentScripts", R"({"scripts":[{"id":"fine","matches":["https://a.example/*"],"js":["late.js"]},{"id":"_x","matches":["https://a.example/*"],"js":["late.js"]}]})").error,
                std::string("Script's ID '_x' must not start with '_'"));
            CHECK_EQ(call("scripting.registerContentScripts", R"({"scripts":[{"id":"n","js":["late.js"]}]})").error, std::string("Script with ID 'n' must specify 'matches'."));
            CHECK_EQ(call("scripting.registerContentScripts", R"({"scripts":[{"id":"e","matches":["https://a.example/*"]}]})").error,
                std::string("Script with ID 'e' must specify at least one js or css file."));
            CHECK(call("scripting.registerContentScripts", R"({"scripts":[{"id":"b","matches":["nowhere"],"js":["late.js"]}]})").error.starts_with("Script with ID 'b' has invalid value for matches[0]"));
            CHECK_EQ(call("scripting.registerContentScripts", R"({"scripts":[{"id":"kept","matches":["https://a.example/*"],"js":["late.js"]}]})").error, std::string("Duplicate script ID 'kept'"));
            CHECK_EQ(call("scripting.updateContentScripts", R"({"scripts":[{"id":"nobody","runAt":"document_end"}]})").error,
                std::string("Script with ID 'nobody' does not exist or is not fully registered"));
            CHECK_EQ(call("scripting.unregisterContentScripts", R"({"filter":{"ids":["kept","nobody"]}})").error, std::string("Nonexistent script ID 'nobody'"));
            CHECK_EQ(store.scripts().of(page.extension).size(), std::size_t { 2 });
            // An update changes what it names, and leaves the rest.
            CHECK(call("scripting.updateContentScripts", R"({"scripts":[{"id":"kept","runAt":"document_start","world":"MAIN"}]})").error.empty());
            now = store.scripts().of(page.extension);
            CHECK(now.size() == 2 && now[1].script.run_at == RunAt::DocumentStart && now[1].script.world == ScriptWorld::Main
                && now[1].applies_to(at("https://www.example/a"), true) && now[1].js.size() == 1);
            CHECK_EQ(call("scripting.getRegisteredContentScripts", R"({"filter":{"ids":["kept"]}})").json,
                std::string(R"([{"id":"kept","matches":["https://*.example/*"],"js":["late.js"],"allFrames":false,"runAt":"document_start","matchOriginAsFallback":false,"world":"MAIN","persistAcrossSessions":true}])"));
            // User scripts are a list of their own, with worlds of their own.
            CHECK(call("userScripts.register", R"({"scripts":[{"id":"u","matches":["https://*.example/*"],"js":[{"code":"1"},{"file":"late.js"}],"worldId":"w"},{"id":"g","includeGlobs":["*://glob.example/*"],"js":[{"code":"2"}],"world":"MAIN"}]})").error.empty());
            CHECK_EQ(call("userScripts.register", R"({"scripts":[{"id":"s","matches":["https://a.example/*"]}]})").error,
                std::string("User script with ID 's' must specify at least one js source."));
            std::string const users = call("userScripts.getScripts", R"({"filter":null})").json;
            CHECK(users.find(R"("js":[{"code":"1"},{"file":"late.js"}],"allFrames":false,"runAt":"document_idle","world":"USER_SCRIPT","worldId":"w")") != std::string::npos);
            CHECK(users.find(R"("id":"g","matches":[],"includeGlobs":["*://glob.example/*"])") != std::string::npos);
            CHECK(users.find("kept") == std::string::npos);
            CHECK(call("scripting.getRegisteredContentScripts", R"({"filter":null})").json.find("\"u\"") == std::string::npos);
            now = store.scripts().of(page.extension);
            CHECK_EQ(now.size(), std::size_t { 4 });
            if (now.size() == 4) {
                CHECK(now[3].user && now[3].own_world && now[3].world_id == "w" && now[3].js[0].code && !now[3].js[1].code);
                CHECK(now[2].user && !now[2].own_world && now[2].script.world == ScriptWorld::Main);
                CHECK(now[2].applies_to(at("https://glob.example/page"), true)); // by its glob alone
                CHECK(!now[2].applies_to(at("https://www.example/page"), true));
            }
            // A user script is for the pages its patterns name and for those
            // its globs do; what it excludes is left out of both.
            CHECK(call("userScripts.update", R"({"scripts":[{"id":"u","includeGlobs":["*://glob.example/*"],"excludeGlobs":["*private*"]}]})").error.empty());
            now = store.scripts().of(page.extension);
            if (now.size() == 4) {
                CHECK(now[3].applies_to(at("https://www.example/page"), true));
                CHECK(now[3].applies_to(at("https://glob.example/page"), true));
                CHECK(!now[3].applies_to(at("https://elsewhere.test/page"), true));
                CHECK(!now[3].applies_to(at("https://www.example/private"), true));
                CHECK(!now[3].applies_to(at("https://glob.example/private"), true));
            }
            // What a user script gets wrong is said in words of its own.
            auto const refused = [&](std::string const& script) { return call("userScripts.register", "{\"scripts\":[" + script + "]}").error; };
            CHECK_EQ(refused(R"({"id":"s","matches":["https://a.example/*"],"js":[{"code":"1","file":"late.js"}]})"),
                std::string("User script with ID 's' must specify exactly one of 'code' or 'file' as a js source."));
            CHECK_EQ(refused(R"({"id":"s","js":[{"code":"1"}]})"), std::string("User script with ID 's' must specify 'matches'."));
            CHECK_EQ(refused(R"({"id":"s","matches":["https://a.example/*"],"js":[{"code":"1"}],"worldId":"_w"})"), std::string("World IDs beginning with '_' are reserved."));
            CHECK_EQ(refused(R"({"id":"s","matches":["https://a.example/*"],"js":[{"code":"1"}],"worldId":")" + std::string(257, 'w') + "\"}"),
                std::string("World IDs must be at most 256 characters."));
            CHECK_EQ(refused(R"({"id":"s","matches":["https://a.example/*"],"js":[{"code":"1"}],"world":"MAIN","worldId":"w"})"),
                std::string("World ID can only be specified for USER_SCRIPT worlds."));
            // An empty list of names is none of the user scripts.
            CHECK(call("userScripts.unregister", R"({"filter":{"ids":[]}})").error.empty());
            CHECK_EQ(store.scripts().of(page.extension).size(), std::size_t { 4 });
            // A world sends its extension messages only once that is turned
            // on: for all of them, or for the one that is named.
            CHECK(!store.scripts().user_messaging(page.extension, "w"));
            CHECK(call("userScripts.configureWorld", R"({"properties":{"messaging":true}})").error.empty());
            CHECK(store.scripts().user_messaging(page.extension, "w"));
            CHECK(call("userScripts.configureWorld", R"({"properties":{"worldId":"w","messaging":false,"csp":"script-src 'self'"}})").error.empty());
            CHECK(!store.scripts().user_messaging(page.extension, "w"));
            CHECK(store.scripts().user_messaging(page.extension, ""));
            CHECK_EQ(call("userScripts.getWorldConfigurations", "{}").json,
                std::string(R"([{"messaging":true},{"messaging":false,"csp":"script-src 'self'","worldId":"w"}])"));
            // A call changes what it names and leaves the rest, and a world
            // with no policy of its own has the default one's.
            CHECK(call("userScripts.configureWorld", R"({"properties":{"csp":"script-src 'unsafe-eval'"}})").error.empty());
            CHECK(store.scripts().user_messaging(page.extension, ""));
            CHECK_EQ(store.scripts().user_policy(page.extension, "").value_or("none"), std::string("script-src 'unsafe-eval'"));
            CHECK_EQ(store.scripts().user_policy(page.extension, "w").value_or("none"), std::string("script-src 'self'"));
            CHECK_EQ(store.scripts().user_policy(page.extension, "other").value_or("none"), std::string("script-src 'unsafe-eval'"));
            CHECK_EQ(call("userScripts.configureWorld", R"({"properties":{"worldId":"_w"}})").error, std::string("World IDs beginning with '_' are reserved."));
            // Without the permission there is no such call; a context of an
            // extension that asks for none of this is told so.
            Context plain;
            plain.extension = sample_id;
            std::uint64_t const outsider = store.bus().join(plain, nullptr);
            CHECK_EQ(answer_call(store, outsider, "userScripts.getScripts", "{}").error, std::string("The extension's manifest does not ask for userScripts."));
            store.bus().leave(outsider);

            // The session ends: what was registered for it alone is gone, and
            // a store that reads the same profile has the rest.
            Store next;
            next.set_directory(profile);
            CHECK(next.restore(store.json()));
            std::vector<RegisteredScript> const later = next.scripts().of(page.extension);
            CHECK_EQ(later.size(), std::size_t { 3 });
            if (later.size() == 3) {
                CHECK(later[0].id == "kept" && later[0].script.run_at == RunAt::DocumentStart && later[0].script.world == ScriptWorld::Main);
                CHECK(later[2].id == "u" && later[2].user && later[2].world_id == "w" && later[2].js.size() == 2 && later[2].js[0].code);
                CHECK(later[1].id == "g" && later[1].script.include_globs.size() == 1);
            }
            CHECK(!next.scripts().user_messaging(page.extension, "w") && next.scripts().user_messaging(page.extension, "other"));
            store.scripts().end_session(page.extension);
            CHECK_EQ(store.scripts().of(page.extension).size(), std::size_t { 3 });
            // An empty list of names is every one of the other scripts.
            CHECK(call("scripting.unregisterContentScripts", R"({"filter":{"ids":[]}})").error.empty());
            CHECK_EQ(store.scripts().of(page.extension).size(), std::size_t { 2 });

            // --- Entries for the menu a right-click opens -----------------------
            {
                auto const made = [&](std::string_view properties) { return call("contextMenus.create", "{\"properties\":" + std::string(properties) + "}").error; };
                CHECK(made(R"({"id":"page","title":"On &the page"})").empty());
                CHECK(made(R"({"id":7,"title":"Find \"%s\"","contexts":["selection","link"]})").empty());
                CHECK(made(R"({"id":"group","title":"Pictures","contexts":["image"],"targetUrlPatterns":["https://*.example/*","data:image/*"]})").empty());
                CHECK(made(R"({"id":"a","parentId":"group","type":"radio","title":"Small","checked":true})").empty());
                CHECK(made(R"({"id":"b","parentId":"group","type":"radio","title":"Large"})").empty());
                CHECK(made(R"({"id":"rule","parentId":"group","type":"separator"})").empty());
                CHECK(made(R"({"id":"c","parentId":"group","type":"radio","title":"Apart","checked":true})").empty());
                CHECK(made(R"({"id":"site","title":"Here only","documentUrlPatterns":["https://docs.example/*"]})").empty());
                CHECK_EQ(made(R"({"id":"page","title":"Again"})"), std::string("Cannot create item with duplicate id page"));
                CHECK_EQ(made(R"({"id":"orphan","parentId":"nobody","title":"x"})"), std::string("Cannot find menu item with id nobody"));
                CHECK_EQ(made(R"({"id":"blank"})"), std::string("Extension menu items must have a title unless they are separators."));
                CHECK_EQ(made(R"({"id":"bad","title":"x","documentUrlPatterns":["nowhere"]})"), std::string("Invalid url pattern 'nowhere'"));
                auto const labels = [&](MenuPlace const& place) {
                    std::string out;
                    for (MenuShown const& one : store.menus().shown(page.extension, place)) {
                        out += (out.empty() ? "" : " | ") + one.label;
                        for (MenuShown const& child : one.children)
                            out += " > " + (child.entry.type == "separator" ? std::string("-") : (child.entry.checked ? "*" : "") + child.label);
                    }
                    return out;
                };
                MenuPlace place;
                place.page = at("https://www.example/a");
                CHECK_EQ(labels(place), std::string("On the page"));
                place.page = at("https://docs.example/a");
                CHECK_EQ(labels(place), std::string("On the page | Here only"));
                place.selection = "some chosen words that go on for longer than a menu has room for";
                CHECK_EQ(labels(place), std::string("Find \"some chosen words that go on for longer …\""));
                place.selection.clear();
                place.picture = at("https://img.example/p.png");
                CHECK_EQ(labels(place), std::string("Pictures > *Small > Large > - > *Apart"));
                place.picture = at("data:image/png;base64,AAAA");
                CHECK_EQ(labels(place), std::string("Pictures > *Small > Large > - > *Apart")); // by a pattern that is no match pattern
                place.picture = at("https://elsewhere.test/p.png");
                CHECK_EQ(labels(place), std::string());
                // A radio entry chosen takes the mark from the others of its
                // run, and from none past the separator.
                place.picture = at("https://img.example/p.png");
                std::optional<Menus::Chosen> const chosen = store.menus().choose(page.extension, "\"b\"");
                CHECK(chosen.has_value() && !chosen->was_checked && chosen->entry.checked);
                CHECK_EQ(labels(place), std::string("Pictures > Small > *Large > - > *Apart"));
                if (chosen) {
                    CHECK_EQ(Menus::info_json(*chosen, place, 0),
                        std::string(R"({"menuItemId":"b","parentMenuItemId":"group","editable":false,"frameId":0,"pageUrl":"https://docs.example/a","srcUrl":"https://img.example/p.png","mediaType":"image","wasChecked":false,"checked":true})"));
                }
                CHECK(!store.menus().choose(page.extension, "\"nobody\"").has_value());
                // Changed, moved and removed: an entry cannot come to lie
                // under itself, and one removed takes what lay under it.
                CHECK(call("contextMenus.update", R"({"id":7,"properties":{"title":"Renamed","contexts":["page"]}})").error.empty());
                CHECK_EQ(call("contextMenus.update", R"({"id":"group","properties":{"parentId":"a"}})").error,
                    std::string("Cannot set an item to be a child of itself or one of its children."));
                CHECK_EQ(call("contextMenus.remove", R"({"id":"gone"})").error, std::string("Cannot find menu item with id gone"));
                place.picture.reset();
                CHECK_EQ(labels(place), std::string("On the page | Renamed | Here only"));
                // An extension whose background is a service worker makes
                // its entries once: they are there for the next session.
                Store after;
                after.set_directory(profile);
                CHECK(after.restore(store.json()));
                place.picture = at("https://img.example/p.png");
                auto const labels_after = [&] {
                    std::string out;
                    for (MenuShown const& one : after.menus().shown(page.extension, place)) {
                        out += (out.empty() ? "" : " | ") + one.label;
                        for (MenuShown const& child : one.children)
                            out += " > " + (child.entry.type == "separator" ? std::string("-") : (child.entry.checked ? "*" : "") + child.label);
                    }
                    return out;
                };
                CHECK_EQ(labels_after(), std::string("Pictures > Small > *Large > - > *Apart"));
                CHECK(call("contextMenus.remove", R"({"id":"group"})").error.empty());
                CHECK_EQ(labels(place), std::string());
                CHECK(call("contextMenus.removeAll", "{}").error.empty());
                place.picture.reset();
                CHECK_EQ(labels(place), std::string());
            }

            // Asked about itself; and removed, its scripts go with it.
            std::string const self = call("management.getSelf", "{}").json;
            CHECK(self.find("\"name\":\"Toolbox\"") != std::string::npos && self.find("\"installType\":\"development\"") != std::string::npos
                && self.find("\"hostPermissions\":[\"file:///*\"]") != std::string::npos);
            CHECK(call("management.getAll", "{}").json.find("\"id\":\"" + sample_id + "\"") != std::string::npos);
            CHECK(!call("management.get", R"({"id":"nobody"})").error.empty());
            store.bus().leave(caller);
            CHECK(store.remove(page.extension));
            CHECK(store.scripts().of(page.extension).empty());
        }
        // --- What an extension stores, and the calls that reach it --------------
        {
            std::shared_ptr<Storage> const storage = store.storage(sample_id);
            CHECK(storage != nullptr);
            // A call is made by a part of the extension that is on the bus.
            Context page;
            page.extension = sample_id;
            page.url = "chrome-extension://" + sample_id + "/popup.html";
            page.tab = 7;
            std::uint64_t const caller = store.bus().join(page, nullptr);
            Context other_page = page;
            other_page.url = "chrome-extension://" + sample_id + "/options.html";
            other_page.tab = 8;
            std::uint64_t const listener = store.bus().join(other_page, nullptr);
            CHECK(store.storage(sample_id) == storage); // one for all its pages
            CHECK(store.storage("unknown") == nullptr);
            ApiAnswer answer = answer_call(store, caller, "storage.set", R"({"area":"local","items":[["a","1"],["b","{\"c\":[true]}"]]})");
            CHECK(answer.error.empty());
            CHECK_EQ(answer.json, std::string(R"({"a":null,"b":null})")); // neither was there before
            answer = answer_call(store, caller, "storage.set", R"({"area":"local","items":[["a","2"]]})");
            CHECK_EQ(answer.json, std::string(R"({"a":"1"})")); // what it replaced
            answer = answer_call(store, caller, "storage.get", R"({"area":"local","keys":["a","zz"]})");
            CHECK_EQ(answer.json, std::string(R"({"a":"2"})"));
            answer = answer_call(store, caller, "storage.get", R"({"area":"local","keys":null})");
            CHECK_EQ(answer.json, std::string(R"({"a":"2","b":"{\"c\":[true]}"})"));
            answer = answer_call(store, caller, "storage.bytes", R"({"area":"local","keys":["a"]})");
            CHECK_EQ(answer.json, std::string("2"));
            // The areas are apart, and a session's is not written down.
            CHECK_EQ(answer_call(store, caller, "storage.get", R"({"area":"sync","keys":null})").json, std::string("{}"));
            CHECK(answer_call(store, caller, "storage.set", R"({"area":"session","items":[["s","1"]]})").error.empty());
            std::string const kept_in = (std::filesystem::path(store.find(sample_id)->path).parent_path() / "storage.json").string();
            std::string const written = [&] {
                std::vector<std::uint8_t> const bytes = file_bytes(kept_in);
                return std::string(bytes.begin(), bytes.end());
            }();
            CHECK(written.find("\"a\": \"2\"") != std::string::npos);
            CHECK(written.find("\"s\"") == std::string::npos);
            // Read back by a storage of the same file, as the next start reads it.
            Storage const again_read(kept_in);
            CHECK_EQ(again_read.get("local", nullptr).size(), std::size_t { 2 });
            CHECK(again_read.get("session", nullptr).empty());
            // The limits: one item of sync's too large, and local's whole.
            std::string const large(9000, 'x');
            answer = answer_call(store, caller, "storage.set", R"({"area":"sync","items":[["big","\")" + large + R"(\""]]})");
            CHECK_EQ(answer.error, std::string("QUOTA_BYTES_PER_ITEM quota exceeded"));
            CHECK(storage->get("sync", nullptr).empty()); // and nothing of it stored
            Storage::Replaced took_place_of;
            std::string limit;
            CHECK(!storage->set("local", { { "huge", std::string(Storage::local_bytes, 'x') } }, took_place_of, limit));
            CHECK_EQ(limit, std::string("QUOTA_BYTES quota exceeded"));
            CHECK(took_place_of.empty());
            CHECK_EQ(storage->get("local", nullptr).size(), std::size_t { 2 });
            // Removing and clearing say what went.
            CHECK_EQ(answer_call(store, caller, "storage.remove", R"({"area":"local","keys":["a","zz"]})").json, std::string(R"({"a":"2"})"));
            CHECK_EQ(answer_call(store, caller, "storage.clear", R"({"area":"local"})").json, std::string(R"({"b":"{\"c\":[true]}"})"));
            CHECK_EQ(answer_call(store, caller, "storage.get", R"({"area":"local","keys":null})").json, std::string("{}"));
            // Every part of the extension heard of each change, the one that made it too.
            {
                std::vector<std::string> const told = store.bus().take(listener);
                CHECK_EQ(told.size(), std::size_t { 5 }); // two sets, the session's, a remove, a clear
                if (told.size() == 5) {
                    CHECK_EQ(told[0], std::string(R"({"type":"storage","area":"local","changes":{"a":{"old":null,"new":"1"},"b":{"old":null,"new":"{\"c\":[true]}"}}})"));
                    CHECK_EQ(told[1], std::string(R"({"type":"storage","area":"local","changes":{"a":{"old":"1","new":"2"}}})"));
                }
                CHECK_EQ(store.bus().take(caller).size(), std::size_t { 5 });
                CHECK(store.bus().take(caller).empty()); // taken once
            }
            // --- What its scripts in pages of the web may ask -------------------
            {
                Bus& bus = store.bus();
                Context scripted;
                scripted.extension = sample_id;
                scripted.kind = ContextKind::Content;
                scripted.tab = 5;
                scripted.url = "https://example.org/";
                std::uint64_t const in_page = bus.join(scripted, nullptr);
                scripted.user_script = true;
                std::uint64_t const users = bus.join(scripted, nullptr);
                std::string const no_storage = "Access to storage is not allowed from this context.";
                // The session's area is the extension's own parts' alone until
                // one of them says otherwise, and its changes are told so too.
                CHECK(answer_call(store, caller, "storage.set", R"({"area":"session","items":[["key","\"kept\""]]})").error.empty());
                for (char const* const verb : { "get", "set", "remove", "clear", "bytes" })
                    CHECK_EQ(answer_call(store, in_page, "storage." + std::string(verb), R"({"area":"session","keys":null,"items":[]})").error, no_storage);
                CHECK(bus.take(in_page).empty());
                CHECK_EQ(answer_call(store, in_page, "storage.access", R"({"area":"session","level":"TRUSTED_AND_UNTRUSTED_CONTEXTS"})").error,
                    std::string("Context cannot set the storage access level"));
                CHECK(!answer_call(store, caller, "storage.access", R"({"area":"session","level":"EVERYONE"})").error.empty());
                CHECK_EQ(answer_call(store, in_page, "storage.get", R"({"area":"session","keys":null})").error, no_storage);
                CHECK(answer_call(store, caller, "storage.access", R"({"area":"session","level":"TRUSTED_AND_UNTRUSTED_CONTEXTS"})").error.empty());
                CHECK(answer_call(store, in_page, "storage.get", R"({"area":"session","keys":["key"]})").json.find("kept") != std::string::npos);
                CHECK(answer_call(store, caller, "storage.set", R"({"area":"session","items":[["key","\"again\""]]})").error.empty());
                CHECK_EQ(bus.take(in_page).size(), std::size_t { 1 });
                // What was said is still so at the next start.
                CHECK(Storage(kept_in).open_to_pages("session"));
                CHECK(Storage(kept_in).open_to_pages("local"));
                CHECK(answer_call(store, caller, "storage.access", R"({"area":"session","level":"TRUSTED_CONTEXTS"})").error.empty());
                // The other areas are open until they are closed.
                CHECK(answer_call(store, in_page, "storage.get", R"({"area":"local","keys":null})").error.empty());
                CHECK(answer_call(store, caller, "storage.access", R"({"area":"local","level":"TRUSTED_CONTEXTS"})").error.empty());
                CHECK_EQ(answer_call(store, in_page, "storage.get", R"({"area":"local","keys":null})").error, no_storage);
                CHECK(!Storage(kept_in).open_to_pages("local"));
                CHECK(answer_call(store, caller, "storage.access", R"({"area":"local","level":"TRUSTED_AND_UNTRUSTED_CONTEXTS"})").error.empty());
                // A user script has no storage at all, and hears of none.
                CHECK_EQ(answer_call(store, users, "storage.get", R"({"area":"local","keys":null})").error, no_storage);
                CHECK(bus.take(users).empty());
                // The rest of the API is the extension's own parts', whatever
                // the script in the page was given to call.
                for (char const* const method : { "cookies.getAll", "webRequest.listen", "declarativeNetRequest.getDynamicRules", "management.getSelf",
                         "management.uninstallSelf", "contextMenus.create", "scripting.registerContentScripts", "userScripts.register", "dns.resolve",
                         "permissions.getAll", "runtime.getContexts", "tabs.sendMessage", "tabs.connect", "worker.listen", "runtime.connectNative" }) {
                    std::string const refused = std::string(method) + " is not for a script in a page.";
                    CHECK_EQ(answer_call(store, in_page, method, "{}").error, refused);
                    CHECK_EQ(answer_call(store, users, method, "{}").error, refused);
                }
                CHECK(store.find(sample_id).has_value());
                bus.leave(in_page);
                bus.leave(users);
                bus.take(caller);
                bus.take(listener);
            }
            // What is no area, no method, no arguments, no extension.
            CHECK(!answer_call(store, caller, "storage.get", R"({"area":"elsewhere"})").error.empty());
            CHECK_EQ(answer_call(store, caller, "tabs.query", "{}").error, std::string("tabs.query is not supported yet."));
            CHECK(!answer_call(store, caller, "storage.get", "not json").error.empty());
            CHECK(!answer_call(store, 987654, "storage.get", R"({"area":"local"})").error.empty());
            CHECK(answer_call(store, caller, "runtime.getPlatformInfo", "{}").json.find("\"os\"") != std::string::npos);
            // --- The timeline of what goes on between them --------------------
            {
                std::string const path = profile + "-timeline.txt";
                Bus& bus = store.bus();
                bus.take(caller);
                bus.take(listener);
                timeline_to(path);
                CHECK(timeline_on());
                Context brief;
                brief.extension = sample_id;
                brief.kind = ContextKind::Content;
                brief.tab = 3;
                brief.frame = 2;
                brief.document = "0123456789ABCDEF0123456789ABCDEF";
                brief.url = "https://example.org/a";
                std::uint64_t const visitor = bus.join(brief, nullptr);
                std::string const name = "#" + std::to_string(visitor) + " " + sample_id.substr(0, 12) + " content tab 3 frame 2 doc 01234567 | ";
                bus.post(visitor, R"({"type":"event","name":"first"})");
                bus.post(visitor, R"({"type":"event","name":"second"})");
                CHECK(bus.take_first({ visitor }, bus.last_event()).has_value());
                bus.leave(visitor);
                bus.post(visitor, R"({"type":"event","name":"third"})");
                timeline("tab 3", "a line\nof two, and " + timeline_text(std::string(20, 'x'), 5));
                timeline_to({});
                CHECK(!timeline_on());
                bus.post(listener, R"({"type":"event","name":"unwritten"})");
                bus.take(listener);
                std::vector<std::uint8_t> const bytes = file_bytes(path);
                std::string const text(bytes.begin(), bytes.end());
                std::filesystem::remove(path);
                // In the order it happened: each line with the clock, who it is
                // about, and what.
                std::size_t at = 0;
                for (std::string const& line : { name + "joins at https://example.org/a\n", name + R"(hears {"type":"event","name":"first"} after )",
                         name + R"(never heard {"type":"event","name":"second"})", name + "leaves\n",
                         "#" + std::to_string(visitor) + R"( | is gone and never hears {"type":"event","name":"third"})",
                         std::string("tab 3 | a line of two, and xxxxx... (20 bytes)\n") }) {
                    std::size_t const found = text.find(line, at);
                    CHECK(found != std::string::npos);
                    if (found != std::string::npos)
                        at = found + line.size();
                }
                CHECK(text.starts_with("["));
                CHECK(text.find("unwritten") == std::string::npos);
            }
            // --- Messages between its parts -----------------------------------
            {
                Bus& bus = store.bus();
                // Of several parts' events the first left is the first handed
                // over, and none that came after the round began.
                bus.take(caller);
                bus.take(listener);
                bus.post(listener, "1");
                bus.post(caller, "2");
                bus.post(listener, "3");
                std::uint64_t const last = bus.last_event();
                bus.post(caller, "4");
                std::string order;
                while (auto const next = bus.take_first({ caller, listener }, last))
                    order += (next->first == caller ? "c" : "l") + next->second;
                CHECK_EQ(order, std::string("l1c2l3"));
                CHECK_EQ(bus.take(caller).size(), std::size_t { 1 });
                // To the extension's other parts, with who sent it.
                ApiAnswer sent = answer_call(store, caller, "runtime.sendMessage", R"({"message":"{\"hello\":1}"})");
                CHECK(sent.error.empty());
                CHECK(sent.pending != 0);
                std::vector<std::string> heard = bus.take(listener);
                CHECK_EQ(heard.size(), std::size_t { 1 });
                if (heard.size() == 1) {
                    CHECK(heard[0].starts_with("{\"type\":\"message\",\"request\":" + std::to_string(sent.pending) + ",\"message\":{\"hello\":1},\"sender\":{\"id\":"));
                    CHECK(heard[0].find("\"tab\":{\"id\":7,") != std::string::npos);
                    CHECK(heard[0].find("\"origin\":\"chrome-extension://" + sample_id + "\"") != std::string::npos);
                }
                CHECK(bus.take(caller).empty()); // the sender does not hear itself
                // The listener answers: the sender's reply, once.
                CHECK(answer_call(store, listener, "runtime.respond", "{\"request\":" + std::to_string(sent.pending) + R"(,"response":"[1,2]"})").error.empty());
                heard = bus.take(caller);
                CHECK_EQ(heard.size(), std::size_t { 1 });
                if (heard.size() == 1)
                    CHECK_EQ(heard[0], "{\"type\":\"reply\",\"id\":" + std::to_string(sent.pending) + ",\"result\":[1,2]}");
                answer_call(store, listener, "runtime.respond", "{\"request\":" + std::to_string(sent.pending) + R"(,"response":"3"})");
                CHECK(bus.take(caller).empty());
                // Listeners that ran and do not answer: said, for whoever asked
                // to make an error of or not.
                sent = answer_call(store, caller, "runtime.sendMessage", R"({"message":"1"})");
                bus.take(listener);
                answer_call(store, listener, "runtime.decline", "{\"request\":" + std::to_string(sent.pending) + ",\"how\":1}");
                heard = bus.take(caller);
                CHECK(heard.size() == 1 && heard[0] == "{\"type\":\"reply\",\"id\":" + std::to_string(sent.pending) + ",\"unanswered\":true}");
                // No listener anywhere: the error both browsers give.
                sent = answer_call(store, caller, "runtime.sendMessage", R"({"message":"1"})");
                bus.take(listener);
                answer_call(store, listener, "runtime.decline", "{\"request\":" + std::to_string(sent.pending) + ",\"how\":0}");
                heard = bus.take(caller);
                CHECK(heard.size() == 1 && heard[0].find("Receiving end does not exist") != std::string::npos);
                // One that said it would answer later, and went away instead.
                Context third = other_page;
                std::uint64_t const leaver = bus.join(third, nullptr);
                sent = answer_call(store, caller, "runtime.sendMessage", R"({"message":"1"})");
                answer_call(store, listener, "runtime.decline", "{\"request\":" + std::to_string(sent.pending) + ",\"how\":1}");
                answer_call(store, leaver, "runtime.decline", "{\"request\":" + std::to_string(sent.pending) + ",\"how\":2}");
                CHECK(bus.take(caller).empty()); // still waiting on the one that promised
                bus.leave(leaver);
                heard = bus.take(caller);
                CHECK(heard.size() == 1 && heard[0].find("the message channel closed before a response was received") != std::string::npos);
                bus.take(listener);
                // A script in a page of the web is not "the extension": it is not asked.
                Context in_page = page;
                in_page.kind = ContextKind::Content;
                in_page.url = "https://example.org/";
                std::uint64_t const content = bus.join(in_page, nullptr);
                sent = answer_call(store, caller, "runtime.sendMessage", R"({"message":"1"})");
                CHECK(bus.take(content).empty());
                CHECK_EQ(bus.take(listener).size(), std::size_t { 1 });
                // But it reaches the extension, and says where it is.
                ApiAnswer const from_page = answer_call(store, content, "runtime.sendMessage", R"({"message":"2"})");
                CHECK(from_page.pending != 0);
                heard = bus.take(listener);
                CHECK(heard.size() == 1 && heard[0].find("\"url\":\"https://example.org/\"") != std::string::npos);
                CHECK_EQ(bus.take(caller).size(), std::size_t { 1 });
                bus.leave(content);

                // --- Ports ---------------------------------------------------------
                ApiAnswer const opened = answer_call(store, caller, "runtime.connect", R"({"name":"notes"})");
                CHECK(opened.error.empty());
                std::optional<JsonValue> const port_answer = JsonValue::parse(opened.json);
                std::uint64_t const port = port_answer && port_answer->get("port") ? static_cast<std::uint64_t>(port_answer->get("port")->as_number()) : 0;
                CHECK(port != 0);
                std::string const port_text = std::to_string(port);
                heard = bus.take(listener);
                CHECK(heard.size() == 1 && heard[0].starts_with("{\"type\":\"connect\",\"port\":" + port_text + ",\"name\":\"notes\",\"sender\":"));
                // What the opener posts at once is there when the listener takes the port.
                answer_call(store, caller, "port.post", "{\"port\":" + port_text + R"(,"message":"\"first\""})");
                answer_call(store, listener, "port.accept", "{\"port\":" + port_text + "}");
                heard = bus.take(listener);
                CHECK(heard.size() == 1 && heard[0] == "{\"type\":\"port.message\",\"port\":" + port_text + ",\"message\":\"first\"}");
                answer_call(store, listener, "port.post", "{\"port\":" + port_text + R"(,"message":"{\"back\":true}"})");
                heard = bus.take(caller);
                CHECK(heard.size() == 1 && heard[0] == "{\"type\":\"port.message\",\"port\":" + port_text + ",\"message\":{\"back\":true}}");
                // The listener hangs up: the opener's end closes, with no error.
                answer_call(store, listener, "port.disconnect", "{\"port\":" + port_text + "}");
                heard = bus.take(caller);
                CHECK(heard.size() == 1 && heard[0] == "{\"type\":\"port.disconnect\",\"port\":" + port_text + "}");
                answer_call(store, caller, "port.post", "{\"port\":" + port_text + R"(,"message":"1"})");
                CHECK(bus.take(listener).empty()); // a closed port carries nothing
                // No one takes it: it closes with the error. And the opener leaving closes the other end.
                ApiAnswer const second = answer_call(store, caller, "runtime.connect", R"({"name":""})");
                std::uint64_t const second_port = static_cast<std::uint64_t>(JsonValue::parse(second.json)->get("port")->as_number());
                bus.take(listener);
                answer_call(store, listener, "port.decline", "{\"port\":" + std::to_string(second_port) + "}");
                heard = bus.take(caller);
                CHECK(heard.size() == 1 && heard[0].find("\"error\":\"Could not establish connection.") != std::string::npos);
                Context opener_context = page;
                std::uint64_t const opener = bus.join(opener_context, nullptr);
                ApiAnswer const third_answer = answer_call(store, opener, "runtime.connect", R"({"name":"x"})");
                std::uint64_t const third_port = static_cast<std::uint64_t>(JsonValue::parse(third_answer.json)->get("port")->as_number());
                bus.take(listener);
                bus.take(caller);
                answer_call(store, listener, "port.accept", "{\"port\":" + std::to_string(third_port) + "}");
                bus.leave(opener);
                heard = bus.take(listener);
                CHECK(heard.size() == 1 && heard[0] == "{\"type\":\"port.disconnect\",\"port\":" + std::to_string(third_port) + "}");
                CHECK_EQ(bus.take(caller).size(), std::size_t { 1 }); // the one that never said either way hears it too
                // Two take a port, and one of them hangs up: that is its end.
                std::uint64_t const sharer = bus.join(page, nullptr);
                ApiAnswer const shared_answer = answer_call(store, sharer, "runtime.connect", R"({"name":"shared"})");
                std::string const shared = "{\"port\":" + std::to_string(static_cast<std::uint64_t>(JsonValue::parse(shared_answer.json)->get("port")->as_number()));
                answer_call(store, listener, "port.accept", shared + "}");
                answer_call(store, caller, "port.accept", shared + "}");
                answer_call(store, listener, "port.disconnect", shared + "}");
                heard = bus.take(sharer);
                CHECK(heard.size() == 1 && heard[0].starts_with("{\"type\":\"port.disconnect\""));
                answer_call(store, caller, "port.post", shared + R"(,"message":"1"})");
                CHECK(bus.take(sharer).empty());
                bus.leave(sharer);
                bus.take(listener);
                bus.take(caller);

                // --- Who sends, and which document a message is for ----------------
                {
                    Context inside;
                    inside.extension = page.extension;
                    inside.kind = ContextKind::Content;
                    inside.tab = 31;
                    inside.url = "https://example.org/frame";
                    inside.frame = 2;
                    inside.document = "D2";
                    inside.origin = "null"; // a sandboxed frame's
                    std::string const seen = sender_json(inside, "{\"id\":31}");
                    CHECK_EQ(seen, "{\"id\":\"" + page.extension
                            + R"(","url":"https://example.org/frame","origin":"null","tab":{"id":31},"frameId":2,"documentId":"D2","documentLifecycle":"active"})");
                    std::string const in_firefox = sender_json(inside, "{\"id\":31}", false);
                    CHECK(in_firefox.find("documentLifecycle") == std::string::npos && in_firefox.find("\"documentId\":\"D2\"") != std::string::npos
                        && in_firefox.find("\"envType\":\"content_child\"") != std::string::npos);
                    // A page in no tab: Chrome says nothing of its document.
                    Context hidden = page;
                    hidden.tab = 0;
                    hidden.document = "D9";
                    CHECK(sender_json(hidden).find("D9") == std::string::npos && sender_json(hidden, {}, false).find("D9") != std::string::npos);

                    std::uint64_t const second_frame = bus.join(inside, nullptr);
                    inside.frame = 3;
                    inside.document = "D3";
                    std::uint64_t const third_frame = bus.join(inside, nullptr);
                    auto const sent_to = [&](std::string_view where) {
                        answer_call(store, caller, "tabs.sendMessage", "{\"tab\":31," + std::string(where) + R"(,"message":"1"})");
                        std::string reached = bus.take(second_frame).empty() ? "" : "2";
                        return reached + (bus.take(third_frame).empty() ? "" : "3");
                    };
                    CHECK_EQ(sent_to(R"("frame":-1,"document":"")"), std::string("23"));
                    CHECK_EQ(sent_to(R"("frame":3,"document":"")"), std::string("3"));
                    CHECK_EQ(sent_to(R"("frame":-1,"document":"D2")"), std::string("2"));
                    CHECK_EQ(sent_to(R"("frame":3,"document":"D2")"), std::string()); // no frame is both
                    CHECK_EQ(sent_to(R"("frame":-1,"document":"D7")"), std::string());
                    bus.leave(second_frame);
                    bus.leave(third_frame);
                    bus.take(caller);
                }
                CHECK(!bus.waiting());
                // What a background is to hear first waits for it.
                bus.greet(sample_id, R"({"type":"event","name":"runtime.onStartup","args":[]})");
                Context background;
                background.extension = sample_id;
                background.kind = ContextKind::Background;
                std::uint64_t const background_id = bus.join(background, nullptr);
                CHECK(bus.waiting(background_id));
                CHECK_EQ(bus.take(background_id).size(), std::size_t { 1 });
                bus.leave(background_id);
                CHECK_EQ(bus.contexts(sample_id).size(), std::size_t { 2 });
                // One that is on its way is spoken to as if it were there.
                Context waiter;
                waiter.extension = "coming";
                waiter.kind = ContextKind::Content;
                std::uint64_t const page_id = bus.join(waiter, nullptr);
                bus.expect("coming", "chrome-extension://coming/background.html");
                bus.expect("coming", "chrome-extension://coming/background.html");
                CHECK_EQ(bus.contexts("coming").size(), std::size_t { 2 });
                std::uint64_t const coming_id = bus.contexts("coming").back().id;
                std::uint64_t const asked = bus.send_message(page_id, { coming_id }, "1", "{}");
                CHECK(asked != 0 && bus.open_port(page_id, { coming_id }, "\"p\"", "{}") != 0);
                CHECK(!bus.waiting(page_id));
                bus.greet("coming", R"({"type":"event","name":"runtime.onStartup","args":[]})");
                background.extension = "coming";
                CHECK_EQ(bus.join(background, nullptr), coming_id);
                std::vector<std::string> const first_heard = bus.take(coming_id);
                CHECK(first_heard.size() == 3 && first_heard[0].find("onStartup") != std::string::npos && first_heard[1].find("\"message\"") != std::string::npos
                    && first_heard[2].find("\"connect\"") != std::string::npos);
                bus.respond(asked, coming_id, "2");
                CHECK_EQ(bus.take(page_id).size(), std::size_t { 1 });
                bus.expect_no_more("coming"); // it came: nothing to call off
                CHECK(bus.context(coming_id).has_value());
                bus.leave(coming_id);
                bus.take(page_id); // (the port that closed)
                // And one that does not come: whoever waited is told.
                bus.expect("coming", "");
                CHECK(bus.send_message(page_id, { bus.contexts("coming").back().id }, "1", "{}") != 0);
                bus.expect_no_more("coming");
                std::vector<std::string> const told = bus.take(page_id);
                CHECK(told.size() == 1 && told[0].find("Receiving end does not exist") != std::string::npos);
                bus.leave(page_id);
            }
            // One that is off is answered with nothing.
            CHECK(store.set_enabled(sample_id, false));
            CHECK(!answer_call(store, caller, "storage.get", R"({"area":"local","keys":null})").error.empty());
        }

        // Removed: off the list, its copy gone; the developer's folder stays.
        std::string const copy = store.find(sample_id)->path;
        CHECK(store.remove(sample_id));
        CHECK(!std::filesystem::exists(copy));
        CHECK(!store.find(sample_id).has_value());
        CHECK(store.open(sample_id) == nullptr);
        CHECK(!store.remove(sample_id));
        CHECK(store.remove("notes@example.org"));
        CHECK(std::filesystem::is_regular_file(fixtures + "/sample/manifest.json"));
        CHECK(store.list().empty());
        std::filesystem::remove_all(profile, error);
    }

    // --- What it asks to be allowed to do, in words ------------------------------
    {
        auto const warnings_of = [](std::string_view manifest) {
            std::optional<Manifest> const parsed = parse_manifest(manifest);
            return parsed ? permission_warnings(*parsed) : std::vector<std::string> { "no manifest" };
        };
        std::vector<std::string> const none = warnings_of(R"({"manifest_version":3,"name":"A","version":"1","action":{},
            "permissions":["storage","alarms","activeTab","contextMenus","scripting"]})");
        CHECK(none.empty());
        std::vector<std::string> const some = warnings_of(R"({"manifest_version":3,"name":"A","version":"1","action":{},
            "permissions":["tabs","webNavigation","bookmarks","notifications"],
            "host_permissions":["https://*.example.org/*","https://example.com/*"],
            "content_scripts":[{"matches":["https://example.com/*","https://one.test/*"],"js":["a.js"]}]})");
        CHECK_EQ(some.size(), std::size_t { 4 });
        if (some.size() == 4) {
            CHECK_EQ(some[0], std::string("Read and change your data on all sites under example.org, example.com, one.test"));
            CHECK_EQ(some[1], std::string("Read your browsing history")); // said once for the two that mean it
            CHECK_EQ(some[2], std::string("Read and change your bookmarks"));
            CHECK_EQ(some[3], std::string("Display notifications"));
        }
        std::vector<std::string> const all = warnings_of(R"({"manifest_version":2,"name":"A","version":"1","browser_action":{},
            "permissions":["<all_urls>","webRequest","webRequestBlocking","https://example.org/*"]})");
        CHECK_EQ(all.size(), std::size_t { 2 });
        if (all.size() == 2) {
            CHECK_EQ(all[0], std::string("Read and change all your data on all websites"));
            CHECK_EQ(all[1], std::string("Block content on any page"));
        }
        std::vector<std::string> const many = warnings_of(R"({"manifest_version":3,"name":"A","version":"1","action":{},
            "host_permissions":["https://a.test/*","https://b.test/*","https://c.test/*","https://d.test/*","https://e.test/*","https://f.test/*"]})");
        CHECK(many.size() == 1 && many[0] == "Read and change your data on a.test, b.test, c.test, d.test and 2 other sites");
    }

    // --- The stores' addresses -----------------------------------------------------
    {
        StoreAddress const firefox = parse_store_address("  https://addons.mozilla.org/en-US/firefox/addon/sample-notes/?utm=1 ");
        CHECK(firefox.kind == StoreAddress::Kind::Firefox && firefox.name == "sample-notes");
        StoreAddress const chrome = parse_store_address("https://chromewebstore.google.com/detail/sample-notes/" + sample_id + "?hl=en");
        CHECK(chrome.kind == StoreAddress::Kind::Chrome && chrome.name == sample_id);
        StoreAddress const older = parse_store_address("https://chrome.google.com/webstore/detail/" + sample_id);
        CHECK(older.kind == StoreAddress::Kind::Chrome && older.name == sample_id);
        StoreAddress const bare = parse_store_address(sample_id);
        CHECK(bare.kind == StoreAddress::Kind::Chrome && bare.name == sample_id);
        for (std::string_view const not_one : { "", "sample-notes", "https://example.org/addon/x/", "https://addons.mozilla.org/en-US/firefox/",
                 "https://chromewebstore.google.com/detail/sample-notes", "ftp://addons.mozilla.org/firefox/addon/x/", "abcdefghijklmnopqrstuvwxyzabcdef" })
            CHECK(parse_store_address(not_one).kind == StoreAddress::Kind::None);
        net::Url const from = *net::parse_url("https://addons.mozilla.org/api/v5/addons/addon/sample-notes/");
        std::optional<CatalogEntry> const entry = parse_catalog_entry(R"({"type":"extension","guid":"notes@example.org",
            "current_version":{"file":{"url":"https://addons.mozilla.org/firefox/downloads/file/1/notes.xpi","hash":"sha256:00ff"}}})", from);
        CHECK(entry.has_value());
        if (entry) {
            CHECK_EQ(entry->type, std::string("extension"));
            CHECK_EQ(entry->id, std::string("notes@example.org"));
            CHECK_EQ(entry->package_url, std::string("https://addons.mozilla.org/firefox/downloads/file/1/notes.xpi"));
            CHECK_EQ(entry->sha256, std::string("00ff"));
        }
        std::optional<CatalogEntry> const relative = parse_catalog_entry(R"({"current_version":{"files":[{"url":"../files/a.xpi"}]}})", from);
        CHECK(relative && relative->package_url == "https://addons.mozilla.org/api/v5/addons/addon/files/a.xpi" && relative->sha256.empty());
        CHECK(!parse_catalog_entry("{}", from).has_value());
        CHECK(!parse_catalog_entry("[]", from).has_value());
        CHECK(!parse_catalog_entry("not json", from).has_value());
        std::uint8_t const abc[] = { 'a', 'b', 'c' };
        CHECK_EQ(sha256_hex(abc), std::string("ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad"));
    }

    // --- Offers --------------------------------------------------------------------
    {
        std::error_code error;
        std::filesystem::remove_all(profile, error);
        Store store;
        store.set_directory(profile);
        std::vector<std::string> problems;
        std::optional<Offer> const first = store.offer(fixtures + "/sample.crx", &problems);
        CHECK(first.has_value());
        CHECK(store.list().empty()); // looked at, and not installed
        if (first) {
            CHECK_EQ(first->entry.id, sample_id);
            CHECK_EQ(first->entry.name, std::string("Sample Notes"));
            CHECK(first->installed_version.empty());
            CHECK(first->entry.signature == Signature::Verified);
            CHECK(std::find(first->warnings.begin(), first->warnings.end(), "Read and change all your data on all websites") != first->warnings.end());
            CHECK(store.offered(first->token).has_value());
            std::optional<std::string> const id = store.accept(first->token, 100, &problems);
            CHECK_EQ(id.value_or("?"), sample_id);
            CHECK(!store.offered(first->token).has_value()); // taken up once
            CHECK(!store.accept(first->token, 100).has_value());
        }
        CHECK_EQ(store.list().size(), std::size_t { 1 });
        // One that is installed already is offered as such.
        std::optional<Offer> const again = store.offer_archive(file_bytes(fixtures + "/sample.crx"), "sample.crx");
        CHECK(again && again->installed_version == "1.4.2");
        if (again) {
            store.decline(again->token);
            CHECK(!store.offered(again->token).has_value());
        }
        // What cannot be installed is not offered.
        std::vector<std::uint8_t> changed = file_bytes(fixtures + "/sample.crx");
        changed[changed.size() - 40] ^= 0x01;
        CHECK(!store.offer_archive(changed, "changed.crx").has_value());
        CHECK(!store.offer(fixtures + "/../themes/firefox-sample.xpi").has_value());
        CHECK(!store.offer(fixtures + "/missing.crx").has_value());
        // Only the last few offers are kept.
        std::optional<Offer> const oldest = store.offer(fixtures + "/sample.xpi");
        for (int i = 0; i < 4; ++i)
            CHECK(store.offer(fixtures + "/sample.xpi").has_value());
        CHECK(oldest && !store.offered(oldest->token).has_value());
        std::filesystem::remove_all(profile, error);
    }

    // --- Signed .xpi packages -----------------------------------------------------
    // tests/fixtures/extensions/signed*.xpi are one small extension signed as
    // the add-on store signs one, under a root made for these tests
    // (signing-root.der), and copies of it with one thing wrong each.
    {
        auto const state = [&](std::string const& name) {
            std::vector<std::string> said;
            std::optional<Package> const package = Package::open_path(fixtures + "/" + name, &said);
            if (!package)
                return std::string("unreadable");
            switch (package->signature()) {
            case Signature::None:
                return std::string("none");
            case Signature::Verified:
                return "verified " + package->carried_id();
            case Signature::Broken:
                return "broken: " + (said.empty() ? std::string() : said.back());
            }
            return std::string();
        };
        // Under the root every real package is signed under, one signed under another is no good.
        CHECK_EQ(state("signed.xpi"), std::string("broken: signed.xpi: it was not signed under the add-on signing root"));
        CHECK_EQ(state("sample.xpi"), std::string("none"));
        use_xpi_roots({ file_bytes(fixtures + "/signing-root.der") });
        CHECK_EQ(state("signed.xpi"), std::string("verified signed@example.org"));
        // Signed the oldest way (SHA-1 throughout), and with the signature straight over the digest file.
        CHECK_EQ(state("signed-old.xpi"), std::string("verified signed@example.org"));
        CHECK_EQ(state("signed-plain.xpi"), std::string("verified signed@example.org"));
        // A file changed, a file added, the list of files taken out, another signer's root.
        CHECK_EQ(state("signed-changed.xpi"), std::string("broken: signed-changed.xpi: a file was changed after it was signed: background.js"));
        CHECK_EQ(state("signed-added.xpi"), std::string("broken: signed-added.xpi: it holds a file that was not signed: extra.js"));
        CHECK_EQ(state("signed-unlisted.xpi"), std::string("broken: signed-unlisted.xpi: its signature is incomplete"));
        CHECK_EQ(state("signed-elsewhere.xpi"), std::string("broken: signed-elsewhere.xpi: it was not signed under the add-on signing root"));
        CHECK_EQ(state("sample.xpi"), std::string("none"));

        // The store takes the one that holds, under the identity it was
        // signed for, and none of the others; one signed for another add-on
        // than its manifest names holds as a package and is refused too.
        std::error_code error;
        std::filesystem::remove_all(profile, error);
        Store store;
        store.set_directory(profile);
        std::vector<std::string> why;
        std::optional<std::string> const id = store.install(fixtures + "/signed.xpi", 5000, &why);
        CHECK_EQ(id.value_or("?"), std::string("signed@example.org"));
        if (std::optional<Installed> const entry = store.find("signed@example.org")) {
            CHECK(entry->signature == Signature::Verified);
            CHECK(entry->flavor == Flavor::Firefox);
        }
        CHECK(store.open("signed@example.org") != nullptr);
        why.clear();
        CHECK(!store.install(fixtures + "/signed-changed.xpi", 5000, &why).has_value());
        CHECK(!why.empty() && why.back() == "signed-changed.xpi was changed after it was signed, and is not installed");
        CHECK_EQ(state("signed-renamed.xpi"), std::string("verified signed@example.org"));
        why.clear();
        CHECK(!store.install(fixtures + "/signed-renamed.xpi", 5000, &why).has_value());
        CHECK(!why.empty() && why.back() == "signed-renamed.xpi was signed for another add-on (signed@example.org), and is not installed");
        CHECK(!store.offer(fixtures + "/signed-added.xpi").has_value());
        std::optional<Offer> const offer = store.offer(fixtures + "/signed-old.xpi");
        CHECK(offer.has_value() && offer->entry.signature == Signature::Verified && offer->installed_version == "2.0");
        // A copy in the profile that is changed afterwards no longer opens.
        if (std::optional<Installed> const entry = store.find("signed@example.org")) {
            std::vector<std::uint8_t> bytes = file_bytes(entry->path);
            CHECK(bytes.size() > 200);
            if (bytes.size() > 200) {
                bytes[bytes.size() / 2] ^= 0x20;
                std::ofstream(entry->path, std::ios::binary | std::ios::trunc).write(reinterpret_cast<char const*>(bytes.data()), static_cast<std::streamsize>(bytes.size()));
                Store again;
                again.set_directory(profile);
                CHECK(again.restore(store.json()));
                CHECK(again.open("signed@example.org") == nullptr);
            }
        }
        use_xpi_roots({});
        std::filesystem::remove_all(profile, error);
    }

    // The proxy settings an extension gives, read into the network's:
    // Chrome's value and Firefox's, and what is refused with its reason.
    {
        std::string why = "left over from an earlier call";
        auto const chrome = [&why](std::string_view json) { return extension_proxy_of(*JsonValue::parse(json), false, why); };
        auto const firefox = [&why](std::string_view json) { return extension_proxy_of(*JsonValue::parse(json), true, why); };
        using Mode = net::ProxyConfig::Mode;

        std::optional<ExtensionProxy> direct = chrome(R"({"mode": "direct"})");
        CHECK(direct && !direct->system && direct->config.mode == Mode::Direct);
        CHECK(why.empty()); // what an earlier call left is no reason
        std::optional<ExtensionProxy> const system = chrome(R"({"mode": "system"})");
        CHECK(system && system->system);

        // One proxy for everything.
        std::optional<ExtensionProxy> const single
            = chrome(R"({"mode": "fixed_servers", "rules": {"singleProxy": {"scheme": "socks5", "host": "Socks.Test", "port": 9050}, "bypassList": ["*.inside.test", "<local>", ""]}})");
        CHECK(single && single->config.mode == Mode::Manual);
        CHECK(single && single->config.fallback && single->config.fallback->key() == "socks5://socks.test:9050");
        CHECK(single && !single->config.http && !single->config.https);
        CHECK(single && single->config.bypass == std::vector<std::string>({ "*.inside.test", "<local>" }));
        // One for each protocol; a scheme left out is http, a port left out the scheme's own.
        std::optional<ExtensionProxy> const each = chrome(
            R"({"mode": "fixed_servers", "rules": {"proxyForHttp": {"host": "web.test"}, "proxyForHttps": {"scheme": "https", "host": "secure.test"}, "fallbackProxy": {"scheme": "socks4", "host": "[::1]"}}})");
        CHECK(each && each->config.http && each->config.http->key() == "http://web.test:80");
        CHECK(each && each->config.https && each->config.https->key() == "https://secure.test:443");
        CHECK(each && each->config.fallback && each->config.fallback->key() == "socks4://[::1]:1080");

        // A script: its text, or where it is.
        std::optional<ExtensionProxy> const data = chrome(R"({"mode": "pac_script", "pacScript": {"data": "function FindProxyForURL() { return 'DIRECT'; }"}})");
        CHECK(data && data->config.mode == Mode::Script && data->config.script.starts_with("function FindProxyForURL") && data->config.script_url.empty());
        std::optional<ExtensionProxy> const at = chrome(R"({"mode": "pac_script", "pacScript": {"url": "https://example.test/proxy.pac", "mandatory": true}})");
        CHECK(at && at->config.mode == Mode::Script && at->config.script_url == "https://example.test/proxy.pac");

        // Refused, each with its reason.
        for (std::string_view const bad : {
                 R"([])", R"({})", R"({"mode": "sideways"})", R"({"mode": "auto_detect"})", R"({"mode": "fixed_servers"})",
                 R"({"mode": "fixed_servers", "rules": {}})", R"({"mode": "fixed_servers", "rules": {"singleProxy": {"port": 80}}})",
                 R"({"mode": "fixed_servers", "rules": {"singleProxy": {"host": "a.test", "port": 70000}}})",
                 R"({"mode": "fixed_servers", "rules": {"singleProxy": {"host": "a.test", "port": 80.5}}})",
                 R"({"mode": "fixed_servers", "rules": {"singleProxy": {"scheme": "quic", "host": "a.test"}}})",
                 R"({"mode": "fixed_servers", "rules": {"singleProxy": {"host": "user:secret@a.test"}}})",
                 R"({"mode": "fixed_servers", "rules": {"singleProxy": {"host": "a.test"}, "proxyForHttp": {"host": "b.test"}}})",
                 R"({"mode": "pac_script"})", R"({"mode": "pac_script", "pacScript": {}})" }) {
            CHECK(!chrome(bad).has_value());
            CHECK(!why.empty());
        }
        CHECK(!chrome(R"({"mode": "auto_detect"})").has_value());
        CHECK(why.find("not supported yet") != std::string::npos);

        // Firefox's value.
        std::optional<ExtensionProxy> const none = firefox(R"({"proxyType": "none"})");
        CHECK(none && !none->system && none->config.mode == Mode::Direct);
        CHECK(firefox(R"({"proxyType": "system"})")->system);
        std::optional<ExtensionProxy> const manual = firefox(
            R"({"proxyType": "manual", "http": "web.test:3128", "ssl": "https://secure.test", "socks": "socks.test", "socksVersion": 4, "passthrough": "localhost, .inside.test ,10.0.0.0/8"})");
        CHECK(manual && manual->config.mode == Mode::Manual);
        CHECK(manual && manual->config.http && manual->config.http->key() == "http://web.test:3128");
        CHECK(manual && manual->config.https && manual->config.https->key() == "https://secure.test:443");
        CHECK(manual && manual->config.fallback && manual->config.fallback->key() == "socks4://socks.test:1080");
        CHECK(manual && manual->config.bypass == std::vector<std::string>({ "localhost", ".inside.test", "10.0.0.0/8" }));
        std::optional<ExtensionProxy> const five = firefox(R"({"proxyType": "manual", "socks": "socks.test:9"})");
        CHECK(five && five->config.fallback && five->config.fallback->key() == "socks5://socks.test:9");
        std::optional<ExtensionProxy> const all = firefox(R"({"proxyType": "manual", "http": "web.test:3128", "httpProxyAll": true})");
        CHECK(all && all->config.https && all->config.https->key() == "http://web.test:3128");
        std::optional<ExtensionProxy> const nothing = firefox(R"({"proxyType": "manual"})");
        CHECK(nothing && nothing->config.mode == Mode::Direct); // by hand, with no server named: no proxy
        std::optional<ExtensionProxy> const script = firefox(R"({"proxyType": "autoConfig", "autoConfigUrl": "https://example.test/proxy.pac"})");
        CHECK(script && script->config.mode == Mode::Script && script->config.script_url == "https://example.test/proxy.pac");
        for (std::string_view const bad : { R"({})", R"({"proxyType": "autoDetect"})", R"({"proxyType": "autoConfig"})",
                 R"({"proxyType": "manual", "http": "ftp://old.test"})", R"({"mode": "direct"})" }) {
            CHECK(!firefox(bad).has_value());
            CHECK(!why.empty());
        }
        // And Chrome's reader does not take Firefox's value.
        CHECK(!chrome(R"({"proxyType": "none"})").has_value());
    }

    test_mirror(fixtures, profile + "-mirror");
    return test::report("test_extensions");
}
