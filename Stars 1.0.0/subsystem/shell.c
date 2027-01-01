/* Stars shell: user-facing commands, all routed through the subsystem manager */
#include "subsystem/shell.h"
#include "subsystem/keyboard.h"
#include "subsystem/output.h"
#include "subsystem/string.h"
#include "subsystem/rtc/rtc.h"
#include "subsystem/net/net.h"
#include "subsystem/mm.h"
#include "subsystem/sfs.h"
#include "setting/settings.h"

static int parse_uint(const char *s, unsigned int *out)
{
    unsigned int v = 0;
    if (!s || !*s)
        return -1;
    if (s[0] == '0' && (s[1] == 'x' || s[1] == 'X')) {
        s += 2;
        if (!*s)
            return -1;
        while (*s) {
            unsigned int d;
            if (*s >= '0' && *s <= '9') d = (unsigned int)(*s - '0');
            else if (*s >= 'a' && *s <= 'f') d = (unsigned int)(*s - 'a' + 10);
            else if (*s >= 'A' && *s <= 'F') d = (unsigned int)(*s - 'A' + 10);
            else return -1;
            v = v * 16 + d;
            s++;
        }
    } else {
        while (*s) {
            if (*s < '0' || *s > '9')
                return -1;
            v = v * 10 + (unsigned int)(*s - '0');
            s++;
        }
    }
    *out = v;
    return 0;
}

static void trim_right(char *s)
{
    int n = (int)strlen(s);
    while (n > 0 && (s[n - 1] == ' ' || s[n - 1] == '\t'))
        s[--n] = '\0';
}

static void put_str(const char *s)
{
    ssm_call("output", OUTPUT_CMD_PRINT, (void *)s);
}

static void pad_to(const char *s, int width)
{
    int n = (int)strlen(s);
    char pad[16];
    int i;
    if (n >= width)
        return;
    for (i = 0; i < width - n; i++)
        pad[i] = ' ';
    pad[i] = '\0';
    put_str(pad);
}

static void format_value(unsigned int v, int hex, char *buf)
{
    if (hex) {
        const char *d = "0123456789ABCDEF";
        buf[0] = '0'; buf[1] = 'x';
        buf[2] = d[(v >> 4) & 0xF];
        buf[3] = d[v & 0xF];
        buf[4] = '\0';
    } else {
        char tmp[12];
        int n = 0;
        do {
            tmp[n++] = (char)('0' + (v % 10));
            v /= 10;
        } while (v);
        while (n--)
            *buf++ = tmp[n];
        *buf = '\0';
    }
}

static void cmd_help(void)
{
    put_str("Commands:\n"
            "  help              show this list\n"
            "  settings          list available settings\n"
            "  set <key> <val>   change a setting (timezone = RTC +/- hours)\n"
            "  time              show local time\n"
            "  zone              show detected timezone\n"
            "  net [cmd]         network status, dhcp, dns, arp, ping, http\n"
            "  mem               show memory stats\n"
            "  memmap            show the E820 memory map\n"
            "  sfs [cmd]         format, list, read, create folder, write, delete, goto\n"
            "  clear             clear the screen\n"
            "  echo <text>       print text\n"
            "  reboot            restart the machine\n");
}

static void cmd_settings(void)
{
    setting_entry_t entries[SETTING_KEY_COUNT];
    settings_list_t list = { entries, SETTING_KEY_COUNT, 0 };
    unsigned int i;

    if (ssm_call("settings", SETTINGS_CMD_LIST, &list) != SS_OK)
        return;
    for (i = 0; i < list.count; i++) {
        char val[16];
        int hex = strcasecmp(entries[i].name, "color") == 0;
        if ((setting_key_t)i == SETTING_TIMEZONE) {
            rtc_zone_t z;
            if (ssm_call("rtc", RTC_CMD_GET_ZONE, &z) == SS_OK) {
                unsigned int j = 0;
                while (j + 1u < sizeof(val) && z.label[j]) {
                    val[j] = z.label[j];
                    j++;
                }
                val[j] = '\0';
            } else {
                format_value(entries[i].value, 0, val);
            }
        } else {
            format_value(entries[i].value, hex, val);
        }
        put_str(entries[i].name);
        pad_to(entries[i].name, 10);
        put_str("= ");
        put_str(val);
        pad_to(val, 10);
        put_str(entries[i].desc);
        put_str("\n");
    }
}

