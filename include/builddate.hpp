#pragma once

// JKSV Peer release date, shown as "v. MM.DD.YYYY" on the main screen. Keep it in sync with APP_VERSION in the Makefile.
// tasks/update.cpp also compares this against the latest upstream J-D-K/JKSV release tag.
namespace builddate
{
    inline constexpr int MONTH = 12;
    inline constexpr int DAY   = 22;
    inline constexpr int YEAR  = 2026;
}
