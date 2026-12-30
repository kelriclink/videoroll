#ifndef VR_DUBBING_TIMELINE_H
#define VR_DUBBING_TIMELINE_H

#include "dubbing_private.h"

/* Call after loading the old source pin. A canonical timeline returns an owned
 * temporary SRT (unlink then free) and JSON proof (free); fixed SRTs and
 * legacy pins leave both pointers NULL. */
bool vr_dub_timeline(vr_dubbing *d,vr_error *error);

#endif
