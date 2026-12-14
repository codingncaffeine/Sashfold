#pragma once

// DEFLATE decoding (RFC 1951) with the zlib (RFC 1950) and gzip (RFC 1952)
// containers — the decompression half of the web: Content-Encoding gzip and
// deflate now, PNG IDAT later. All three block types, integrity checks
// (Adler-32 / CRC-32 / ISIZE), and a hard output cap so hostile streams
// cannot balloon.

#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <vector>

namespace sashfold {

// Raw DEFLATE stream. nullopt on any malformed input or when the output
// would exceed `max_output`.
std::optional<std::vector<std::uint8_t>> inflate(std::vector<std::uint8_t> const& data,
    std::size_t max_output = 256u * 1024u * 1024u);

// zlib wrapper: header checks + Adler-32 verification.
std::optional<std::vector<std::uint8_t>> zlib_decompress(std::vector<std::uint8_t> const& data,
    std::size_t max_output = 256u * 1024u * 1024u);

// What a reader of damaged files makes of a zlib stream (PDF's
// FlateDecode, as every viewer reads it): the header is optional, the
// checksum unread, and a stream that breaks gives every byte decoded
// before the break. Never fails; empty is what nothing decoded to.
std::vector<std::uint8_t> zlib_decompress_lenient(std::vector<std::uint8_t> const& data,
    std::size_t max_output = 256u * 1024u * 1024u);

// gzip wrapper: header parse (flags honored), CRC-32 + ISIZE verification.
std::optional<std::vector<std::uint8_t>> gzip_decompress(std::vector<std::uint8_t> const& data,
    std::size_t max_output = 256u * 1024u * 1024u);

// What the first bytes of a gzip stream decode to, while the rest is still
// to come: every byte decoded whole from them, the checks at its end not
// made. nullopt when what has come is already malformed.
std::optional<std::vector<std::uint8_t>> gzip_decompress_prefix(std::vector<std::uint8_t> const& data,
    std::size_t max_output = 256u * 1024u * 1024u);

// The same three, a piece at a time, as the bytes come: each piece gives
// all that can be known of the output by then. What is kept is the block
// under way and the 32 KB a distance can reach back over.
class InflateStream {
public:
    enum class Format : std::uint8_t { Raw, Zlib, Gzip };
    explicit InflateStream(Format format)
        : m_format(format)
    {
    }
    // Adds to `out` what the bytes give; false when they are not of the
    // format, or go on past its end.
    bool feed(std::span<std::uint8_t const> bytes, std::vector<std::uint8_t>& out);
    // Whether all of it has come, its checks right.
    bool finished() const { return m_finished; }

private:
    bool read_header();

    Format m_format;
    std::vector<std::uint8_t> m_data; // from the block under way on
    std::size_t m_byte = 0; // where that block begins
    int m_bit = 0;
    std::vector<std::uint8_t> m_window; // what came of the data, as far back as it is needed
    std::size_t m_block_out = 0; // where the block's own begins in it
    std::size_t m_given = 0; // how much of it has been given out
    std::uint32_t m_crc = 0xFFFFFFFF;
    std::uint32_t m_adler_a = 1;
    std::uint32_t m_adler_b = 0;
    std::uint32_t m_total = 0;
    bool m_started = false; // the header has been read
    bool m_body_done = false;
    bool m_finished = false;
    bool m_failed = false;
};

// The CRC-32 of the bytes (the polynomial gzip, zip and PNG share): what a
// gzip member and a zip entry are checked against once they are unpacked.
std::uint32_t crc32_of(std::vector<std::uint8_t> const& data);

// The other direction, as far as this engine writes it: a zlib stream of
// one fixed-Huffman deflate block over the bytes — the PNG encoder's
// stream (defined beside it), which a test that needs a compressed
// wrapper, a WOFF, uses too.
std::vector<std::uint8_t> zlib_compress(std::vector<std::uint8_t> const& raw);

}
