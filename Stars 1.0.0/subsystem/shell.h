#ifndef STARS_SHELL_H
#define STARS_SHELL_H

#include "sub_system_manager.h"

#define SHELL_CMD_RUN  1
#define SHELL_CMD_LOOP 2

int  shell_run(const char *line);
void shell_loop(void);

extern const subsystem_t shell_subsystem;

#endif
