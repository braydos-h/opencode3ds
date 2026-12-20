#pragma once

#include <3ds.h>

#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

namespace oc3ds {

using Color = std::uint32_t;

struct Rect {
    int x;
    int y;
    int w;
    int h;

    bool contains(int px, int py) const;
};

class Screen {
public:
    // The framebuffer is valid for one draw, until the next buffer swap.
    explicit Screen(gfxScreen_t display);

    void fill(Rect rect, Color color) const;
    void grayscale(Rect rect, const std::uint8_t* image, int imageWidth, int imageHeight) const;
    void text(int x, int y, std::string_view value, Color color, int scale = 1) const;
    void line(int x, int y, std::string_view value, Color color, std::size_t columns) const;

private:
    std::uint8_t* pixels_;
    int width_;
    int height_;
};

std::string displayText(std::string_view text);
std::vector<std::string> wrapText(std::string_view text, std::size_t width, bool hardWrap = false);
std::string keyboard(const char* hint, const char* confirm, int limit, bool secret = false,
                     bool multiline = true);

} // namespace oc3ds
