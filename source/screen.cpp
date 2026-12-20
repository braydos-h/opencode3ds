#include "screen.hpp"

#include <algorithm>

namespace oc3ds {
namespace {

constexpr int bytesPerPixel = 3;
constexpr int glyphSize = 8;

} // namespace

bool Rect::contains(int px, int py) const
{
    return px >= x && px < x + w && py >= y && py < y + h;
}

Screen::Screen(gfxScreen_t display)
{
    // Libctru reports the physical portrait dimensions of the rotated framebuffer.
    u16 portraitWidth = 0;
    u16 portraitHeight = 0;
    pixels_ = gfxGetFramebuffer(display, GFX_LEFT, &portraitWidth, &portraitHeight);
    width_ = portraitHeight;
    height_ = portraitWidth;
}

void Screen::fill(Rect rect, Color color) const
{
    const int left = std::max(rect.x, 0);
    const int right = std::min(rect.x + rect.w, width_);
    const int top = std::max(rect.y, 0);
    const int bottom = std::min(rect.y + rect.h, height_);
    if (left >= right || top >= bottom) return;

    const auto blue = static_cast<std::uint8_t>(color);
    const auto green = static_cast<std::uint8_t>(color >> 8);
    const auto red = static_cast<std::uint8_t>(color >> 16);
    for (int x = left; x < right; ++x) {
        // Each column begins at the bottom of the screen and uses BGR byte order.
        auto* pixel = pixels_ + (x * height_ + height_ - bottom) * bytesPerPixel;
        for (int y = bottom; y > top; --y) {
            *pixel++ = blue;
            *pixel++ = green;
            *pixel++ = red;
        }
    }
}

void Screen::grayscale(Rect rect, const std::uint8_t* image, int imageWidth, int imageHeight) const
{
    const int left = std::max(rect.x, 0);
    const int right = std::min(rect.x + rect.w, width_);
    const int top = std::max(rect.y, 0);
    const int bottom = std::min(rect.y + rect.h, height_);
    if (left >= right || top >= bottom) return;

    for (int x = left; x < right; ++x) {
        const int sourceX = (x - rect.x) * imageWidth / rect.w;
        auto* pixel = pixels_ + (x * height_ + height_ - bottom) * bytesPerPixel;
        for (int y = bottom - 1; y >= top; --y) {
            const int sourceY = (y - rect.y) * imageHeight / rect.h;
            const auto shade = image[sourceY * imageWidth + sourceX];
            *pixel++ = shade;
            *pixel++ = shade;
            *pixel++ = shade;
        }
    }
}

void Screen::text(int x, int y, std::string_view value, Color color, int scale) const
{
    if (scale < 1) return;
    const auto& font = consoleGetDefault()->font;
    const int advance = glyphSize * scale;
    for (const unsigned char byte : value) {
        if (byte == '\n' || x >= width_) break;
        const int glyph = (byte >= ' ' && byte < 127 ? byte : '?') - font.asciiOffset;
        if (byte != ' ' && glyph >= 0 && glyph < font.numChars) {
            for (int row = 0; row < glyphSize; ++row) {
                const auto bits = font.gfx[glyph * glyphSize + row];
                for (int col = 0; col < glyphSize; ++col) {
                    if (bits & (0x80 >> col)) fill({x + col * scale, y + row * scale, scale, scale}, color);
                }
            }
        }
        x += advance;
    }
}

void Screen::line(int x, int y, std::string_view value, Color color, std::size_t columns) const
{
    if (columns == 0) return;
    std::string visible = displayText(value.substr(0, value.find('\n')));
    if (visible.size() > columns) {
        const auto dots = std::min(columns, std::size_t{3});
        visible.replace(columns - dots, std::string::npos, dots, '.');
    }
    text(x, y, visible, color);
}

std::string keyboard(const char* hint, const char* confirm, int limit, bool secret, bool multiline)
{
    SwkbdState state;
    swkbdInit(&state, SWKBD_TYPE_QWERTY, 2, limit);
    swkbdSetHintText(&state, hint);
    swkbdSetButton(&state, SWKBD_BUTTON_LEFT, "Cancel", false);
    swkbdSetButton(&state, SWKBD_BUTTON_RIGHT, confirm, true);
    swkbdSetValidation(&state, SWKBD_NOTEMPTY_NOTBLANK, 0, 0);
    if (secret) swkbdSetPasswordMode(&state, SWKBD_PASSWORD_HIDE);
    else swkbdSetFeatures(&state, SWKBD_PREDICTIVE_INPUT | (multiline ? SWKBD_MULTILINE : 0));

    std::vector<char> buffer(static_cast<std::size_t>(limit) * 4 + 1);
    if (swkbdInputText(&state, buffer.data(), buffer.size()) != SWKBD_BUTTON_CONFIRM) return {};
    return buffer.data();
}

std::string displayText(std::string_view input)
{
    std::string text;
    text.reserve(input.size());
    for (std::size_t index = 0; index < input.size(); ++index) {
        const auto byte = static_cast<unsigned char>(input[index]);
        if (byte == '\r') continue;
        if (byte == '\t') {
            text += "    ";
        } else if (byte == '\n' || (byte >= ' ' && byte < 127)) {
            text += static_cast<char>(byte);
        } else if (byte < 128 || (byte & 0xc0) != 0x80) {
            // The bitmap font is single-byte. Keep the original UTF-8 in the chat and files.
            text += '?';
        }
    }
    return text;
}

std::vector<std::string> wrapText(std::string_view input, std::size_t width, bool hardWrap)
{
    if (width == 0) return {};
    const std::string text = displayText(input);
    std::vector<std::string> lines;
    std::size_t start = 0;
    for (;;) {
        std::size_t end = text.find('\n', start);
        if (end == std::string::npos) end = text.size();
        while (end - start > width) {
            std::size_t split = start + width;
            if (!hardWrap && text[split] != ' ') {
                const std::size_t space = text.rfind(' ', split);
                if (space != std::string::npos && space > start + width / 2) split = space;
            }
            lines.emplace_back(text, start, split - start);
            start = split;
            if (!hardWrap && text[start] == ' ') ++start;
        }
        lines.emplace_back(text, start, end - start);
        if (end == text.size()) break;
        start = end + 1;
    }
    return lines;
}

} // namespace oc3ds
