//
// Created by Administrator on 2019/1/10/010.
//

#include <string.h>
#include <time.h>
#include "byteutils.h"
#ifdef WIN32
#include <Windows.h>
#endif // WIN32

/* One second in the 32 bit fraction of an NTP timestamp. */
#define NTP_FRACTION_UNIT 0x100000000ULL
#define OFFSET_1900_TO_1970 2208988800ULL

int byteutils_get_int(const unsigned char* b, int offset) {
    return (int)(((uint32_t)b[offset + 3] << 24) | ((uint32_t)b[offset + 2] << 16) | ((uint32_t)b[offset + 1] << 8) | (uint32_t)b[offset]);
}

float byteutils_get_float(const unsigned char* b, int offset) {
    float value;
    memcpy(&value, b + offset, sizeof(value));
    return value;
}

static uint64_t byteutils_get_int2(const unsigned char* b, int offset) {
    return ((uint64_t)(b[offset + 3] & 0xff) << 24) | ((uint64_t)(b[offset + 2] & 0xff) << 16) | ((uint64_t)(b[offset + 1] & 0xff) << 8) | ((uint64_t)b[offset] & 0xff);
}

uint64_t byteutils_get_long(const unsigned char* b, int offset) {
    return (byteutils_get_int2(b, offset + 4)) << 32 | byteutils_get_int2(b, offset);
}

//s -> us
uint64_t ntptopts(uint64_t ntp) {
    return (((ntp >> 32) & 0xffffffff)* 1000000) + ((ntp & 0xffffffff) * 1000 * 1000 / NTP_FRACTION_UNIT) ;
}

static uint64_t byteutils_read_int(const unsigned char* b, int offset) {
    return ((uint64_t)b[offset]  << 24) | ((uint64_t)b[offset + 1]  << 16) | ((uint64_t)b[offset + 2] << 8) | ((uint64_t)b[offset + 3]  << 0);
}
//s->us
uint64_t byteutils_read_timeStamp(const unsigned char* b, int offset) {
    uint64_t seconds = (uint32_t)(byteutils_read_int(b, offset) - OFFSET_1900_TO_1970);
    return (seconds * 1000000) + ((byteutils_read_int(b, offset + 4) * 1000000) / NTP_FRACTION_UNIT);
}
// us time to ntp
void byteutils_put_timeStamp(unsigned char* b, int offset, uint64_t time) {
    uint64_t seconds = time / 1000000L;
    uint64_t microseconds = time - seconds * 1000000L;
    seconds += OFFSET_1900_TO_1970;

    // write seconds in big endian format
    b[offset++] = (uint8_t)(seconds >> 24);
    b[offset++] = (uint8_t)(seconds >> 16);
    b[offset++] = (uint8_t)(seconds >> 8);
    b[offset++] = (uint8_t)(seconds >> 0);

    uint64_t fraction = microseconds * NTP_FRACTION_UNIT / 1000000L;
    // write fraction in big endian format
    b[offset++] = (uint8_t)(fraction >> 24);
    b[offset++] = (uint8_t)(fraction >> 16);
    b[offset++] = (uint8_t)(fraction >> 8);
    b[offset++] = (uint8_t)(fraction >> 0);
}

uint64_t now_us() {
#ifdef WIN32
    LARGE_INTEGER frequency;
    LARGE_INTEGER counter;

    QueryPerformanceFrequency(&frequency);
    QueryPerformanceCounter(&counter);
    return (uint64_t)(counter.QuadPart / frequency.QuadPart) * 1000000ULL
        + (uint64_t)(counter.QuadPart % frequency.QuadPart) * 1000000ULL / (uint64_t)frequency.QuadPart;
#else
    struct timespec time;
    clock_gettime(CLOCK_MONOTONIC, &time);
    return (uint64_t)time.tv_sec * 1000000L + (uint64_t)(time.tv_nsec / 1000);
#endif
}
