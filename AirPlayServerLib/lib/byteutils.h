//
// Created by Administrator on 2019/1/10/010.
//

#ifndef AIRPLAYSERVER_BYTEUTILS_H
#define AIRPLAYSERVER_BYTEUTILS_H
#include <stdint.h>

/* Little-endian fields of the mirror stream header. */
int byteutils_get_int(const unsigned char* b, int offset);
float byteutils_get_float(const unsigned char* b, int offset);
uint64_t byteutils_get_long(const unsigned char* b, int offset);

/* NTP timestamps (64 bit fixed point seconds) to and from microseconds. */
uint64_t ntptopts(uint64_t ntp);
uint64_t byteutils_read_timeStamp(const unsigned char* b, int offset);
void byteutils_put_timeStamp(unsigned char* b, int offset, uint64_t time);

/* Monotonic time in microseconds. */
uint64_t now_us();

#endif //AIRPLAYSERVER_BYTEUTILS_H
