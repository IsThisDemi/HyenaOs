#pragma once
#include <stdint.h>

/* 6-byte Ethernet MAC address */
typedef struct { uint8_t b[6]; } mac_addr_t;

/* IPv4 address in host byte order */
typedef uint32_t ip4_t;

/* Convenience macro: IP4(192,168,1,1) */
#define IP4(a,b,c,d) ((ip4_t)(((uint32_t)(a)<<24)|((uint32_t)(b)<<16)|  \
                               ((uint32_t)(c)<<8) |(uint32_t)(d)))

/* ── Network state (valid after net_up / DHCP) ──────────────────────────── */
extern mac_addr_t g_net_mac;
extern ip4_t      g_net_ip;
extern ip4_t      g_net_gw;
extern ip4_t      g_net_mask;
extern ip4_t      g_net_dns;
extern int        g_net_ready;   /* 1 after DHCP succeeded */
extern int        g_net_hw_ok;   /* 1 if RTL8139 was found */

/* ── Wall-clock time ─────────────────────────────────────────────────────
 * g_wall_time: seconds since Unix epoch (0 = unknown)
 * g_wall_tick: timer_ticks value at the moment g_wall_time was set
 * Current time: g_wall_time + (timer_ticks - g_wall_tick) / 100          */
extern volatile uint64_t g_wall_time;
extern volatile uint32_t g_wall_tick;

/* Initialise the NIC (and read RTC for approximate wall time).
 * Must be called once from kmain, before the scheduler starts.           */
void net_init(void);

/* Run the DHCP 4-way handshake to obtain an IP address.
 * Returns 1 on success, 0 on timeout/no NIC.                            */
int net_up(void);

/* Query an NTP server (IP in host byte order) for the current time.
 * On success sets g_wall_time and returns 1; 0 on failure.              */
int net_ntp(ip4_t server_ip, uint64_t *unix_time_out);

/* Resolve a hostname to an IPv4 address via g_net_dns.
 * Returns 1 on success (sets *out); 0 on failure.                       */
int net_dns_resolve(const char *name, ip4_t *out);

/* Poll the NIC for incoming frames (call from idle loop or shell).       */
void net_poll(void);

/* Return current Unix time (uses g_wall_time + elapsed ticks).
 * Returns 0 if no time source is available.                             */
uint64_t net_get_time(void);

/* Format unix timestamp as "YYYY-MM-DD HH:MM:SS UTC" into buf[26].      */
void net_fmt_time(uint64_t ts, char *buf26);

/* Format IPv4 address as "A.B.C.D" into buf[16].                        */
void net_fmt_ip(ip4_t ip, char *buf16);

/* Format MAC address as "aa:bb:cc:dd:ee:ff" into buf[18].               */
void net_fmt_mac(const mac_addr_t *mac, char *buf18);

/* ── ICMP ping ──────────────────────────────────────────────────────────────
 * Send one ICMP echo request; wait up to 5 s for reply.
 * Returns 0 on success (*rtt_ms_out = round-trip ms), -1 on timeout.        */
int net_ping(ip4_t target, uint16_t id, uint16_t seq, uint32_t *rtt_ms_out);

/* ── TCP client — API indicizzata (multi-connessione, bloccante) ─────────────
 * Ogni connessione ha un indice (handle) 0..N-1.
 * Uso: open → write → read loop → shut                                    */
int  net_tcp_open(ip4_t remote_ip, uint16_t remote_port);   /* handle o -1 */
int  net_tcp_write(int c, const uint8_t *data, uint32_t len);
int  net_tcp_read(int c, uint8_t *buf, uint32_t maxlen, uint32_t timeout_ticks);
void net_tcp_shut(int c);
int  net_tcp_status(int c);

/* ── TCP client (wrapper "connessione singola", legacy) ──────────────────────
 * Usage: connect → send → recv loop → close                               */

/* Open a TCP connection to remote_ip:remote_port.
 * Returns 1 on success (ESTABLISHED), 0 on failure.                      */
int  net_tcp_connect(ip4_t remote_ip, uint16_t remote_port);

/* Send data on the established connection.
 * Returns 1 on success, 0 if not connected.                              */
int  net_tcp_send(const uint8_t *data, uint32_t len);

/* Receive up to maxlen bytes into buf.
 * Blocks until data arrives or timeout_ticks elapses.
 * Returns bytes read; 0 = timeout; -1 = connection closed/reset.        */
int  net_tcp_recv(uint8_t *buf, uint32_t maxlen, uint32_t timeout_ticks);

/* Close the connection gracefully (sends FIN).                           */
void net_tcp_close(void);

/* ── UDP socket (ABI Linux: SOCK_DGRAM, es. resolver DNS di musl) ────────── */
/* UDP sockets for userspace (per-socket port and datagram queue). */
int      net_udp_socket(void);
int      net_udp_bind(int id, uint16_t port);
uint16_t net_udp_port(int id);
void     net_udp_free(int id);
int      net_udp_pending(int id);
uint32_t net_udp_gen(int id);
int      net_udp_send(int id, ip4_t dst, uint16_t dport, const uint8_t *data, uint32_t len);
int      net_udp_recv_from(int id, uint8_t *buf, uint32_t max, ip4_t *src, uint16_t *sport, uint32_t *full, int peek);
int  net_udp_open(void);                                  /* porta locale (o -1) */
void net_udp_close(void);
int  net_udp_sendto(ip4_t dst, uint16_t dport, const uint8_t *data, uint32_t len);
int  net_udp_recv(uint8_t *buf, uint32_t maxlen, ip4_t *src, uint16_t *sport,
                  uint32_t timeout_ticks);

/* Returns TCP_CLOSED/TCP_SYN_SENT/TCP_ESTABLISHED/TCP_FIN_WAIT/… (0-4). */
int  net_tcp_state(void);
