#ifndef STARS_SETTINGS_H
#define STARS_SETTINGS_H

#include "sub_system_manager.h"

#define SETTINGS_CMD_INIT 0
#define SETTINGS_CMD_SET  1
#define SETTINGS_CMD_GET  2
#define SETTINGS_CMD_LIST 3

/* Timezone value is stored as (offset_minutes + 720), so 720 = UTC / raw RTC. */
#define SETTING_TZ_BIAS 720u

typedef enum {
    SETTING_BOOTANIM = 0,
    SETTING_TEXT_COLOR,
    SETTING_TIMEZONE,
    SETTING_KEY_COUNT
} setting_key_t;

typedef struct {
    setting_key_t key;
    unsigned int  value;
} setting_req_t;

typedef struct {
    const char   *name;
    const char   *desc;
    unsigned int  value;
} setting_entry_t;

typedef struct {
    setting_entry_t *entries;
    unsigned int     capacity;
    unsigned int     count;
} settings_list_t;

int          settings_set(setting_key_t key, unsigned int value);
unsigned int settings_get(setting_key_t key);
const char  *settings_name(setting_key_t key);

extern const subsystem_t settings_subsystem;

#endif
