#pragma once

// An extension as it ships: a folder with a manifest.json in it (the form a
// developer loads), an .xpi (Firefox's: a zip) or a .crx (Chrome's: a zip
// behind a signed header). One reader for the three, answering for a file
// by the path the manifest writes.
//
// A .crx names its publisher: the header holds public keys with a signature
// each over the archive, and the extension's identity is the hash of the
// one key the header calls its own. That is checked here (`verify`), so an
// identity read from a .crx is one its bytes prove. An .xpi's signature is
// Mozilla's over a list of its files, made by a certificate that names the
// add-on; that is checked too (ext/XpiSignature.h).

#include "core/Zip.h"

#include <cstdint>
#include <functional>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace sashfold::ext {

enum class Container : std::uint8_t { Folder, Xpi, Crx };

enum class Signature : std::uint8_t {
    None, // a folder, or an archive carrying no signature
    Verified,
    Broken, // one is there and does not hold: the package is not to be run
};

class Package {
public:
    // A folder holding a manifest.json, or an .xpi, a .zip or a .crx.
    // Nullopt with the reason in `problems` for anything else.
    static std::optional<Package> open_path(std::string const& path, std::vector<std::string>* problems = nullptr);
    // An archive held in memory, as it arrived. `named` is what to call it
    // in a problem.
    static std::optional<Package> open_archive(std::vector<std::uint8_t> bytes, std::string const& named,
        std::vector<std::string>* problems = nullptr);

    // One whose files are somewhere else: `files` is asked for each by its
    // path, made plain.
    using Files = std::function<std::optional<std::vector<std::uint8_t>>(std::string const& path)>;
    static Package elsewhere(Container container, Files files);

    Container container() const { return m_container; }
    Signature signature() const { return m_signature; }
    // The identity the package itself carries: a .crx's from its key, an
    // .xpi's from the certificate it was signed with. Empty for a folder
    // and for an archive that names none; the manifest may still name one.
    std::string const& carried_id() const { return m_carried_id; }
    // Where it was read from, for a folder; empty for an archive.
    std::string const& folder() const { return m_folder; }

    // The file of that path ("popup.html", "/icons/16.png", "a/./b.js"), or
    // nullopt when there is none, it lies outside the package, or it is
    // larger than `max_size`.
    // `literal`: the path is a file's name as it is, and no part of a URL:
    // a # or a ? in it is the name's.
    std::optional<std::vector<std::uint8_t>> read(std::string_view path, std::size_t max_size = 64u << 20, bool literal = false) const;
    std::optional<std::string> read_text(std::string_view path, std::size_t max_size = 16u << 20, bool literal = false) const;
    bool has(std::string_view path) const;
    // Every file's path, folders left out, in the package's own order; none
    // for one whose files are elsewhere.
    std::vector<std::string> files() const;

private:
    Container m_container = Container::Folder;
    Signature m_signature = Signature::None;
    std::string m_carried_id;
    std::string m_folder;
    std::optional<ZipArchive> m_archive;
    Files m_files;
};

// A path inside a package made plain: forward slashes, no leading one, `.`
// parts dropped and `..` resolved. Nullopt for one that would leave the
// package, or names nothing.
std::optional<std::string> normalize_package_path(std::string_view path, bool literal = false);

// Chrome's identity for a public key: the first sixteen bytes of its
// SHA-256, each half-byte written as a letter from `a` to `p`.
std::string id_from_public_key(std::span<std::uint8_t const> spki);
// The same from a manifest's "key" (base64, spaces and line breaks
// allowed); empty when it does not decode.
std::string id_from_manifest_key(std::string_view key);
// Chrome's identity for an unpacked folder with no key: the same letters
// from the hash of its path.
std::string id_from_folder(std::string_view absolute_path);

// What a .crx header says, read apart from the archive behind it.
struct CrxHeader {
    struct Proof {
        std::vector<std::uint8_t> public_key; // SubjectPublicKeyInfo DER
        std::vector<std::uint8_t> signature;
        bool ecdsa = false; // else RSA PKCS #1 v1.5; SHA-256 either way
    };
    std::vector<Proof> proofs;
    std::vector<std::uint8_t> signed_data; // the bytes every proof signs first
    std::vector<std::uint8_t> crx_id; // sixteen bytes
    std::size_t archive_offset = 0; // where the zip begins
};

// Nullopt for bytes that are no version 3 .crx.
std::optional<CrxHeader> parse_crx_header(std::span<std::uint8_t const> bytes);
// Whether every proof in the header holds over the archive and one of them
// is the key the header's identity names. On success `id` is that identity.
bool verify_crx(CrxHeader const& header, std::span<std::uint8_t const> bytes, std::string* id = nullptr);

}
