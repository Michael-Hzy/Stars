/* CMOS RTC with automatic timezone, city and daylight saving detection */
#include "subsystem/rtc/rtc.h"
#include "subsystem/idt/idt.h"
#include "subsystem/output.h"
#include "subsystem/string.h"
#include "setting/settings.h"

static inline unsigned char inb(unsigned short port)
{
    unsigned char ret;
    __asm__ volatile ("inb %1, %0" : "=a"(ret) : "Nd"(port));
    return ret;
}

static inline void outb(unsigned short port, unsigned char val)
{
    __asm__ volatile ("outb %0, %1" : : "a"(val), "Nd"(port));
}

static unsigned char cmos_read(unsigned char reg)
{
    outb(0x70, reg);
    return inb(0x71);
}

static void cmos_write(unsigned char reg, unsigned char val)
{
    outb(0x70, reg);
    outb(0x71, val);
}

static unsigned char bcd_to_dec(unsigned char bcd)
{
    return (unsigned char)(((bcd >> 4) * 10) + (bcd & 0x0F));
}

static rtc_zone_t g_zone;
static volatile unsigned int g_ticks = 0;
static int g_rtc_is_utc = 1;
static int g_zone_manual = 0;

static void rtc_sync_setting(void)
{
    setting_req_t req;
    req.key = SETTING_TIMEZONE;
    req.value = (unsigned int)(g_zone.offset_min + (int)SETTING_TZ_BIAS);
    ssm_call("settings", SETTINGS_CMD_SET, &req);
}

static void append_str(char *dst, const char *src)
{
    while (*dst)
        dst++;
    while (*src)
        *dst++ = *src++;
    *dst = '\0';
}

static void copy_str(char *dst, unsigned int limit, const char *src)
{
    unsigned int i = 0;
    while (i + 1 < limit && src[i]) {
        dst[i] = src[i];
        i++;
    }
    dst[i] = '\0';
}

static int sig4(const void *p, const char *s)
{
    const unsigned char *b = (const unsigned char *)p;
    return b[0] == (unsigned char)s[0] && b[1] == (unsigned char)s[1] &&
           b[2] == (unsigned char)s[2] && b[3] == (unsigned char)s[3];
}

/* ACPI FADT FeatureFlags bit 0 (RTC_STS): 1 = CMOS RTC holds local time,
 * 0 = CMOS RTC holds UTC. This is the authoritative hardware statement. */
static int acpi_rtc_utc(int *found, int *qemu_oem)
{
    unsigned char *p;
    *found = 0;
    *qemu_oem = 0;
    for (p = (unsigned char *)0xE0000; p < (unsigned char *)0x100000; p += 16) {
        unsigned int sum = 0, rsdt, len, i, n, k;
        unsigned int *ent;
        int is_qemu;
        if (!sig4(p, "RSD ") || !sig4(p + 4, "PTR "))
            continue;
        for (i = 0; i < 20; i++)
            sum += p[i];
        if ((sum & 0xFFu) != 0)
            continue;
        is_qemu = sig4(p + 9, "BOCHS") || sig4(p + 9, "BXPC");
        rsdt = *(unsigned int *)(p + 16);
        if (rsdt < 0x1000u || rsdt >= 0xFFF00000u)
            continue;
        if (!sig4((const void *)rsdt, "RSDT"))
            continue;
        len = *(unsigned int *)(rsdt + 4);
        if (len < 36u || len > 65536u)
            continue;
        n = (len - 36u) / 4u;
        ent = (unsigned int *)(rsdt + 36);
        for (k = 0; k < n; k++) {
            unsigned int addr = ent[k];
            if (addr < 0x1000u || addr >= 0xFFF00000u)
                continue;
            if (sig4((const void *)addr, "FACP")) {
                *found = 1;
                *qemu_oem = is_qemu ||
                            sig4((const void *)(addr + 9), "BOCHS") ||
                            sig4((const void *)(addr + 9), "BXPC");
                return (*(unsigned int *)(addr + 0x44) & 1u) == 0;
            }
        }
    }
    return 1;
}

/* Fallback when no ACPI table is present: VMware keeps the guest RTC in host
 * local time, while most other virtual machines keep it in UTC. */
static int vmware_rtc_local(void)
{
    unsigned int i;
    for (i = 0; i < 256u; i++) {
        unsigned int addr = 0x80000000u | (i << 11);
        unsigned int id;
        __asm__ volatile ("outl %0, %1" : : "a"(addr), "Nd"((unsigned short)0xCF8));
        __asm__ volatile ("inl %1, %0" : "=a"(id) : "Nd"((unsigned short)0xCFC));
        if ((id & 0xFFFFu) == 0x15ADu)
            return 1;
    }
    return 0;
}

/* Stars global zone table covering every standard UTC offset and the major
 * daylight saving rules. Aliases are lowercase compact words separated by '|'.
 * DST rules: 0 = none, 1 = North America, 2 = Europe/Levant,
 * 3 = Australia, 4 = New Zealand, 5 = southern South America,
 * 6 = North Africa (Morocco). */
