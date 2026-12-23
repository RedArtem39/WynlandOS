/*
 * WynlandOS - UDP sockets
 *
 * AF_INET/SOCK_DGRAM for programs (the kernel's own DHCP and DNS clients
 * are in drivers/net/net.c). Allocated as needed: the 16 fixed ones ran out
 * with one browser, and then no program could look a name up. Errors are
 * negative errno values; addresses in network order, ports in host order.
 *
 * Copyright (C) 2026 Red_Artem39. GPL-2.0-or-later.
 */
#pragma once

#include <wynland/types.h>
#include <wynland/waitqueue.h>

#define UDP_MAX_SOCKETS      16384        /* the table of pointers; as many as ports */
#define UDP_RX_BUF_SIZE      (208 * 1024) /* waiting datagrams, Linux's default */
#define UDP_MAX_PAYLOAD      1472         /* one Ethernet frame: nothing is fragmented */
#define UDP_EPHEMERAL_BASE   32768
#define UDP_EPHEMERAL_COUNT  16384        /* (TCP's are above) */

int  udp_socket_create(void);             /* its index, one reference, a port of its own */
void udp_socket_ref(int idx);
void udp_socket_unref(int idx);

int  udp_socket_bind(int idx, uint16_t port, bool share);   /* 0: any */
/* the peer: where plain send() goes, and the only one heard; ip 0: none again */
void udp_socket_connect(int idx, uint32_t ip, uint16_t port);

/* ip 0: the connected peer. The data in kernel memory. */
int  udp_socket_sendto(int idx, const void *data, uint32_t len, uint32_t ip, uint16_t port);
/* the oldest datagram into buf (user or kernel memory): the bytes copied,
   *full its whole length */
int  udp_socket_recvfrom(int idx, void *buf, uint32_t max, uint32_t *ip, uint16_t *port,
                         bool nonblock, bool peek, uint32_t *full);

bool udp_socket_readable(int idx);
uint32_t udp_socket_avail(int idx);       /* FIONREAD: the first datagram's length */
WaitQueue *udp_socket_wq(int idx);
uint16_t udp_socket_local_port(int idx);
bool udp_socket_remote(int idx, uint32_t *ip, uint16_t *port);

/* net.c's handle_udp(): a datagram for a program. false: nobody's. */
bool udp_socket_deliver(uint32_t src_ip, uint16_t src_port,
                        uint16_t dst_port, const void *data, uint32_t len);
