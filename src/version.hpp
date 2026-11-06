#pragma once

// Single source for the reported engine version. The Makefile defines
// CROSSFEED_VERSION from its VERSION variable; keep this default in sync when
// bumping a release. Used by IPC HELLO and the GUI About dialog.
#ifndef CROSSFEED_VERSION
#define CROSSFEED_VERSION "2.8.0"
#endif

namespace crossfeed {

inline constexpr const char* CROSSFEED_VERSION_STRING = CROSSFEED_VERSION;

} // namespace crossfeed
