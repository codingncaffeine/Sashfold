#pragma once

// What the reader has said of single sites, in one store the window's
// thread and every page's share:
//
//   - the sites they chose to go on to over plain HTTP where their settings
//     ask for HTTPS everywhere — for this run of the browser, as the
//     exceptions made on a certificate warning are;
//   - what each site may do that sites are otherwise asked about or kept
//     from: open windows unasked ("pop-ups"), start sound by itself
//     ("autoplay"), see and hear them ("camera", "microphone") — kept in
//     the profile's site-permissions.json;
//   - the secret each site's names for the reader's cameras and microphones
//     are made from, which goes with the rest of the site's data — kept in
//     capture-names.json;
//   - the certificates gone on to from a warning, where the settings have
//     them kept for later runs — kept in certificate-exceptions.json.
//
// A site's notifications are older than this store and stay in their own
// file (Browser::notification_sites). Safe from any thread.

#include <cstdint>
#include <map>
#include <mutex>
#include <set>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace sashfold::ui {

class SiteRules {
public:
    // --- Plain HTTP, for this run ------------------------------------------
    void allow_plain_http(std::string_view host);
    bool plain_http_allowed(std::string_view host) const;
    bool forget_plain_http(std::string_view host);
    std::vector<std::string> plain_http_hosts() const;

    // --- Permissions ---------------------------------------------------------
    // What a site may do, by the permission's name and the site's origin
    // ("https://example.org"). Unsaid is the rule every site begins with.
    enum class Answer { Unsaid, Allow, Block };
    // The permissions there are, each with the words the pages that list
    // them use: its name in the file, what it is called, and what Allow and
    // Block mean for it.
    struct Permission {
        std::string_view name;
        std::string_view title;
        std::string_view unsaid; // what happens while the reader has said nothing
        bool asked = false; // which is that the reader is asked
    };
    static std::vector<Permission> const& permissions();
    Answer answer(std::string_view permission, std::string_view origin) const;
    // False for a permission that is none; Unsaid takes the site's answer away.
    bool set_answer(std::string_view permission, std::string_view origin, Answer answer);
    // Every answer given, by origin and then by permission.
    struct Said {
        std::string origin;
        std::string permission;
        Answer answer = Answer::Unsaid;
    };
    std::vector<Said> said() const;
    // Every answer a site was given is taken away; how many went.
    std::size_t forget_site(std::string_view origin);

    // site-permissions.json: its text, a text read back (false, nothing
    // changed, for one that is not that file), and a count that moves with
    // every change to it.
    std::string permissions_json() const;
    bool restore_permissions(std::string_view json);
    std::uint64_t permissions_changes() const;

    // --- The names of cameras and microphones --------------------------------
    // The site's secret, made when it is first asked for; `now` is when that
    // is, in seconds. Two sites never have the same.
    std::string capture_secret(std::string_view origin, std::int64_t now);
    // Taken away with a site's data (every site's for no origin): those made
    // since then, all for 0. How many went.
    std::size_t forget_capture_secrets(std::int64_t since, std::string_view origin = {});
    std::string capture_secrets_json() const;
    bool restore_capture_secrets(std::string_view json);
    std::uint64_t capture_secrets_changes() const;

    // --- Certificates gone on to ---------------------------------------------
    // Each a host with the SHA-256 of the certificate it showed, in
    // lower-case hex. The TLS client is told of them elsewhere
    // (platform::add_certificate_exception); here they are listed, taken
    // away and kept.
    void note_certificate(std::string_view host, std::string_view sha256_hex);
    bool forget_certificate(std::string_view host);
    std::vector<std::pair<std::string, std::string>> certificates() const;
    std::string certificates_json() const;
    bool restore_certificates(std::string_view json);
    std::uint64_t certificates_changes() const;

private:
    mutable std::mutex m_mutex;
    std::set<std::string, std::less<>> m_plain_http;
    std::map<std::pair<std::string, std::string>, Answer> m_answers; // (origin, permission)
    std::uint64_t m_permission_changes = 0;
    std::vector<std::pair<std::string, std::string>> m_certificates;
    std::uint64_t m_certificate_changes = 0;
    std::map<std::string, std::pair<std::string, std::int64_t>, std::less<>> m_capture_secrets; // by origin, with when it was made
    std::uint64_t m_capture_secret_changes = 0;
};

// Whether a host is this computer or one of a private network — localhost,
// a name under .localhost, an address a network keeps to itself, a name
// with no dot in it — which a setting that asks for HTTPS everywhere leaves
// alone, as other browsers do.
bool is_local_host(std::string_view host);

}