typedef struct {
    int           std_min;
    unsigned char dst_rule;
    const char   *region;
    const char   *alias;
} zone_entry_t;

static const zone_entry_t g_zone_table[] = {
    { -720, 0, "Baker Island, United States",
      "bakerisland|etcgmt12" },
    { -660, 0, "Pago Pago, American Samoa",
      "pagopago|americansamoa|midway|niue" },
    { -600, 0, "Honolulu, United States",
      "honolulu|hawaii|hawaiian" },
    { -600, 0, "Papeete, French Polynesia",
      "papeete|tahiti|frenchpolynesia" },
    { -540, 1, "Anchorage, United States",
      "anchorage|alaska|uswest" },
    { -480, 1, "Los Angeles, United States",
      "losangeles|sanfrancisco|sanjose|seattle|portland|vancouver|california|oregon|washingtonstate|bajacalifornia|tijuana|pacific" },
    { -420, 1, "Denver, United States",
      "denver|colorado|utah|saltlakecity|phoenix|arizona|mountain" },
    { -360, 1, "Chicago, United States",
      "chicago|dallas|houston|austin|neworleans|minneapolis|kansascity|central" },
    { -360, 0, "Mexico City, Mexico",
      "mexicocity|mexico|guatemala|guatemalacity|belize|belmopan|honduras|tegucigalpa|elsalvador|sansalvador|nicaragua|managua|cocosislands" },
    { -300, 1, "New York, United States",
      "newyork|nyc|boston|washington|miami|atlanta|detroit|toronto|ottawa|montreal|eastern|usa|unitedstates|america" },
    { -300, 1, "Havana, Cuba",
      "havana|cuba|cayman|georgetown" },
    { -300, 0, "Bogota, Colombia",
      "bogota|colombia|lima|peru|quito|ecuador|panama|panamacity|kingston|jamaica|nassau|bahamas|portauprince|haiti|sanjose|costarica" },
    { -240, 1, "Halifax, Canada",
      "halifax|moncton|fredericton|charlottetown|atlanticcanada" },
    { -240, 0, "Santo Domingo, Dominican Republic",
      "santodomingo|dominican|puertorico|sanjuan|caracas|venezuela|lapaz|bolivia|guyana|georgetown|aruba|curacao|stmartin|antigua|barbados|bridgetown|trinidad|portofspain|stlucia|grenada|stvincent" },
    { -240, 5, "Asuncion, Paraguay",
      "asuncion|paraguay" },
    { -210, 1, "St. John's, Canada",
      "stjohns|newfoundland|labrador" },
    { -180, 0, "Buenos Aires, Argentina",
      "buenosaires|argentina|saopaulo|brazil|brasilia|rio|riodejaneiro|salvador|fortaleza|montevideo|uruguay|paramaribo|suriname|cayenne|frenchguiana|falklands|stanley|maceio|recife" },
    { -180, 5, "Santiago, Chile",
      "santiago|chile|valparaiso" },
    { -120, 2, "Nuuk, Greenland",
      "nuuk|greenland" },
    { -120, 0, "Fernando de Noronha, Brazil",
      "fernandodenoronha|noronha" },
    {  -60, 2, "Ponta Delgada, Portugal",
      "pontadelgada|azores" },
    {  -60, 0, "Praia, Cape Verde",
      "praia|capeverde|caboverde" },
    {    0, 2, "London, United Kingdom",
      "london|uk|unitedkingdom|england|scotland|wales|britain|dublin|ireland|lisbon|portugal|funchal|madeira|reykjavik|iceland|gmt|utc|westerneurope|westerneurope|canary|laspalmas" },
    {    0, 0, "Accra, Ghana",
      "accra|ghana|abidjan|ivorycoast|dakar|senegal|bamako|mali|conakry|guinea|freetown|sierraleone|monrovia|liberia|lome|togo|ouagadougou|burkinafaso|niamey|niger|ndjamena|chad|sthelena|ascension|gmtzero" },
    {    0, 6, "Casablanca, Morocco",
      "casablanca|morocco|rabat|marrakesh" },
    {   60, 2, "Paris, France",
      "paris|france|berlin|germany|madrid|spain|rome|italy|amsterdam|netherlands|brussels|belgium|vienna|austria|warsaw|poland|prague|czech|budapest|hungary|zurich|switzerland|stockholm|sweden|oslo|norway|copenhagen|denmark|monaco|andorra|luxembourg|bratislava|slovakia|ljubljana|slovenia|zagreb|croatia|belgrade|serbia|europe" },
    {   60, 0, "Lagos, Nigeria",
      "lagos|nigeria|abuja|algiers|algeria|tunis|tunisia|tripoli|libya|kinshasa|congo|luanda|angola|yaounde|cameroon|libreville|gabon|brazzaville|malabo|equatorialguinea|saotome|saotome|benin|portonovo" },
    {  120, 2, "Athens, Greece",
      "athens|greece|helsinki|finland|tallinn|estonia|riga|latvia|vilnius|lithuania|bucharest|romania|sofia|bulgaria|kyiv|ukraine|chisinau|moldova|sarajevo|bosnia|podgorica|montenegro|skopje|macedonia|tirana|albania|easterneurope" },
    {  120, 0, "Cairo, Egypt",
      "cairo|egypt|alexandria|johannesburg|southafrica|capetown|pretoria|durban|harare|zimbabwe|lusaka|zambia|gaborone|botswana|windhoek|namibia|khartoum|sudan|maputo|mozambique|juba|southsudan|mbabane|eswatini|maseru|lesotho|antananarivo|madagascar|dzaoudzi|mayotte|comoros" },
    {  120, 2, "Beirut, Lebanon",
      "beirut|lebanon|amman|jordan|damascus|syria|jerusalem|israel|telaviv|palestine|gaza|ramallah" },
    {  180, 0, "Moscow, Russia",
      "moscow|russia|istanbul|turkey|ankara|nairobi|kenya|addisababa|ethiopia|jeddah|saudiarabia|riyadh|doha|qatar|kuwait|bahrain|manama|baghdad|iraq|sanaa|yemen|djibouti|asmara|eritrea|kampala|uganda|kigali|rwanda|darussalam|tanzania|moroni|comoros|minsk|belarus|kaliningrad" },
    {  210, 0, "Tehran, Iran",
      "tehran|iran" },
    {  240, 0, "Dubai, United Arab Emirates",
      "dubai|uae|unitedarabemirates|abudhabi|baku|azerbaijan|tbilisi|georgia|yerevan|armenia|mauritius|portlouis|mahab|sechelles|victoria|mahe|muscat|oman|tbilisi" },
    {  270, 0, "Kabul, Afghanistan",
      "kabul|afghanistan" },
    {  300, 0, "Karachi, Pakistan",
      "karachi|pakistan|islamabad|lahore|tashkent|uzbekistan|ekaterinburg|ural|male|maldives|bishkek|kyrgyzstan|dushanbe|tajikistan|ashgabat|turkmenistan|samara|volga|atyrau" },
    {  330, 0, "New Delhi, India",
      "newdelhi|delhi|mumbai|kolkata|chennai|bangalore|bengaluru|hyderabad|india|colombo|srilanka" },
    {  345, 0, "Kathmandu, Nepal",
      "kathmandu|nepal" },
    {  360, 0, "Dhaka, Bangladesh",
      "dhaka|bangladesh|almaty|kazakhstan|omsk|siberia|thimphu|bhutan" },
    {  390, 0, "Yangon, Myanmar",
      "yangon|myanmar|burma" },
    {  390, 3, "Cocos Islands, Australia",
      "cocosislands|keeling" },
    {  420, 0, "Bangkok, Thailand",
      "bangkok|thailand|jakarta|indonesia|hanoi|vietnam|hochiminh|phnompenh|cambodia|vientiane|laos|krasnoyarsk|novokuznetsk|barnaul" },
    {  480, 0, "Beijing, China",
      "beijing|shanghai|guangzhou|shenzhen|chengdu|china|cst|singapore|hongkong|taipei|manila|philippines|kualalumpur|malaysia|ulaanbaatar|mongolia|brunei|bandarseribegawan|irkutsk|asia|zhuhai" },
    {  480, 3, "Perth, Australia",
      "perth|westernaustralia|westaustralia" },
    {  525, 3, "Eucla, Australia",
      "eucla" },
    {  540, 0, "Tokyo, Japan",
      "tokyo|osaka|japan|seoul|southkorea|korea|pyongyang|palau|yakutsk|jayapura|papua" },
    {  570, 0, "Darwin, Australia",
      "darwin|northernterritory" },
    {  570, 3, "Adelaide, Australia",
      "adelaide|southaustralia" },
    {  600, 3, "Sydney, Australia",
      "sydney|melbourne|canberra|hobart|tasmania|newsouthwales|victoria" },
    {  600, 0, "Brisbane, Australia",
      "brisbane|queensland|portmoresby|papuanewguinea|vladivostok|guam|saipan|northernmariana" },
    {  630, 3, "Lord Howe Island, Australia",
      "lordhoweisland|lordhowe" },
    {  660, 0, "Honiara, Solomon Islands",
      "honiara|solomonislands|magadan|sakhalin|palikir|micronesia|marshallislands|majuro|noumea|newcaledonia|vanuatu|portvila" },
    {  690, 0, "Norfolk Island, Australia",
      "norfolkisland|norfolk" },
    {  720, 0, "Suva, Fiji",
      "suva|fiji|wallis|futuna|tuvalu|funafuti|kiribati|tarawa|nauru|magadan|kamchatka|petropavlovsk|anadyr|chukotka" },
    {  720, 4, "Auckland, New Zealand",
      "auckland|wellington|newzealand|christchurch|dunedin|hamilton|nz" },
    {  765, 4, "Chatham Islands, New Zealand",
      "chatham|chathamislands" },
    {  780, 0, "Nuku'alofa, Tonga",
      "tonga|nukualofa|phoenixislands|samoa|apia|tokelau" },
    {  840, 0, "Kiritimati, Kiribati",
      "kiritimati|lineislands|christmasisland" }
};

