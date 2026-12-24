#include "css/ColorSpaces.h"

#include "core/Ascii.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <numbers>
#include <string_view>
#include <vector>

// The conversions are css-color-4's sample code (§18), its matrices to full
// precision: every space goes through CIE XYZ (D65, or D50 for Lab, LCH and
// ProPhoto, adapted by Bradford), and OKLab through its own LMS.

namespace sashfold::css {

namespace {

using Vec = std::array<double, 3>;
using Mat = std::array<Vec, 3>;

Vec mul(Mat const& m, Vec const& v)
{
    return { m[0][0] * v[0] + m[0][1] * v[1] + m[0][2] * v[2], m[1][0] * v[0] + m[1][1] * v[1] + m[1][2] * v[2],
        m[2][0] * v[0] + m[2][1] * v[1] + m[2][2] * v[2] };
}

constexpr Mat linear_srgb_to_xyz { { { 0.41239079926595934, 0.357584339383878, 0.1804807884018343 },
    { 0.21263900587151027, 0.715168678767756, 0.07219231536073371 },
    { 0.01933081871559182, 0.11919477979462598, 0.9505321522496607 } } };
constexpr Mat xyz_to_linear_srgb { { { 3.2409699419045226, -1.537383177570094, -0.4986107602930034 },
    { -0.9692436362808796, 1.8759675015077202, 0.04155505740717559 },
    { 0.05563007969699366, -0.20397695888897652, 1.0569715142428786 } } };
constexpr Mat d50_to_d65 { { { 0.955473421488075, -0.02309845494876471, 0.06325924320057072 },
    { -0.0283697093338637, 1.0099953980813041, 0.021041441191917323 },
    { 0.012314014864481998, -0.020507649298898964, 1.330365926242124 } } };
constexpr Mat d65_to_d50 { { { 1.0479297925449969, 0.022946870601609652, -0.05019226628920524 },
    { 0.02962780877005599, 0.9904344267538799, -0.017073799063418826 },
    { -0.009243040646204504, 0.015055191490298152, 0.7518742814281371 } } };
constexpr Mat xyz_to_lms { { { 0.8190224379967030, 0.3619062600528904, -0.1288737815209879 },
    { 0.0329836539323885, 0.9292868615863434, 0.0361446663506424 },
    { 0.0481771893596242, 0.2642395317527308, 0.6335478284694309 } } };
constexpr Mat lms_to_oklab { { { 0.2104542683093140, 0.7936177747023054, -0.0040720430116193 },
    { 1.9779985324311684, -2.4285922420485799, 0.4505937096174110 },
    { 0.0259040424655478, 0.7827717124575296, -0.8086757549230774 } } };
constexpr Mat oklab_to_lms { { { 1.0000000000000000, 0.3963377773761749, 0.2158037573099136 },
    { 1.0000000000000000, -0.1055613458156586, -0.0638541728258133 },
    { 1.0000000000000000, -0.0894841775298119, -1.2914855480194092 } } };
constexpr Mat lms_to_xyz { { { 1.2268798758459243, -0.5578149944602171, 0.2813910456659647 },
    { -0.0405757452148008, 1.1122868032803170, -0.0717110580655164 },
    { -0.0763729366746601, -0.4214933324022432, 1.5869240198367816 } } };
constexpr Mat linear_p3_to_xyz { { { 0.4865709486482162, 0.26566769316909306, 0.1982172852343625 },
    { 0.2289745640697488, 0.6917385218365064, 0.079286914093745 }, { 0.0, 0.04511338185890264, 1.043944368900976 } } };
constexpr Mat xyz_to_linear_p3 { { { 2.493496911941425, -0.9313836179191239, -0.40271078445071684 },
    { -0.8294889695615747, 1.7626640603183463, 0.023624685841943577 },
    { 0.03584583024378447, -0.07617238926804182, 0.9568845240076872 } } };
constexpr Mat linear_a98_to_xyz { { { 0.5766690429101305, 0.1855582379065463, 0.1882286462349947 },
    { 0.29734497525053605, 0.6273635662554661, 0.07529145849399788 },
    { 0.02703136138641234, 0.07068885253582723, 0.9913375368376388 } } };
constexpr Mat xyz_to_linear_a98 { { { 2.0415879038107465, -0.5650069742788596, -0.34473135077832956 },
    { -0.9692436362808795, 1.8759675015077202, 0.04155505740717557 },
    { 0.013444280632031142, -0.11836239223101838, 1.0151749943912054 } } };
constexpr Mat linear_prophoto_to_xyz_d50 { { { 0.7977666449006423, 0.13518129740053308, 0.0313477341283922 },
    { 0.2880748288194013, 0.711835234241873, 0.00008993693872564 }, { 0.0, 0.0, 0.8251046025104602 } } };
constexpr Mat xyz_d50_to_linear_prophoto { { { 1.3457868816471583, -0.25557208737979464, -0.05110186497554526 },
    { -0.5446307051249019, 1.5082477428451468, 0.02052744743642139 }, { 0.0, 0.0, 1.2119675456389452 } } };
constexpr Mat linear_rec2020_to_xyz { { { 0.6369580483012914, 0.14461690358620832, 0.1688809751641721 },
    { 0.2627002120112671, 0.6779980715188708, 0.05930171646986196 }, { 0.0, 0.028072693049087428, 1.060985057710791 } } };
constexpr Mat xyz_to_linear_rec2020 { { { 1.7166511879712674, -0.35567078377639233, -0.25336628137365974 },
    { -0.6666843518324892, 1.6164812366349395, 0.01576854581391113 },
    { 0.017639857445310783, -0.042770613257808524, 0.9421031212354738 } } };

double srgb_to_linear(double c)
{
    double const magnitude = std::fabs(c);
    if (magnitude <= 0.04045)
        return c / 12.92;
    return std::copysign(std::pow((magnitude + 0.055) / 1.055, 2.4), c);
}

double linear_to_srgb(double c)
{
    double const magnitude = std::fabs(c);
    if (magnitude <= 0.0031308)
        return c * 12.92;
    return std::copysign(1.055 * std::pow(magnitude, 1.0 / 2.4) - 0.055, c);
}

Vec map(Vec v, double (*f)(double))
{
    return { f(v[0]), f(v[1]), f(v[2]) };
}

double a98_to_linear(double c) { return std::copysign(std::pow(std::fabs(c), 563.0 / 256.0), c); }
double linear_to_a98(double c) { return std::copysign(std::pow(std::fabs(c), 256.0 / 563.0), c); }

double prophoto_to_linear(double c)
{
    double const magnitude = std::fabs(c);
    if (magnitude <= 16.0 / 512.0)
        return c / 16.0;
    return std::copysign(std::pow(magnitude, 1.8), c);
}

double linear_to_prophoto(double c)
{
    double const magnitude = std::fabs(c);
    if (magnitude >= 1.0 / 512.0)
        return std::copysign(std::pow(magnitude, 1.0 / 1.8), c);
    return 16.0 * c;
}

constexpr double rec2020_alpha = 1.09929682680944;
constexpr double rec2020_beta = 0.018053968510807;

double rec2020_to_linear(double c)
{
    double const magnitude = std::fabs(c);
    if (magnitude < rec2020_beta * 4.5)
        return c / 4.5;
    return std::copysign(std::pow((magnitude + rec2020_alpha - 1.0) / rec2020_alpha, 1.0 / 0.45), c);
}

double linear_to_rec2020(double c)
{
    double const magnitude = std::fabs(c);
    if (magnitude > rec2020_beta)
        return std::copysign(rec2020_alpha * std::pow(magnitude, 0.45) - (rec2020_alpha - 1.0), c);
    return 4.5 * c;
}

constexpr Vec d50_white { 0.3457 / 0.3585, 1.0, (1.0 - 0.3457 - 0.3585) / 0.3585 };
constexpr double lab_kappa = 24389.0 / 27.0;
constexpr double lab_epsilon = 216.0 / 24389.0;

Vec lab_to_xyz_d50(Vec lab)
{
    double const f1 = (lab[0] + 16.0) / 116.0;
    double const f0 = lab[1] / 500.0 + f1;
    double const f2 = f1 - lab[2] / 200.0;
    double const x = f0 * f0 * f0 > lab_epsilon ? f0 * f0 * f0 : (116.0 * f0 - 16.0) / lab_kappa;
    double const y = lab[0] > lab_kappa * lab_epsilon ? f1 * f1 * f1 : lab[0] / lab_kappa;
    double const z = f2 * f2 * f2 > lab_epsilon ? f2 * f2 * f2 : (116.0 * f2 - 16.0) / lab_kappa;
    return { x * d50_white[0], y * d50_white[1], z * d50_white[2] };
}

Vec xyz_d50_to_lab(Vec xyz)
{
    Vec f;
    for (int i = 0; i < 3; ++i) {
        double const v = xyz[i] / d50_white[i];
        f[i] = v > lab_epsilon ? std::cbrt(v) : (lab_kappa * v + 16.0) / 116.0;
    }
    return { 116.0 * f[1] - 16.0, 500.0 * (f[0] - f[1]), 200.0 * (f[1] - f[2]) };
}

Vec oklab_to_xyz(Vec lab)
{
    Vec lms = mul(oklab_to_lms, lab);
    for (double& v : lms)
        v = v * v * v;
    return mul(lms_to_xyz, lms);
}

Vec xyz_to_oklab(Vec xyz)
{
    Vec lms = mul(xyz_to_lms, xyz);
    for (double& v : lms)
        v = std::cbrt(v);
    return mul(lms_to_oklab, lms);
}

constexpr double degrees = 180.0 / std::numbers::pi;

Vec polar_to_rect(Vec lch)
{
    double const hue = lch[2] / degrees;
    return { lch[0], lch[1] * std::cos(hue), lch[1] * std::sin(hue) };
}

// Achromatic colors have no hue (powerless, css-color-4 §4.4): reported as
// NaN so interpolation can take the other side's.
Vec rect_to_polar(Vec lab, double achromatic)
{
    double const chroma = std::hypot(lab[1], lab[2]);
    double hue = std::atan2(lab[2], lab[1]) * degrees;
    if (hue < 0)
        hue += 360.0;
    if (chroma <= achromatic)
        hue = std::nan("");
    return { lab[0], chroma, hue };
}

Vec hsl_to_srgb(double hue, double saturation, double lightness)
{
    hue = std::fmod(hue, 360.0);
    if (hue < 0)
        hue += 360.0;
    auto const channel = [&](double n) {
        double const k = std::fmod(n + hue / 30.0, 12.0);
        double const a = saturation * std::min(lightness, 1.0 - lightness);
        return lightness - a * std::max(-1.0, std::min({ k - 3.0, 9.0 - k, 1.0 }));
    };
    return { channel(0), channel(8), channel(4) };
}

Vec srgb_to_hsl(Vec rgb)
{
    double const max = std::max({ rgb[0], rgb[1], rgb[2] });
    double const min = std::min({ rgb[0], rgb[1], rgb[2] });
    double hue = std::nan("");
    double saturation = 0;
    double const lightness = (min + max) / 2.0;
    double const d = max - min;
    if (d != 0) {
        saturation = (lightness == 0 || lightness == 1) ? 0 : (max - lightness) / std::min(lightness, 1.0 - lightness);
        if (max == rgb[0])
            hue = (rgb[1] - rgb[2]) / d + (rgb[1] < rgb[2] ? 6 : 0);
        else if (max == rgb[1])
            hue = (rgb[2] - rgb[0]) / d + 2;
        else
            hue = (rgb[0] - rgb[1]) / d + 4;
        hue *= 60;
    }
    if (saturation < 0) {
        hue = std::isnan(hue) ? hue : std::fmod(hue + 180.0, 360.0);
        saturation = -saturation;
    }
    return { hue, saturation, lightness };
}

Vec hwb_to_srgb(double hue, double white, double black)
{
    if (white + black >= 1.0) {
        double const gray = white / (white + black);
        return { gray, gray, gray };
    }
    Vec rgb = hsl_to_srgb(hue, 1.0, 0.5);
    for (double& v : rgb)
        v = v * (1.0 - white - black) + white;
    return rgb;
}

Vec srgb_to_hwb(Vec rgb)
{
    Vec const hsl = srgb_to_hsl(rgb);
    double const white = std::min({ rgb[0], rgb[1], rgb[2] });
    double const black = 1.0 - std::max({ rgb[0], rgb[1], rgb[2] });
    double hue = hsl[0];
    if (white + black >= 1.0 - 1e-9)
        hue = std::nan("");
    return { hue, white, black };
}

// The color spaces a color can be written or mixed in.
enum class Space {
    Srgb,
    SrgbLinear,
    DisplayP3,
    A98Rgb,
    ProphotoRgb,
    Rec2020,
    XyzD50,
    XyzD65,
    Lab,
    Lch,
    Oklab,
    Oklch,
    Hsl,
    Hwb,
};

std::optional<Space> space_named(std::string_view name, bool predefined_only)
{
    struct Entry {
        std::string_view name;
        Space space;
        bool predefined;
    };
    static constexpr Entry entries[] = { { "srgb", Space::Srgb, true }, { "srgb-linear", Space::SrgbLinear, true },
        { "display-p3", Space::DisplayP3, true }, { "a98-rgb", Space::A98Rgb, true },
        { "prophoto-rgb", Space::ProphotoRgb, true }, { "rec2020", Space::Rec2020, true },
        { "xyz", Space::XyzD65, true }, { "xyz-d65", Space::XyzD65, true }, { "xyz-d50", Space::XyzD50, true },
        { "lab", Space::Lab, false }, { "lch", Space::Lch, false }, { "oklab", Space::Oklab, false },
        { "oklch", Space::Oklch, false }, { "hsl", Space::Hsl, false }, { "hwb", Space::Hwb, false } };
    for (Entry const& entry : entries) {
        if (ascii_ci_equals(name, entry.name) && (entry.predefined || !predefined_only))
            return entry.space;
    }
    return std::nullopt;
}

bool is_polar(Space space)
{
    return space == Space::Lch || space == Space::Oklch || space == Space::Hsl || space == Space::Hwb;
}

// Which of a polar space's components is the hue.
int hue_index(Space space)
{
    return space == Space::Hsl || space == Space::Hwb ? 0 : 2;
}

// sRGB-encoded components to XYZ D65, and back, through every space.
Vec to_xyz(Space space, Vec c)
{
    switch (space) {
    case Space::Srgb: return mul(linear_srgb_to_xyz, map(c, srgb_to_linear));
    case Space::SrgbLinear: return mul(linear_srgb_to_xyz, c);
    case Space::DisplayP3: return mul(linear_p3_to_xyz, map(c, srgb_to_linear));
    case Space::A98Rgb: return mul(linear_a98_to_xyz, map(c, a98_to_linear));
    case Space::ProphotoRgb: return mul(d50_to_d65, mul(linear_prophoto_to_xyz_d50, map(c, prophoto_to_linear)));
    case Space::Rec2020: return mul(linear_rec2020_to_xyz, map(c, rec2020_to_linear));
    case Space::XyzD50: return mul(d50_to_d65, c);
    case Space::XyzD65: return c;
    case Space::Lab: return mul(d50_to_d65, lab_to_xyz_d50(c));
    case Space::Lch: return mul(d50_to_d65, lab_to_xyz_d50(polar_to_rect({ c[0], c[1], std::isnan(c[2]) ? 0 : c[2] })));
    case Space::Oklab: return oklab_to_xyz(c);
    case Space::Oklch: return oklab_to_xyz(polar_to_rect({ c[0], c[1], std::isnan(c[2]) ? 0 : c[2] }));
    case Space::Hsl: return to_xyz(Space::Srgb, hsl_to_srgb(std::isnan(c[0]) ? 0 : c[0], c[1], c[2]));
    case Space::Hwb: return to_xyz(Space::Srgb, hwb_to_srgb(std::isnan(c[0]) ? 0 : c[0], c[1], c[2]));
    }
    return c;
}

Vec from_xyz(Space space, Vec xyz)
{
    switch (space) {
    case Space::Srgb: return map(mul(xyz_to_linear_srgb, xyz), linear_to_srgb);
    case Space::SrgbLinear: return mul(xyz_to_linear_srgb, xyz);
    case Space::DisplayP3: return map(mul(xyz_to_linear_p3, xyz), linear_to_srgb);
    case Space::A98Rgb: return map(mul(xyz_to_linear_a98, xyz), linear_to_a98);
    case Space::ProphotoRgb: return map(mul(xyz_d50_to_linear_prophoto, mul(d65_to_d50, xyz)), linear_to_prophoto);
    case Space::Rec2020: return map(mul(xyz_to_linear_rec2020, xyz), linear_to_rec2020);
    case Space::XyzD50: return mul(d65_to_d50, xyz);
    case Space::XyzD65: return xyz;
    case Space::Lab: return xyz_d50_to_lab(mul(d65_to_d50, xyz));
    case Space::Lch: return rect_to_polar(xyz_d50_to_lab(mul(d65_to_d50, xyz)), 0.0015);
    case Space::Oklab: return xyz_to_oklab(xyz);
    case Space::Oklch: return rect_to_polar(xyz_to_oklab(xyz), 0.000004);
    case Space::Hsl: return srgb_to_hsl(from_xyz(Space::Srgb, xyz));
    case Space::Hwb: return srgb_to_hwb(from_xyz(Space::Srgb, xyz));
    }
    return xyz;
}

Vec to_srgb(Space space, Vec c)
{
    if (space == Space::Srgb)
        return c;
    if (space == Space::Hsl)
        return hsl_to_srgb(std::isnan(c[0]) ? 0 : c[0], c[1], c[2]);
    if (space == Space::Hwb)
        return hwb_to_srgb(std::isnan(c[0]) ? 0 : c[0], c[1], c[2]);
    return from_xyz(Space::Srgb, to_xyz(space, c));
}

Vec from_srgb(Space space, Vec rgb)
{
    if (space == Space::Srgb)
        return rgb;
    if (space == Space::Hsl)
        return srgb_to_hsl(rgb);
    if (space == Space::Hwb)
        return srgb_to_hwb(rgb);
    return from_xyz(space, to_xyz(Space::Srgb, rgb));
}

bool in_srgb_gamut(Vec rgb)
{
    constexpr double tolerance = 0.000075;
    for (double const v : rgb) {
        if (v < -tolerance || v > 1.0 + tolerance)
            return false;
    }
    return true;
}

Vec clip(Vec rgb)
{
    return { std::clamp(rgb[0], 0.0, 1.0), std::clamp(rgb[1], 0.0, 1.0), std::clamp(rgb[2], 0.0, 1.0) };
}

double delta_eok(Vec a_rgb, Vec b_rgb)
{
    Vec const a = from_srgb(Space::Oklab, a_rgb);
    Vec const b = from_srgb(Space::Oklab, b_rgb);
    return std::sqrt((a[0] - b[0]) * (a[0] - b[0]) + (a[1] - b[1]) * (a[1] - b[1]) + (a[2] - b[2]) * (a[2] - b[2]));
}

// css-color-4 §13.2: a color outside sRGB loses chroma in OKLCH, lightness
// and hue kept, until clipping what is left moves it less than a just
// noticeable difference.
Vec gamut_map(Vec rgb)
{
    if (in_srgb_gamut(rgb))
        return clip(rgb);
    Vec origin = from_srgb(Space::Oklch, rgb);
    if (origin[0] >= 1.0)
        return { 1, 1, 1 };
    if (origin[0] <= 0.0)
        return { 0, 0, 0 };
    if (std::isnan(origin[2]))
        origin[2] = 0;
    constexpr double jnd = 0.02;
    constexpr double epsilon = 0.0001;
    double min = 0;
    double max = origin[1];
    bool min_in_gamut = true;
    Vec current = origin;
    Vec clipped = clip(to_srgb(Space::Oklch, current));
    if (delta_eok(clipped, to_srgb(Space::Oklch, current)) < jnd)
        return clipped;
    while (max - min > epsilon) {
        double const chroma = (min + max) / 2.0;
        current[1] = chroma;
        Vec const rgb_current = to_srgb(Space::Oklch, current);
        if (min_in_gamut && in_srgb_gamut(rgb_current)) {
            min = chroma;
            continue;
        }
        clipped = clip(rgb_current);
        double const e = delta_eok(clipped, rgb_current);
        if (e < jnd) {
            if (jnd - e < epsilon)
                return clipped;
            min_in_gamut = false;
            min = chroma;
        } else {
            max = chroma;
        }
    }
    return clipped;
}

// --- Parsing --------------------------------------------------------------------

std::vector<ComponentValue const*> significant(std::vector<ComponentValue> const& values)
{
    std::vector<ComponentValue const*> out;
    for (ComponentValue const& value : values) {
        if (!value.is_token(Token::Type::Whitespace))
            out.push_back(&value);
    }
    return out;
}

bool is_none(ComponentValue const* value)
{
    return value->is_token(Token::Type::Ident) && ascii_ci_equals(value->token().value, "none");
}

// A hue: an angle, or a number of degrees.
std::optional<double> hue_of(ComponentValue const* value)
{
    if (!value->is_token())
        return std::nullopt;
    Token const& token = value->token();
    if (token.type == Token::Type::Number)
        return token.numeric_value;
    if (token.type != Token::Type::Dimension)
        return std::nullopt;
    if (ascii_ci_equals(token.unit, "deg"))
        return token.numeric_value;
    if (ascii_ci_equals(token.unit, "grad"))
        return token.numeric_value * 0.9;
    if (ascii_ci_equals(token.unit, "rad"))
        return token.numeric_value * degrees;
    if (ascii_ci_equals(token.unit, "turn"))
        return token.numeric_value * 360.0;
    return std::nullopt;
}

// A number, or a percentage of `hundred`.
std::optional<double> number_of(ComponentValue const* value, double hundred)
{
    if (!value->is_token())
        return std::nullopt;
    Token const& token = value->token();
    if (token.type == Token::Type::Number)
        return token.numeric_value;
    if (token.type == Token::Type::Percentage)
        return token.numeric_value / 100.0 * hundred;
    return std::nullopt;
}

// Three channels and an optional alpha, modern syntax only: `a b c` or
// `a b c / alpha`. Each slot holds its value or `none` (NaN).
struct Channels {
    std::array<ComponentValue const*, 3> values {};
    ComponentValue const* alpha = nullptr;
};

std::optional<Channels> split_channels(std::vector<ComponentValue const*> const& items)
{
    Channels out;
    if (items.size() == 3) {
        std::copy(items.begin(), items.end(), out.values.begin());
        return out;
    }
    if (items.size() == 5 && items[3]->is_token(Token::Type::Delim) && items[3]->token().delim == U'/') {
        std::copy(items.begin(), items.begin() + 3, out.values.begin());
        out.alpha = items[4];
        return out;
    }
    return std::nullopt;
}

std::optional<double> alpha_of(ComponentValue const* value)
{
    if (!value)
        return 1.0;
    if (is_none(value))
        return 0.0;
    std::optional<double> const alpha = number_of(value, 1.0);
    if (!alpha)
        return std::nullopt;
    return std::clamp(*alpha, 0.0, 1.0);
}

// A channel: `none` reads 0 (NaN for a hue, which is powerless).
std::optional<double> channel(ComponentValue const* value, double hundred, bool hue)
{
    if (is_none(value))
        return hue ? std::nan("") : 0.0;
    if (hue)
        return hue_of(value);
    return number_of(value, hundred);
}

ColorF from_space(Space space, Vec c, double alpha)
{
    Vec const rgb = to_srgb(space, c);
    return ColorF { rgb[0], rgb[1], rgb[2], alpha };
}

// `bytes`: rgb()'s channels, numbers up to 255.
std::optional<ColorF> parse_space_function(Space space, std::vector<ComponentValue const*> const& items, bool bytes = false)
{
    std::optional<Channels> const channels = split_channels(items);
    if (!channels)
        return std::nullopt;
    std::optional<double> const alpha = alpha_of(channels->alpha);
    if (!alpha)
        return std::nullopt;
    // The percentage reference ranges of css-color-4 §8-9.
    double hundred[3] = { 1, 1, 1 };
    bool hue[3] = { false, false, false };
    switch (space) {
    case Space::Lab: hundred[0] = 100; hundred[1] = 125; hundred[2] = 125; break;
    case Space::Lch: hundred[0] = 100; hundred[1] = 150; hue[2] = true; break;
    case Space::Oklab: hundred[1] = 0.4; hundred[2] = 0.4; break;
    case Space::Oklch: hundred[1] = 0.4; hue[2] = true; break;
    case Space::Hsl:
    case Space::Hwb: hue[0] = true; hundred[1] = 1; hundred[2] = 1; break;
    case Space::Srgb:
        if (bytes)
            hundred[0] = hundred[1] = hundred[2] = 255;
        break;
    default: break;
    }
    Vec c {};
    for (int i = 0; i < 3; ++i) {
        std::optional<double> const value = channel(channels->values[static_cast<std::size_t>(i)], hundred[i], hue[i]);
        if (!value)
            return std::nullopt;
        c[static_cast<std::size_t>(i)] = *value;
    }
    switch (space) {
    case Space::Lab:
        c[0] = std::clamp(c[0], 0.0, 100.0);
        break;
    case Space::Lch:
        c[0] = std::clamp(c[0], 0.0, 100.0);
        c[1] = std::max(c[1], 0.0);
        break;
    case Space::Oklab:
        c[0] = std::clamp(c[0], 0.0, 1.0);
        break;
    case Space::Oklch:
        c[0] = std::clamp(c[0], 0.0, 1.0);
        c[1] = std::max(c[1], 0.0);
        break;
    case Space::Srgb:
        if (bytes)
            c = { c[0] / 255.0, c[1] / 255.0, c[2] / 255.0 };
        break;
    case Space::Hsl:
    case Space::Hwb: {
        // A bare number is a percentage here (css-color-4 §7, §8).
        for (std::size_t i = 1; i < 3; ++i) {
            ComponentValue const* const value = channels->values[i];
            if (!is_none(value) && value->token().type == Token::Type::Number)
                c[i] /= 100.0;
        }
        break;
    }
    default:
        break;
    }
    return from_space(space, c, *alpha);
}

// color( <space> c1 c2 c3 [/ alpha] ).
std::optional<ColorF> parse_color_of_space(std::vector<ComponentValue const*> const& items)
{
    if (items.empty() || !items[0]->is_token(Token::Type::Ident))
        return std::nullopt;
    std::optional<Space> const space = space_named(items[0]->token().value, true);
    if (!space)
        return std::nullopt;
    return parse_space_function(*space, std::vector<ComponentValue const*>(items.begin() + 1, items.end()));
}

enum class HueMethod { Shorter, Longer, Increasing, Decreasing };

// The two hues adjusted for the method (css-color-4 §12.4).
void fix_hues(double& a, double& b, HueMethod method)
{
    if (std::isnan(a) && std::isnan(b)) {
        a = b = 0;
        return;
    }
    if (std::isnan(a))
        a = b;
    if (std::isnan(b))
        b = a;
    a = std::fmod(a, 360.0);
    if (a < 0)
        a += 360.0;
    b = std::fmod(b, 360.0);
    if (b < 0)
        b += 360.0;
    double const d = b - a;
    switch (method) {
    case HueMethod::Shorter:
        if (d > 180)
            a += 360;
        else if (d < -180)
            b += 360;
        break;
    case HueMethod::Longer:
        if (d > 0 && d < 180)
            a += 360;
        else if (d > -180 && d <= 0)
            b += 360;
        break;
    case HueMethod::Increasing:
        if (d < 0)
            b += 360;
        break;
    case HueMethod::Decreasing:
        if (d > 0)
            a += 360;
        break;
    }
}

// color-mix( in <space> [<hue> hue]?, <color> <pct>?, <color> <pct>? )
// (css-color-5 §2), premultiplied, the hue not.
std::optional<ColorF> parse_color_mix(std::vector<ComponentValue const*> const& items,
    std::function<std::optional<ColorF>(ComponentValue const&)> const& nested)
{
    // Split at the commas.
    std::vector<std::vector<ComponentValue const*>> parts(1);
    for (ComponentValue const* item : items) {
        if (item->is_token(Token::Type::Comma))
            parts.emplace_back();
        else
            parts.back().push_back(item);
    }
    if (parts.size() != 3)
        return std::nullopt;
    std::vector<ComponentValue const*> const& method = parts[0];
    if (method.size() < 2 || !method[0]->is_token(Token::Type::Ident) || !ascii_ci_equals(method[0]->token().value, "in")
        || !method[1]->is_token(Token::Type::Ident))
        return std::nullopt;
    std::optional<Space> const space = space_named(method[1]->token().value, false);
    if (!space)
        return std::nullopt;
    HueMethod hue_method = HueMethod::Shorter;
    if (method.size() == 4) {
        if (!is_polar(*space) || !method[2]->is_token(Token::Type::Ident) || !method[3]->is_token(Token::Type::Ident)
            || !ascii_ci_equals(method[3]->token().value, "hue"))
            return std::nullopt;
        std::string_view const word = method[2]->token().value;
        if (ascii_ci_equals(word, "shorter"))
            hue_method = HueMethod::Shorter;
        else if (ascii_ci_equals(word, "longer"))
            hue_method = HueMethod::Longer;
        else if (ascii_ci_equals(word, "increasing"))
            hue_method = HueMethod::Increasing;
        else if (ascii_ci_equals(word, "decreasing"))
            hue_method = HueMethod::Decreasing;
        else
            return std::nullopt;
    } else if (method.size() != 2) {
        return std::nullopt;
    }
    struct Side {
        ColorF color;
        std::optional<double> percentage;
    };
    Side sides[2];
    for (std::size_t i = 0; i < 2; ++i) {
        std::vector<ComponentValue const*> const& part = parts[i + 1];
        std::optional<ColorF> color;
        std::optional<double> percentage;
        for (ComponentValue const* item : part) {
            if (item->is_token(Token::Type::Percentage) && !percentage) {
                percentage = item->token().numeric_value;
                if (*percentage < 0 || *percentage > 100)
                    return std::nullopt;
                continue;
            }
            if (color)
                return std::nullopt;
            color = nested(*item);
            if (!color)
                return std::nullopt;
        }
        if (!color)
            return std::nullopt;
        sides[i] = { *color, percentage };
    }
    double p1 = 0;
    double p2 = 0;
    if (!sides[0].percentage && !sides[1].percentage) {
        p1 = p2 = 50;
    } else if (!sides[1].percentage) {
        p1 = *sides[0].percentage;
        p2 = 100 - p1;
    } else if (!sides[0].percentage) {
        p2 = *sides[1].percentage;
        p1 = 100 - p2;
    } else {
        p1 = *sides[0].percentage;
        p2 = *sides[1].percentage;
    }
    double const sum = p1 + p2;
    if (sum <= 0)
        return std::nullopt;
    double const alpha_multiplier = sum < 100 ? sum / 100.0 : 1.0;
    p1 /= sum;
    p2 /= sum;
    Vec a = from_srgb(*space, { sides[0].color.r, sides[0].color.g, sides[0].color.b });
    Vec b = from_srgb(*space, { sides[1].color.r, sides[1].color.g, sides[1].color.b });
    double const alpha_a = sides[0].color.alpha;
    double const alpha_b = sides[1].color.alpha;
    int const hue = is_polar(*space) ? hue_index(*space) : -1;
    if (hue >= 0)
        fix_hues(a[static_cast<std::size_t>(hue)], b[static_cast<std::size_t>(hue)], hue_method);
    double const alpha = alpha_a * p1 + alpha_b * p2;
    Vec mixed {};
    for (int i = 0; i < 3; ++i) {
        auto const index = static_cast<std::size_t>(i);
        if (i == hue) {
            mixed[index] = a[index] * p1 + b[index] * p2;
            continue;
        }
        double const premultiplied = a[index] * alpha_a * p1 + b[index] * alpha_b * p2;
        mixed[index] = alpha > 0 ? premultiplied / alpha : 0;
    }
    return from_space(*space, mixed, alpha * alpha_multiplier);
}

}

ColorF to_color_f(Color color)
{
    return ColorF { color.r / 255.0, color.g / 255.0, color.b / 255.0, color.a / 255.0 };
}

Color to_display_color(ColorF color)
{
    Vec const rgb = gamut_map({ color.r, color.g, color.b });
    auto const byte = [](double v) { return static_cast<std::uint8_t>(std::clamp(std::lround(v * 255.0), 0L, 255L)); };
    return Color { byte(rgb[0]), byte(rgb[1]), byte(rgb[2]), byte(std::clamp(color.alpha, 0.0, 1.0)) };
}

std::optional<ColorChannels> channels_of(std::string_view function, std::string_view space_name, ColorF const& color)
{
    auto const is = [&](std::string_view name) { return ascii_ci_equals(function, name); };
    ColorChannels out;
    Space space = Space::Srgb;
    double scale[3] = { 1, 1, 1 };
    if (is("rgb") || is("rgba")) {
        out.names = { "r", "g", "b" };
        scale[0] = scale[1] = scale[2] = 255;
    } else if (is("hsl") || is("hsla")) {
        space = Space::Hsl;
        out.names = { "h", "s", "l" };
        scale[1] = scale[2] = 100;
    } else if (is("hwb")) {
        space = Space::Hwb;
        out.names = { "h", "w", "b" };
        scale[1] = scale[2] = 100;
    } else if (is("lab") || is("oklab")) {
        space = is("lab") ? Space::Lab : Space::Oklab;
        out.names = { "l", "a", "b" };
    } else if (is("lch") || is("oklch")) {
        space = is("lch") ? Space::Lch : Space::Oklch;
        out.names = { "l", "c", "h" };
    } else if (is("color")) {
        std::optional<Space> const named = space_named(space_name, true);
        if (!named)
            return std::nullopt;
        space = *named;
        if (space == Space::XyzD50 || space == Space::XyzD65)
            out.names = { "x", "y", "z" };
        else
            out.names = { "r", "g", "b" };
    } else {
        return std::nullopt;
    }
    Vec const channels = from_srgb(space, { color.r, color.g, color.b });
    for (std::size_t i = 0; i < 3; ++i)
        out.values[i] = std::isnan(channels[i]) ? 0 : channels[i] * scale[i]; // a hue that is none of them is 0
    return out;
}

std::optional<ColorF> parse_relative_color(std::string_view function, std::vector<ComponentValue const*> const& items)
{
    if (ascii_ci_equals(function, "color"))
        return parse_color_of_space(items);
    if (ascii_ci_equals(function, "rgb") || ascii_ci_equals(function, "rgba"))
        return parse_space_function(Space::Srgb, items, true);
    if (ascii_ci_equals(function, "hsl") || ascii_ci_equals(function, "hsla"))
        return parse_space_function(Space::Hsl, items);
    for (std::string_view const own : { "lab", "lch", "oklab", "oklch", "hwb" }) {
        if (ascii_ci_equals(function, own))
            return parse_space_function(*space_named(own, false), items);
    }
    return std::nullopt;
}

bool is_color_space_function(std::string_view name)
{
    for (std::string_view const known : { "lab", "lch", "oklab", "oklch", "color", "hwb", "color-mix", "light-dark" }) {
        if (ascii_ci_equals(name, known))
            return true;
    }
    return false;
}

namespace {

thread_local bool dark_colors_now = false;

}

bool dark_colors() { return dark_colors_now; }

DarkColors::DarkColors(bool dark)
    : m_before(dark_colors_now)
{
    dark_colors_now = dark;
}

DarkColors::~DarkColors() { dark_colors_now = m_before; }

std::optional<ColorF> parse_color_function(FunctionValue const& function,
    std::function<std::optional<ColorF>(ComponentValue const&)> const& nested)
{
    std::vector<ComponentValue const*> const items = significant(function.values);
    std::string_view const name = function.name;
    if (ascii_ci_equals(name, "color"))
        return parse_color_of_space(items);
    if (ascii_ci_equals(name, "color-mix"))
        return parse_color_mix(items, nested);
    if (ascii_ci_equals(name, "light-dark")) {
        // light-dark( <light>, <dark> ): the one the used color scheme of
        // the element it is worked out for asks for.
        if (items.size() != 3 || !items[1]->is_token(Token::Type::Comma))
            return std::nullopt;
        std::optional<ColorF> const light = nested(*items[0]);
        std::optional<ColorF> const dark = nested(*items[2]);
        if (!light || !dark)
            return std::nullopt;
        return dark_colors() ? dark : light;
    }
    for (ComponentValue const* item : items) {
        if (item->is_token(Token::Type::Comma))
            return std::nullopt; // no legacy syntax for these
    }
    // Only these name a function of their own; the predefined spaces are
    // written through color().
    for (std::string_view const own : { "lab", "lch", "oklab", "oklch", "hwb" }) {
        if (ascii_ci_equals(name, own))
            return parse_space_function(*space_named(own, false), items);
    }
    return std::nullopt;
}

std::optional<InterpolationMethod> parse_interpolation_method(std::vector<ComponentValue const*> const& items,
    std::size_t& at)
{
    std::size_t i = at;
    if (i + 1 >= items.size() || !items[i]->is_token(Token::Type::Ident) || !ascii_ci_equals(items[i]->token().value, "in")
        || !items[i + 1]->is_token(Token::Type::Ident))
        return std::nullopt;
    std::optional<Space> const space = space_named(items[i + 1]->token().value, false);
    if (!space)
        return std::nullopt;
    InterpolationMethod method;
    method.space = static_cast<InterpolationSpace>(*space);
    i += 2;
    if (is_polar(*space) && i + 1 < items.size() && items[i]->is_token(Token::Type::Ident)
        && items[i + 1]->is_token(Token::Type::Ident) && ascii_ci_equals(items[i + 1]->token().value, "hue")) {
        std::string_view const word = items[i]->token().value;
        if (ascii_ci_equals(word, "shorter"))
            method.hue = HueInterpolation::Shorter;
        else if (ascii_ci_equals(word, "longer"))
            method.hue = HueInterpolation::Longer;
        else if (ascii_ci_equals(word, "increasing"))
            method.hue = HueInterpolation::Increasing;
        else if (ascii_ci_equals(word, "decreasing"))
            method.hue = HueInterpolation::Decreasing;
        else
            return std::nullopt;
        i += 2;
    }
    at = i;
    return method;
}

bool is_non_legacy_color(ComponentValue const& value)
{
    if (!value.is_function())
        return false;
    // The relative form of any of them is none of the legacy ones.
    for (ComponentValue const& first : value.function().values) {
        if (first.is_token(Token::Type::Whitespace))
            continue;
        if (first.is_token(Token::Type::Ident) && ascii_ci_equals(first.token().value, "from"))
            return true;
        break;
    }
    for (std::string_view const name : { "lab", "lch", "oklab", "oklch", "color", "color-mix" }) {
        if (ascii_ci_equals(value.function().name, name))
            return true;
    }
    return false;
}

ColorF interpolate_colors(ColorF a, ColorF b, double t, InterpolationMethod method)
{
    auto const space = static_cast<Space>(method.space);
    Vec ca = from_srgb(space, { a.r, a.g, a.b });
    Vec cb = from_srgb(space, { b.r, b.g, b.b });
    int const hue = is_polar(space) ? hue_index(space) : -1;
    if (hue >= 0)
        fix_hues(ca[static_cast<std::size_t>(hue)], cb[static_cast<std::size_t>(hue)], static_cast<HueMethod>(method.hue));
    double const alpha = a.alpha + (b.alpha - a.alpha) * t;
    Vec mixed {};
    for (int i = 0; i < 3; ++i) {
        auto const index = static_cast<std::size_t>(i);
        if (i == hue) {
            mixed[index] = ca[index] + (cb[index] - ca[index]) * t;
            continue;
        }
        double const premultiplied = ca[index] * a.alpha + (cb[index] * b.alpha - ca[index] * a.alpha) * t;
        mixed[index] = alpha > 0 ? premultiplied / alpha : ca[index] + (cb[index] - ca[index]) * t;
    }
    return from_space(space, mixed, alpha);
}

}
