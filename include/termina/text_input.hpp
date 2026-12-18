#pragma once

#include <cstdint>
#include <string>
#include <vector>

namespace termina {

// MV and the Vita IME both measure text limits in UTF-16 code units.
inline std::vector<std::uint16_t> inputUtf16(const std::string& text,
                                           std::size_t limit) {
    std::vector<std::uint16_t> result;
    for (std::size_t i = 0; i < text.size();) {
        const auto lead = static_cast<unsigned char>(text[i++]);
        std::uint32_t cp = lead;
        int extra = 0;
        if (lead >= 0xc2 && lead <= 0xdf) { cp &= 0x1f; extra = 1; }
        else if (lead >= 0xe0 && lead <= 0xef) { cp &= 0x0f; extra = 2; }
        else if (lead >= 0xf0 && lead <= 0xf4) { cp &= 7; extra = 3; }
        else if (lead >= 0x80) continue;
        bool valid = i + extra <= text.size();
        for (int n = 0; valid && n < extra; ++n) {
            const auto next = static_cast<unsigned char>(text[i + n]);
            valid = (next & 0xc0) == 0x80;
            cp = (cp << 6) | (next & 0x3f);
        }
        if (!valid) continue;
        i += extra;
        if ((extra == 1 && cp < 0x80) || (extra == 2 && cp < 0x800) ||
            (extra == 3 && cp < 0x10000) || cp > 0x10ffff ||
            (cp >= 0xd800 && cp <= 0xdfff) || cp < 0x20 || cp == 0x7f) continue;
        const std::size_t units = cp > 0xffff ? 2 : 1;
        if (result.size() + units > limit) break;
        if (units == 2) {
            cp -= 0x10000;
            result.push_back(static_cast<std::uint16_t>(0xd800 + (cp >> 10)));
            result.push_back(static_cast<std::uint16_t>(0xdc00 + (cp & 0x3ff)));
        } else result.push_back(static_cast<std::uint16_t>(cp));
    }
    result.push_back(0);
    return result;
}

inline std::string inputUtf8(const std::uint16_t* text, std::size_t size) {
    std::string result;
    for (std::size_t i = 0; i < size && text[i]; ++i) {
        std::uint32_t cp = text[i];
        if (cp >= 0xd800 && cp <= 0xdbff) {
            if (i + 1 >= size || text[i + 1] < 0xdc00 || text[i + 1] > 0xdfff) continue;
            cp = 0x10000 + ((cp - 0xd800) << 10) + (text[++i] - 0xdc00);
        } else if (cp >= 0xdc00 && cp <= 0xdfff) continue;
        if (cp < 0x80) result += static_cast<char>(cp);
        else {
            if (cp < 0x800) result += static_cast<char>(0xc0 | (cp >> 6));
            else {
                if (cp < 0x10000) result += static_cast<char>(0xe0 | (cp >> 12));
                else {
                    result += static_cast<char>(0xf0 | (cp >> 18));
                    result += static_cast<char>(0x80 | ((cp >> 12) & 0x3f));
                }
                result += static_cast<char>(0x80 | ((cp >> 6) & 0x3f));
            }
            result += static_cast<char>(0x80 | (cp & 0x3f));
        }
    }
    return result;
}

inline std::string limitedInputText(const std::string& text, std::size_t limit) {
    const auto utf16 = inputUtf16(text, limit);
    return inputUtf8(utf16.data(), utf16.size());
}

} // namespace termina
