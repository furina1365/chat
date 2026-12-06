#include "common/AssistantText.hpp"
#include "common/BuildInfo.hpp"
#include "common/Crypto.hpp"
#include "common/Curl.hpp"
#include "support/curl_call_fault.hpp"

#include <gtest/gtest.h>

#include <array>
#include <cstdlib>
#include <memory>
#include <stdexcept>
#include <string>
#include <string_view>

namespace
{
TEST(AssistantText, TreatsAsciiAndBrowserTrimWhitespaceAsEmpty)
{
  EXPECT_FALSE(chat::HasMeaningfulText(""));
  EXPECT_FALSE(chat::HasMeaningfulText(" \t\n\v\f\r "));
  EXPECT_FALSE(chat::HasMeaningfulText(
      u8"\u00a0\u1680\u2000\u2001\u2002\u2003\u2004\u2005\u2006\u2007"
      u8"\u2008\u2009\u200a\u2028\u2029\u202f\u205f\u3000\ufeff"));
}

TEST(AssistantText, PreservesVisibleTextAndNonTrimBytes)
{
  EXPECT_TRUE(chat::HasMeaningfulText(" a "));
  EXPECT_TRUE(chat::HasMeaningfulText(u8"\u3000中文\u00a0"));
  EXPECT_TRUE(chat::HasMeaningfulText(u8"\u0085"));
  EXPECT_TRUE(chat::HasMeaningfulText(u8"\u200b"));
  EXPECT_TRUE(chat::HasMeaningfulText(std::string_view("\xe3\x80", 2)));
  EXPECT_TRUE(chat::HasMeaningfulText(std::string_view("\0", 1)));
}

TEST(Crypto, ProducesLowercaseHexForBinaryInput)
{
  const std::array<unsigned char, 5> bytes{0x00, 0x0f, 0x10, 0xae, 0xff};
  EXPECT_EQ(crypto::Hex(bytes.data(), bytes.size()), "000f10aeff");
  EXPECT_EQ(crypto::Hex(nullptr, 0), "");
}

TEST(Crypto, ComputesSha256ForAnEmptyStringAndAKnownMessage)
{
  EXPECT_EQ(crypto::Hash(""), "e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855");
  EXPECT_EQ(crypto::Hash("abc"), "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad");
  EXPECT_EQ(crypto::Hash(std::string("a\0b", 3)),
            "59b271ae1bbcb1d31d41929817f4b16fb439eb4f31520b5ad1d5ce98920a7138");
}

TEST(Crypto, ReturnsRequestedRandomByteCountsAsHex)
{
  const auto default_token = crypto::Random();
  EXPECT_EQ(default_token.size(), 64U);
  EXPECT_EQ(default_token.find_first_not_of("0123456789abcdef"), std::string::npos);
  EXPECT_EQ(crypto::Random(1).size(), 2U);
  EXPECT_EQ(crypto::Random(0), "");
}

#if defined(OPENSSL_VERSION_MAJOR) && OPENSSL_VERSION_MAJOR >= 3
TEST(CryptoDeathTest, ReportsADigestFailureWhenOpenSslCannotProvideSha256)
{
  EXPECT_EXIT({
    if (EVP_set_default_properties(nullptr, "provider=missing_chat_test_provider") != 1)
      std::_Exit(2);
    try
    {
      crypto::Hash("fixture input");
    }
    catch (const std::runtime_error &error)
    {
      std::exit(std::string_view(error.what()) == "Digest computation failed" ? 0 : 1);
    }
    std::exit(1);
  }, ::testing::ExitedWithCode(0), "");
}

TEST(CryptoDeathTest, ReportsAnErrorWhenOpenSslCannotGenerateRandomBytes)
{
  EXPECT_EXIT({
    if (EVP_set_default_properties(nullptr, "provider=missing_chat_test_provider") != 1)
      std::_Exit(2);
    try { crypto::Random(); }
    catch (const std::runtime_error &error)
    {
      std::exit(std::string_view(error.what()) == "Random number generation failed" ? 0 : 1);
    }
    std::exit(1);
  }, ::testing::ExitedWithCode(0), "");
}
#endif

TEST(CurlRuntime, AllowsRepeatedInitializationAndCreatingAnEasyHandle)
{
  transport::InitCurl();
  transport::InitCurl();
  using Curl = std::unique_ptr<CURL, decltype(&curl_easy_cleanup)>;
  Curl handle(curl_easy_init(), curl_easy_cleanup);
  ASSERT_NE(handle, nullptr);
  EXPECT_EQ(curl_easy_setopt(handle.get(), CURLOPT_URL, "http://127.0.0.1/"), CURLE_OK);
}

TEST(CurlRuntimeDeathTest, ReportsInitializationFailureAndAllowsRetry)
{
  GTEST_FLAG_SET(death_test_style, "threadsafe");
  EXPECT_EXIT({
    chat::test::CurlCallFault fault(std::monostate{});
    try
    {
      transport::InitCurl();
    }
    catch (const std::runtime_error &error)
    {
      if (!fault.Triggered() || std::string_view(error.what()) != "Failed to initialize libcurl")
        std::exit(1);
      transport::InitCurl();
      auto *handle = curl_easy_init();
      if (!handle)
        std::exit(1);
      curl_easy_cleanup(handle);
      std::exit(0);
    }
    std::exit(1);
  }, ::testing::ExitedWithCode(0), "");
}

TEST(BuildInfo, FormatsTheConfiguredTagAndOptionalCommit)
{
  const std::string tag(build::Tag());
  const std::string commit(build::Commit());
  const std::string source_root(build::SourceRoot());
  EXPECT_EQ(tag, CHAT_BUILD_TAG);
  EXPECT_EQ(commit, CHAT_BUILD_COMMIT);
  EXPECT_EQ(source_root, CHAT_SOURCE_ROOT);
  if (commit.empty() || commit == "unknown")
  {
    EXPECT_EQ(build::VersionString(), tag);
  }
  else
  {
    EXPECT_EQ(build::VersionString(), tag + " (" + commit + ")");
  }
}
TEST(BuildInfo, FormatsTagsWithAndWithoutACommit)
{
  EXPECT_EQ(build::FormatVersion("v1.2.0", "a1b2c3d4"), "v1.2.0 (a1b2c3d4)");
  EXPECT_EQ(build::FormatVersion("v1.2.0", "unknown"), "v1.2.0");
  EXPECT_EQ(build::FormatVersion("v1.2.0", ""), "v1.2.0");
}
} // namespace
