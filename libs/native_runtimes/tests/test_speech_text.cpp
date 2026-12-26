#include <catch2/catch_test_macros.hpp>

#include <string>

#include "../src/speech_text.hpp"

using inferdeck::native_runtimes::openai_voice_index;
using inferdeck::native_runtimes::split_speech_text;

TEST_CASE("speech text splits at sentences without losing or repeating words", "[speech]")
{
    const std::string text =
        "Dr. Smith said \"stop!\" Then it cost 3.50, or so. A clause, then another clause without an end "
        "Superlongunbrokenwordthatneverends \xE4\xBD\xA0\xE5\xA5\xBD\xE4\xBD\xA0\xE5\xA5\xBD\xE4\xBD\xA0\xE5\xA5\xBD done.";
    for (const std::size_t limit : {8u, 20u, 40u, 1000u})
    {
        std::string joined;
        for (const std::string& piece : split_speech_text(text, limit))
        {
            CHECK_FALSE(piece.empty());
            CHECK(piece.size() <= limit);
            CHECK((static_cast<unsigned char>(piece.front()) & 0xc0) != 0x80);
            joined += piece;
        }
        const auto without_spaces = [](std::string value)
        {
            std::erase(value, ' ');
            return value;
        };
        CHECK(without_spaces(joined) == without_spaces(text));
    }
    const auto pieces = split_speech_text("First one. Second one. Third", 24);
    REQUIRE(pieces.size() == 2);
    CHECK(pieces[0] == "First one. Second one.");
    CHECK(pieces[1] == "Third");
    CHECK(split_speech_text(" \n ", 10).empty());
}

TEST_CASE("OpenAI voice names are known in any letter case", "[speech]")
{
    CHECK(openai_voice_index("alloy") == 0);
    CHECK(openai_voice_index("Nova") == 5);
    CHECK_FALSE(openai_voice_index("rupert-lively"));
    CHECK_FALSE(openai_voice_index(""));
}

TEST_CASE("English amounts and times are rewritten into forms the speech template reads", "[speech]")
{
    using inferdeck::native_runtimes::spell_english_amounts;
    const std::string pound = "\xC2\xA3";
    CHECK(spell_english_amounts(pound + "2.5m, " + pound + "3bn and $1tn.") ==
          pound + "2.5 million, " + pound + "3 billion and $1 trillion.");
    CHECK(spell_english_amounts(pound + "250K at 9.30am") == pound + "250 thousand at 9:30 am");
    CHECK(spell_english_amounts(pound + "3,000,000,000.50") == "3,000,000,000 pounds and 50 pence");
    CHECK(spell_english_amounts("$1234567890.00") == "1234567890 dollars");
    for (const std::string unchanged : {pound + "1,234.56", pound + "3 million", std::string("5m tall, version 9.30"),
                                        pound + "20 M&S voucher", pound + "9.50 pm", pound + "12.50pm"})
    {
        CHECK(spell_english_amounts(unchanged) == unchanged);
    }
}
