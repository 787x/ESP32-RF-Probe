#include "posix_tz.h"

// Parse without changing the process-wide timezone. Newlib tzset_r.c accepts
// 3-10 characters per name and unsigned transition times.
static bool take(const char **p, char ch)
{
    if (**p != ch) return false;
    ++*p;
    return true;
}

static bool digit(char ch)
{
    return ch >= '0' && ch <= '9';
}

static bool number(const char **p, unsigned min, unsigned max, unsigned width)
{
    unsigned value = 0, count = 0;
    while (digit(**p)) {
        if (++count > width) return false;
        value = value * 10 + (**p - '0');
        ++*p;
    }
    return count && value >= min && value <= max;
}

static bool abbreviation(const char **p)
{
    bool quoted = take(p,'<');
    const char *start = *p;
    for (;;) {
        char c = **p;
        if (!((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') ||
              (quoted && (digit(c) || c == '+' || c == '-')))) break;
        ++*p;
    }
    return *p-start >= 3 && *p-start <= 10 && (!quoted || take(p,'>'));
}

static bool optional_minutes_seconds(const char **p)
{
    if (!take(p,':')) return true;
    if (!number(p,0,59,2)) return false;
    return !take(p,':') || number(p,0,59,2);
}

static bool utc_offset(const char **p)
{
    if (**p == '-' || **p == '+') ++*p;
    return number(p,0,24,2) && optional_minutes_seconds(p);
}

static bool transition_time(const char **p)
{
    return number(p,0,167,3) && optional_minutes_seconds(p);
}

static bool transition(const char **p)
{
    if (take(p,'M')) {
        if (!number(p,1,12,2) || !take(p,'.') || !number(p,1,5,1) ||
            !take(p,'.') || !number(p,0,6,1)) return false;
    } else {
        bool julian = take(p,'J');
        if (!number(p,julian ? 1 : 0,365,3)) return false;
    }
    return !take(p,'/') || transition_time(p);
}

bool probe_valid_tz(const char *tz)
{
    take(&tz,':');
    if (!abbreviation(&tz) || !utc_offset(&tz)) return false;
    if (!*tz) return true;
    if (!abbreviation(&tz)) return false;
    if (*tz && *tz != ',' && !utc_offset(&tz)) return false;
    // Omitted rules select Newlib's default DST dates. Otherwise require both.
    return !*tz || (take(&tz,',') && transition(&tz) &&
                    take(&tz,',') && transition(&tz) && !*tz);
}
