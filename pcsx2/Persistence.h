#ifndef PCSX2_PERSISTENCE_H
#define PCSX2_PERSISTENCE_H

#include <boolean.h>

#ifdef __cplusplus
extern "C" {
#endif

/* The libretro thread sets this before boot; writers read it through teardown. */
void emu_set_persistence_allowed(bool allowed);
bool emu_persistence_allowed(void);

#ifdef __cplusplus
}
#endif

#endif
