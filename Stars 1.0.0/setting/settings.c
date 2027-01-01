/* Static key-value store for Stars global settings, with CMOS persistence */
#include "setting/settings.h"

/* Two redundant CMOS bytes, each carrying its own tag and value in one byte:
 *   0xA0 = boot animation off, 0xA1 = boot animation on.
 * Some BIOSes (notably VMware) rewrite CMOS 0x3F as the century byte during
 * POST, so a separate magic byte can be lost. Self-tagged copies survive even
 * when one of the two locations is overwritten by the BIOS. */
#define CMOS_BOOTANIM_A 0x3E
#define CMOS_BOOTANIM_B 0x3F
#define CMOS_TAG        0xA0

static unsigned int g_settings[SETTING_KEY_COUNT] = {
    [SETTING_BOOTANIM]   = 1,
    [SETTING_TEXT_COLOR] = 0x0F,
    [SETTING_TIMEZONE]   = SETTING_TZ_BIAS,
};

static inline unsigned char cmos_read(unsigned char reg)
{
    unsigned char val;
    __asm__ volatile ("outb %0, %1" : : "a"(reg), "Nd"((unsigned short)0x70));
    __asm__ volatile ("inb %1, %0" : "=a"(val) : "Nd"((unsigned short)0x71));
    return val;
}

static inline void cmos_write(unsigned char reg, unsigned char val)
{
    __asm__ volatile ("outb %0, %1" : : "a"(reg), "Nd"((unsigned short)0x70));
    __asm__ volatile ("outb %0, %1" : : "a"(val), "Nd"((unsigned short)0x71));
}

static const char *const g_names[SETTING_KEY_COUNT] = {
    [SETTING_BOOTANIM]   = "bootanim",
    [SETTING_TEXT_COLOR] = "color",
    [SETTING_TIMEZONE]   = "timezone",
};

static const char *const g_descs[SETTING_KEY_COUNT] = {
    [SETTING_BOOTANIM]   = "boot animation on startup (0=off, 1=on)",
    [SETTING_TEXT_COLOR] = "foreground color index (0x00-0xFF)",
    [SETTING_TIMEZONE]   = "RTC hour offset (set timezone +8)",
};

static unsigned char bootanim_record(unsigned int on)
{
    return (unsigned char)(CMOS_TAG | (on ? 1 : 0));
}

int settings_init(void)
{
    unsigned char a = cmos_read(CMOS_BOOTANIM_A);
    unsigned char b = cmos_read(CMOS_BOOTANIM_B);
    unsigned int on = 1;

    if ((a & 0xFE) == CMOS_TAG)
        on = a & 1;
    else if ((b & 0xFE) == CMOS_TAG)
        on = b & 1;
    g_settings[SETTING_BOOTANIM] = on;
    g_settings[SETTING_TEXT_COLOR] = 0x0F;
    g_settings[SETTING_TIMEZONE] = SETTING_TZ_BIAS;
    return SS_OK;
}

int settings_set(setting_key_t key, unsigned int value)
{
    if (key >= SETTING_KEY_COUNT)
        return SS_ERR_BAD_ARG;
    if (key == SETTING_TIMEZONE && value > 840u + SETTING_TZ_BIAS)
        return SS_ERR_BAD_ARG;
    g_settings[key] = value;
    if (key == SETTING_BOOTANIM) {
        unsigned char rec = bootanim_record(value ? 1 : 0);
        cmos_write(CMOS_BOOTANIM_A, rec);
        cmos_write(CMOS_BOOTANIM_B, rec);
    }
    return SS_OK;
}

unsigned int settings_get(setting_key_t key)
{
    if (key >= SETTING_KEY_COUNT)
        return 0;
    return g_settings[key];
}

const char *settings_name(setting_key_t key)
{
    if (key >= SETTING_KEY_COUNT)
        return "?";
    return g_names[key];
}

static int settings_dispatch(int cmd, void *arg)
{
    setting_req_t *req = (setting_req_t *)arg;
    settings_list_t *list = (settings_list_t *)arg;
    unsigned int i, n;

    switch (cmd) {
    case SETTINGS_CMD_INIT:
        return settings_init();
    case SETTINGS_CMD_SET:
        if (!req)
            return SS_ERR_BAD_ARG;
        return settings_set(req->key, req->value);
    case SETTINGS_CMD_GET:
        if (!req || req->key >= SETTING_KEY_COUNT)
            return SS_ERR_BAD_ARG;
        req->value = settings_get(req->key);
        return SS_OK;
    case SETTINGS_CMD_LIST:
        if (!list || !list->entries)
            return SS_ERR_BAD_ARG;
        n = list->capacity < SETTING_KEY_COUNT ? list->capacity : SETTING_KEY_COUNT;
        for (i = 0; i < n; i++) {
            list->entries[i].name  = g_names[i];
            list->entries[i].desc  = g_descs[i];
            list->entries[i].value = g_settings[i];
        }
        list->count = n;
        return SS_OK;
    default:
        return SS_ERR_BAD_CMD;
    }
}

const subsystem_t settings_subsystem = { "settings", settings_dispatch };
