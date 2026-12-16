// Port specific: wall-clock day number with a test override. See DayClock.h.
#include "platform/DayClock.h"

#include <cstdlib>
#include <ctime>

namespace FN {

int Platform_GetDayNumber() {
    const char* fixedDay = std::getenv("FN_FIXED_DAY");
    if (fixedDay && fixedDay[0]) {
        return std::atoi(fixedDay);
    }
    return (int)(std::time(NULL) / 86400);
}

} // namespace FN