static void cmd_set_timezone(const char *spec)
{
    rtc_zone_t z;
    char buf[128];
    if (ssm_call("rtc", RTC_CMD_SET_ZONE, (void *)spec) != SS_OK) {
        put_str("ERR: bad timezone, use RTC offset hours (e.g. 8, -5, 0)\n");
        return;
    }
    if (ssm_call("rtc", RTC_CMD_GET_ZONE, &z) != SS_OK)
        return;
    put_str("timezone = ");
    rtc_format_zone(&z, buf);
    put_str(buf);
}

static void cmd_set(char *rest)
{
    char *key, *valstr;
    setting_entry_t entries[SETTING_KEY_COUNT];
    settings_list_t list = { entries, SETTING_KEY_COUNT, 0 };
    setting_req_t req;
    unsigned int val, i;
    int found = 0;

    key = rest;
    while (*key == ' ' || *key == '\t')
        key++;
    valstr = key;
    while (*valstr && *valstr != ' ' && *valstr != '\t' && *valstr != '=')
        valstr++;
    if (*valstr == '\0') {
        put_str("ERR: use: set <key> <value>\n");
        return;
    }
    if (*valstr == '=') {
        *valstr++ = '\0';
    } else {
        *valstr++ = '\0';
        while (*valstr == ' ' || *valstr == '\t')
            valstr++;
    }
    trim_right(valstr);

    if (ssm_call("settings", SETTINGS_CMD_LIST, &list) != SS_OK)
        return;
    for (i = 0; i < list.count; i++) {
        if (strcasecmp(entries[i].name, key) == 0) {
            req.key = (setting_key_t)i;
            found = 1;
            break;
        }
    }
    if (!found) {
        put_str("ERR: unknown setting\n");
        return;
    }
    if (req.key == SETTING_TIMEZONE) {
        cmd_set_timezone(valstr);
        return;
    }
    if (parse_uint(valstr, &val) != 0) {
        put_str("ERR: bad value\n");
        return;
    }
    req.value = val;
    if (ssm_call("settings", SETTINGS_CMD_SET, &req) != SS_OK) {
        put_str("ERR: cannot set value\n");
        return;
    }
    {
        char shown[16];
        format_value(val, req.key == SETTING_TEXT_COLOR, shown);
        put_str(entries[req.key].name);
        put_str(" = ");
        put_str(shown);
        put_str("\n");
    }
    /* bootanim is a startup setting: replaying the animation here would
     * re-enter the graphics pipeline from inside the shell, so always ask
     * for a reboot instead. */
    if (req.key == SETTING_BOOTANIM)
        put_str("(applies on next boot, or type reboot)\n");
}

static void cmd_time(void)
{
    rtc_time_t t;
    rtc_zone_t z;
    char buf[128];
    int n;

    if (ssm_call("rtc", RTC_CMD_GET_TIME, &t) != SS_OK ||
        ssm_call("rtc", RTC_CMD_GET_ZONE, &z) != SS_OK)
        return;
    rtc_format_time(&t, buf);
    trim_right(buf);
    n = (int)strlen(buf);
    if (n > 0 && buf[n - 1] == '\n')
        buf[n - 1] = '\0';
    put_str("Local time: ");
    put_str(buf);
    put_str("  [");
    put_str(z.label);
    put_str("]\n");
}

static void cmd_zone(void)
{
    rtc_zone_t z;
    char buf[128];
    if (ssm_call("rtc", RTC_CMD_GET_ZONE, &z) != SS_OK)
        return;
    put_str("Timezone: ");
    rtc_format_zone(&z, buf);
    put_str(buf);
}

static void cmd_mem(char *rest)
{
    char buf[256];
    if (*rest != '\0') {
        put_str("ERR: use: mem\n");
        return;
    }
    mm_stats(buf, sizeof(buf));
    put_str(buf);
}

