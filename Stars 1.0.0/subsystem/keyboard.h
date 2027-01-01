#ifndef STARS_KEYBOARD_H
#define STARS_KEYBOARD_H

#include "sub_system_manager.h"

#define KEYBOARD_CMD_INIT 1

int keyboard_getchar(void);   /* -1 when no key is queued */

extern const subsystem_t keyboard_subsystem;

#endif
