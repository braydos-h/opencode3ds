#include "screen.hpp"

#include <cstdio>

namespace oc3ds {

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
            // The libctru console font is single-byte. Keep the original UTF-8 in the chat and files.
            text += '?';
        }
    }
    return text;
}

std::vector<std::string> wrapText(std::string_view input, std::size_t width, bool hardWrap)
{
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

void drawLine(int row, const std::string& input, int color, std::size_t width)
{
    std::string text = displayText(input);
    const auto newline = text.find('\n');
    if (newline != std::string::npos) text.erase(newline);
    if (text.size() > width) text.replace(width - 3, std::string::npos, "...");
    std::printf("\x1b[%d;1H\x1b[%dm%-*s\x1b[0m", row + 1, color, static_cast<int>(width), text.c_str());
}

} // namespace oc3ds
