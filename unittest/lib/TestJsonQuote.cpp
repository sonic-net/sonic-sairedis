#include "JsonQuote.h"

#include <gtest/gtest.h>
#include <nlohmann/json.hpp>

#include <string>

using namespace sairedis;

TEST(JsonQuote, appendsPlainAndEscapedStrings)
{
    const std::string values[] = {"", "192.0.2.0/24", "quote\" and backslash\\", std::string(1, '\x7f')};
    for (const auto& value : values)
    {
        std::string out = "[";
        ASSERT_TRUE(append_json_quoted(out, value.data(), value.size()));
        EXPECT_EQ(out, "[" + nlohmann::json(value).dump());
    }
}

TEST(JsonQuote, unsupportedBytesRestoreTheOutput)
{
    const std::string prefix = "[\"key\",";
    for (const char byte : {'\0', '\x1f', '\x80', '\xff'})
    {
        std::string value = "route";
        value += byte;
        std::string out = prefix;

        EXPECT_FALSE(append_json_quoted(out, value.data(), value.size()));
        EXPECT_EQ(out, prefix);
        EXPECT_FALSE(json_is_plain(value.data(), value.size()));
    }
}

TEST(JsonQuote, plainStringsExcludeQuoteAndBackslash)
{
    EXPECT_TRUE(json_is_plain("", 0));
    EXPECT_TRUE(json_is_plain("route key", 9));
    EXPECT_FALSE(json_is_plain("a\"b", 3));
    EXPECT_FALSE(json_is_plain("a\\b", 3));
}
