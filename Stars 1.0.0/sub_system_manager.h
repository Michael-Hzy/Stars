#ifndef STARS_SUB_SYSTEM_MANAGER_H
#define STARS_SUB_SYSTEM_MANAGER_H

/* Stars core: subsystem contract and single dispatch entry */
#define SS_OK            0
#define SS_ERR_NOT_FOUND -1
#define SS_ERR_BAD_CMD   -2
#define SS_ERR_BAD_ARG   -3

typedef int (*ss_dispatch_fn)(int cmd, void *arg);

typedef struct {
    const char    *name;
    ss_dispatch_fn dispatch;
} subsystem_t;

int ssm_call(const char *name, int cmd, void *arg);

#define call_ss(name, cmd, arg) ssm_call((name), (cmd), (void *)(arg))

#endif
