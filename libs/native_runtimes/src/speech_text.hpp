#pragma once

#include <array>
#include <cctype>
#include <cstddef>
#include <optional>
#include <regex>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace inferdeck::native_runtimes {

/// <summary>
/// The speaker number a multi-speaker model uses for an OpenAI voice name, in any letter case. Sherpa and ZONOS3 both
/// accept these names, so a speech alias can move between them without changing its clients.
/// </summary>
inline std::optional<int> openai_voice_index(std::string voice)
{
    for (char& value : voice) value = static_cast<char>(std::tolower(static_cast<unsigned char>(value)));
    static constexpr std::array<std::pair<std::string_view, int>, 13> names{{
        {"alloy", 0}, {"ash", 2}, {"ballad", 1}, {"coral", 7}, {"echo", 3}, {"fable", 4}, {"nova", 5},
        {"onyx", 0}, {"sage", 8}, {"shimmer", 6}, {"verse", 9}, {"marin", 10}, {"cedar", 11},
    }};
    for (const auto& [name, index] : names)
    {
        if (name == voice) return index;
    }
    return std::nullopt;
}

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

/// <summary>
/// Rewrites English amounts and times that llama.cpp's ZONOS3 template reads wrongly: "£2.5m", "9.30am", and
/// amounts of ten or more digits with pence, which lose their pounds. Call it on one short piece at a time,
/// because std::regex recurses with the length of its input.
/// </summary>
inline std::string spell_english_amounts(std::string text)
{
    struct Rule
    {
        std::regex pattern;
        const char* replacement;
    };
    const auto insensitive = std::regex::ECMAScript | std::regex::icase;
    const std::string amount = "((?:[$]|\xC2\xA3|\xE2\x82\xAC)\\s?\\d[\\d,]*(?:\\.\\d+)?)";
    const std::string large = "\\s?(\\d{10,}|\\d{1,3}(?:,\\d{3}){3,})\\.";
    static const std::vector<Rule> rules{
        {std::regex(amount + "k\\b", insensitive), "$1 thousand"},
        {std::regex(amount + "m\\b", insensitive), "$1 million"},
        {std::regex(amount + "\\s?bn\\b", insensitive), "$1 billion"},
        {std::regex(amount + "\\s?tn\\b", insensitive), "$1 trillion"},
        {std::regex("(^|[^\\w$\xA3\xAC])(1[0-2]|0?[1-9])\\.([0-5]\\d)\\s?([ap]\\.?m)\\b", insensitive), "$1$2:$3 $4"},
        {std::regex("\xC2\xA3" + large + "00\\b"), "$1 pounds"},
        {std::regex("\xC2\xA3" + large + "(\\d\\d)\\b"), "$1 pounds and $2 pence"},
        {std::regex("[$]" + large + "00\\b"), "$1 dollars"},
        {std::regex("[$]" + large + "(\\d\\d)\\b"), "$1 dollars and $2 cents"},
        {std::regex("\xE2\x82\xAC" + large + "00\\b"), "$1 euros"},
        {std::regex("\xE2\x82\xAC" + large + "(\\d\\d)\\b"), "$1 euros and $2 cents"},
    };
    for (const Rule& rule : rules) text = std::regex_replace(text, rule.pattern, rule.replacement);
    return text;
}

}
