#include "ui/FieldMessage.h"

#include "core/Unicode.h"
#include "ui/ChromeText.h"

#include <algorithm>
#include <cmath>
#include <vector>

namespace sashfold::ui {

namespace {

constexpr float widest_text = 280;
constexpr std::size_t most_lines = 8;

struct Laid {
    Rect box;
    std::vector<std::u32string> lines;
    int padding = 0;
    int line_height = 0;
    int mark = 0; // the side of the mark before the text
    int point = 0; // how far the point stands out of the box
    int point_x = 0;
    bool above = false;
};

Laid lay_out(FieldMessage const& message, Rect const& area, ChooserLook const& look)
{
    Laid laid;
    auto const px = [&look](float css) { return static_cast<int>(std::lround(css * look.scale)); };
    Rect const& field = message.field;
    if (message.text.empty() || field.bottom() <= area.y || field.y >= area.bottom() || field.right() <= area.x || field.x >= area.right())
        return laid;
    float const size = look.font_size * look.scale;
    laid.padding = px(10);
    laid.mark = px(18);
    laid.point = px(7);
    laid.line_height = static_cast<int>(std::lround(size * 1.4f));
    int const beside = 2 * laid.padding + laid.mark + px(8);
    int const room = std::min(px(widest_text), area.width - beside - 2 * px(4));
    if (room <= 0)
        return laid;
    laid.lines = chrome_wrap(decode_utf8(message.text), static_cast<float>(room), size, most_lines);
    float widest = 0;
    for (std::u32string const& line : laid.lines)
        widest = std::max(widest, chrome_text_width(line, size));
    int const width = beside + static_cast<int>(std::ceil(widest));
    int const height = 2 * laid.padding + std::max(laid.mark, static_cast<int>(laid.lines.size()) * laid.line_height);
    laid.point_x = std::clamp(field.x + std::min(field.width / 2, px(24)), area.x + px(20), std::max(area.x + px(20), area.right() - px(20)));
    int const under = area.bottom() - field.bottom();
    laid.above = height + laid.point > under && field.y - area.y > under;
    laid.box = Rect { laid.point_x - px(24), laid.above ? field.y - laid.point - height : field.bottom() + laid.point, width, height };
    laid.box.x = std::clamp(laid.box.x, area.x + px(4), std::max(area.x + px(4), area.right() - px(4) - width));
    laid.box.y = std::clamp(laid.box.y, area.y, std::max(area.y, area.bottom() - height));
    return laid;
}

}

Rect field_message_box(FieldMessage const& message, Rect const& area, ChooserLook const& look)
{
    return lay_out(message, area, look).box;
}

void paint_field_message(Bitmap& target, FieldMessage const& message, Rect const& area, ChooserLook const& look)
{
    Laid const laid = lay_out(message, area, look);
    if (laid.box.is_empty())
        return;
    auto const px = [&look](float css) { return static_cast<int>(std::lround(css * look.scale)); };
    Rect const& box = laid.box;
    int const line = std::max(1, px(1));
    int const radius = px(8);
    target.set_clip(area);
    for (int i = 1; i <= 4; ++i)
        target.fill_round_rect(Rect { box.x - i, box.y - i + px(2), box.width + 2 * i, box.height + 2 * i }, radius + i,
            Color::rgba(0, 0, 0, static_cast<std::uint8_t>(0x18 - i * 4)));
    target.fill_round_box(box, radius, line, look.border, look.background);
    // The point, row by row from its tip, its two sides in the border's
    // color; its last row covers the box's own border.
    for (int row = 0; row < laid.point + line; ++row) {
        int const y = laid.above ? box.bottom() + laid.point - 1 - row : box.y - laid.point + row;
        target.fill_rect(Rect { laid.point_x - row, y, 2 * row + 1, 1 }, look.background);
        target.fill_rect(Rect { laid.point_x - row, y, std::min(line, 2 * row + 1), 1 }, look.border);
        target.fill_rect(Rect { laid.point_x + row + 1 - std::min(line, 2 * row + 1), y, std::min(line, 2 * row + 1), 1 }, look.border);
    }
    // The mark: an exclamation point on the accent color.
    Rect const mark { box.x + laid.padding, box.y + laid.padding, laid.mark, laid.mark };
    target.fill_round_rect(mark, px(4), look.accent);
    Color const ink = 0.3f * look.accent.r + 0.59f * look.accent.g + 0.11f * look.accent.b > 150 ? Color::rgb(0, 0, 0) : Color::rgb(255, 255, 255);
    int const stroke = std::max(2, px(2));
    int const middle = mark.x + (mark.width - stroke) / 2;
    target.fill_rect(Rect { middle, mark.y + px(4), stroke, px(6) }, ink);
    target.fill_rect(Rect { middle, mark.bottom() - px(4) - stroke, stroke, stroke }, ink);
    float const size = look.font_size * look.scale;
    int const text_height = static_cast<int>(laid.lines.size()) * laid.line_height;
    int y = box.y + std::max(laid.padding, (box.height - text_height) / 2);
    for (std::u32string const& text : laid.lines) {
        chrome_draw_text(target, text, static_cast<float>(mark.right() + px(8)),
            chrome_centered_baseline(Rect { box.x, y, box.width, laid.line_height }, size), size, look.text);
        y += laid.line_height;
    }
    target.set_clip(std::nullopt);
}

}
