#ifndef FN_PLATFORM_DAYCLOCK_H
#define FN_PLATFORM_DAYCLOCK_H

// Port specific: the one wall-clock read that reaches game state.
//
// Returns the current day number counted from the Unix epoch
// (1970-01-01 = 0), i.e. time(NULL) / 86400. Callers that need the binary's
// days-since-1900 value add 25569 themselves (GameOver's m_LastPlayedDay
// stamp, FruitSaveData's GetDaysSince1900).
//
// Test override: if the FN_FIXED_DAY env var is set (non-empty), its integer
// value is returned instead, so scenario traces (tests/scenarios/) do not
// change with the calendar. Set it through the C runtime (setenv /
// _putenv_s) -- this reads std::getenv. The game never sets it.
//
// Plain ISO C (time + getenv), so it builds for every platform.

namespace FN {

int Platform_GetDayNumber();

} // namespace FN

#endif // FN_PLATFORM_DAYCLOCK_H
