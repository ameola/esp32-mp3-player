// UTC-only localtime_r() and mktime(). The player never sets a time zone,
// so these are all it needs, and defining them here keeps newlib's own
// (and its time zone code behind them) out of the link: with PSRAM's cache
// workaround those sit in IRAM, ~1.8 KB that Bluetooth's controller needs
// (the link overflowed IRAM without this). FatFs's file dates
// (get_fattime) and HTTPClient call them.
#include <time.h>

extern "C" struct tm *localtime_r(const time_t *t, struct tm *out) {
  return gmtime_r(t, out);
}

extern "C" struct tm *localtime(const time_t *t) {
  static struct tm buf;
  return gmtime_r(t, &buf);
}

// Days since 1970-01-01 of a proleptic Gregorian date (month 1-12).
static long daysFromCivil(long y, int m, int d) {
  y -= m <= 2;
  const long era = (y >= 0 ? y : y - 399) / 400;
  const long yoe = y - era * 400;
  const long doy = (153 * (m + (m > 2 ? -3 : 9)) + 2) / 5 + d - 1;
  return era * 146097 + yoe * 365 + yoe / 4 - yoe / 100 + doy - 719468;
}

extern "C" time_t mktime(struct tm *tm) {
  // Fields out of range (tm_mon 13, tm_mday 0...) carry over, as mktime's do.
  long y = tm->tm_year + 1900L, m = tm->tm_mon;
  y += m / 12;
  m %= 12;
  if (m < 0) {
    m += 12;
    y--;
  }
  const time_t t = static_cast<time_t>(daysFromCivil(y, m + 1, 1) + tm->tm_mday - 1) * 86400 +
                   tm->tm_hour * 3600L + tm->tm_min * 60L + tm->tm_sec;
  gmtime_r(&t, tm);  // normalised fields, weekday and day of the year
  return t;
}
