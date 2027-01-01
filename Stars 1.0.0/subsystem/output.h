#ifndef STARS_OUTPUT_H
#define STARS_OUTPUT_H

#include "sub_system_manager.h"

#define OUTPUT_CMD_PRINT    1
#define OUTPUT_CMD_CLEAR    2
#define OUTPUT_CMD_PUTCHAR  3   /* arg: (void *)(unsigned int)ch */
#define OUTPUT_CMD_STATUS   4   /* arg: const char *, top status row */
#define OUTPUT_CMD_BOOTANIM 5   /* plays boot animation if SETTING_BOOTANIM is on */

void printchar(char c);
void print(const char *s);
void output_clear(void);
void output_status(const char *s);
void output_boot_anim(void);
void output_tick(void);
int  output_is_animating(void);

extern const subsystem_t output_subsystem;

#endif
