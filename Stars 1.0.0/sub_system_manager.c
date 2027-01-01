/* Stars subsystem manager: static registry plus unified dispatch */
#include "services.h"

static const subsystem_t *const g_subsystems[] = {
    &settings_subsystem,
    &output_subsystem,
    &idt_subsystem,
    &rtc_subsystem,
    &keyboard_subsystem,
    &shell_subsystem,
    &net_subsystem,
    &sfs_subsystem,
};

#define SS_COUNT (sizeof(g_subsystems) / sizeof(g_subsystems[0]))

int ssm_call(const char *name, int cmd, void *arg)
{
    unsigned int i;
    if (!name)
        return SS_ERR_BAD_ARG;

    for (i = 0; i < SS_COUNT; i++) {
        if (strcmp(g_subsystems[i]->name, name) == 0)
            return g_subsystems[i]->dispatch(cmd, arg);
    }
    return SS_ERR_NOT_FOUND;
}
