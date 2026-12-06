#include "library/ShareAddress.hpp"

#include <gtest/gtest.h>

namespace
{
TEST(LibraryShareAddress, RecognizesLocalBrowserAuthorities)
{
  for (const auto *authority : {"http://127.0.0.42:53411", "http://0.0.0.0:53411", "[::1]:53411",
                                "[::]:53411", "chat.localhost:53411", "LocalHost."})
  {
    EXPECT_TRUE(library::IsLocalShareAuthority(authority)) << authority;
  }
  for (const auto *authority : {"https://chat.example.test:8443", "127.0.0.1.example.test",
                                "192.168.1.22:53411", "localhost.example.test"})
  {
    EXPECT_FALSE(library::IsLocalShareAuthority(authority)) << authority;
  }
}

TEST(LibraryShareAddress, OnlyAdvertisesTheBoundAddressWhenListeningOnOneInterface)
{
  EXPECT_TRUE(library::LanShareOrigins("127.0.0.42", 53411).empty());
  EXPECT_TRUE(library::LanShareOrigins("::1", 53411).empty());
  EXPECT_EQ(library::LanShareOrigins("192.168.1.22", 53411),
            std::vector<std::string>{"http://192.168.1.22:53411"});
}
} // namespace
