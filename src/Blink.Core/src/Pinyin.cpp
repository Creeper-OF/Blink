#include "Blink/Core/BlkIndex.h"

#include <windows.h>

namespace blink::core {

namespace {

// GB2312 Level-1 Hanzi (0xB0A1..0xD7F9) are sorted strictly by Pinyin alphabetical order.
// Each pair is {first_gbk_code, initial_letter}.
struct GbkRange {
    uint16_t code;
    char initial;
};

constexpr GbkRange kGbkPinyinTable[] = {
    {0xB0A1, 'a'}, {0xB0C5, 'b'}, {0xB2C1, 'c'}, {0xB4EE, 'd'}, {0xB6EA, 'e'},
    {0xB7A2, 'f'}, {0xB8C1, 'g'}, {0xB9FE, 'h'}, {0xBBF7, 'j'}, {0xBFA6, 'k'},
    {0xC0AC, 'l'}, {0xC2E8, 'm'}, {0xC4C3, 'n'}, {0xC5B6, 'o'}, {0xC5BE, 'p'},
    {0xC6DA, 'q'}, {0xC8BB, 'r'}, {0xC8F6, 's'}, {0xCBFA, 't'}, {0xCDDA, 'w'},
    {0xCEF4, 'x'}, {0xD1B9, 'y'}, {0xD4D1, 'z'}
};

char HanziInitial(wchar_t wc) {
    if (wc < 0x4E00 || wc > 0x9FFF) return 0;
    char gbk[4]{};
    const int n = WideCharToMultiByte(936, 0, &wc, 1, gbk, sizeof(gbk), nullptr, nullptr);
    if (n != 2) return 0;
    const uint16_t code = (static_cast<uint16_t>(static_cast<uint8_t>(gbk[0])) << 8) |
                          static_cast<uint8_t>(gbk[1]);
    if (code < 0xB0A1 || code > 0xD7F9) return 0;

    char ch = 'a';
    for (const auto& entry : kGbkPinyinTable) {
        if (code >= entry.code) ch = entry.initial;
        else break;
    }
    return ch;
}

} // namespace

std::string ExtractPinyinInitialsUtf8(const std::wstring& w) {
    bool has_cjk = false;
    for (wchar_t c : w) {
        if (c >= 0x4E00 && c <= 0x9FFF) {
            has_cjk = true;
            break;
        }
    }
    if (!has_cjk) return {};

    std::string out;
    out.reserve(w.size());
    for (wchar_t c : w) {
        if (c >= 0x4E00 && c <= 0x9FFF) {
            const char init = HanziInitial(c);
            if (init) out.push_back(init);
        } else if (c >= L'A' && c <= L'Z') {
            out.push_back(static_cast<char>(c - L'A' + 'a'));
        } else if (c >= 0x20 && c < 0x7F) {
            out.push_back(static_cast<char>(c));
        }
    }
    return out;
}

uint16_t HashExtensionLower(const char* lower_utf8, size_t len) {
    if (!lower_utf8 || len == 0) return 0;
    size_t dot = len;
    for (size_t i = len; i > 0; --i) {
        if (lower_utf8[i - 1] == '.') {
            dot = i - 1;
            break;
        }
    }
    if (dot == 0 || dot + 1 >= len) return 0;
    uint32_t h = 2166136261u;
    for (size_t i = dot + 1; i < len; ++i) {
        h ^= static_cast<uint8_t>(lower_utf8[i]);
        h *= 16777619u;
    }
    return static_cast<uint16_t>((h ^ (h >> 16)) & 0xFFFFu);
}

uint64_t Fnv1a64(const void* data, size_t len, uint64_t seed) {
    const auto* p = static_cast<const uint8_t*>(data);
    uint64_t h = seed;
    for (size_t i = 0; i < len; ++i) {
        h ^= p[i];
        h *= 1099511628211ULL;
    }
    return h;
}

} // namespace blink::core