static unsigned int days_in_month(unsigned int year, unsigned int month)
{
    static const unsigned int dm[12] = {
        31, 28, 31, 30, 31, 30, 31, 31, 30, 31, 30, 31
    };
    if (month < 1 || month > 12)
        return 30;
    if (month == 2 && ((year % 4 == 0 && year % 100 != 0) || year % 400 == 0))
        return 29;
    return dm[month - 1];
}

/* Days since 1970-01-01 (civil date, proleptic Gregorian). */
static int days_from_civil(unsigned int y, unsigned int m, unsigned int d)
{
    unsigned int era, yoe, mp, doy, doe;
    y -= (m <= 2);
    era = y / 400;
    yoe = y - era * 400;
    mp = (m > 2) ? (m - 3) : (m + 9);
    doy = (153 * mp + 2) / 5 + d - 1;
    doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
    return (int)(era * 146097u) + (int)doe - 719468;
}

/* 0 = Sunday, 1 = Monday, ... 6 = Saturday. */
static unsigned int weekday_from_date(unsigned int y, unsigned int m,
                                      unsigned int d)
{
    int days = days_from_civil(y, m, d);
    int w = (days + 4) % 7;
    if (w < 0)
        w += 7;
    return (unsigned int)w;
}

static unsigned int nth_weekday(unsigned int y, unsigned int m,
                                unsigned int wd, unsigned int nth)
{
    unsigned int first = weekday_from_date(y, m, 1);
    unsigned int delta = (wd + 7 - first) % 7;
    unsigned int day = 1 + delta + (nth - 1) * 7;
    if (day > days_in_month(y, m))
        return 0;
    return day;
}

