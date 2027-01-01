/* Freestanding string helpers, built in-tree instead of external libc */
#include "subsystem/string.h"

void *memset(void *dst, int c, size_t n)
{
    unsigned char *p = (unsigned char *)dst;
    unsigned char *start = p;
    unsigned int dwords, tail;
    unsigned int fill = (unsigned int)(unsigned char)c * 0x01010101u;

    while (n > 0 && ((unsigned int)p & 3) != 0) {
        *p++ = (unsigned char)c;
        n--;
    }
    dwords = (unsigned int)(n >> 2);
    tail = (unsigned int)(n & 3);
    if (dwords) {
        __asm__ volatile ("cld\n\trep stosl"
                          : "+D"(p), "+c"(dwords)
                          : "a"(fill)
                          : "memory");
    }
    while (tail--)
        *p++ = (unsigned char)c;
    (void)start;
    return dst;
}

int memcmp(const void *a, const void *b, size_t n)
{
    const unsigned char *x = (const unsigned char *)a;
    const unsigned char *y = (const unsigned char *)b;
    while (n--) {
        if (*x != *y)
            return (int)*x - (int)*y;
        x++;
        y++;
    }
    return 0;
}

void *memcpy(void *dst, const void *src, size_t n)
{
    unsigned char *d = (unsigned char *)dst;
    const unsigned char *s = (const unsigned char *)src;
    unsigned int dwords, tail;

    if ((((unsigned int)d ^ (unsigned int)s) & 3) == 0) {
        while (n > 0 && ((unsigned int)d & 3) != 0) {
            *d++ = *s++;
            n--;
        }
        dwords = (unsigned int)(n >> 2);
        tail = (unsigned int)(n & 3);
        if (dwords) {
            __asm__ volatile ("cld\n\trep movsl"
                              : "+D"(d), "+S"(s), "+c"(dwords)
                              :
                              : "memory");
        }
    } else {
        dwords = (unsigned int)(n >> 2);
        tail = (unsigned int)(n & 3);
        while (dwords--) {
            d[0] = s[0]; d[1] = s[1]; d[2] = s[2]; d[3] = s[3];
            d += 4;
            s += 4;
        }
    }
    while (tail--)
        *d++ = *s++;
    return dst;
}

int strcmp(const char *a, const char *b)
{
    while (*a && *a == *b) {
        a++;
        b++;
    }
    return (int)(unsigned char)*a - (int)(unsigned char)*b;
}

static char lower_ascii(char c)
{
    if (c >= 'A' && c <= 'Z')
        return (char)(c - 'A' + 'a');
    return c;
}

int strcasecmp(const char *a, const char *b)
{
    while (*a && lower_ascii(*a) == lower_ascii(*b)) {
        a++;
        b++;
    }
    return (int)(unsigned char)lower_ascii(*a) -
           (int)(unsigned char)lower_ascii(*b);
}

int strncasecmp(const char *a, const char *b, size_t n)
{
    while (n > 0 && *a && lower_ascii(*a) == lower_ascii(*b)) {
        a++;
        b++;
        n--;
    }
    if (n == 0)
        return 0;
    return (int)(unsigned char)lower_ascii(*a) -
           (int)(unsigned char)lower_ascii(*b);
}

size_t strlen(const char *s)
{
    size_t n = 0;
    while (s[n])
        n++;
    return n;
}