static void cmd_memmap(void)
{
    char line[96];
    unsigned int i, count = mm_e820_count();
    put_str("E820 memory map:\n");
    for (i = 0; i < count; i++) {
        if (mm_e820_entry(i, line, sizeof(line)) == 0)
            put_str(line);
    }
    put_str("RAM above the 64 MiB kernel pool is left idle.\n");
}

static void cmd_reboot(void)
{
    /* Pulse the 8042 keyboard controller CPU reset line */
    __asm__ volatile ("mov $0x64, %%dx\n\t"
                      "mov $0xFE, %%al\n\t"
                      "outb %%al, %%dx"
                      : : : "eax", "edx");
    for (;;)
        __asm__ volatile ("hlt");
}

int shell_run(const char *line)
{
    const char *p = line;
    char cmd[24], rest[72];
    unsigned int n = 0;

    while (*p == ' ' || *p == '\t')
        p++;
    if (*p == '\0')
        return SS_OK;

    while (*p && *p != ' ' && *p != '\t' && n < 23)
        cmd[n++] = *p++;
    cmd[n] = '\0';
    while (*p == ' ' || *p == '\t')
        p++;
    n = 0;
    while (*p && n < 71)
        rest[n++] = *p++;
    rest[n] = '\0';
    trim_right(rest);

    if (strcasecmp(cmd, "help") == 0)
        cmd_help();
    else if (strcasecmp(cmd, "settings") == 0)
        cmd_settings();
    else if (strcasecmp(cmd, "set") == 0)
        cmd_set(rest);
    else if (strcasecmp(cmd, "time") == 0)
        cmd_time();
    else if (strcasecmp(cmd, "zone") == 0)
        cmd_zone();
    else if (strcasecmp(cmd, "net") == 0)
        ssm_call("net", NET_CMD_SHELL, rest);
    else if (strcasecmp(cmd, "mem") == 0)
        cmd_mem(rest);
    else if (strcasecmp(cmd, "memmap") == 0)
        cmd_memmap();
    else if (strcasecmp(cmd, "sfs") == 0)
        ssm_call("sfs", SFS_CMD_SHELL, rest);
    else if (strcasecmp(cmd, "clear") == 0)
        ssm_call("output", OUTPUT_CMD_CLEAR, 0);
    else if (strcasecmp(cmd, "echo") == 0) {
        put_str(rest);
        put_str("\n");
    } else if (strcasecmp(cmd, "reboot") == 0)
        cmd_reboot();
    else {
        put_str("ERR: unknown command, try help\n");
        return SS_ERR_BAD_CMD;
    }
    return SS_OK;
}

void shell_loop(void)
{
    char line[80];
    char prompt[128];
    int c, n;

    for (;;) {
        if (sfs_path(prompt, sizeof(prompt)) == 0) {
            put_str(prompt);
            put_str("> ");
        } else {
            put_str("Stars> ");
        }
        n = 0;
        for (;;) {
            while ((c = keyboard_getchar()) < 0)
                __asm__ volatile ("hlt");
            if (c == '\n') {
                line[n] = '\0';
                ssm_call("output", OUTPUT_CMD_PUTCHAR, (void *)(unsigned int)'\n');
                shell_run(line);
                break;
            }
            if (c == '\b') {
                if (n > 0) {
                    n--;
                    ssm_call("output", OUTPUT_CMD_PUTCHAR, (void *)(unsigned int)'\b');
                }
            } else if (n < 78 && c >= 32 && c < 127) {
                line[n++] = (char)c;
                ssm_call("output", OUTPUT_CMD_PUTCHAR, (void *)(unsigned int)c);
            }
        }
    }
}

static int shell_dispatch(int cmd, void *arg)
{
    if (cmd == SHELL_CMD_RUN) {
        if (!arg)
            return SS_ERR_BAD_ARG;
        return shell_run((const char *)arg);
    }
    if (cmd == SHELL_CMD_LOOP) {
        shell_loop();
        return SS_OK;
    }
    return SS_ERR_BAD_CMD;
}

const subsystem_t shell_subsystem = { "shell", shell_dispatch };