static unsigned int last_weekday(unsigned int y, unsigned int m,
                                 unsigned int wd)
{
    int d = (int)days_in_month(y, m);
    while (d >= 1) {
        if (weekday_from_date(y, m, (unsigned int)d) == wd)
            return (unsigned int)d;
        d--;
    }
    return 0;
}

static int date_key(unsigned int y, unsigned int m, unsigned int d)
{
    return (int)(y * 10000u + m * 100u + d);
}

static int dst_rule_active(unsigned char rule, unsigned int y,
                           unsigned int m, unsigned int d)
{
    int key = date_key(y, m, d);
    int start, end;
    unsigned int day;

    switch (rule) {
    case 1: /* North America: 2nd Sunday of March .. 1st Sunday of November */
        day = nth_weekday(y, 3, 0, 2);
        start = day ? date_key(y, 3, day) : date_key(y, 3, 8);
        day = nth_weekday(y, 11, 0, 1);
        end = day ? date_key(y, 11, day) : date_key(y, 11, 1);
        return key >= start && key < end;
    case 2: /* Europe: last Sunday of March .. last Sunday of October */
        day = last_weekday(y, 3, 0);
        start = day ? date_key(y, 3, day) : date_key(y, 3, 31);
        day = last_weekday(y, 10, 0);
        end = day ? date_key(y, 10, day) : date_key(y, 10, 31);
        return key >= start && key < end;
    case 3: /* Australia: 1st Sunday of October .. 1st Sunday of April */
        day = nth_weekday(y, 10, 0, 1);
        start = day ? date_key(y, 10, day) : date_key(y, 10, 1);
        day = nth_weekday(y, 4, 0, 1);
        end = day ? date_key(y, 4, day) : date_key(y, 4, 1);
        return key >= start || key < end;
    case 4: /* New Zealand: last Sunday of September .. 1st Sunday of April */
        day = last_weekday(y, 9, 0);
        start = day ? date_key(y, 9, day) : date_key(y, 9, 30);
        day = nth_weekday(y, 4, 0, 1);
        end = day ? date_key(y, 4, day) : date_key(y, 4, 1);
        return key >= start || key < end;
    case 5: /* Southern South America: 1st Sunday of Sep .. 1st Sunday of Apr */
        day = nth_weekday(y, 9, 0, 1);
        start = day ? date_key(y, 9, day) : date_key(y, 9, 1);
        day = nth_weekday(y, 4, 0, 1);
        end = day ? date_key(y, 4, day) : date_key(y, 4, 1);
        return key >= start || key < end;
    case 6: /* North Africa: last Sunday of April .. last Sunday of October */
        day = last_weekday(y, 4, 0);
        start = day ? date_key(y, 4, day) : date_key(y, 4, 30);
        day = last_weekday(y, 10, 0);
        end = day ? date_key(y, 10, day) : date_key(y, 10, 31);
        return key >= start && key < end;
    default:
        return 0;
    }
}

