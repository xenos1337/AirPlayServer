/**
 *  Copyright (C) 2011-2012  Juho Vähä-Herttua
 *
 *  This library is free software; you can redistribute it and/or
 *  modify it under the terms of the GNU Lesser General Public
 *  License as published by the Free Software Foundation; either
 *  version 2.1 of the License, or (at your option) any later version.
 *
 *  This library is distributed in the hope that it will be useful,
 *  but WITHOUT ANY WARRANTY; without even the implied warranty of
 *  MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the GNU
 *  Lesser General Public License for more details.
 */

#ifndef NETUTILS_H
#define NETUTILS_H

#include "compat.h"

int netutils_init();
void netutils_cleanup();

/* Creates a socket bound to *port on every interface; port 0 picks a free one
 * and stores it in *port. Returns SOCKET_HANDLE_INVALID on failure and leaves
 * the socket error set. */
socket_handle_t netutils_init_socket(unsigned short *port, int use_ipv6, int use_udp);
unsigned char *netutils_get_address(void *sockaddr, int *length);
int netutils_parse_address(int family, const char *src, void *dst, int dstlen);
/* 1 if both socket addresses carry the same IP address; ports are ignored. */
int netutils_same_address(const struct sockaddr_storage *first, const struct sockaddr_storage *second);
/* Keeps child processes from inheriting the socket. */
void netutils_no_inherit(socket_handle_t socket_fd);
/* Makes TCP notice a vanished peer after idle_ms without traffic plus ten
 * unanswered probes sent interval_ms apart. */
void netutils_set_keepalive(socket_handle_t socket_fd, unsigned int idle_ms, unsigned int interval_ms);

#endif
