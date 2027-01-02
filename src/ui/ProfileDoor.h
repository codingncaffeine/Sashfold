#pragma once

// What a page asks of the profile — what sites have stored — and is answered
// at once, for its script waits for it. The stores are the window's side's: a
// page holds a copy of what it was given and nothing it could reach the rest
// through. Question and answer cross as bytes (core/Wire.h), so that the page
// may be in a process of its own.
//
// Whose container is asked about is not in a question, since the window's
// side knows whom it answers. The order of Question and Answer is the wire's:
// a new one goes at its end.

#include "core/Wire.h"

#include <cstdint>
#include <optional>
#include <string>
#include <variant>
#include <vector>

namespace sashfold::ui::door {

// An origin's localStorage as it stands; the page hears of every change made
// to it from then on (news::AreaChanged).
struct OpenArea {
    std::string origin;
    template<typename Wire> void fields(Wire& wire) { wire(origin); }
    bool operator==(OpenArea const&) const = default;
};
// A change to one: the key given the value, or removed for want of one; with
// no key, everything in it cleared. `url` is the document's that made it.
struct ChangeArea {
    std::string origin;
    std::optional<std::string> key;
    std::optional<std::string> value;
    std::string url;
    template<typename Wire> void fields(Wire& wire) { wire(origin, key, value, url); }
    bool operator==(ChangeArea const&) const = default;
};

// What document.cookie reads for a document, and a line written to it. The
// first party is the page's, where the document is a frame's.
struct CookiesOf {
    std::string url;
    std::optional<std::string> first_party;
    template<typename Wire> void fields(Wire& wire) { wire(url, first_party); }
    bool operator==(CookiesOf const&) const = default;
};
struct SetCookie {
    std::string url;
    std::optional<std::string> first_party;
    std::string line;
    template<typename Wire> void fields(Wire& wire) { wire(url, first_party, line); }
    bool operator==(SetCookie const&) const = default;
};

// The reader came to an address, which goes into their history; and what the
// page there turned out to be called. Neither is kept of a private tab.
struct NoteVisit {
    std::string url;
    std::string title;
    bool typed = false; // the reader wrote the address out
    template<typename Wire> void fields(Wire& wire) { wire(url, title, typed); }
    bool operator==(NoteVisit const&) const = default;
};
struct NameVisit {
    std::string url;
    std::string title;
    template<typename Wire> void fields(Wire& wire) { wire(url, title); }
    bool operator==(NameVisit const&) const = default;
};
// What the reader has said a site may do (SiteRules::answer).
struct SitePermission {
    std::string permission;
    std::string origin;
    template<typename Wire> void fields(Wire& wire) { wire(permission, origin); }
    bool operator==(SitePermission const&) const = default;
};
// The secret a site's names for cameras and microphones are made from.
struct CaptureSecret {
    std::string origin;
    template<typename Wire> void fields(Wire& wire) { wire(origin); }
    bool operator==(CaptureSecret const&) const = default;
};

// A file the page has the whole of — a blob's, a picture's, a PDF with its
// form filled in — saved into the downloads folder and listed.
struct SaveFile {
    std::string name;
    std::vector<std::uint8_t> bytes;
    std::string url;
    std::string referrer;
    std::string type;
    template<typename Wire> void fields(Wire& wire) { wire(name, bytes, url, referrer, type); }
    bool operator==(SaveFile const&) const = default;
};
// A download begun of what is at an address, under a name of the page's or,
// with none, the one the address gives it.
struct StartDownload {
    std::string url;
    std::string referrer;
    std::string name;
    template<typename Wire> void fields(Wire& wire) { wire(url, referrer, name); }
    bool operator==(StartDownload const&) const = default;
};

// The misspelled words of a text, the spellings there are for one, and a word
// the reader adds to theirs.
struct Misspelled {
    std::u32string text;
    template<typename Wire> void fields(Wire& wire) { wire(text); }
    bool operator==(Misspelled const&) const = default;
};
struct Spellings {
    std::u32string word;
    template<typename Wire> void fields(Wire& wire) { wire(word); }
    bool operator==(Spellings const&) const = default;
};
struct AddWord {
    std::u32string word;
    template<typename Wire> void fields(Wire& wire) { wire(word); }
    bool operator==(AddWord const&) const = default;
};
// The language words are checked in and those there are; and what the reader
// chose in a page's menu. (Whether they are checked is news::SpellingIs.)
struct SpellingLanguages {
    template<typename Wire> void fields(Wire&) { }
    bool operator==(SpellingLanguages const&) const = default;
};
struct ChooseSpelling {
    std::optional<bool> on;
    std::optional<std::string> language;
    template<typename Wire> void fields(Wire& wire) { wire(on, language); }
    bool operator==(ChooseSpelling const&) const = default;
};

// A file the page's site sent that may be a theme of another browser's: it is
// made into one of the reader's, and the window puts it on.
struct TakeTheme {
    std::string name;
    std::string type;
    std::vector<std::uint8_t> bytes;
    template<typename Wire> void fields(Wire& wire) { wire(name, type, bytes); }
    bool operator==(TakeTheme const&) const = default;
};

// Whether a host asked to be reached over HTTPS only.
struct RequiresHttps {
    std::string host;
    template<typename Wire> void fields(Wire& wire) { wire(host); }
    bool operator==(RequiresHttps const&) const = default;
};
// What the reader's lists hide on a site's pages.
struct HiddenOn {
    std::string host;
    template<typename Wire> void fields(Wire& wire) { wire(host); }
    bool operator==(HiddenOn const&) const = default;
};
// An extension's package the page's site sent: offered on the add-ons page.
struct OfferExtension {
    std::string name;
    std::vector<std::uint8_t> bytes;
    template<typename Wire> void fields(Wire& wire) { wire(name, bytes); }
    bool operator==(OfferExtension const&) const = default;
};

using Question = std::variant<OpenArea, ChangeArea, CookiesOf, SetCookie, NoteVisit, NameVisit, SitePermission, CaptureSecret, SaveFile, StartDownload, Misspelled,
    Spellings, AddWord, SpellingLanguages, ChooseSpelling, TakeTheme, RequiresHttps, HiddenOn, OfferExtension>;

// The question could not be read, or is not the page's to ask.
struct Refused {
    template<typename Wire> void fields(Wire&) { }
    bool operator==(Refused const&) const = default;
};
// `number` counts the area's changes: the one this is the state after.
struct AreaIs {
    struct Item {
        std::string key;
        std::string value;
        template<typename Wire> void fields(Wire& wire) { wire(key, value); }
        bool operator==(Item const&) const = default;
    };
    std::vector<Item> items;
    std::uint64_t number = 0;
    template<typename Wire> void fields(Wire& wire) { wire(items, number); }
    bool operator==(AreaIs const&) const = default;
};
// Whether there was room for the change, and its number.
struct AreaTook {
    bool taken = false;
    std::uint64_t number = 0;
    template<typename Wire> void fields(Wire& wire) { wire(taken, number); }
    bool operator==(AreaTook const&) const = default;
};

struct CookiesAre {
    std::string text;
    template<typename Wire> void fields(Wire& wire) { wire(text); }
    bool operator==(CookiesAre const&) const = default;
};
// Done, with nothing to say of it.
struct Done {
    template<typename Wire> void fields(Wire&) { }
    bool operator==(Done const&) const = default;
};

struct PermissionIs {
    std::optional<bool> allowed; // nothing: the reader has not said
    template<typename Wire> void fields(Wire& wire) { wire(allowed); }
    bool operator==(PermissionIs const&) const = default;
};
struct SecretIs {
    std::string secret;
    template<typename Wire> void fields(Wire& wire) { wire(secret); }
    bool operator==(SecretIs const&) const = default;
};

// The download's place in the list (0: there is none) and the name it has
// there, or why the file could not be saved.
struct DownloadIs {
    std::uint64_t id = 0;
    std::string file_name;
    std::string error;
    template<typename Wire> void fields(Wire& wire) { wire(id, file_name, error); }
    bool operator==(DownloadIs const&) const = default;
};

// Each misspelled word, [start, end) in code points.
struct MisspelledAre {
    struct Word {
        std::uint64_t start = 0;
        std::uint64_t end = 0;
        template<typename Wire> void fields(Wire& wire) { wire(start, end); }
        bool operator==(Word const&) const = default;
    };
    std::vector<Word> words;
    template<typename Wire> void fields(Wire& wire) { wire(words); }
    bool operator==(MisspelledAre const&) const = default;
};
struct SpellingsAre {
    std::vector<std::u32string> spellings;
    template<typename Wire> void fields(Wire& wire) { wire(spellings); }
    bool operator==(SpellingsAre const&) const = default;
};
struct LanguagesAre {
    std::string chosen;
    std::vector<std::string> all;
    template<typename Wire> void fields(Wire& wire) { wire(chosen, all); }
    bool operator==(LanguagesAre const&) const = default;
};

// What the theme is called; refused where the file is none.
struct ThemeTaken {
    std::string name;
    template<typename Wire> void fields(Wire& wire) { wire(name); }
    bool operator==(ThemeTaken const&) const = default;
};

struct HttpsIs {
    bool required = false;
    bool plain_allowed = false; // the reader went on to it over plain HTTP
    template<typename Wire> void fields(Wire& wire) { wire(required, plain_allowed); }
    bool operator==(HttpsIs const&) const = default;
};
struct HiddenAre {
    std::vector<std::string> selectors;
    template<typename Wire> void fields(Wire& wire) { wire(selectors); }
    bool operator==(HiddenAre const&) const = default;
};
// Refused where the file is no extension.
struct ExtensionOffered {
    std::uint64_t token = 0;
    std::string name;
    template<typename Wire> void fields(Wire& wire) { wire(token, name); }
    bool operator==(ExtensionOffered const&) const = default;
};

using Answer = std::variant<Refused, AreaIs, AreaTook, CookiesAre, Done, PermissionIs, SecretIs, DownloadIs, MisspelledAre, SpellingsAre, LanguagesAre, ThemeTaken, HttpsIs, HiddenAre, ExtensionOffered>;

std::vector<std::uint8_t> encode(Question const& question);
std::vector<std::uint8_t> encode(Answer const& answer);
// Nothing for bytes that are no message, cut short, or run on past its end.
std::optional<Question> decode_question(std::uint8_t const* bytes, std::size_t size);
std::optional<Answer> decode_answer(std::uint8_t const* bytes, std::size_t size);

}