static void make_offset_label(int offset_min, char *label)
{
    unsigned int abs_min = (unsigned int)(offset_min < 0 ?
                                          -offset_min : offset_min);
    char sign = offset_min < 0 ? '-' : '+';
    label[0] = 'U'; label[1] = 'T'; label[2] = 'C';
    label[3] = sign;
    label[4] = (char)('0' + (abs_min / 60) / 10);
    label[5] = (char)('0' + (abs_min / 60) % 10);
    label[6] = ':';
    label[7] = (char)('0' + (abs_min % 60) / 10);
    label[8] = (char)('0' + (abs_min % 60) % 10);
    label[9] = '\0';
}

static void shift_days(rtc_time_t *t, int days)
{
    int d = (int)t->day + days;
    while (d < 1) {
        if (t->month == 1) {
            t->month = 12;
            t->year--;
        } else {
            t->month--;
        }
        d += (int)days_in_month(t->year, t->month);
    }
    while ((unsigned int)d > days_in_month(t->year, t->month)) {
        d -= (int)days_in_month(t->year, t->month);
        if (t->month == 12) {
            t->month = 1;
            t->year++;
        } else {
            t->month++;
        }
    }
    t->day = (unsigned int)d;
}

static void apply_offset(rtc_time_t *t, int minutes)
{
    int total = (int)(t->hour * 60u + t->minute) + minutes;
    int day_shift = 0;
    while (total < 0) {
        total += 1440;
        day_shift--;
    }
    while (total >= 1440) {
        total -= 1440;
        day_shift++;
    }
    t->hour = (unsigned int)(total / 60);
    t->minute = (unsigned int)(total % 60);
    if (day_shift != 0)
        shift_days(t, day_shift);
}

static void read_cmos_time(rtc_time_t *out)
{
    while (cmos_read(0x8A) & 0x80)   /* wait until UIP = 0 */
        ;
    out->second = bcd_to_dec(cmos_read(0x00));
    out->minute = bcd_to_dec(cmos_read(0x02));
    out->hour   = bcd_to_dec(cmos_read(0x04));
    out->day    = bcd_to_dec(cmos_read(0x07));
    out->month  = bcd_to_dec(cmos_read(0x08));
    out->year   = 2000u + bcd_to_dec(cmos_read(0x09));
}

static void detect_rtc_base(void)
{
    int acpi_found = 0;
    int qemu_oem = 0;

    /* ACPI FADT is the authoritative statement of whether CMOS RTC holds
     * UTC or local time. VMware Workstation keeps the guest RTC in host local
     * time even when its ACPI tables are vague, while QEMU/SeaBIOS with the
     * VMware SVGA device keeps UTC; the ACPI OEM ID separates the two. */
    g_rtc_is_utc = acpi_rtc_utc(&acpi_found, &qemu_oem);
    if (!acpi_found)
        g_rtc_is_utc = !vmware_rtc_local();
    else if (!qemu_oem && vmware_rtc_local())
        g_rtc_is_utc = 0;
}

static void rtc_select_zone(unsigned int zone_sel)
{
    unsigned int count =
        (unsigned int)(sizeof(g_zone_table) / sizeof(g_zone_table[0]));
    int std_min = 0;                  /* raw RTC time when no location exists */
    unsigned char dst_rule = 0;
    rtc_time_t raw;
    int dst;

    memset(&g_zone, 0, sizeof(g_zone));
    detect_rtc_base();

    if (zone_sel >= 1 && zone_sel <= count) {
        std_min = g_zone_table[zone_sel - 1].std_min;
        dst_rule = g_zone_table[zone_sel - 1].dst_rule;
        copy_str(g_zone.region, sizeof(g_zone.region),
                 g_zone_table[zone_sel - 1].region);
    } else {
        copy_str(g_zone.region, sizeof(g_zone.region), "RTC clock");
    }
    if (g_zone.region[0] == '\0')
        copy_str(g_zone.region, sizeof(g_zone.region), "RTC clock");

    g_zone.std_offset_min = std_min;
    g_zone.has_dst = dst_rule != 0;

    read_cmos_time(&raw);
    if (g_rtc_is_utc)
        apply_offset(&raw, std_min);   /* approximate local date for DST */

    dst = dst_rule_active(dst_rule, raw.year, raw.month, raw.day);
    g_zone.dst_active = dst;
    g_zone.offset_min = std_min + (dst ? 60 : 0);
    make_offset_label(g_zone.offset_min, g_zone.label);

    if (!g_zone.has_dst)
        copy_str(g_zone.season, sizeof(g_zone.season),
                 "Standard time (no DST)");
    else if (dst)
        copy_str(g_zone.season, sizeof(g_zone.season),
                 "Daylight saving time (summer)");
    else
        copy_str(g_zone.season, sizeof(g_zone.season),
                 "Standard time (winter)");
}

