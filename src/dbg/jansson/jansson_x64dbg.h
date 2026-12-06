#pragma once

#include "jansson.h"
#include <string>

typedef json_t* JSON;

static JSON_INLINE
json_t* json_hex(unsigned json_int_t value)
{
    static constexpr char digits[] = "0123456789ABCDEF";
    char hexvalue[20] = "0x";
    char tmp[16];
    int count = 0;
    auto remaining = (unsigned long long)value;
    do
    {
        tmp[count++] = digits[remaining & 0xF];
        remaining >>= 4;
    }
    while(remaining);
    for(int i = 0; i < count; i++)
        hexvalue[2 + i] = tmp[count - 1 - i];
    return json_stringn(hexvalue, size_t(2 + count));
}

static JSON_INLINE
unsigned json_int_t json_hex_value(const json_t* hex)
{
    const char* hexvalue = json_string_value(hex);
    if(!hexvalue)
        return 0;

    if(hexvalue[0] == '0' && (hexvalue[1] == 'x' || hexvalue[1] == 'X') && hexvalue[2] != '\0')
    {
        const char* p = hexvalue + 2;
        while(*p == '0')
            p++;
        unsigned long long result = 0;
        size_t digits = 0;
        bool valid = true;
        for(; *p; p++)
        {
            unsigned digit;
            const char c = *p;
            if(c >= '0' && c <= '9')
                digit = unsigned(c - '0');
            else if(c >= 'a' && c <= 'f')
                digit = unsigned(c - 'a' + 10);
            else if(c >= 'A' && c <= 'F')
                digit = unsigned(c - 'A' + 10);
            else
            {
                valid = false;
                break;
            }
            if(++digits > 16)
            {
                valid = false;
                break;
            }
            result = (result << 4) | digit;
        }
        if(valid)
            return result;
    }

    unsigned json_int_t ret = 0;
    sscanf_s(hexvalue, "0x%llX", &ret);
    return ret;
}

static JSON_INLINE
json_t* json_string(const std::string & str)
{
    return json_stringn(str.c_str(), str.length());
}
