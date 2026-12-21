#pragma once
#include <ctype.h>
#include <stdbool.h>
#include <stdint.h>

static inline bool wifi_country_code(const uint8_t raw[3], char code[4])
{
    if (!isalnum(raw[0]) || !isalnum(raw[1]))
        return false;
    int env = toupper(raw[2]);
    code[0] = (char)toupper(raw[0]);
    code[1] = (char)toupper(raw[1]);
    code[2] = env == 'I' || env == 'O' || env == 'X' ? (char)env : 0;
    code[3] = 0;
    return true;
}