static int contains_substr(const char *hay, const char *needle);
static unsigned int rtc_city_index(const char *name);

static unsigned char infer_dst_rule(const char *iana, int std_min, int dst)
{
    if (!dst)
        return 0;
    if (contains_substr(iana, "auckland") || contains_substr(iana, "chatham"))
        return 4;
    if (contains_substr(iana, "australia") || contains_substr(iana, "sydney") ||
        contains_substr(iana, "melbourne") || contains_substr(iana, "adelaide") ||
        contains_substr(iana, "hobart") || contains_substr(iana, "perth") ||
        contains_substr(iana, "lord_howe") || contains_substr(iana, "eucla"))
        return 3;
    if (contains_substr(iana, "santiago") || contains_substr(iana, "asuncion") ||
        contains_substr(iana, "paraguay"))
        return 5;
    if (contains_substr(iana, "casablanca") || contains_substr(iana, "morocco"))
        return 6;
    if (contains_substr(iana, "europe") || contains_substr(iana, "africa") ||
        contains_substr(iana, "beirut") || contains_substr(iana, "amman") ||
        contains_substr(iana, "damascus") || contains_substr(iana, "jerusalem") ||
        contains_substr(iana, "atlantic"))
        return 2;
    if (contains_substr(iana, "america"))
        return 1;
    return std_min < 0 ? 1 : 0;
}

/* Apply a detected geographical location. The exact offset and DST flag come
 * from the location service, so every IANA zone and every city is handled,
 * including half-hour and 45-minute offsets not present in the static table. */
static void rtc_apply_location(const rtc_location_t *loc)
{
    unsigned int idx = 0, i;
    char region[64];
    int off, dst, std;
    unsigned char rule;

    if (!loc)
        return;
    if (loc->iana[0])
        idx = rtc_city_index(loc->iana);
    if (!idx && loc->city[0])
        idx = rtc_city_index(loc->city);
    rtc_select_zone(idx);

    off = loc->offset_min;
    if (off < -720 || off > 840)
        off = g_zone.offset_min;
    dst = loc->dst ? 1 : 0;
    std = off - (dst ? 60 : 0);
    rule = infer_dst_rule(loc->iana, std, dst);

    region[0] = '\0';
    if (loc->city[0]) {
        copy_str(region, sizeof(region), loc->city);
        if (loc->country[0]) {
            append_str(region, ", ");
            append_str(region, loc->country);
        }
    } else if (loc->iana[0]) {
        const char *p = loc->iana;
        while (*p && *p != '/')
            p++;
        if (*p == '/')
            p++;
        copy_str(region, sizeof(region), p);
    }
    for (i = 0; region[i]; i++) {
        if (region[i] == '_')
            region[i] = ' ';
    }
    if (region[0])
        copy_str(g_zone.region, sizeof(g_zone.region), region);

    g_zone.has_dst = (idx != 0 && g_zone.has_dst) || (rule != 0);
    g_zone.dst_active = dst;
    g_zone.offset_min = off;
    g_zone.std_offset_min = std;
    make_offset_label(off, g_zone.label);
    if (!g_zone.has_dst)
        copy_str(g_zone.season, sizeof(g_zone.season),
                 "Standard time (no DST)");
    else if (dst)
        copy_str(g_zone.season, sizeof(g_zone.season),
                 "Daylight saving time (summer)");
    else
        copy_str(g_zone.season, sizeof(g_zone.season),
                 "Standard time (winter)");
    rtc_sync_setting();
}

static char lower_ascii(char c)
{
    if (c >= 'A' && c <= 'Z')
        return (char)(c - 'A' + 'a');
    return c;
}

static int alias_matches(const char *aliases, const char *name)
{
    char word[40];
    unsigned int n = 0;
    const char *p = aliases;

    for (;;) {
        while (*p == '|')
            p++;
        n = 0;
        while (*p && *p != '|') {
            if (n + 1 < sizeof(word))
                word[n++] = *p;
            p++;
        }
        word[n] = '\0';
        if (word[0] && strcmp(word, name) == 0)
            return 1;
        if (!*p)
            break;
    }
    return 0;
}

static int contains_substr(const char *hay, const char *needle)
{
    unsigned int nl = strlen(needle);
    if (nl == 0)
        return 0;
    while (*hay) {
        unsigned int i = 0;
        while (i < nl && hay[i] && hay[i] == needle[i])
            i++;
        if (i == nl)
            return 1;
        hay++;
    }
    return 0;
}

/* Map an IANA-style city or timezone string (e.g. "Asia/Shanghai") to a
 * Stars city index. Returns 0 when no match is found. */
