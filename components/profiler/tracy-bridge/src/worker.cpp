// The C API of the client, which the game's Python uses, also reports the end of a zone that began during an earlier
// capture. Tracy takes it for broken instrumentation and stops. Such a zone encloses everything its thread has done
// since, so the end always arrives when nothing else is open, and leaving it out changes no other zone.
#include "TracyWorker.hpp"

// The only use of this name is `m_failure = Failure::ZoneDoubleEnd;`. The number of the zone, sent ahead of the end, has
// to go as well, or the next zone of the thread would take it for its own.
#define ZoneDoubleEnd None; GetCurrentThreadData()->nextZoneId = 0
#include "TracyWorker.cpp"
