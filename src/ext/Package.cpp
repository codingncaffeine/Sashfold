#include "ext/Package.h"

#include "ext/XpiSignature.h"
#include "platform/ReadFile.h"

#include "core/Base64.h"
#include "crypto/Rsa.h"
#include "crypto/Sha2.h"
#include "net/tls/X509.h"

#include <filesystem>
#include <fstream>
#include <iterator>
#include <system_error>

namespace sashfold::ext {

namespace {

void say(std::vector<std::string>* problems, std::string text)
{
    if (problems)
        problems->push_back(std::move(text));
}

std::optional<std::vector<std::uint8_t>> file_bytes(std::filesystem::path const& path, std::size_t max_size)
{
    std::error_code error;
    std::uintmax_t const size = std::filesystem::file_size(path, error);
    if (error || size > max_size)
        return std::nullopt;
    std::optional<std::string> const text = platform::read_file(path, max_size);
    if (!text)
        return std::nullopt;
    return std::vector<std::uint8_t>(text->begin(), text->end());
}

std::string letters_of(std::span<std::uint8_t const> sixteen)
{
    std::string id;
    id.reserve(sixteen.size() * 2);
    for (std::uint8_t const byte : sixteen) {
        id.push_back(static_cast<char>('a' + (byte >> 4)));
        id.push_back(static_cast<char>('a' + (byte & 0x0F)));
    }
    return id;
}

// --- Protocol buffers, as much as a .crx header needs ---------------------------------

struct Field {
    std::uint32_t number = 0;
    std::span<std::uint8_t const> bytes; // a length-delimited field's
};

std::optional<std::uint64_t> read_varint(std::span<std::uint8_t const>& in)
{
    std::uint64_t value = 0;
    for (int shift = 0; shift < 64; shift += 7) {
        if (in.empty())
            return std::nullopt;
        std::uint8_t const byte = in.front();
        in = in.subspan(1);
        value |= static_cast<std::uint64_t>(byte & 0x7F) << shift;
        if (!(byte & 0x80))
            return value;
    }
    return std::nullopt;
}

// The message's length-delimited fields in order; the other wire types are
// stepped over. Nullopt when the bytes end inside a field.
std::optional<std::vector<Field>> read_fields(std::span<std::uint8_t const> in)
{
    std::vector<Field> fields;
    while (!in.empty()) {
        std::optional<std::uint64_t> const tag = read_varint(in);
        if (!tag)
            return std::nullopt;
        switch (*tag & 7) {
        case 0:
            if (!read_varint(in))
                return std::nullopt;
            break;
        case 1:
            if (in.size() < 8)
                return std::nullopt;
            in = in.subspan(8);
            break;
        case 2: {
            std::optional<std::uint64_t> const length = read_varint(in);
            if (!length || *length > in.size())
                return std::nullopt;
            fields.push_back({ static_cast<std::uint32_t>(*tag >> 3), in.first(static_cast<std::size_t>(*length)) });
            in = in.subspan(static_cast<std::size_t>(*length));
            break;
        }
        case 5:
            if (in.size() < 4)
                return std::nullopt;
            in = in.subspan(4);
            break;
        default:
            return std::nullopt;
        }
    }
    return fields;
}

std::uint32_t little_endian_32(std::span<std::uint8_t const> bytes)
{
    return static_cast<std::uint32_t>(bytes[0]) | static_cast<std::uint32_t>(bytes[1]) << 8
        | static_cast<std::uint32_t>(bytes[2]) << 16 | static_cast<std::uint32_t>(bytes[3]) << 24;
}

}

std::optional<std::string> normalize_package_path(std::string_view path, bool literal)
{
    // A query or a fragment is the URL's, not the file's.
    if (std::size_t const cut = literal ? std::string_view::npos : path.find_first_of("?#"); cut != std::string_view::npos)
        path = path.substr(0, cut);
    std::vector<std::string_view> parts;
    while (!path.empty()) {
        std::size_t const slash = path.find_first_of("/\\");
        std::string_view const part = path.substr(0, slash);
        path = slash == std::string_view::npos ? std::string_view {} : path.substr(slash + 1);
        if (part.empty() || part == ".")
            continue;
        if (part == "..") {
            if (parts.empty())
                return std::nullopt;
            parts.pop_back();
            continue;
        }
        parts.push_back(part);
    }
    if (parts.empty())
        return std::nullopt;
    std::string out;
    for (std::string_view const part : parts) {
        if (!out.empty())
            out.push_back('/');
        out.append(part);
    }
    return out;
}

std::string id_from_public_key(std::span<std::uint8_t const> spki)
{
    crypto::Sha256::Digest const digest = crypto::Sha256::hash(spki);
    return letters_of(std::span<std::uint8_t const>(digest).first(16));
}

std::string id_from_manifest_key(std::string_view key)
{
    std::string packed;
    for (char const c : key) {
        if (c != ' ' && c != '\n' && c != '\r' && c != '\t')
            packed.push_back(c);
    }
    std::optional<std::vector<std::uint8_t>> const spki = base64_decode(packed);
    if (!spki || spki->empty())
        return {};
    return id_from_public_key(*spki);
}

std::string id_from_folder(std::string_view absolute_path)
{
    std::span<std::uint8_t const> const bytes(reinterpret_cast<std::uint8_t const*>(absolute_path.data()), absolute_path.size());
    return id_from_public_key(bytes);
}

std::optional<CrxHeader> parse_crx_header(std::span<std::uint8_t const> bytes)
{
    // "Cr24", the format's version, the header's length, the header.
    if (bytes.size() < 12 || bytes[0] != 'C' || bytes[1] != 'r' || bytes[2] != '2' || bytes[3] != '4')
        return std::nullopt;
    if (little_endian_32(bytes.subspan(4, 4)) != 3)
        return std::nullopt;
    std::uint32_t const header_size = little_endian_32(bytes.subspan(8, 4));
    if (header_size > bytes.size() - 12)
        return std::nullopt;
    std::optional<std::vector<Field>> const fields = read_fields(bytes.subspan(12, header_size));
    if (!fields)
        return std::nullopt;
    CrxHeader header;
    header.archive_offset = 12 + static_cast<std::size_t>(header_size);
    for (Field const& field : *fields) {
        if (field.number == 2 || field.number == 3) {
            std::optional<std::vector<Field>> const parts = read_fields(field.bytes);
            if (!parts)
                return std::nullopt;
            CrxHeader::Proof proof;
            proof.ecdsa = field.number == 3;
            for (Field const& part : *parts) {
                if (part.number == 1)
                    proof.public_key.assign(part.bytes.begin(), part.bytes.end());
                else if (part.number == 2)
                    proof.signature.assign(part.bytes.begin(), part.bytes.end());
            }
            header.proofs.push_back(std::move(proof));
        } else if (field.number == 10000) {
            header.signed_data.assign(field.bytes.begin(), field.bytes.end());
            std::optional<std::vector<Field>> const parts = read_fields(field.bytes);
            if (!parts)
                return std::nullopt;
            for (Field const& part : *parts) {
                if (part.number == 1)
                    header.crx_id.assign(part.bytes.begin(), part.bytes.end());
            }
        }
    }
    return header;
}

bool verify_crx(CrxHeader const& header, std::span<std::uint8_t const> bytes, std::string* id)
{
    if (header.crx_id.size() != 16 || header.proofs.empty() || header.archive_offset > bytes.size())
        return false;
    // What each key signs: a fixed label with its closing zero, the signed
    // data's length, the signed data, and the archive to its end.
    static constexpr char label[] = "CRX3 SignedData";
    std::vector<std::uint8_t> message(std::begin(label), std::end(label));
    std::uint32_t const length = static_cast<std::uint32_t>(header.signed_data.size());
    for (int shift = 0; shift < 32; shift += 8)
        message.push_back(static_cast<std::uint8_t>(length >> shift));
    message.insert(message.end(), header.signed_data.begin(), header.signed_data.end());
    std::span<std::uint8_t const> const archive = bytes.subspan(header.archive_offset);
    message.insert(message.end(), archive.begin(), archive.end());

    // An extension keeps the key it was first published with, and the
    // stores still hand out packages whose key is an RSA key of 1,024 bits:
    // such a key is taken here as both browsers take it, and none smaller.
    constexpr std::size_t smallest_rsa_bits = 1024;
    crypto::Sha256::Digest const message_digest = crypto::Sha256::hash(message);

    bool named_key_proved = false;
    for (CrxHeader::Proof const& proof : header.proofs) {
        std::optional<tls::PublicKey> const key = tls::parse_public_key(proof.public_key);
        if (!key)
            return false;
        if ((proof.ecdsa && key->kind != tls::PublicKey::Kind::Ec) || (!proof.ecdsa && key->kind != tls::PublicKey::Kind::Rsa))
            return false;
        if (proof.ecdsa) {
            tls::SignatureAlgorithm algorithm;
            algorithm.kind = tls::SignatureKind::Ecdsa;
            algorithm.hash = crypto::HashId::Sha256;
            if (!tls::verify_signature(*key, algorithm, message, proof.signature))
                return false;
        } else if (key->rsa.n.bit_length() < smallest_rsa_bits
            || !crypto::rsa_verify_pkcs1_v15_any(key->rsa, crypto::HashId::Sha256, message_digest, proof.signature)) {
            return false;
        }
        crypto::Sha256::Digest const digest = crypto::Sha256::hash(proof.public_key);
        if (std::equal(header.crx_id.begin(), header.crx_id.end(), digest.begin()))
            named_key_proved = true;
    }
    if (!named_key_proved)
        return false;
    if (id)
        *id = letters_of(header.crx_id);
    return true;
}

std::optional<Package> Package::open_archive(std::vector<std::uint8_t> bytes, std::string const& named,
    std::vector<std::string>* problems)
{
    Package package;
    package.m_container = Container::Xpi;
    if (bytes.size() >= 4 && bytes[0] == 'C' && bytes[1] == 'r' && bytes[2] == '2' && bytes[3] == '4') {
        package.m_container = Container::Crx;
        std::optional<CrxHeader> const header = parse_crx_header(bytes);
        if (!header) {
            say(problems, named + " is a .crx of a version this does not read");
            return std::nullopt;
        }
        if (verify_crx(*header, bytes, &package.m_carried_id)) {
            package.m_signature = Signature::Verified;
        } else {
            package.m_signature = Signature::Broken;
            say(problems, named + ": the signature in its header does not hold over its contents");
        }
    }
    package.m_archive = ZipArchive::open(std::move(bytes));
    if (!package.m_archive) {
        say(problems, named + " is not an archive this reads");
        return std::nullopt;
    }
    if (!package.m_archive->find("manifest.json")) {
        say(problems, named + " holds no manifest.json");
        return std::nullopt;
    }
    if (package.m_container == Container::Xpi) {
        // Signed, it is what its signer signed or it is not to be run; the
        // identity the signature names is the add-on's.
        XpiSignature const checked = check_xpi_signature(*package.m_archive);
        package.m_signature = checked.state;
        package.m_carried_id = checked.signer;
        if (checked.state == Signature::Broken)
            say(problems, named + ": " + checked.problem);
    }
    return package;
}

std::optional<Package> Package::open_path(std::string const& path, std::vector<std::string>* problems)
{
    std::error_code error;
    std::filesystem::path where(path);
    if (std::filesystem::is_regular_file(where, error) && where.filename() == "manifest.json")
        where = where.parent_path();
    if (std::filesystem::is_directory(where, error)) {
        if (!std::filesystem::is_regular_file(where / "manifest.json", error)) {
            say(problems, path + " holds no manifest.json");
            return std::nullopt;
        }
        Package package;
        package.m_container = Container::Folder;
        package.m_folder = std::filesystem::absolute(where, error).lexically_normal().string();
        return package;
    }
    std::optional<std::vector<std::uint8_t>> bytes = file_bytes(where, 512u << 20);
    if (!bytes) {
        say(problems, path + " could not be read");
        return std::nullopt;
    }
    return open_archive(std::move(*bytes), where.filename().string(), problems);
}

Package Package::elsewhere(Container container, Files files)
{
    Package package;
    package.m_container = container;
    package.m_files = std::move(files);
    return package;
}

std::optional<std::vector<std::uint8_t>> Package::read(std::string_view path, std::size_t max_size, bool literal) const
{
    std::optional<std::string> const plain = normalize_package_path(path, literal);
    if (!plain)
        return std::nullopt;
    if (m_files) {
        std::optional<std::vector<std::uint8_t>> bytes = m_files(*plain);
        return bytes && bytes->size() <= max_size ? std::move(bytes) : std::nullopt;
    }
    if (m_archive) {
        ZipEntry const* const entry = m_archive->find(*plain);
        if (!entry || entry->is_directory())
            return std::nullopt;
        return m_archive->read(*entry, max_size);
    }
    std::error_code error;
    std::filesystem::path const file = std::filesystem::path(m_folder) / *plain;
    // A link inside the folder may point out of it: the file read is the one
    // the path resolves to, and it has to lie under the folder.
    std::filesystem::path const real = std::filesystem::weakly_canonical(file, error);
    std::filesystem::path const root = std::filesystem::weakly_canonical(m_folder, error);
    if (error || !std::filesystem::is_regular_file(real, error))
        return std::nullopt;
    std::filesystem::path const relative = real.lexically_relative(root);
    if (relative.empty() || *relative.begin() == "..")
        return std::nullopt;
    return file_bytes(real, max_size);
}

std::optional<std::string> Package::read_text(std::string_view path, std::size_t max_size, bool literal) const
{
    std::optional<std::vector<std::uint8_t>> const bytes = read(path, max_size, literal);
    if (!bytes)
        return std::nullopt;
    return std::string(bytes->begin(), bytes->end());
}

bool Package::has(std::string_view path) const
{
    std::optional<std::string> const plain = normalize_package_path(path);
    if (!plain)
        return false;
    if (m_files)
        return m_files(*plain).has_value();
    if (m_archive) {
        ZipEntry const* const entry = m_archive->find(*plain);
        return entry && !entry->is_directory();
    }
    std::error_code error;
    return std::filesystem::is_regular_file(std::filesystem::path(m_folder) / *plain, error);
}

std::vector<std::string> Package::files() const
{
    std::vector<std::string> out;
    if (m_files)
        return out;
    if (m_archive) {
        for (ZipEntry const& entry : m_archive->entries()) {
            if (!entry.is_directory())
                out.push_back(entry.name);
        }
        return out;
    }
    std::error_code error;
    for (std::filesystem::recursive_directory_iterator it(m_folder, error), end; !error && it != end; it.increment(error)) {
        if (it->is_regular_file(error))
            out.push_back(it->path().lexically_relative(m_folder).generic_string());
    }
    return out;
}

}