static unsigned int rtc_city_index(const char *name)
{
    char norm[64], city[40];
    unsigned int n = 0, ci = 0, i, count;
    const char *p = name ? name : "";
    const char *slash = 0;

    while (*p) {
        if (*p == '/')
            slash = p + 1;
        p++;
    }
    p = name ? name : "";
    while (*p && n + 1 < sizeof(norm)) {
        char c = lower_ascii(*p);
        if ((c >= 'a' && c <= 'z') || (c >= '0' && c <= '9'))
            norm[n++] = c;
        p++;
    }
    norm[n] = '\0';
    if (n == 0)
        return 0;

    if (slash) {
        p = slash;
        while (*p && ci + 1 < sizeof(city)) {
            char c = lower_ascii(*p);
            if ((c >= 'a' && c <= 'z') || (c >= '0' && c <= '9'))
                city[ci++] = c;
            p++;
        }
        city[ci] = '\0';
    }

    count = (unsigned int)(sizeof(g_zone_table) / sizeof(g_zone_table[0]));

    /* Prefer the city segment of an IANA name, e.g. "Shanghai". */
    if (city[0]) {
        for (i = 0; i < count; i++)
            if (alias_matches(g_zone_table[i].alias, city))
                return i + 1;
    }
    /* Then try the compact full name, e.g. "asiashanghai". */
    for (i = 0; i < count; i++)
        if (alias_matches(g_zone_table[i].alias, norm))
            return i + 1;

    /* Finally use the longest alias token contained in the full name. */
    {
        unsigned int best = 0, best_len = 0;
        for (i = 0; i < count; i++) {
            const char *a = g_zone_table[i].alias;
            while (*a) {
                char word[40];
                unsigned int w = 0;
                while (*a == '|')
                    a++;
                while (*a && *a != '|') {
                    if (w + 1 < sizeof(word))
                        word[w++] = *a;
                    a++;
                }
                word[w] = '\0';
                if (w > best_len && w >= 3 && contains_substr(norm, word)) {
                    best = i + 1;
                    best_len = w;
                }
            }
        }
        return best;
    }
}

/* Set a manual timezone as hours added to or subtracted from raw RTC time:
 * "8", "-5", "+8", "+5:30", "UTC+8", "auto" (raw RTC) or a city alias.
 * Manual settings are not overwritten by autozone. */
static int rtc_set_zone(const char *spec)
{
    const char *p = spec ? spec : "";
    int neg = 0, hours = 0, mins = 0, off;
    int has_digits = 0;
    unsigned int idx;

    while (*p == ' ' || *p == '\t')
        p++;
    if (strcasecmp(p, "auto") == 0 || strcasecmp(p, "rtc") == 0 ||
        strcasecmp(p, "local") == 0 || strcasecmp(p, "none") == 0 ||
        strcasecmp(p, "utc") == 0 || strcasecmp(p, "gmt") == 0 ||
        strcasecmp(p, "z") == 0) {
        g_zone_manual = 0;
        rtc_select_zone(0);
        rtc_sync_setting();
        return 0;
    }
    if ((strncasecmp(p, "utc", 3) == 0 || strncasecmp(p, "gmt", 3) == 0) &&
        (p[3] == '+' || p[3] == '-' || p[3] == ':' ||
         (p[3] >= '0' && p[3] <= '9'))) {
        p += 3;
    }
    if (*p == '+' || *p == '-') {
        neg = (*p == '-');
        p++;
    }
    if (*p < '0' || *p > '9')
        goto by_city;
    while (*p >= '0' && *p <= '9') {
        hours = hours * 10 + (*p - '0');
        has_digits = 1;
        p++;
    }
    if (*p == ':') {
        p++;
        while (*p >= '0' && *p <= '9') {
            mins = mins * 10 + (*p - '0');
            p++;
        }
    }
    while (*p == ' ' || *p == '\t')
        p++;
    if (*p != '\0' || !has_digits)
        goto by_city;
    off = hours * 60 + mins;         /* plain number = hours from RTC */
    if (neg)
        off = -off;
    if (off < -720 || off > 840)
        return -1;

    g_zone_manual = 1;
    rtc_select_zone(0);
    g_zone.offset_min = off;
    g_zone.std_offset_min = off;
    g_zone.has_dst = 0;
    g_zone.dst_active = 0;
    copy_str(g_zone.region, sizeof(g_zone.region), "Manual timezone");
    make_offset_label(off, g_zone.label);
    copy_str(g_zone.season, sizeof(g_zone.season),
             "Standard time (no DST)");
    rtc_sync_setting();
    return 0;

by_city:
    idx = rtc_city_index(spec);
    if (idx == 0)
        return -1;
    g_zone_manual = 1;
    rtc_select_zone(idx);
    rtc_sync_setting();
    return 0;
}

/* Produce civil local time. When CMOS already holds local time (as on VMware
 * or a Windows-configured BIOS), do not apply the offset a second time. */
static void rtc_read_local(rtc_time_t *out)
{
    read_cmos_time(out);
    if (g_rtc_is_utc)
        apply_offset(out, g_zone.offset_min);
}

