#include "media/Yuv.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <mutex>

namespace sashfold::media {

namespace {

// Y'CbCr to R'G'B' (ITU-R BT.601/709/2020, SMPTE 240M): with Kr and Kb the
// red and blue weights of luma and Kg = 1 - Kr - Kb,
//   R = Y + 2(1 - Kr) Cr
//   G = Y - 2 Kb (1 - Kb) / Kg Cb - 2 Kr (1 - Kr) / Kg Cr
//   B = Y + 2(1 - Kb) Cb
// with Y, Cb and Cr scaled from their range: studio luma runs 16-235 and
// the differences 16-240 about 128. Everything is in 16-bit fixed point
// and rounded once, at the end.
struct Coefficients {
    int y_offset;
    int y_scale;
    int cr_r;
    int cb_g;
    int cr_g;
    int cb_b;
    bool identity; // G, B, R planes: each scaled as luma is (H.273's 0)
};

Coefficients coefficients(YuvColour colour)
{
    double kr = 0.2126;
    double kb = 0.0722;
    switch (colour.matrix) {
    case YuvMatrix::Bt601: kr = 0.299, kb = 0.114; break;
    case YuvMatrix::Bt709: break;
    case YuvMatrix::Smpte240: kr = 0.212, kb = 0.087; break;
    case YuvMatrix::Bt2020: kr = 0.2627, kb = 0.0593; break;
    case YuvMatrix::Identity: break; // (4:2:0 has none: BT.709's numbers where a stream claims it)
    }
    double const kg = 1.0 - kr - kb;
    double const luma = colour.full_range ? 1.0 : 255.0 / 219.0;
    double const chroma = colour.full_range ? 1.0 : 255.0 / 224.0;
    auto const fixed = [](double value) { return static_cast<int>(std::lround(value * 65536.0)); };
    return Coefficients {
        colour.full_range ? 0 : 16,
        fixed(luma),
        fixed(2 * (1 - kr) * chroma),
        fixed(2 * kb * (1 - kb) / kg * chroma),
        fixed(2 * kr * (1 - kr) / kg * chroma),
        fixed(2 * (1 - kb) * chroma),
        colour.matrix == YuvMatrix::Identity,
    };
}

}

YuvColour vp9_colour(int color_space, bool color_range, int height)
{
    YuvColour colour;
    colour.full_range = color_range;
    switch (color_space) {
    case 1: // BT.601
    case 3: // SMPTE 170, BT.601's matrix
        colour.matrix = YuvMatrix::Bt601;
        break;
    case 2:
        colour.matrix = YuvMatrix::Bt709;
        break;
    case 4:
        colour.matrix = YuvMatrix::Smpte240;
        break;
    case 5:
        colour.matrix = YuvMatrix::Bt2020;
        break;
    case 7: // sRGB: the planes are G, B and R, full range
        colour.matrix = YuvMatrix::Identity;
        colour.full_range = true;
        break;
    default: // unknown or reserved: by the picture's size
        colour.matrix = height > 576 ? YuvMatrix::Bt709 : YuvMatrix::Bt601;
        break;
    }
    return colour;
}

YuvColour h264_colour(bool present, int matrix_coefficients, bool full_range, int height)
{
    YuvColour colour;
    colour.full_range = full_range;
    switch (present ? matrix_coefficients : 2) {
    case 0:
        colour.matrix = YuvMatrix::Identity;
        break;
    case 1:
        colour.matrix = YuvMatrix::Bt709;
        break;
    case 5:
    case 6:
        colour.matrix = YuvMatrix::Bt601;
        break;
    case 7:
        colour.matrix = YuvMatrix::Smpte240;
        break;
    case 9:
    case 10:
        colour.matrix = YuvMatrix::Bt2020;
        break;
    default: // unspecified or beyond: by the picture's size
        colour.matrix = height > 576 ? YuvMatrix::Bt709 : YuvMatrix::Bt601;
        break;
    }
    return colour;
}

namespace {

// One row: the pixels in pairs that share a chroma sample, in a loop the
// compiler vectorizes; an odd width's last pixel alone. The arithmetic is
// the same 16-bit fixed point whichever way it is compiled.
[[gnu::always_inline]] inline void convert_row(std::uint8_t const* luma, std::uint8_t const* chroma, std::uint8_t* out, std::size_t width,
    Coefficients const& k)
{
    auto const pixel = [&k](std::uint8_t* to, int y, int red, int green, int blue) {
        int const l = (y - k.y_offset) * k.y_scale + (1 << 15);
        to[0] = static_cast<std::uint8_t>(std::clamp((l + red) >> 16, 0, 255));
        to[1] = static_cast<std::uint8_t>(std::clamp((l + green) >> 16, 0, 255));
        to[2] = static_cast<std::uint8_t>(std::clamp((l + blue) >> 16, 0, 255));
        to[3] = 255;
    };
    std::size_t const pairs = width / 2;
    for (std::size_t i = 0; i < pairs; ++i) {
        int const cb = chroma[i * 2] - 128;
        int const cr = chroma[i * 2 + 1] - 128;
        int const red = k.cr_r * cr, green = -k.cb_g * cb - k.cr_g * cr, blue = k.cb_b * cb;
        pixel(out + i * 8, luma[i * 2], red, green, blue);
        pixel(out + i * 8 + 4, luma[i * 2 + 1], red, green, blue);
    }
    if (width & 1) {
        int const cb = chroma[pairs * 2] - 128;
        int const cr = chroma[pairs * 2 + 1] - 128;
        pixel(out + pairs * 8, luma[pairs * 2], k.cr_r * cr, -k.cb_g * cb - k.cr_g * cr, k.cb_b * cb);
    }
}

// An 8-bit 4:2:0 picture's two planes, whoever holds them.
struct Planes {
    std::uint8_t const* luma;
    std::uint8_t const* chroma;
    int width;
    int chroma_width;
};

// Rows first to end of the picture.
[[gnu::always_inline]] inline void convert(Planes const& picture, Coefficients const& k, std::uint8_t* rgba, int first, int end)
{
    auto const width = static_cast<std::size_t>(picture.width);
    std::size_t const chroma_row = static_cast<std::size_t>(picture.chroma_width) * 2;
    for (auto y = static_cast<std::size_t>(first); y < static_cast<std::size_t>(end); ++y)
        convert_row(picture.luma + y * width, picture.chroma + (y / 2) * chroma_row, rgba + y * width * 4, width, k);
}

#if (defined(__x86_64__) || defined(__i386__)) && (defined(__GNUC__) || defined(__clang__))
// The same loop with AVX2's eight-wide 32-bit multiplies, where the
// processor has them.
__attribute__((target("avx2"))) void convert_avx2(Planes const& picture, Coefficients const& k, std::uint8_t* rgba, int first, int end)
{
    convert(picture, k, rgba, first, end);
}
bool has_avx2()
{
    // Asked once, after the processor has been looked at (a static
    // initializer may run before libgcc's own does).
    static bool const yes = [] {
        __builtin_cpu_init();
        return __builtin_cpu_supports("avx2") != 0;
    }();
    return yes;
}
#endif

void convert_baseline(Planes const& picture, Coefficients const& k, std::uint8_t* rgba, int first, int end)
{
    convert(picture, k, rgba, first, end);
}

void convert_planes(Planes const& picture, Coefficients const& k, std::uint8_t* rgba, int first, int end)
{
#if (defined(__x86_64__) || defined(__i386__)) && (defined(__GNUC__) || defined(__clang__))
    if (has_avx2()) {
        convert_avx2(picture, k, rgba, first, end);
        return;
    }
#endif
    convert_baseline(picture, k, rgba, first, end);
}

// The 8x8 ordered dither's thresholds (the recursive index matrix
// M(2n) = [4M + 0, 4M + 2; 4M + 3, 4M + 1]), as fractions of a level in
// 16-bit fixed point: (index + 0.5) / 64.
struct DitherMatrix {
    std::array<std::array<int, 8>, 8> threshold {};
    constexpr DitherMatrix()
    {
        for (int y = 0; y < 8; ++y)
            for (int x = 0; x < 8; ++x) {
                int index = 0;
                for (int bit = 0; bit < 3; ++bit) {
                    int const xb = (x >> bit) & 1, yb = (y >> bit) & 1;
                    // Each level's 2x2 pattern: 0 top left, 2 top right, 3 bottom left, 1 bottom right.
                    int const quad = yb ? (xb ? 1 : 3) : (xb ? 2 : 0);
                    index += quad << (2 * (2 - bit));
                }
                threshold[static_cast<std::size_t>(y)][static_cast<std::size_t>(x)] = ((2 * index + 1) << 16) / 128;
            }
    }
};
constexpr DitherMatrix dither_matrix;

// Rows first to end of a planar picture: each sample at its depth taken
// to the 8-bit scale with 16 bits below it (64-bit arithmetic: 14-bit
// samples times the coefficients pass 31 bits), then rounded — or, deeper
// than 8 bits, dithered.
void convert_planar_rows(Nv12Picture const& picture, Coefficients const& k, std::uint8_t* rgba, int first, int end)
{
    Nv12Picture::Planar const& p = *picture.planar;
    int const dl = p.bit_depth_luma - 8, dc = p.bit_depth_chroma - 8;
    int const sx = p.chroma_format == 1 || p.chroma_format == 2 ? 1 : 0, sy = p.chroma_format == 1 || p.chroma_format == 4 ? 1 : 0;
    bool const dither = dl > 0 || dc > 0;
    bool const mono = p.chroma_format == 0;
    std::int64_t const y_offset = static_cast<std::int64_t>(k.y_offset) << dl;
    std::int64_t const c_offset = k.identity ? static_cast<std::int64_t>(k.y_offset) << dc : std::int64_t { 128 } << dc;
    auto const width = static_cast<std::size_t>(picture.width);
    auto const chroma_width = static_cast<std::size_t>(p.chroma_width);
    for (int y = first; y < end; ++y) {
        std::uint16_t const* luma = p.y.data() + static_cast<std::size_t>(y) * width;
        std::size_t const crow = static_cast<std::size_t>(y >> sy) * chroma_width;
        std::uint8_t* out = rgba + static_cast<std::size_t>(y) * width * 4;
        std::array<int, 8> const& thresholds = dither_matrix.threshold[static_cast<std::size_t>(y & 7)];
        for (std::size_t x = 0; x < width; ++x, out += 4) {
            std::int64_t const l = ((luma[x] - y_offset) * k.y_scale) >> dl;
            std::int64_t cb = 0, cr = 0;
            if (!mono) {
                cb = p.cb[crow + (x >> sx)] - c_offset;
                cr = p.cr[crow + (x >> sx)] - c_offset;
            }
            std::int64_t red, green, blue;
            if (k.identity) {
                // Y' is G, Cb is B, Cr is R, each on the luma's scale.
                green = l;
                blue = (cb * k.y_scale) >> dc;
                red = (cr * k.y_scale) >> dc;
            } else {
                red = l + ((k.cr_r * cr) >> dc);
                green = l - ((k.cb_g * cb + k.cr_g * cr) >> dc);
                blue = l + ((k.cb_b * cb) >> dc);
            }
            int const t = dither ? thresholds[x & 7] : 1 << 15;
            out[0] = static_cast<std::uint8_t>(std::clamp<std::int64_t>((red + t) >> 16, 0, 255));
            out[1] = static_cast<std::uint8_t>(std::clamp<std::int64_t>((green + t) >> 16, 0, 255));
            out[2] = static_cast<std::uint8_t>(std::clamp<std::int64_t>((blue + t) >> 16, 0, 255));
            out[3] = 255;
        }
    }
}

void convert_rows(Nv12Picture const& picture, Coefficients const& k, std::uint8_t* rgba, int first, int end)
{
    if (picture.planar) {
        convert_planar_rows(picture, k, rgba, first, end);
        return;
    }
    convert_planes(Planes { picture.luma.data(), picture.chroma.data(), picture.width, picture.chroma_width() }, k, rgba, first, end);
}

bool fits(Nv12Picture const& picture, std::span<std::uint8_t> rgba)
{
    auto const width = static_cast<std::size_t>(picture.width);
    auto const height = static_cast<std::size_t>(picture.height);
    if (picture.planar) {
        Nv12Picture::Planar const& p = *picture.planar;
        int const sx = p.chroma_format == 1 || p.chroma_format == 2 ? 1 : 0, sy = p.chroma_format == 1 || p.chroma_format == 4 ? 1 : 0;
        auto const chroma = static_cast<std::size_t>(p.chroma_width) * static_cast<std::size_t>(p.chroma_height);
        bool const chroma_fits = p.chroma_format == 0
            || (p.chroma_width >= (picture.width + (1 << sx) - 1) >> sx && p.chroma_height >= (picture.height + (1 << sy) - 1) >> sy && p.cb.size() >= chroma
                && p.cr.size() >= chroma);
        return rgba.size() >= width * height * 4 && p.y.size() >= width * height && chroma_fits && p.bit_depth_luma >= 8 && p.bit_depth_luma <= 16
            && p.bit_depth_chroma >= 8 && p.bit_depth_chroma <= 16;
    }
    std::size_t const chroma_row = static_cast<std::size_t>(picture.chroma_width()) * 2;
    return rgba.size() >= width * height * 4 && picture.luma.size() >= width * height
        && picture.chroma.size() >= chroma_row * static_cast<std::size_t>(picture.chroma_height());
}

}

void nv12_to_rgba(Nv12Picture const& picture, YuvColour colour, std::span<std::uint8_t> rgba)
{
    if (fits(picture, rgba))
        convert_rows(picture, coefficients(colour), rgba.data(), 0, picture.height);
}

std::shared_ptr<gpu::YuvPicture const> decoded_picture(Nv12Picture&& picture, YuvColour colour)
{
    if (picture.planar || picture.width <= 0 || picture.height <= 0)
        return nullptr;
    std::size_t const chroma_row = static_cast<std::size_t>(picture.chroma_width()) * 2;
    if (!picture.on_gpu
        && (picture.luma.size() < static_cast<std::size_t>(picture.width) * static_cast<std::size_t>(picture.height)
            || picture.chroma.size() < chroma_row * static_cast<std::size_t>(picture.chroma_height())))
        return nullptr;
    auto kept = std::make_shared<gpu::YuvPicture>();
    kept->width = picture.width;
    kept->height = picture.height;
    kept->chroma_width = picture.chroma_width();
    kept->chroma_height = picture.chroma_height();
    kept->luma = std::move(picture.luma);
    kept->chroma = std::move(picture.chroma);
    // Left on the GPU: the planes there, with what brings them here.
    kept->on_gpu = std::move(picture.on_gpu);
    kept->lease = std::move(picture.lease);
    kept->crop_x = picture.crop_x;
    kept->crop_y = picture.crop_y;
    kept->fetch = std::move(picture.fetch);
    set_colors(*kept, colour);
    return kept;
}

void set_colors(gpu::YuvPicture& picture, YuvColour colour)
{
    picture.matrix = static_cast<std::uint8_t>(colour.matrix);
    picture.full_range = colour.full_range;
    // The same numbers as the fixed-point conversion's, for samples and
    // colors counted from 0 to 1.
    Coefficients const k = coefficients(colour);
    auto const real = [](int fixed) { return static_cast<float>(fixed) / 65536.0f; };
    float const luma = real(k.y_scale);
    float const luma_from = -luma * static_cast<float>(k.y_offset) / 255.0f;
    float const half = 128.0f / 255.0f;
    float const cr_r = real(k.cr_r), cb_g = real(k.cb_g), cr_g = real(k.cr_g), cb_b = real(k.cb_b);
    float const rows[3][4] = {
        { luma, 0, cr_r, luma_from - cr_r * half },
        { luma, -cb_g, -cr_g, luma_from + (cb_g + cr_g) * half },
        { luma, cb_b, 0, luma_from - cb_b * half },
    };
    std::memcpy(picture.to_rgb, rows, sizeof rows);
    picture.convert = [k](gpu::YuvPicture const& from, std::span<std::uint8_t> rgba) {
        if (rgba.size() >= static_cast<std::size_t>(from.width) * static_cast<std::size_t>(from.height) * 4u)
            convert_planes(Planes { from.luma_bytes().data(), from.chroma_bytes().data(), from.width, from.chroma_width }, k, rgba.data(), 0, from.height);
    };
}

// What the caller and the helpers share: the picture of the moment, cut
// into bands taken in turn.
struct Nv12Converter::Shared {
    std::mutex mutex;
    std::condition_variable wake;
    std::condition_variable finished;
    std::uint64_t generation = 0;
    bool stop = false;
    int helpers_working = 0;
    Nv12Picture const* picture = nullptr;
    Coefficients k {};
    std::uint8_t* rgba = nullptr;
    int bands = 0;
    std::atomic<int> next_band { 0 };

