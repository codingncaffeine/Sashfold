#include "Test.h"

#include "crypto/Md5.h"
#include "media/Vp8.h"

#include <array>
#include <cstdint>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <string>
#include <vector>

// The VP8 decoder (media/Vp8.h) on a small stream of its own (two passes:
// hidden alternate references, four token partitions, a sharpness): every
// picture it shows the same as ffmpeg's decoding, which agrees with the
// reference decoder byte for byte. tests/vp9_conformance holds it to the
// WebM project's 62 VP8 test vectors where they are fetched.

namespace {

using namespace sashfold;

// ffmpeg -i tiny.ivf -f framemd5 -pix_fmt yuv420p: the MD5 of each shown
// picture's three planes.
constexpr std::array<char const*, 30> tiny_pictures {
    "8f10080dd2fe14b9ea373666b74df985",
    "42c7eebaa2c82ccac136470474c9ce1e",
    "17e5a10decfabb77a18f8df0ea36a0f6",
    "a048b4004f01a81aa985e09876c56960",
    "4f5a0e8e1f4c24b2c5f9d227d884531a",
    "bd596061ceda254a21b4e6902f55d297",
    "f3e393c89c9e358a8e055965340ca5a0",
    "c053e37e7abc5d70ece8da22f1f5da04",
    "239f4b0d7c683a69d351a58236fa9fa9",
    "b1cd6b8a6e63174b11dbe7cd06bae162",
    "972e6fe8c04c167a0ba8e71fdc184449",
    "11b527dbec2735df713a9ba5d8d2fd28",
    "9c64331ba1922a4c77d02ac342b60bd6",
    "35ad08b4e9f0081578bbffdd67a213aa",
    "167c22cf1c7f0b116bc560abc9c14d82",
    "7f84278d9a386a3aa57dcb295a46a8ac",
    "20ba1e601e6993891a86000c212b8bda",
    "4b33770b84eb877df7701fccf1aaa550",
    "cd9216a24b0a1f3c866377c9270e8b7d",
    "286160c2c2b0728b4ab025b1401c4013",
    "42ec72a7b22bc3219cb944e1ca19d80e",
    "ea2302b6377e19c69775e0fe1a7fe0a6",
    "3c2211ebe36e2d4799cb932ad0e86a1e",
    "6a4f2b4c788fa67587ea1e506073185e",
    "7fbfe2da33ee4371c1e19d4ef2589bb4",
    "98db543bb353683cb5eaedfa4885aebb",
    "2adee46b5519c6e2b8c819de5419c4e4",
    "15009eef31a98b8fc20a6a0eb35e7da4",
    "7980a24a656418571a97ac9fbf6c33c9",
    "e3f8c7ba500fb8b452b24f31be7f92a1",
};

std::vector<std::vector<std::uint8_t>> ivf_frames(std::vector<std::uint8_t> const& file)
{
    std::vector<std::vector<std::uint8_t>> frames;
    std::size_t at = 32;
    while (at + 12 <= file.size()) {
        std::size_t const size = file[at] | (file[at + 1] << 8) | (file[at + 2] << 16) | (static_cast<std::size_t>(file[at + 3]) << 24);
        at += 12;
        if (size > file.size() - at)
            break;
        frames.emplace_back(file.begin() + static_cast<std::ptrdiff_t>(at), file.begin() + static_cast<std::ptrdiff_t>(at + size));
        at += size;
    }
    return frames;
}

std::string md5_of(media::Nv12Picture const& picture)
{
    crypto::Md5 md5;
    md5.update(picture.luma);
    std::size_t const chroma = static_cast<std::size_t>(picture.chroma_width()) * static_cast<std::size_t>(picture.chroma_height());
    std::vector<std::uint8_t> plane(chroma);
    for (int c = 0; c < 2; ++c) {
        for (std::size_t i = 0; i < chroma; ++i)
            plane[i] = picture.chroma[2 * i + static_cast<std::size_t>(c)];
        md5.update(plane);
    }
    std::string hex;
    char buf[3];
    for (std::uint8_t b : md5.finish()) {
        std::snprintf(buf, sizeof buf, "%02x", b);
        hex += buf;
    }
    return hex;
}

std::vector<std::vector<std::uint8_t>> fixture()
{
    auto const path = std::filesystem::path(__FILE__).parent_path() / "fixtures" / "media" / "vp8" / "tiny.ivf";
    std::ifstream in(path, std::ios::binary);
    std::vector<std::uint8_t> const file { std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>() };
    return ivf_frames(file);
}

void test_frame_tags()
{
    std::vector<std::vector<std::uint8_t>> const frames = fixture();
    CHECK_EQ(frames.size(), 32u);
    auto const key = media::parse_vp8_frame_tag(frames[0]);
    CHECK(key && key->key_frame && key->width == 100 && key->height == 60 && key->version == 0);
    int hidden = 0;
    for (auto const& frame : frames) {
        auto const tag = media::parse_vp8_frame_tag(frame);
        CHECK(tag.has_value());
        hidden += tag && !tag->show_frame;
    }
    CHECK_EQ(hidden, 2);
    // A key frame without its start code, or too short to hold its size.
    std::vector<std::uint8_t> broken = frames[0];
    broken[3] = 0;
    CHECK(!media::parse_vp8_frame_tag(broken));
    CHECK(!media::parse_vp8_frame_tag(std::vector<std::uint8_t> { 0x10, 0x02, 0x00, 0x9d, 0x01 }));
}

void test_pictures_exact()
{
    media::Vp8Decoder decoder;
    std::size_t shown = 0;
    std::size_t exact = 0;
    for (auto const& frame : fixture()) {
        CHECK(decoder.decode(frame));
        if (!decoder.shown())
            continue;
        auto const picture = decoder.picture();
        exact += picture && shown < tiny_pictures.size() && md5_of(*picture) == tiny_pictures[shown];
        shown++;
    }
    CHECK_EQ(shown, tiny_pictures.size());
    CHECK_EQ(exact, tiny_pictures.size());
}

// Frames damaged at random: each decoded or refused, nothing out of bounds
// (the sanitizer lane watches), and the stream exact again after reset().
void test_damaged_frames()
{
    std::vector<std::vector<std::uint8_t>> const frames = fixture();
    media::Vp8Decoder decoder;
    std::uint32_t seed = 4242;
    auto const next = [&seed] {
        seed = seed * 1664525u + 1013904223u;
        return seed >> 8;
    };
    for (int round = 0; round < 60; ++round) {
        decoder.reset();
        for (auto const& frame : frames) {
            std::vector<std::uint8_t> damaged = frame;
            int const flips = static_cast<int>(next() % 6);
            for (int i = 0; i < flips && !damaged.empty(); ++i)
                damaged[next() % damaged.size()] ^= static_cast<std::uint8_t>(1u << (next() % 8));
            if (next() % 9 == 0)
                damaged.resize(next() % (damaged.size() + 1));
            if (decoder.decode(damaged) && decoder.shown())
                (void)decoder.picture();
        }
    }
    decoder.reset();
    std::size_t exact = 0;
    std::size_t shown = 0;
    for (auto const& frame : frames) {
        if (decoder.decode(frame) && decoder.shown()) {
            auto const picture = decoder.picture();
            exact += picture && shown < tiny_pictures.size() && md5_of(*picture) == tiny_pictures[shown];
            shown++;
        }
    }
    CHECK_EQ(exact, tiny_pictures.size());
    // An inter frame first: refused, nothing shown.
    media::Vp8Decoder fresh;
    CHECK(!fresh.decode(frames[1]));
    CHECK(!fresh.picture().has_value());
}

}

int main()
{
    test_frame_tags();
    test_pictures_exact();
    test_damaged_frames();
    return test::report("test_vp8");
}
