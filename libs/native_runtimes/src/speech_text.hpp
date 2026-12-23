#pragma once

#include <cstddef>
#include <string>
#include <string_view>
#include <vector>

namespace inferdeck::native_runtimes {

/// <summary>
/// Splits text into pieces of at most limit bytes for a speech model with a
/// bounded context. Prefers sentence ends, then clause punctuation, then
/// spaces. Only whitespace at a cut is dropped, so no word is lost or repeated.
/// </summary>
inline std::vector<std::string> split_speech_text(std::string_view text, std::size_t limit)
{
    const auto is_space = [](char value)
    {
        return value == ' ' || value == '\n' || value == '\r' || value == '\t';
    };
    const auto trim = [&is_space](std::string_view value)
    {
        while (!value.empty() && is_space(value.front())) value.remove_prefix(1);
        while (!value.empty() && is_space(value.back())) value.remove_suffix(1);
        return value;
    };
    std::vector<std::string> pieces;
    text = trim(text);
    while (text.size() > limit)
    {
        std::size_t sentence = 0;
        std::size_t clause = 0;
        std::size_t space = 0;
        for (std::size_t index = 1; index <= limit; ++index)
        {
            if (!is_space(text[index])) continue;
            space = index;
            std::size_t last = index - 1;
            while (last > 0 && (text[last] == '"' || text[last] == '\'' || text[last] == ')')) --last;
            const char mark = text[last];
            if (mark == '.' || mark == '!' || mark == '?' || text[index] == '\n') sentence = index;
            if (mark == ',' || mark == ';' || mark == ':') clause = index;
        }
        std::size_t cut = sentence ? sentence : clause ? clause : space;
        if (!cut)
        {
            cut = limit;
            while (cut > 1 && (static_cast<unsigned char>(text[cut]) & 0xc0) == 0x80) --cut;
        }
        pieces.emplace_back(trim(text.substr(0, cut)));
        text = trim(text.substr(cut));
    }
    if (!text.empty()) pieces.emplace_back(text);
    return pieces;
}

}