void rtc_format_time(const rtc_time_t *t, char *buf)
{
    buf[0]  = (char)('0' + t->hour / 10);
    buf[1]  = (char)('0' + t->hour % 10);
    buf[2]  = ':';
    buf[3]  = (char)('0' + t->minute / 10);
    buf[4]  = (char)('0' + t->minute % 10);
    buf[5]  = ':';
    buf[6]  = (char)('0' + t->second / 10);
    buf[7]  = (char)('0' + t->second % 10);
    buf[8]  = ' ';
    buf[9]  = (char)('0' + (t->year / 1000) % 10);
    buf[10] = (char)('0' + (t->year / 100) % 10);
    buf[11] = (char)('0' + (t->year / 10) % 10);
    buf[12] = (char)('0' + t->year % 10);
    buf[13] = '-';
    buf[14] = (char)('0' + t->month / 10);
    buf[15] = (char)('0' + t->month % 10);
    buf[16] = '-';
    buf[17] = (char)('0' + t->day / 10);
    buf[18] = (char)('0' + t->day % 10);
    buf[19] = '\n';
    buf[20] = '\0';
}

void rtc_format_zone(const rtc_zone_t *z, char *buf)
{
    buf[0] = '\0';
    append_str(buf, z->label);
    append_str(buf, " ");
    append_str(buf, z->region);
    append_str(buf, " ");
    append_str(buf, z->season);
    append_str(buf, "\n");
}

void rtc_format_clock(const rtc_time_t *t, char *buf)
{
    buf[0] = (char)('0' + t->hour / 10);
    buf[1] = (char)('0' + t->hour % 10);
    buf[2] = ':';
    buf[3] = (char)('0' + t->minute / 10);
    buf[4] = (char)('0' + t->minute % 10);
    buf[5] = ':';
    buf[6] = (char)('0' + t->second / 10);
    buf[7] = (char)('0' + t->second % 10);
    buf[8] = '\0';
}

static void rtc_refresh_status(void)
{
    rtc_time_t now;
    char clock[16];
    rtc_read_local(&now);
    rtc_format_clock(&now, clock);
    ssm_call("output", OUTPUT_CMD_STATUS, clock);
}

unsigned int rtc_ticks(void)
{
    return g_ticks;
}

/* IRQ8 ticks refresh the status row clock without disturbing the shell */
static void rtc_handler(registers_t *r)
{
    (void)r;
    cmos_read(0x0C);
    g_ticks++;
    if (!output_is_animating()) {
        rtc_refresh_status();
        output_tick();
    }
}

static int rtc_init(void)
{
    unsigned char reg_b;

    cmos_write(0x8A, (unsigned char)((cmos_read(0x8A) & 0xF0) | 0x0F));
    reg_b = cmos_read(0x8B);
    reg_b &= (unsigned char)~(0x20 | 0x10 | 0x08 | 0x04);
    cmos_write(0x8B, (unsigned char)(reg_b | 0x40 | 0x02));
    cmos_read(0x0C);

    rtc_select_zone(0);
    outb(0xA1, (unsigned char)(inb(0xA1) & ~0x01));
    isr_install_handler(40, rtc_handler);
    /* Do not paint the status bar here: the boot animation owns the screen
     * until it finishes, and then restores the clock itself. */

    return SS_OK;
}

static int rtc_dispatch(int cmd, void *arg)
{
    const char *city = (const char *)arg;

    switch (cmd) {
    case RTC_CMD_INIT:
        return rtc_init();
    case RTC_CMD_GET_TIME:
        if (!arg)
            return SS_ERR_BAD_ARG;
        rtc_read_local((rtc_time_t *)arg);
        return SS_OK;
    case RTC_CMD_GET_ZONE:
        if (!arg)
            return SS_ERR_BAD_ARG;
        *(rtc_zone_t *)arg = g_zone;
        return SS_OK;
    case RTC_CMD_SET_CITY:
        if (!city)
            return SS_ERR_BAD_ARG;
        /* Keep the discovered city for this boot only; the stable CMOS record
         * holds bootanim alone so moving to another region never inherits a
         * stale city when offline. */
        rtc_select_zone(rtc_city_index(city));
        return SS_OK;
    case RTC_CMD_SET_LOCATION:
        if (!arg)
            return SS_ERR_BAD_ARG;
        if (g_zone_manual)
            return SS_OK;
        rtc_apply_location((const rtc_location_t *)arg);
        return SS_OK;
    case RTC_CMD_SET_ZONE:
        if (!arg)
            return SS_ERR_BAD_ARG;
        if (rtc_set_zone((const char *)arg) != 0)
            return SS_ERR_BAD_ARG;
        return SS_OK;
    default:
        return SS_ERR_BAD_CMD;
    }
}

const subsystem_t rtc_subsystem = { "rtc", rtc_dispatch };
