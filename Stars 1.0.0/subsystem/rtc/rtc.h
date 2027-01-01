#ifndef STARS_RTC_H
#define STARS_RTC_H

#include "sub_system_manager.h"

#define RTC_CMD_INIT         1
#define RTC_CMD_GET_TIME     2   /* arg: rtc_time_t * */
#define RTC_CMD_GET_ZONE     3   /* arg: rtc_zone_t * */
#define RTC_CMD_SET_CITY     4   /* arg: const char * city alias; "" = automatic */
#define RTC_CMD_SET_LOCATION 5   /* arg: const rtc_location_t * */
#define RTC_CMD_SET_ZONE     6   /* arg: const char * offset, city or "auto" */

typedef struct {
    unsigned int year, month, day, hour, minute, second;
} rtc_time_t;

typedef struct {
    char iana[48];       /* IANA zone name, e.g. "Asia/Shanghai" */
    char city[32];       /* detected city, e.g. "Beijing" */
    char country[32];    /* detected country/region, e.g. "China" */
    int  offset_min;     /* effective UTC offset in minutes (DST included) */
    int  dst;            /* 1 when DST is currently active */
} rtc_location_t;

typedef struct {
    int   offset_min;        /* effective offset east of UTC (includes DST) */
    int   std_offset_min;    /* standard offset east of UTC */
    int   dst_active;        /* 1 when daylight saving time is in effect */
    int   has_dst;           /* 1 when the city observes daylight saving */
    char  label[16];         /* e.g. "UTC+08:00" (effective offset) */
    char  region[32];        /* e.g. "Beijing, China" */
    char  season[32];        /* e.g. "Standard time (no DST)" */
} rtc_zone_t;

unsigned int rtc_ticks(void);
void rtc_format_time(const rtc_time_t *t, char *buf);
void rtc_format_clock(const rtc_time_t *t, char *buf);
void rtc_format_zone(const rtc_zone_t *z, char *buf);

extern const subsystem_t rtc_subsystem;

#endif
