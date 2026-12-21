#pragma once

// Header-only pure logic for desktop session-token refresh (AUDIT4 R7):
// star-nav sessions live at most 30 days (14 idle); the server recommends
// rotation inside the last 7 days (POST /api/auth/refresh, old token
// keeps a 10-minute grace). The desktop client never refreshed, so every
// install was hard-kicked at day 30. This header parses the ISO-8601
// timestamps the server returns (tokenExpiresAt / refreshAfter) and
// decides when a refresh is due; vault_http.cpp owns the HTTP + storage.

#include <cstdint>
#include <string>

namespace vaultrefresh {

// Days since 1970-01-01 for a proleptic Gregorian date
// (Howard Hinnant's days_from_civil).
inline int64_t DaysFromCivil(int64_t y, unsigned m, unsigned d) {
  y -= m <= 2;
  const int64_t era = (y >= 0 ? y : y - 399) / 400;
  const unsigned yoe = static_cast<unsigned>(y - era * 400);
  const unsigned doy = (153 * (m + (m > 2 ? -3 : 9)) + 2) / 5 + d - 1;
  const unsigned doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
  return era * 146097 + static_cast<int64_t>(doe) - 719468;
}

// Parse an ISO-8601 UTC timestamp ("2027-01-15T08:30:00.000Z", fractional
// seconds and a space separator tolerated; a missing zone is read as
// UTC, matching the server's SQLite datetime strings). Returns epoch
// seconds, or -1 when unparseable. Explicit offsets (+08:00) are
// honoured. No timezone database, no local-time guessing.
inline int64_t ParseIso8601Utc(const std::string& s) {
  auto digit = [&](size_t i) -> int {
    return (i < s.size() && s[i] >= '0' && s[i] <= '9') ? s[i] - '0' : -1;
  };
  auto num = [&](size_t i, size_t n) -> int {
    int v = 0;
    for (size_t k = 0; k < n; ++k) {
      const int d = digit(i + k);
      if (d < 0) return -1;
      v = v * 10 + d;
    }
    return v;
  };
  if (s.size() < 19) return -1;
  const int year = num(0, 4);
  const int month = num(5, 2);
  const int day = num(8, 2);
  const int hour = num(11, 2);
  const int minute = num(14, 2);
  const int second = num(17, 2);
  if (year < 1970 || year > 9999 || s[4] != '-' || s[7] != '-' ||
      (s[10] != 'T' && s[10] != ' ') || s[13] != ':' || s[16] != ':' ||
      month < 1 || month > 12 || day < 1 || day > 31 || hour < 0 ||
      hour > 23 || minute < 0 || minute > 59 || second < 0 || second > 60) {
    return -1;
  }
  size_t i = 19;
  if (i < s.size() && s[i] == '.') {
    ++i;
    if (digit(i) < 0) return -1;
    while (digit(i) >= 0) ++i;
  }
  int64_t offset_sec = 0;
  if (i < s.size() && (s[i] == '+' || s[i] == '-')) {
    const int sign = s[i] == '-' ? -1 : 1;
    const int oh = num(i + 1, 2);
    if (oh < 0 || oh > 23) return -1;
    size_t j = i + 3;
    if (j < s.size() && s[j] == ':') ++j;
    const int om = num(j, 2);
    if (om < 0 || om > 59) return -1;
    offset_sec = sign * (oh * 3600 + om * 60);
    i = j + 2;
  } else if (i < s.size() && s[i] == 'Z') {
    ++i;
  }
  if (i != s.size()) return -1;
  const int64_t days =
      DaysFromCivil(year, static_cast<unsigned>(month),
                    static_cast<unsigned>(day));
  return days * 86400 + hour * 3600 + minute * 60 + second - offset_sec;
}

// Server policy mirrors (worker.js SESSION_*): refresh inside the last
// 7 days of the 30-day absolute lifetime.
inline constexpr int64_t kRefreshWindowSec = 7 * 24 * 3600;
// After a failed refresh (network/5xx) wait before retrying; shorten
// when expiry is close so a transient outage near day 30 still recovers.
inline constexpr int64_t kRefreshRetrySec = 3600;
inline constexpr int64_t kRefreshRetryUrgentSec = 300;

enum class RefreshDecision {
  NotLoggedIn,  // no token: nothing to refresh
  NotDue,       // metadata says the token is still comfortably valid
  Due,          // rotate now (refreshAfter reached / inside window)
  ProbeMe,      // no stored metadata (legacy session): ask /auth/me
};

// `expires_at` / `refresh_after` are the stored server timestamps (may
// be empty for sessions saved before refresh support). An unparseable
// expiry is treated as missing metadata (probe), never as "expired":
// only the server's 401 may kill a session.
inline RefreshDecision DecideRefresh(bool has_token, int64_t now_epoch,
                                     const std::string& expires_at,
                                     const std::string& refresh_after) {
  if (!has_token) return RefreshDecision::NotLoggedIn;
  const int64_t refresh_after_epoch = ParseIso8601Utc(refresh_after);
  if (refresh_after_epoch >= 0 && now_epoch >= refresh_after_epoch) {
    return RefreshDecision::Due;
  }
  const int64_t expires_epoch = ParseIso8601Utc(expires_at);
  if (expires_epoch >= 0) {
    return expires_epoch - now_epoch <= kRefreshWindowSec
               ? RefreshDecision::Due
               : RefreshDecision::NotDue;
  }
  if (refresh_after_epoch >= 0) return RefreshDecision::NotDue;
  return RefreshDecision::ProbeMe;
}

// Retry delay after a failed attempt, by time left before expiry
// (unknown expiry -> normal delay; the /me probe will re-learn it).
inline int64_t RefreshRetryDelaySec(int64_t now_epoch,
                                    const std::string& expires_at) {
  const int64_t expires_epoch = ParseIso8601Utc(expires_at);
  if (expires_epoch >= 0 && expires_epoch - now_epoch <= 24 * 3600) {
    return kRefreshRetryUrgentSec;
  }
  return kRefreshRetrySec;
}

}  // namespace vaultrefresh
