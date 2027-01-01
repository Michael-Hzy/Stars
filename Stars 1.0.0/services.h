#ifndef STARS_SERVICES_H
#define STARS_SERVICES_H

/* Service catalog: kernel and shell see only this header */
#include "sub_system_manager.h"
#include "setting/settings.h"
#include "subsystem/string.h"
#include "subsystem/output.h"
#include "subsystem/keyboard.h"
#include "subsystem/shell.h"
#include "subsystem/idt/idt.h"
#include "subsystem/rtc/rtc.h"
#include "subsystem/net/net.h"
#include "subsystem/sfs.h"

extern const subsystem_t sfs_subsystem;

#define call_settings(key, val) \
    ssm_call("settings", SETTINGS_CMD_SET, \
             &(setting_req_t){ (setting_key_t)(key), (unsigned int)(val) })

#define call_output(cmd, arg)   ssm_call("output",   (cmd), (void *)(arg))
#define call_idt(cmd, arg)      ssm_call("idt",      (cmd), (void *)(arg))
#define call_keyboard(cmd, arg) ssm_call("keyboard", (cmd), (void *)(arg))
#define call_rtc(cmd, arg)      ssm_call("rtc",      (cmd), (void *)(arg))
#define call_shell(cmd, arg)    ssm_call("shell",    (cmd), (void *)(arg))
#define call_sfs(cmd, arg)      ssm_call("sfs",      (cmd), (void *)(arg))

#endif
