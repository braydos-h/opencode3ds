#pragma once

#include <cstddef>
#include <string>
#include <string_view>
#include <vector>

namespace oc3ds {

constexpr std::size_t topWidth = 49;
constexpr std::size_t topRows = 24;

std::string displayText(std::string_view text);
std::vector<std::string> wrapText(std::string_view text, std::size_t width, bool hardWrap = false);
void drawLine(int row, const std::string& text, int color = 37, std::size_t width = topWidth);

} // namespace oc3ds