    void take_bands()
    {
        for (;;) {
            int const band = next_band.fetch_add(1, std::memory_order_relaxed);
            if (band >= bands)
                return;
            int const height = picture->height;
            convert_rows(*picture, k, rgba, static_cast<int>(static_cast<long long>(height) * band / bands),
                static_cast<int>(static_cast<long long>(height) * (band + 1) / bands));
        }
    }
};

Nv12Converter::Nv12Converter(int threads)
    : m_shared(std::make_unique<Shared>())
{
    if (threads <= 0)
        threads = std::clamp(static_cast<int>(std::thread::hardware_concurrency()), 1, 4);
    for (int i = 1; i < threads; ++i)
        m_helpers.emplace_back([shared = m_shared.get()] {
            std::uint64_t seen = 0;
            for (;;) {
                {
                    std::unique_lock lock(shared->mutex);
                    shared->wake.wait(lock, [&] { return shared->stop || shared->generation != seen; });
                    if (shared->stop)
                        return;
                    seen = shared->generation;
                }
                shared->take_bands();
                {
                    std::lock_guard lock(shared->mutex);
                    --shared->helpers_working;
                }
                shared->finished.notify_all();
            }
        });
}

Nv12Converter::~Nv12Converter()
{
    {
        std::lock_guard lock(m_shared->mutex);
        m_shared->stop = true;
    }
    m_shared->wake.notify_all();
    for (std::thread& t : m_helpers)
        t.join();
}

void Nv12Converter::convert(Nv12Picture const& picture, YuvColour colour, std::span<std::uint8_t> rgba)
{
    if (!fits(picture, rgba))
        return;
    // Below a million pixels a picture is quicker done than handed out.
    if (m_helpers.empty() || static_cast<long long>(picture.width) * picture.height < 1'000'000) {
        convert_rows(picture, coefficients(colour), rgba.data(), 0, picture.height);
        return;
    }
    Shared& s = *m_shared;
    {
        std::lock_guard lock(s.mutex);
        s.picture = &picture;
        s.k = coefficients(colour);
        s.rgba = rgba.data();
        s.bands = static_cast<int>(m_helpers.size() + 1) * 4;
        s.next_band.store(0, std::memory_order_relaxed);
        s.helpers_working = static_cast<int>(m_helpers.size());
        ++s.generation;
    }
    s.wake.notify_all();
    s.take_bands();
    std::unique_lock lock(s.mutex);
    s.finished.wait(lock, [&] { return s.helpers_working == 0; });
}

}
