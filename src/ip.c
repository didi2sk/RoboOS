/*
 * TCP/IP for RoboOS: glue between lwIP (lwip/, BSD license, raw API without an
 * operating system) and the Ethernet driver (eth.c).
 *
 *  - frames that are not RoboOS messages (EtherType 0x88B5, net.c) go to lwIP
 *  - lwIP's timers (ARP, DHCP, TCP) run from the console idle loop, like the
 *    rest of the network: net_poll() -> ip_poll() every 5 ms
 *  - address: DHCP by default (the board's name is sent as the host name, so the
 *    router lists it), or a static address saved in /IP.TXT
 *
 * Commands: ip, ping, http (a small web page + the JSON API of webapi.c).
 * Sockets for programs (C API, BASIC): numbered TCP / UDP connections with a
 * receive buffer each; see the "sockets" section below.
 *
 * lwIP runs on the I/O core (core 1, smp.c) under the io lock. Everything here
 * that core 0 calls takes that lock, and lets go of it while it waits for an
 * answer, so the I/O core can receive it.
 */
#include "usb.h"
#include "sd.h"
#include "lwip/init.h"
#include "lwip/netif.h"
#include "lwip/dhcp.h"
#include "lwip/dns.h"
#include "lwip/timeouts.h"
#include "lwip/etharp.h"
#include "lwip/raw.h"
#include "lwip/icmp.h"
#include "lwip/inet_chksum.h"
#include "lwip/prot/ip4.h"
#include "lwip/tcp.h"
#include "lwip/udp.h"
#include "lwip/igmp.h"
#include "netif/ethernet.h"
#include "bearssl.h"
br_ssl_engine_context *tls_engine(struct tls_conn *c);   /* tls.c */

static struct netif nif;
static int lwip_ready, started, use_dhcp = 1, announce;
static ip4_addr_t shown_ip;

/* ---------------- lwIP port functions ---------------- */

u32_t sys_now(void) { return (u32_t)(timer_us() / 1000); }

unsigned int lwip_port_rand(void)
{
    static u64 x = 0x9E3779B97F4A7C15UL;
    x ^= timer_us();
    x ^= x << 13; x ^= x >> 7; x ^= x << 17;
    return (unsigned int)x;
}

void lwip_port_assert(const char *msg, int line, const char *file)
{
    con_color(COL_RED);
    kprintf("\n[lwIP] assertion failed: %s (%s:%d)\n", msg, file, line);
    con_color(COL_DEFAULT);
}

/* ---------------- network interface ---------------- */

/* frame counters for 'ip' (diagnostics on the screen) */
static u32 rx_all, rx_arp, rx_ip, rx_vlan, rx_other, tx_all, tx_err;

static err_t link_out(struct netif *n, struct pbuf *p)
{
    static u8 f[1536];
    (void)n;
    if (p->tot_len > 1514) return ERR_IF;
    pbuf_copy_partial(p, f, p->tot_len, 0);
    int len = p->tot_len;
    if (len < 60) { memset(f + len, 0, 60 - len); len = 60; }   /* minimum frame */
    tx_all++;
    if (link_send(f, len) < 0) { tx_err++; return ERR_IF; }
    return ERR_OK;
}

err_t hue_igmp_filter(struct netif *n, const ip4_addr_t *g, enum netif_mac_filter_action a);

static err_t nif_init(struct netif *n)
{
    n->name[0] = 'e'; n->name[1] = '0';
    n->output = etharp_output;
    n->linkoutput = link_out;
    n->mtu = 1500;
    n->hwaddr_len = 6;
    memcpy(n->hwaddr, link_mac(), 6);
    n->flags = NETIF_FLAG_BROADCAST | NETIF_FLAG_ETHARP | NETIF_FLAG_ETHERNET | NETIF_FLAG_IGMP;
    n->igmp_mac_filter = hue_igmp_filter;
    netif_set_hostname(n, net_name());
    return ERR_OK;
}

static void load_http(void);
static int  tls_want;
static int  https_start(void);
static int  http_want;                     /* /HTTP.TXT says "on": start with the network */
static int  http_start(void);

/* /IP.TXT: "dhcp", or "address [mask [gateway [dns]]]" */
static void load_config(ip4_addr_t *a, ip4_addr_t *m, ip4_addr_t *g, ip4_addr_t *d)
{
    struct fat_file f;
    char b[96], *w[4];
    int n = 0, k = 0;
    use_dhcp = 1;
    if (!fat_mounted() || fat_open("/IP.TXT", &f) || f.is_dir) return;
    n = fat_read(&f, b, sizeof(b) - 1);
    if (n <= 0) return;
    b[n] = 0;
    for (char *p = b; *p && k < 4; ) {
        while (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n') *p++ = 0;
        if (!*p) break;
        w[k++] = p;
        while (*p && *p != ' ' && *p != '\t' && *p != '\r' && *p != '\n') p++;
    }
    if (!k || !ip4addr_aton(w[0], a)) return;
    use_dhcp = 0;
    if (k < 2 || !ip4addr_aton(w[1], m)) IP4_ADDR(m, 255, 255, 255, 0);
    if (k < 3 || !ip4addr_aton(w[2], g)) ip4_addr_set_zero(g);
    if (k < 4 || !ip4addr_aton(w[3], d)) ip4_addr_copy(*d, *g);
}

/* /IP.TXT is read on core 0 (the FAT code is not for two cores), before core 1 starts */
static ip4_addr_t cfg_a, cfg_m, cfg_g, cfg_d;
static int cfg_loaded;

void ip_prepare(void)
{
    if (cfg_loaded || !fat_mounted() || smp_core() != 0) return;
    ip4_addr_set_zero(&cfg_a); ip4_addr_set_zero(&cfg_m); ip4_addr_set_zero(&cfg_g); ip4_addr_set_zero(&cfg_d);
    load_config(&cfg_a, &cfg_m, &cfg_g, &cfg_d);
    load_http();
    cfg_loaded = 1;
}

/* ---- 0.171: LTE = its own lwIP interface (raw IP over PPP, no ARP) next to the LAN one ----
 * The local subnet is routed to the LAN interface by its mask; only the DEFAULT route moves to LTE (no LAN, no
 * internet through the LAN, or `net lte on`). An ICMP probe bound to the LAN interface tells whether the LAN has
 * internet (1.1.1.1 / 8.8.8.8 every 10 s, 3 misses in a row = none). */
static struct netif nif_lte;
static int lte_is_up, dns_on_lte;
static ip_addr_t dns_lan[2];

static err_t lte_output(struct netif *n, struct pbuf *p, const ip4_addr_t *dst)
{
    static u8 f[1500];
    (void)n; (void)dst;
    if (p->tot_len > sizeof(f)) return ERR_IF;
    pbuf_copy_partial(p, f, p->tot_len, 0);
    tx_all++;
    if (lte_ip_send(f, p->tot_len) < 0) { tx_err++; return ERR_IF; }
    return ERR_OK;
}

static err_t lte_netif_init(struct netif *n)
{
    n->name[0] = 'p'; n->name[1] = 'p';
    n->output = lte_output;
    n->linkoutput = 0;
    n->mtu = 1400;
    n->hwaddr_len = 0;
    n->flags = 0;
    return ERR_OK;
}

#define PROBE_ID 0x4C54
static struct raw_pcb *probe_pcb;
static u16 probe_seq;
static int probe_miss, probe_seen;                      /* unanswered in a row / ever answered since the LAN came up */
static u64 probe_next;
static volatile int probe_answered;

static u8 probe_recv(void *arg, struct raw_pcb *pcb, struct pbuf *p, const ip_addr_t *addr)
{
    struct icmp_echo_hdr e;
    u8 vhl;
    (void)arg; (void)pcb; (void)addr;
    if (p->tot_len < IP_HLEN) return 0;
    pbuf_copy_partial(p, &vhl, 1, 0);
    u16 hlen = (u16)((vhl & 0x0F) * 4);
    if (p->tot_len < hlen + sizeof(e)) return 0;
    pbuf_copy_partial(p, &e, sizeof(e), hlen);
    if (e.type != ICMP_ER || e.id != lwip_htons(PROBE_ID)) return 0;
    probe_answered = 1;
    pbuf_free(p);
    return 1;
}

static void probe_tick(int lan_usable)
{
    u64 now = timer_us();
    if (!lan_usable || !link_lte_mode()) { probe_miss = 0; probe_seen = 0; probe_answered = 0; probe_next = 0; return; }
    if (probe_answered) { probe_answered = 0; probe_miss = 0; probe_seen = 1; }
    if (now < probe_next) return;
    probe_next = now + 10000000ULL;
    if (!probe_pcb) {
        probe_pcb = raw_new(IP_PROTO_ICMP);
        if (!probe_pcb) return;
        raw_recv(probe_pcb, probe_recv, 0);
        raw_bind(probe_pcb, IP_ADDR_ANY);
    }
    raw_bind_netif(probe_pcb, &nif);                    /* always through the LAN, whatever the default route is */
    if (probe_seq) probe_miss++;
    probe_seq++;
    ip_addr_t dst;
    IP_ADDR4(&dst, (probe_seq & 1) ? 1 : 8, (probe_seq & 1) ? 1 : 8, (probe_seq & 1) ? 1 : 8, (probe_seq & 1) ? 1 : 8);
    struct pbuf *p = pbuf_alloc(PBUF_IP, sizeof(struct icmp_echo_hdr) + 8, PBUF_RAM);
    if (!p) return;
    struct icmp_echo_hdr *e = p->payload;
    memset(e, 0, p->len);
    e->type = ICMP_ECHO; e->id = lwip_htons(PROBE_ID); e->seqno = lwip_htons(probe_seq);
    e->chksum = inet_chksum(e, p->len);
    raw_sendto(probe_pcb, p, &dst);
    pbuf_free(p);
}

static int lan_ok(void) { return !ip4_addr_isany_val(*netif_ip4_addr(&nif)) && netif_is_link_up(&nif); }
static int inet_state(void) { return !lan_ok() ? -1 : probe_miss >= 3 ? 0 : probe_seen ? 1 : -1; }

/* source based routing: an answer from the LAN (WiFi / cable) address goes out through the LAN, one from the LTE address through LTE -
   otherwise a TCP reply to a client outside the LAN subnet followed the default route (LTE) and was lost; ICMP echo replies already
   leave through the input interface, which is why ping worked while HTTP did not */
struct netif *roboos_route_src(const ip4_addr_t *src, const ip4_addr_t *dest)
{
    (void)dest;
    if (!src || ip4_addr_isany(src)) return 0;
    if (lan_ok() && ip4_addr_cmp(src, netif_ip4_addr(&nif))) return &nif;
    if (lte_is_up && ip4_addr_cmp(src, netif_ip4_addr(&nif_lte))) return &nif_lte;
    return 0;
}

/* every ip_poll: bring the LTE interface up / down, pick the default route and the DNS order, hand packets in */
static void lte_poll(void)
{
    int lan = lan_ok(), inet = inet_state();
    probe_tick(lan);
    lte_tick(inet);
    int up = link_lte_up();
    if (up && !lte_is_up) {
        unsigned char a[16];
        if (ppp_addr(a)) {
            ip4_addr_t ip, peer, mask;
            IP4_ADDR(&ip, a[0], a[1], a[2], a[3]);
            IP4_ADDR(&peer, a[4], a[5], a[6], a[7]);
            IP4_ADDR(&mask, 255, 255, 255, 255);
            netif_set_addr(&nif_lte, &ip, &mask, &peer);
            netif_set_up(&nif_lte);
            netif_set_link_up(&nif_lte);
            lte_is_up = 1;
        }
    } else if (!up && lte_is_up) {
        ip4_addr_t z; ip4_addr_set_zero(&z);
        netif_set_link_down(&nif_lte);
        netif_set_down(&nif_lte);
        netif_set_addr(&nif_lte, &z, &z, &z);
        lte_is_up = 0;
    }
    int want = lte_is_up && link_lte_default(lan, inet);
    if (want && netif_default != &nif_lte) {
        netif_set_default(&nif_lte);
        if (!dns_on_lte) {
            unsigned char a[16];
            dns_lan[0] = *dns_getserver(0); dns_lan[1] = *dns_getserver(1);
            if (ppp_addr(a)) {
                ip_addr_t d0, d1;
                IP_ADDR4(&d0, a[8], a[9], a[10], a[11]); IP_ADDR4(&d1, a[12], a[13], a[14], a[15]);
                if (a[8] | a[9] | a[10] | a[11]) dns_setserver(0, &d0);
                if (a[12] | a[13] | a[14] | a[15]) dns_setserver((a[8] | a[9] | a[10] | a[11]) ? 1 : 0, &d1);
                if ((a[8] | a[9] | a[10] | a[11]) && !(a[12] | a[13] | a[14] | a[15])) dns_setserver(1, &dns_lan[0]);
            }
            dns_on_lte = 1;
        }
    } else if (!want && netif_default != &nif) {
        netif_set_default(&nif);
        if (dns_on_lte) { dns_setserver(0, &dns_lan[0]); dns_setserver(1, &dns_lan[1]); dns_on_lte = 0; }
    }
    if (lte_is_up) {                                     /* packets from the cell network */
        static u8 f[1500];
        for (int i = 0; i < 4; i++) {
            int n = lte_ip_recv(f, sizeof(f));
            if (n <= 0) break;
            rx_all++; rx_ip++;
            struct pbuf *p = pbuf_alloc(PBUF_RAW, (u16_t)n, PBUF_POOL);
            if (!p) break;
            pbuf_take(p, f, (u16_t)n);
            if (ip4_input(p, &nif_lte) != ERR_OK) pbuf_free(p);
        }
    }
}

void ip_lte_status(void) { link_lte_status(lan_ok(), inet_state()); }

/* usable for the services (MQTT, NTP, PCO): LAN with an address, or LTE */
static int net_ready(void) { return lan_ok() || lte_is_up; }

static void start(void)
{
    ip4_addr_t a, m, g, d;
    if (!lwip_ready) { lwip_init(); lwip_ready = 1; }
    ip_prepare();
    a = cfg_a; m = cfg_m; g = cfg_g; d = cfg_d;
    netif_add(&nif, &a, &m, &g, 0, nif_init, ethernet_input);
    netif_set_default(&nif);
    netif_set_up(&nif);
    { ip4_addr_t z; ip4_addr_set_zero(&z); netif_add(&nif_lte, &z, &z, &z, 0, lte_netif_init, ip4_input); }
    if (!use_dhcp && !ip4_addr_isany_val(d)) {
        ip_addr_t dd;
        ip_addr_copy_from_ip4(dd, d);
        dns_setserver(0, &dd);
    }
    if (use_dhcp) dhcp_start(&nif);
    if (http_want) http_start();                         /* /HTTP.TXT: "on" */
    if (http_want && tls_want) https_start();            /* ... "tls" */
    started = 1;
    ip4_addr_set_zero(&shown_ip);
}

int ip_started(void) { return started; }

/* a frame from the wire that is not a RoboOS message */
void ipstack_input(const u8 *f, int n)
{
    static u8 t[1536];
    if (!started || n < 14) return;
    rx_all++;
    if (n >= 18 && f[12] == 0x81 && f[13] == 0x00) {     /* 802.1Q tag (also VLAN 0 = priority only): */
        if (n - 4 > (int)sizeof(t)) return;              /* lwIP drops tagged frames, so step over it */
        memcpy(t, f, 12);
        memcpy(t + 12, f + 16, (size_t)(n - 16));
        f = t; n -= 4;
        rx_vlan++;
    }
    if (f[12] == 0x08 && f[13] == 0x06) rx_arp++;
    else if (f[12] == 0x08 && f[13] == 0x00) rx_ip++;
    else rx_other++;
    struct pbuf *p = pbuf_alloc(PBUF_RAW, (u16_t)n, PBUF_POOL);
    if (!p) return;
    pbuf_take(p, f, (u16_t)n);
    if (nif.input(p, &nif) != ERR_OK) pbuf_free(p);
}

static void put_ip(const ip4_addr_t *a)
{
    char b[16];
    kprintf("%s", ip4addr_ntoa_r(a, b, sizeof(b)));
}

/* ---------------- NTP: the time from a server (SNTP, one UDP packet) ---------------- */

static struct udp_pcb *ntp_pcb;
static u64 ntp_next, ntp_asked;
static int ntp_first = 1;

static void ntp_recv(void *arg, struct udp_pcb *pcb, struct pbuf *p, const ip_addr_t *addr, u16_t port)
{
    u8 b[48];
    (void)arg; (void)pcb; (void)addr; (void)port;
    if (p->tot_len >= 48 && pbuf_copy_partial(p, b, 48, 0) == 48) {
        int mode = b[0] & 7, stratum = b[1];
        u32 sec = (u32)b[40] << 24 | (u32)b[41] << 16 | (u32)b[42] << 8 | b[43];
        u32 frac = (u32)b[44] << 24;
        if ((mode == 4 || mode == 5) && stratum > 0 && stratum < 16 && sec > 2208988800u + 1700000000u) {
            u64 t = (u64)sec - 2208988800u + (frac >= 0x80000000u);
            t += (timer_us() - ntp_asked) / 2000000;     /* half the round trip */
            clock_set_time(t, 1);
            rtc_write(t);                                /* keep the battery clock right */
            ntp_next = timer_us() + 3600ULL * 1000000;   /* again in an hour */
            if (ntp_first) {
                char s[32];
                clock_format(s, t, 0);
                con_color(COL_CYAN); kprintf("\n[NET] time %s (NTP %s)\n", s, clock_server()); con_color(COL_DEFAULT);
                ntp_first = 0;
            }
        }
    }
    pbuf_free(p);
}

static void ntp_send(const ip_addr_t *a)
{
    struct pbuf *p = pbuf_alloc(PBUF_TRANSPORT, 48, PBUF_RAM);
    if (!p) return;
    memset(p->payload, 0, 48);
    ((u8 *)p->payload)[0] = 0x23;                        /* version 4, client */
    ntp_asked = timer_us();
    udp_sendto(ntp_pcb, p, a, 123);
    pbuf_free(p);
}

static void ntp_dns(const char *name, const ip_addr_t *a, void *arg)
{
    (void)name; (void)arg;
    if (a) ntp_send(a);
}

static void ntp_tick(void)
{
    if (!net_ready()) return;
    u64 now = timer_us();
    int forced = clock_ntp_wanted();
    if (!forced && now < ntp_next) return;
    if (!clock_server()[0]) { ntp_next = now + 60ULL * 1000000; return; }
    ntp_next = now + 30ULL * 1000000;                    /* no answer: try again in 30 s */
    if (!ntp_pcb) {
        ntp_pcb = udp_new();
        if (!ntp_pcb) return;
        udp_bind(ntp_pcb, IP_ADDR_ANY, 0);
        udp_recv(ntp_pcb, ntp_recv, 0);
    }
    ip_addr_t a;
    if (dns_gethostbyname(clock_server(), &a, ntp_dns, 0) == ERR_OK) ntp_send(&a);
}

static void http_cam_tick(void);

/* called every 5 ms from net_poll(); notify = may print (shell prompt) */
void ip_poll(int notify)
{
    if (!started) {
        if (!link_present()) return;
        start();
    }
    /* Ethernet <-> WiFi: the other MAC address, so ask DHCP again */
    const u8 *mac = link_mac();
    if (memcmp_n(nif.hwaddr, mac, 6)) {
        memcpy(nif.hwaddr, mac, 6);
        netif_set_link_down(&nif);
        etharp_cleanup_netif(&nif);
        if (use_dhcp) { dhcp_release_and_stop(&nif); dhcp_start(&nif); }
        if (notify) { con_color(COL_CYAN); kprintf("\n[NET] now on %s\n", link_name()); con_color(COL_DEFAULT); }
    }
    int up = link_up();
    if (up && !netif_is_link_up(&nif)) netif_set_link_up(&nif);
    if (!up && netif_is_link_up(&nif)) netif_set_link_down(&nif);
    lte_poll();
    sys_check_timeouts();
    if (upl.state == 3 && !upl.conn) {                   /* written, but the client is gone: still reboot if asked */
        if (upl.reboot && upl.code == 200) api_reboot_later(500);
        __atomic_store_n(&upl.state, 0, __ATOMIC_RELEASE);
    }
    api_poll();
    http_cam_tick();
    ntp_tick();
    broker_poll(net_ready());                            /* 0.179: the built-in MQTT broker */
    ambient_poll1(net_ready());                          /* 0.195: Ambilight colours to WLED */
    mqtt_poll(net_ready());
    pco_poll(net_ready());
    hue_poll1(!ip4_addr_isany_val(*netif_ip4_addr(&nif)) && netif_is_link_up(&nif));

    if (!ip4_addr_cmp(netif_ip4_addr(&nif), &shown_ip)) {
        ip4_addr_copy(shown_ip, *netif_ip4_addr(&nif));
        announce = !ip4_addr_isany_val(shown_ip);
    }
    if (announce && notify) {
        announce = 0;
        con_color(COL_CYAN); kprintf("\n[NET] IP address "); put_ip(&shown_ip);
        kprintf(use_dhcp ? " (DHCP)\n" : " (static)\n"); con_color(COL_DEFAULT);
    }
}

/* run the network for a while (commands that wait for an answer); 1 = Ctrl+C */
static int run_ms(u32 ms)
{
    int d = io_release(), r = 0;                        /* the I/O core works meanwhile */
    u64 end = timer_us() + (u64)ms * 1000;
    while (timer_us() < end)
        if (con_trygetc() == 3) { r = 1; break; }      /* without an I/O core this polls the network */
    io_reacquire(d);
    return r;
}

/* ---------------- command: ip ---------------- */

static int need_net(void)
{
    if (started) return 1;
    if (!link_present()) kprintf("no network: no Ethernet chip, WiFi not started ('wifi join <network> <password>')\n");
    else if (!eth_present()) kprintf("network not started yet (WiFi: 'wifi')\n");
    else kprintf("network not started (Ethernet init failed - see 'net')\n");
    return 0;
}

static void save_config(const char *text)
{
    if (!fat_mounted() || fat_write_file("/IP.TXT", text, (u32)strlen(text)))
        kprintf("(not saved: no SD card or write error)\n");
}

static void ip_cmd_l(int argc, char **argv)
{
    if (!need_net()) return;
    if (argc > 1 && !strcmp(argv[1], "dhcp")) {
        use_dhcp = 1;
        save_config("dhcp\r\n");
        dhcp_start(&nif);
        kprintf("asking for an address (DHCP)...\n");
        for (int i = 0; i < 100 && !dhcp_supplied_address(&nif); i++)
            if (run_ms(100)) break;
    } else if (argc > 2 && !strcmp(argv[1], "set")) {
        ip4_addr_t a, m, g;
        char t[80];
        int n = 0;
        if (!ip4addr_aton(argv[2], &a)) { kprintf("bad address: %s\n", argv[2]); return; }
        if (argc < 4 || !ip4addr_aton(argv[3], &m)) IP4_ADDR(&m, 255, 255, 255, 0);
        if (argc < 5 || !ip4addr_aton(argv[4], &g)) ip4_addr_set_zero(&g);
        dhcp_release_and_stop(&nif);
        use_dhcp = 0;
        netif_set_addr(&nif, &a, &m, &g);
        if (!ip4_addr_isany_val(g)) { ip_addr_t d; ip_addr_copy_from_ip4(d, g); dns_setserver(0, &d); }
        for (int i = 2; i < argc && i < 5; i++) {
            for (const char *s = argv[i]; *s && n < 70; s++) t[n++] = *s;
            t[n++] = ' ';
        }
        t[n++] = '\r'; t[n++] = '\n'; t[n] = 0;
        save_config(t);
    } else if (argc > 1) {
        kprintf("usage: ip [dhcp | set <address> [mask] [gateway]]\n");
        return;
    }
    const ip_addr_t *dns = dns_getserver(0);
    kprintf("host:    %s\n", net_name());
    if (link_wifi()) kprintf("link:    WiFi %s, %s\n", wifi_ssid(), netif_is_link_up(&nif) ? "up" : "not connected");
    else kprintf("link:    Ethernet, %s\n", netif_is_link_up(&nif) ? "up" : "down (cable?)");
    kprintf("address: ");
    if (ip4_addr_isany_val(*netif_ip4_addr(&nif))) kprintf(use_dhcp ? "none yet (waiting for DHCP)" : "none");
    else { put_ip(netif_ip4_addr(&nif)); kprintf(" / "); put_ip(netif_ip4_netmask(&nif)); }
    kprintf("  (%s)\n", use_dhcp ? "DHCP" : "static, /IP.TXT");
    if (lte_is_up) { kprintf("LTE:     "); put_ip(netif_ip4_addr(&nif_lte)); kprintf(" (PPP)%s\n", netif_default == &nif_lte ? ", default route (internet)" : ", backup"); }
    kprintf("gateway: "); put_ip(netif_ip4_gw(&nif));
    kprintf("\ndns:     "); put_ip(ip_2_ip4(dns)); con_putc('\n');
    kprintf("frames:  in %u (ARP %u, IPv4 %u, other %u; VLAN-tagged %u), out %u (errors %u)\n",
            rx_all, rx_arp, rx_ip, rx_other, rx_vlan, tx_all, tx_err);
}

/* ---------------- command: ping ---------------- */

#define PING_ID 0x524F                                  /* "RO" */
static u16 ping_seq;
static volatile int ping_got, ping_ttl;       /* set on the I/O core */

static u8 ping_recv(void *arg, struct raw_pcb *pcb, struct pbuf *p, const ip_addr_t *addr)
{
    struct icmp_echo_hdr e;
    (void)arg; (void)pcb; (void)addr;
    if (p->tot_len < IP_HLEN) return 0;
    u8 vhl, ttl;
    pbuf_copy_partial(p, &vhl, 1, 0);
    pbuf_copy_partial(p, &ttl, 1, 8);
    u16 hlen = (u16)((vhl & 0x0F) * 4);
    if (p->tot_len < hlen + sizeof(e)) return 0;
    pbuf_copy_partial(p, &e, sizeof(e), hlen);
    if (e.type != ICMP_ER || e.id != lwip_htons(PING_ID) || e.seqno != lwip_htons(ping_seq)) return 0;
    ping_got = 1;
    ping_ttl = ttl;
    pbuf_free(p);
    return 1;                                            /* eaten */
}

static struct { volatile int state; ip_addr_t addr; } dns_res;  /* 0 waiting, 1 found, -1 failed */

static void dns_found(const char *name, const ip_addr_t *addr, void *arg)
{
    (void)name; (void)arg;
    if (addr) { ip_addr_copy(dns_res.addr, *addr); dns_res.state = 1; }
    else dns_res.state = -1;
}

/* name or dotted address -> address; 0 = ok, -1 unknown, -2 aborted by idle() */
static int resolve(const char *name, ip_addr_t *out, int (*idle)(void))
{
    if (ipaddr_aton(name, out)) return 0;
    dns_res.state = 0;
    err_t e = dns_gethostbyname(name, out, dns_found, 0);
    if (e == ERR_OK) return 0;
    if (e != ERR_INPROGRESS) return -1;
    u64 end = timer_us() + 5000000;
    int d = io_release(), stop = 0;
    while (!dns_res.state && timer_us() < end)
        if (idle()) { stop = 1; break; }
    io_reacquire(d);
    if (stop) return -2;
    if (dns_res.state != 1) return -1;
    ip_addr_copy(*out, dns_res.addr);
    return 0;
}

static int idle_shell(void) { return con_trygetc() == 3; }   /* polls the network, Ctrl+C aborts */

static void ping_cmd_l(int argc, char **argv)
{
    static struct raw_pcb *pcb;
    ip_addr_t dst;
    u64 count = 4;
    if (argc < 2) { kprintf("usage: ping <address or name> [count]\n"); return; }
    if (!need_net()) return;
    if (argc > 2) parse_num(argv[2], &count);
    int r = resolve(argv[1], &dst, idle_shell);
    if (r == -2) { kprintf("^C\n"); return; }
    if (r) { kprintf("cannot resolve %s\n", argv[1]); return; }
    if (!pcb) {
        pcb = raw_new(IP_PROTO_ICMP);
        if (!pcb) { kprintf("out of memory\n"); return; }
        raw_recv(pcb, ping_recv, 0);
        raw_bind(pcb, IP_ADDR_ANY);
    }
    kprintf("PING %s (", argv[1]); put_ip(ip_2_ip4(&dst)); kprintf(")\n");
    u32 sent = 0, got = 0;
    for (u32 i = 0; i < count; i++) {
        struct pbuf *p = pbuf_alloc(PBUF_IP, sizeof(struct icmp_echo_hdr) + 32, PBUF_RAM);
        if (!p) { kprintf("out of memory\n"); break; }
        struct icmp_echo_hdr *e = p->payload;
        u8 *data = (u8 *)p->payload + sizeof(*e);
        ping_seq++;
        e->type = ICMP_ECHO; e->code = 0; e->chksum = 0;
        e->id = lwip_htons(PING_ID); e->seqno = lwip_htons(ping_seq);
        for (int k = 0; k < 32; k++) data[k] = (u8)('a' + k % 26);
        e->chksum = inet_chksum(e, p->len);
        ping_got = 0;
        u64 t0 = timer_us();
        raw_sendto(pcb, p, &dst);
        pbuf_free(p);
        sent++;
        int stop = 0, d = io_release();
        while (!ping_got && timer_us() - t0 < 1000000)
            if (con_trygetc() == 3) { stop = 1; break; }
        io_reacquire(d);
        if (stop) { kprintf("^C\n"); break; }
        if (ping_got) {
            u32 us = (u32)(timer_us() - t0);
            got++;
            kprintf("reply from "); put_ip(ip_2_ip4(&dst));
            kprintf(": seq=%u ttl=%d time=%u.%u ms\n", ping_seq, ping_ttl, us / 1000, us / 100 % 10);
            if (i + 1 < count && run_ms(1000 - us / 1000 > 1000 ? 0 : 1000 - us / 1000)) { kprintf("^C\n"); break; }
        } else {
            kprintf("no reply (seq=%u)\n", ping_seq);
        }
    }
    kprintf("%u sent, %u received\n", sent, got);
}

/* ---------------- command: http (a small page + the JSON API in webapi.c) ---------------- */

static struct tcp_pcb *http_pcb, *https_pcb;
static u32 http_hits;
static char page[4096];
static int plen;

static void add(const char *s) { while (*s && plen < (int)sizeof(page) - 1) page[plen++] = *s++; page[plen] = 0; }

static char addr_s[16];
int ip_dns_server(char *dst, int max)
{
    const ip_addr_t *d = dns_getserver(0);
    if (!d || ip_addr_isany(d)) return 0;
    char t[24];
    ip4addr_ntoa_r(ip_2_ip4(d), t, sizeof(t));
    int k = 0;
    while (t[k] && k < max - 1) { dst[k] = t[k]; k++; }
    dst[k] = 0;
    return 1;
}
int net_online(void) { return started && net_ready(); }
const char *ip_address_str(void) { return ip4addr_ntoa_r(!lan_ok() && lte_is_up ? netif_ip4_addr(&nif_lte) : netif_ip4_addr(&nif), addr_s, sizeof(addr_s)); }

int https_on(void) { return https_pcb != 0; }
int http_is_on(void) { return http_pcb != 0; }          /* 0.168 the /status page */
static char page_user[24];
static int page_role;

/* 0.128: the home page - built into the connection's request buffer (8 KB) and streamed (the 4 KB page[]
 * was too small for the new design). Status without a login; the Reboot button uses the token / login like
 * the other pages (localStorage "roboos_token"). */
static char *bp; static int bn, bmax;
static void B(const char *s) { while (*s && bn < bmax - 1) bp[bn++] = *s++; bp[bn] = 0; }
static void Be(const char *s)                             /* HTML-escaped */
{
    for (; *s; s++) {
        if (*s == '<') B("&lt;"); else if (*s == '>') B("&gt;"); else if (*s == '&') B("&amp;"); else if (*s == '"') B("&quot;");
        else { char c[2] = { *s, 0 }; B(c); }
    }
}
static void tile(const char *k, const char *v) { B("<div class=\"st\"><span>"); B(k); B("</span><b>"); Be(v); B("</b></div>"); }
static void card(const char *href, const char *title, const char *text)
{
    B("<a class=\"card\" href=\""); B(href); B("\"><b>"); B(title); B("</b><span>"); B(text); B("</span></a>");
}

static int build_home(char *dst, int max)
{
    bp = dst; bmax = max; bn = 0;
    u32 t[2] = { 0, 0 };
    u64 s = timer_us() / 1000000;
    int tc = mbox_prop(0x00030006, t, 2) ? (int)t[1] : -1;
    char v[64];
    B("<!doctype html><html><head><meta charset=\"utf-8\"><title>"); Be(net_name()); B(" - RoboOS</title>"
      "<meta name=\"viewport\" content=\"width=device-width,initial-scale=1\"><style>"
      "body{font-family:system-ui,sans-serif;background:#101418;color:#d0d0d0;margin:0;padding:16px}"
      ".w{max-width:960px;margin:0 auto}h1{color:#55ffff;font-size:1.6em;margin:0}h2{color:#9cf;font-size:1em;margin:22px 0 8px;font-weight:600;text-transform:uppercase;letter-spacing:.06em}"
      ".sub{color:#889;margin:4px 0 0}"
      ".g{display:grid;grid-template-columns:repeat(auto-fill,minmax(170px,1fr));gap:10px}"
      ".st{background:#182028;border:1px solid #2a3440;border-radius:10px;padding:10px 12px}"
      ".st span{display:block;color:#889;font-size:.8em}.st b{color:#fff;font-weight:600;font-size:1.05em;word-break:break-all}"
      ".cards{display:grid;grid-template-columns:repeat(auto-fill,minmax(210px,1fr));gap:12px}"
      ".card{display:block;text-decoration:none;background:#182028;border:1px solid #2a3440;border-radius:12px;padding:14px;color:#ccc}"
      ".card:hover{border-color:#55aaff;background:#1c2632}.card b{display:block;color:#55ffff;font-size:1.1em;margin-bottom:4px}.card span{font-size:.9em;color:#9aa}"
      "button{background:#24303a;color:#e0e0e0;border:1px solid #456;border-radius:6px;padding:9px 16px;font-size:1em;cursor:pointer;margin-right:8px}"
      "button:hover{background:#2f3f4c}button.red{border-color:#a44}#msg{color:#ffb060;margin:10px 0;min-height:1.2em}"
      "#tok{display:none;margin:8px 0}#tok input{background:#0b0e11;color:#ddd;border:1px solid #456;border-radius:4px;padding:6px;width:50%}"
      "</style></head><body><div class=\"w\"><h1>RoboOS &middot; "); Be(net_name());
    B("</h1><p class=\"sub\">"); Be(board_name()); B(" &middot; version "); Be(os_version()); B(" &middot; "); Be(ip_address_str());
    if (page_user[0]) { B(" &middot; logged in as "); Be(page_user); B(page_role == 2 ? " (admin)" : " (view)"); }
    B("</p><h2>Status</h2><div class=\"g\">");
    { int n = 0; char *o = v;
      #define VA(x) do { const char *q_ = (x); while (*q_ && n < 60) o[n++] = *q_++; } while (0)
      #define VN(x) do { char d_[12]; int k_ = 0; u32 x_ = (u32)(x); do d_[k_++] = (char)('0' + x_ % 10); while ((x_ /= 10)); while (k_ && n < 60) o[n++] = d_[--k_]; } while (0)
      if (s >= 86400) { VN(s / 86400); VA(" d "); }
      VN(s / 3600 % 24); VA(" h "); VN(s / 60 % 60); VA(" min");
      o[n] = 0; tile("uptime", v); }
    { u64 now = clock_now(); if (now) { char tb[32]; clock_format(tb, now, 0); tile("time", tb); } else tile("time", "not set"); }
    if (tc >= 0) { int n = 0; char *o = v; VN(tc / 1000); VA("."); VN(tc % 1000 / 100); VA(" C"); o[n] = 0; tile("CPU", v); }
    tile("network", link_name());
    tile("address", ip_address_str());
    tile("alarm", alarm_state_text());
    tile("JSON API", api_token()[0] ? "on (token)" : "off");
    tile("HTTPS", https_pcb ? "on" : "off");
    { int n = 0; char *o = v; VN(http_hits); o[n] = 0; tile("web visits", v); }
    #undef VA
    #undef VN
    B("</div><h2>Pages</h2><div class=\"cards\">");
    card("/status", "What is on", "every module at a glance: network, radios, alarm, sensors, power");
    card("/alarm", "Alarm", "state, arm / disarm, zones, keypad and cards, settings");
    card("/lock", "Door access", "open the door, users with codes and cards, who came and when");
    card("/pins", "Pins", "the 40-pin header: what every pin does, who uses it, switch outputs");
    { char mb[160]; if (modem_info(mb, sizeof(mb))) card("/sms", "SMS", "texts received by the modem, send a text"); card("/modem", "Modem", "allowed numbers, test call, LTE data"); }
    card("/ambient", "Ambilight", "TV colours from the camera to WLED: calibration, colours, test");
    card("/pca", "Servos / PWM", "PCA9685 board: 16 channels, servo angles and LED dimming");
    card("/hue", "Alexa lights", "Philips Hue emulation: outputs and dimmers as lights for Alexa");
    card("/camera", "Camera", "live picture, photo, exposure, colours, IR light");
    if (intercom_enabled()) card("/door", "Door intercom", "listen to the door, hold to talk");
    card("/term", "Terminal", "the board's shell in the browser (admin)");
    card("/microscope", "Photos &amp; videos", "the pictures in /CAM - view, download, delete");
    card("/files", "Files", "everything on the SD card");
    card("/update", "Update", "check GitHub for a new kernel and install it");
    card("/api/status", "JSON API", "for scripts and Home Assistant (token needed)");
    B("</div><h2>Board</h2><div id=\"tok\">API token: <input id=\"tk\" type=\"password\"> <button onclick=\"setTok()\">OK</button></div>"
      "<button class=\"red\" onclick=\"reboot()\">Reboot</button><button onclick=\"location.reload()\">Refresh</button><div id=\"msg\"></div>"
      "<script>let tok=localStorage.getItem('roboos_token')||'';const $=i=>document.getElementById(i);\n"
      "function H(){return tok?{'Authorization':'Bearer '+tok}:{}}\n"
      "function setTok(){tok=$('tk').value.trim();localStorage.setItem('roboos_token',tok);$('tok').style.display='none';reboot();}\n"
      "async function reboot(){if(!confirm('Reboot the board now?'))return;\n"
      " try{const r=await fetch('/api/reboot',{method:'POST',headers:H()});\n"
      "  if(r.status==401||r.status==403||r.status==429){$('tok').style.display='block';let e='';try{e=(await r.json()).error}catch(x){}$('msg').textContent=(e||'an admin login / the token is needed')+' (HTTP '+r.status+')';return;}\n"
      "  if(!r.ok){$('msg').textContent='error '+r.status;return;}}catch(e){}\n"
      " $('msg').textContent='rebooting... the page comes back by itself';\n"
      " for(let i=0;i<90;i++){await new Promise(z=>setTimeout(z,2000));try{const r=await fetch('/',{cache:'no-store'});if(r.ok){location.reload();return;}}catch(e){}}\n"
      " $('msg').textContent='the board did not come back in 3 minutes';}\n"
      "</script></div></body></html>\n");
    return bn;
}

/* one connection: the request is collected until the headers and Content-Length bytes are in.
 * With TLS (port 443) the bytes go through BearSSL first (tls.c), the answer back the same way. */
#define HTTP_CONNS 8
#define HTTP_REQ   8192                 /* 0.120: 8 KB (the alarm settings come as one POST; GET /api/alarm is built here) */
struct http_conn {
    int used, len, done, closing;
    int upload;                    /* the body goes to UPLOAD_BUF (update.c) */
    u8 idle;
    u64 since;
    struct tcp_pcb *pcb;
    struct tls_conn *tls;          /* 0 = plain HTTP */
    struct pbuf *pin;              /* TLS: received bytes not yet given to BearSSL */
    u16 pin_off;
    /* 0.104: a long answer sent in pieces (the camera page, a JPEG): shdr, then sout */
    int streaming, shlen, shoff, cam_wait, cam_hold;
    u32 slen, soff, cam_ticket;
    u64 cam_since;
    const u8 *sout;
    char shdr[360];
    int fdl;                                               /* 0.117: download (attachment) instead of view */
    int mjpeg;                                             /* 0.150: /api/camera.mjpg - 1 first frame, 2 streaming */
    char req[HTTP_REQ + 1];
};
static struct http_conn hconn[HTTP_CONNS];
static int tls_want;               /* /HTTP.TXT says "tls" */
static u32 https_hits;

static void conn_free(struct http_conn *c)
{
    if (!c) return;
    if (c->upload && upl.conn == c) {
        upl.conn = 0;
        if (upl.state == 1) { upl.state = 0; kprintf("\n[UPDATE] the upload broke off - nothing written\n"); }
    }
    c->upload = 0;
    if (c->cam_hold == 1) camera_jpeg_release(c->sout);
    if (c->cam_hold == 2 || c->cam_wait == 2) files_release();   /* 0.117: the files slot (sent, or the client left) */
    c->cam_hold = 0;
    c->cam_wait = 0; c->streaming = 0; c->mjpeg = 0;
    if (c->tls) { tls_close(c->tls); c->tls = 0; }
    if (c->pin) { pbuf_free(c->pin); c->pin = 0; }
    c->used = 0;
}

static void http_err(void *arg, err_t err) { (void)err; conn_free(arg); }   /* the pcb is gone already */

/* ERR_ABRT if the pcb had to be aborted (a callback must then return ERR_ABRT) */
static err_t http_finish(struct tcp_pcb *pcb, struct http_conn *c)
{
    tcp_arg(pcb, 0); tcp_recv(pcb, 0); tcp_err(pcb, 0); tcp_poll(pcb, 0, 0); tcp_sent(pcb, 0);
    conn_free(c);
    if (tcp_close(pcb) != ERR_OK) { tcp_abort(pcb); return ERR_ABRT; }   /* FIN after the queued data */
    return ERR_OK;
}

static void send_text(struct tcp_pcb *pcb, const char *t, int n)
{
    if (n > (int)tcp_sndbuf(pcb)) n = (int)tcp_sndbuf(pcb);
    tcp_write(pcb, t, (u16_t)n, TCP_WRITE_FLAG_COPY);
    tcp_output(pcb);
}

/* the value of a header (case-insensitive name), cut at the end of its line; 0 = none */
static char *header(char *h, const char *name)
{
    int nl = (int)strlen(name);
    for (char *p = strstr(h, "\r\n"); p; p = strstr(p + 2, "\r\n")) {
        char *l = p + 2;
        if (l[0] == '\r') break;                         /* end of the headers */
        int k = 0;
        while (k < nl && l[k] && ((l[k] | 32) == (name[k] | 32))) k++;
        if (k == nl && l[k] == ':') { l += k + 1; while (*l == ' ') l++; return l; }
    }
    return 0;
}

/* ---- uploads: POST /api/update, POST /api/file?path=... (update.c writes them on core 0) ---- */

static void upload_feed(const u8 *d, int n)
{
    if (upl.state != 1) return;
    u32 room = upl.need - upl.got;
    if ((u32)n > room) n = (int)room;
    memcpy(UPLOAD_BUF + upl.got, d, (size_t)n);
    upl.got += (u32)n;
    if (upl.got >= upl.need) { upl.t_rx = timer_us(); __atomic_store_n(&upl.state, 2, __ATOMIC_RELEASE); }   /* core 0 takes over */
}

static void upload_feed_pbuf(struct pbuf *p, int off)
{
    if (upl.state != 1 || off >= p->tot_len) return;
    u32 n = (u32)(p->tot_len - off), room = upl.need - upl.got;
    if (n > room) n = room;
    pbuf_copy_partial(p, UPLOAD_BUF + upl.got, (u16_t)n, (u16_t)off);
    upl.got += n;
    if (upl.got >= upl.need) { upl.t_rx = timer_us(); __atomic_store_n(&upl.state, 2, __ATOMIC_RELEASE); }
}

static int qparam(char *q, const char *name, char *out, int max)   /* ?a=b&c=d, %XX decoded */
{
    int nl = (int)strlen(name);
    for (char *p = q; p && *p; ) {
        if (!strncmp(p, name, (size_t)nl) && p[nl] == '=') {
            p += nl + 1;
            int k = 0;
            while (*p && *p != '&' && k < max - 1) {
                if (*p == '%' && p[1] && p[2]) {
                    int h = 0;
                    for (int j = 1; j <= 2; j++) { char ch = p[j]; h = h * 16 + (ch >= '0' && ch <= '9' ? ch - '0' : (ch | 32) - 'a' + 10); }
                    out[k++] = (char)h; p += 3;
                } else out[k++] = *p++;
            }
            out[k] = 0;
            return 1;
        }
        p = strchr(p, '&');
        if (p) p++;
    }
    return 0;
}

/* 0 = receiving now; 1 = refused, the answer is in page */
static int upload_begin(struct http_conn *c, const char *path, char *query, const char *auth, int role,
                        const char *from, const char *body, int have, int need)
{
    int kind = !strcmp(path, "/api/update") ? 1 : !strcmp(path, "/api/file") ? 2 : 0;
    const char *code = 0, *msg = 0;
    plen = 0;
    int a = kind ? api_admin_ok(auth, role, from) : 1;
    if (!kind) code = "404 Not Found", msg = "unknown path";
    else if (a == -1) code = "429 Too Many Requests", msg = "too many wrong logins from this address - wait a minute";
    else if (a == -2) code = "403 Forbidden", msg = "API off: set a token on the board with 'http token <secret>'";
    else if (a == 0) code = "401 Unauthorized", msg = "an admin login or Authorization: Bearer <token> is needed";
    else if (need <= 0) code = "411 Length Required", msg = "send the file as the body (curl --data-binary @file)";
    else if ((u32)need > UPLOAD_MAX) code = "413 Too Large", msg = "16 MB at most";
    else if (upl.state) code = "409 Conflict", msg = "another upload is running";
    char pth[64] = "";
    if (!code && kind == 2 && (!query || !qparam(query, "path", pth, sizeof(pth)) || pth[0] != '/'))
        code = "400 Bad Request", msg = "add ?path=/DIR/NAME.EXT";
    if (code) {
        add("HTTP/1.0 "); add(code); add("\r\nContent-Type: application/json\r\nConnection: close\r\n");
        if (a == 0 && users_count()) add("WWW-Authenticate: Basic realm=\"RoboOS\", charset=\"UTF-8\"\r\n");
        add("\r\n{\"ok\":false,\"error\":\""); add(msg); add("\"}\n");
        return 1;
    }
    char rb[8] = "";
    upl.kind = kind;
    upl.reboot = kind == 1 && !(query && qparam(query, "reboot", rb, sizeof(rb)) && rb[0] == '0');
    memcpy(upl.path, pth, sizeof(pth));
    upl.need = (u32)need; upl.got = 0; upl.code = 0; upl.answer[0] = 0;
    upl.conn = c;
    c->upload = 1;
    upl.t0 = timer_us();
    upl.state = 1;
    kprintf("\n[UPDATE] receiving %s, %d bytes from %s\n", kind == 1 ? "a kernel" : pth, need, from);
    upload_feed((const u8 *)body, have);
    return 0;
}

static err_t tls_pump(struct tcp_pcb *pcb, struct http_conn *c);

/* core 1: the answer core 0 left in upl.answer goes out, then the connection closes */
static err_t upload_send(struct tcp_pcb *pcb, struct http_conn *c)
{
    plen = 0;
    add(upl.code == 200 ? "HTTP/1.0 200 OK" : upl.code == 400 ? "HTTP/1.0 400 Bad Request" : "HTTP/1.0 500 Internal Server Error");
    add("\r\nContent-Type: application/json\r\nConnection: close\r\n\r\n");
    add(upl.answer); add("\n");
    if (upl.reboot && upl.code == 200) api_reboot_later(1500);   /* after the answer went out */
    c->upload = 0; upl.conn = 0;
    __atomic_store_n(&upl.state, 0, __ATOMIC_RELEASE);
    c->done = 1;
    if (c->tls) { c->closing = 2; return tls_pump(pcb, c); }
    send_text(pcb, page, plen);
    return http_finish(pcb, c);
}

/* ---- 0.104: long answers in pieces ---- */
static void stream_setup(struct http_conn *c, const char *hdr, const void *data, u32 len)
{
    int n = 0;
    while (hdr[n] && n < (int)sizeof(c->shdr) - 1) { c->shdr[n] = hdr[n]; n++; }
    c->shdr[n] = 0;
    c->shlen = n; c->shoff = 0;
    c->sout = (const u8 *)data; c->slen = len; c->soff = 0;
    c->streaming = 1;
}

/* the next piece: pointer + length, 0 = all sent */
static u32 stream_piece(struct http_conn *c, const u8 **p)
{
    if (c->shoff < c->shlen) { *p = (const u8 *)c->shdr + c->shoff; return (u32)(c->shlen - c->shoff); }
    if (c->soff < c->slen) { *p = c->sout + c->soff; return c->slen - c->soff; }
    return 0;
}
static void stream_ack(struct http_conn *c, u32 n)
{
    if (c->shoff < c->shlen) c->shoff += (int)n; else c->soff += n;
    c->idle = 0;
}

/* 0.150: an MJPEG frame is queued (copied into lwIP / BearSSL): give the picture back, ask for the next one */
static void mjpeg_next(struct http_conn *c)
{
    if (c->cam_hold == 1) camera_jpeg_release(c->sout);
    c->cam_hold = 0;
    c->streaming = 0;
    c->sout = 0; c->slen = c->soff = 0; c->shlen = c->shoff = 0;
    c->cam_ticket = camera_jpeg_want();
    c->cam_wait = 1;
    c->cam_since = timer_us();
}

/* plain HTTP: as much as the send buffer takes; closes when all is queued */
static err_t stream_plain(struct tcp_pcb *pcb, struct http_conn *c)
{
    for (;;) {
        const u8 *p;
        u32 n = stream_piece(c, &p);
        if (!n && c->mjpeg == 2) { mjpeg_next(c); break; }    /* 0.150: the next frame, the connection stays */
        if (!n) { tcp_output(pcb); return http_finish(pcb, c); }
        u32 room = tcp_sndbuf(pcb);
        if (!room || tcp_sndqueuelen(pcb) >= TCP_SND_QUEUELEN - 1) break;
        if (n > room) n = room;
        if (n > TCP_MSS) n = TCP_MSS;
        if (tcp_write(pcb, p, (u16_t)n, TCP_WRITE_FLAG_COPY) != ERR_OK) break;
        stream_ack(c, n);
    }
    tcp_output(pcb);
    return ERR_OK;
}

static err_t http_sent(void *arg, struct tcp_pcb *pcb, u16_t len)
{
    struct http_conn *c = arg;
    (void)len;
    if (c && c->streaming && !c->tls) return stream_plain(pcb, c);
    return ERR_OK;
}

/* 1 = the answer is in page[0..plen), 2 = waiting for the camera, 3 = a long answer is set up (stream) */
static int http_try(struct tcp_pcb *pcb, struct http_conn *c)
{
    char *end = strstr(c->req, "\r\n\r\n");
    if (!end) {
        if (c->len >= HTTP_REQ) { plen = 0; add("HTTP/1.0 431 Too Large\r\nConnection: close\r\n\r\n"); return 1; }
        return 0;
    }
    char *body = end + 4;
    int have = c->len - (int)(body - c->req), need = 0;
    char *cl = header(c->req, "Content-Length");
    if (cl) while (*cl >= '0' && *cl <= '9' && need < 0x10000000) need = need * 10 + (*cl++ - '0');
    int up_req = !strncmp(c->req, "POST /api/update", 16) || !strncmp(c->req, "PUT /api/update", 15)
              || ((!strncmp(c->req, "POST /api/file", 14) && (c->req[14] == ' ' || c->req[14] == '?'))
              ||  (!strncmp(c->req, "PUT /api/file", 13) && (c->req[13] == ' ' || c->req[13] == '?')));   /* not /api/files (0.117) */
    if (!up_req && need > HTTP_REQ - (int)(body - c->req)) { plen = 0; add("HTTP/1.0 413 Too Large\r\nConnection: close\r\n\r\n"); return 1; }
    if (!up_req && have < need) return 0;
    if (have > need) have = need;

    /* "METHOD /path HTTP/1.x" */
    char *m = c->req, *path = strchr(m, ' ');
    if (!path) { plen = 0; return 1; }
    *path++ = 0;
    char *sp = strchr(path, ' ');
    if (sp) *sp = 0;
    char *q = strchr(path, '?');
    if (q) *q = 0;
    char *query = q ? q + 1 : 0;
    char from[16];
    ip4addr_ntoa_r(ip_2_ip4(&pcb->remote_ip), from, sizeof(from));

    if (c->tls) https_hits++; else http_hits++;
    if (hue_match(m, path)) {                            /* 0.162: Alexa's Hue bridge API - open on purpose, see hue.c */
        char hp[96], hb[512];
        int hl = 0, hx = 0;
        while (path[hl] && hl < 95) { hp[hl] = path[hl]; hl++; }
        hp[hl] = 0;
        int bl = need < 511 ? need : 511;
        for (int k = 0; k < bl; k++) hb[k] = body[k];
        hb[bl] = 0;
        char hm[8];
        for (int k = 0; k < 7 && m[k]; k++) { hm[k] = m[k]; hm[k + 1] = 0; }
        int n = hue_http(hm, hp, hb, from, c->req, HTTP_REQ, &hx);
        stream_setup(c, hx ? "HTTP/1.0 200 OK\r\nContent-Type: text/xml\r\nCache-Control: no-store\r\nConnection: close\r\n\r\n"
                           : "HTTP/1.0 200 OK\r\nContent-Type: application/json\r\nCache-Control: no-store\r\nAccess-Control-Allow-Origin: *\r\nConnection: close\r\n\r\n",
                     c->req, (u32)n);
        return 3;
    }
    int is_api = !strncmp(path, "/api", 4) && (path[4] == 0 || path[4] == '/');
    /* 0.194: the camera picture may carry the API token in the address (?token=...) for old browsers / tablets
       without JavaScript (page /cam); only for GET of the two camera pictures, and only if no Authorization header came */
    static char url_auth[100];
    int url_tok = 0;
    if (!strcmp(m, "GET") && query && (!strcmp(path, "/api/camera.jpg") || !strcmp(path, "/api/camera.mjpg"))
        && !header(c->req + (sp ? (sp - c->req) + 1 : 0), "Authorization")) {
        char tk[88];
        if (qparam(query, "token", tk, sizeof(tk)) && tk[0]) {
            const char *b = "Bearer ";
            int k = 0;
            while (*b) url_auth[k++] = *b++;
            for (int j = 0; tk[j] && k < (int)sizeof(url_auth) - 1; j++) url_auth[k++] = tk[j];
            url_auth[k] = 0;
            url_tok = 1;
        }
    }
    int role = 0;
    page_user[0] = 0;
    if (users_count() && strcmp(m, "OPTIONS") && !(is_api && !c->tls && https_pcb)) {   /* logins on: users.c (HTTP Basic) */
        if (!c->tls && https_pcb && !is_api) {           /* never ask for a password in clear text when HTTPS is there */
            plen = 0;
            char hb[64];                                 /* the name the browser used, without its port */
            int hn = 0;
            char *hh = header(c->req + (sp ? (sp - c->req) + 1 : 0), "Host");
            if (hh) while (hh[hn] && hh[hn] != '\r' && hh[hn] != ':' && hh[hn] != '/' && hn < 63) { hb[hn] = hh[hn]; hn++; }
            hb[hn] = 0;
            add("HTTP/1.0 301 Moved\r\nLocation: https://"); add(hn ? hb : ip_address_str()); add(path);
            add("\r\nConnection: close\r\n\r\n");
            return 1;
        }
        char *auth = header(c->req + (sp ? (sp - c->req) + 1 : 0), "Authorization");
        if (!auth && url_tok) auth = url_auth;
        char save = 0, *e = auth ? strstr(auth, "\r\n") : 0;
        if (e) { save = *e; *e = 0; }
        role = users_auth(auth, from, page_user, sizeof(page_user));
        if (e) *e = save;
        if (role < 0) {
            plen = 0;
            add("HTTP/1.0 429 Too Many Requests\r\nContent-Type: text/plain\r\nRetry-After: 60\r\nConnection: close\r\n\r\n"
                "Too many wrong logins from this address - wait a minute.\n");
            return 1;
        }
        if (!role && !(is_api && auth && !strncmp(auth, "Bearer ", 7))) {   /* the API may still use the token */
            plen = 0;
            add(is_api ? "HTTP/1.0 401 Unauthorized\r\nContent-Type: application/json\r\n" : "HTTP/1.0 401 Unauthorized\r\nContent-Type: text/html\r\n");
            add("WWW-Authenticate: Basic realm=\"RoboOS\", charset=\"UTF-8\"\r\nConnection: close\r\n\r\n");
            add(is_api ? "{\"ok\":false,\"error\":\"log in (HTTP Basic: curl -u name:password)\"}\n"
                       : "<!doctype html><html><body style=\"font-family:monospace\"><h1>RoboOS</h1>Log in, please.</body></html>\n");
            return 1;
        }
        page_role = role;
    }
    if (is_api) {
        if (!c->tls && https_pcb) {                      /* with HTTPS on, the token must not go in clear text */
            plen = 0;
            add("HTTP/1.0 403 Forbidden\r\nContent-Type: application/json\r\nConnection: close\r\n\r\n"
                "{\"ok\":false,\"error\":\"HTTPS is on: use https://");
            add(ip_address_str());
            add("/api/...\"}\n");
        } else if (!strcmp(m, "OPTIONS")) {              /* a browser asks before a POST from a web page */
            plen = 0;
            add("HTTP/1.0 204 No Content\r\nAccess-Control-Allow-Origin: *\r\n"
                "Access-Control-Allow-Methods: GET, POST, PUT, OPTIONS\r\n"
                "Access-Control-Allow-Headers: Authorization, Content-Type\r\nConnection: close\r\n\r\n");
        } else if (up_req) {
            char *auth = header(c->req + (sp ? (sp - c->req) + 1 : 0), "Authorization");
            if (auth) { char *e = strstr(auth, "\r\n"); if (e) *e = 0; }
            return upload_begin(c, path, query, auth, role, from, body, have, need);
        } else {
            char *auth = header(c->req + (sp ? (sp - c->req) + 1 : 0), "Authorization");
            if (!auth && url_tok) auth = url_auth;
            if (auth) { char *e = strstr(auth, "\r\n"); if (e) *e = 0; }
            body[need] = 0;
            plen = api_handle(m, path, auth, role, body, need, from, page, sizeof(page));
            if (plen <= -3 && plen >= -5) {              /* 0.117: files on the card (files.c, core 0) */
                char fp[96] = "", dl[4] = "";
                int type = plen == -3 ? 1 : plen == -5 ? 2 : 3;
                if (type == 3) {                         /* body {"delete":"/CAM/X.JPG"} */
                    char *d = strstr(body, "\"delete\"");
                    if (d) { d = strchr(d + 8, '"'); }
                    if (d) { d++; int k = 0; while (d[k] && d[k] != '"' && k < 95) { fp[k] = d[k]; k++; } fp[k] = 0; }
                } else if (!query || !qparam(query, "path", fp, sizeof(fp))) {
                    if (type == 1) { fp[0] = '/'; fp[1] = 0; }
                }
                if (query) qparam(query, "dl", dl, sizeof(dl));
                int r = files_request(type, fp);
                if (r) {
                    plen = 0;
                    add(r == -1 ? "HTTP/1.0 503 Busy\r\nContent-Type: application/json\r\nConnection: close\r\n\r\n{\"ok\":false,\"error\":\"the card is busy with another web request - try again\"}\n"
                                : "HTTP/1.0 400 Bad Request\r\nContent-Type: application/json\r\nConnection: close\r\n\r\n{\"ok\":false,\"error\":\"give path=/DIR/FILE (absolute, no ..)\"}\n");
                    return 1;
                }
                c->fdl = dl[0] == '1';
                c->cam_wait = 2;
                c->cam_since = timer_us();
                return 2;
            }
            if (plen == -6 || plen == -7) {              /* 0.120: GET /api/alarm - the request buffer holds the answer (-6 admin) */
                int n = alarm_web_json(c->req, HTTP_REQ, plen == -6);
                stream_setup(c, "HTTP/1.0 200 OK\r\nContent-Type: application/json\r\nCache-Control: no-store\r\nAccess-Control-Allow-Origin: *\r\nConnection: close\r\n\r\n",
                             c->req, (u32)n);
                return 3;
            }
            if (plen == -11 || plen == -12) {            /* 0.153: GET /api/lock - door access: state, users, log */
                int n = lock_web_json(c->req, HTTP_REQ, plen == -11);
                stream_setup(c, "HTTP/1.0 200 OK\r\nContent-Type: application/json\r\nCache-Control: no-store\r\nAccess-Control-Allow-Origin: *\r\nConnection: close\r\n\r\n",
                             c->req, (u32)n);
                return 3;
            }
            if (plen == -13) {                           /* 0.154: GET /api/pins - the 40-pin header */
                int n = pins_web_json(c->req, HTTP_REQ);
                stream_setup(c, "HTTP/1.0 200 OK\r\nContent-Type: application/json\r\nCache-Control: no-store\r\nAccess-Control-Allow-Origin: *\r\nConnection: close\r\n\r\n",
                             c->req, (u32)n);
                return 3;
            }
            if (plen == -8) {                            /* 0.148: GET /api/door/audio - u-law straight from the mic ring */
                char fv[16] = "";
                if (query) qparam(query, "from", fv, sizeof(fv));
                int n = intercom_audio((u8 *)c->req, HTTP_REQ, fv, from);
                stream_setup(c, "HTTP/1.0 200 OK\r\nContent-Type: application/octet-stream\r\nCache-Control: no-store\r\nAccess-Control-Allow-Origin: *\r\nConnection: close\r\n\r\n",
                             c->req, (u32)n);
                return 3;
            }
            if (plen == -10) {                           /* 0.152: GET /api/term?from=N - console output (web terminal) */
                char fv[16] = "";
                long fr = -1;
                if (query && qparam(query, "from", fv, sizeof(fv)) && fv[0] >= '0' && fv[0] <= '9') {
                    fr = 0; for (int k = 0; fv[k] >= '0' && fv[k] <= '9'; k++) fr = fr * 10 + (fv[k] - '0');
                }
                int cols, rows; con_size(&cols, &rows);
                char hl[48]; int hn = 0; u32 nx = 0;
                /* body = "next cols rows\n" + the raw bytes (text + escape sequences) */
                int n = term_read(c->req + 40, HTTP_REQ - 48, fr, &nx);
                #define HNUM(v) do { char t_[12]; int k_ = 0; u32 x_ = (u32)(v); do t_[k_++] = (char)('0' + x_ % 10); while ((x_ /= 10)); while (k_) hl[hn++] = t_[--k_]; } while (0)
                HNUM(nx); hl[hn++] = ' '; HNUM(cols); hl[hn++] = ' '; HNUM(rows); hl[hn++] = '\n';
                #undef HNUM
                char *b = c->req + 40 - hn;
                for (int k = 0; k < hn; k++) b[k] = hl[k];
                stream_setup(c, "HTTP/1.0 200 OK\r\nContent-Type: application/octet-stream\r\nCache-Control: no-store\r\nAccess-Control-Allow-Origin: *\r\nConnection: close\r\n\r\n",
                             b, (u32)(n + hn));
                return 3;
            }
            if (plen == -9) {                            /* 0.150: GET /api/camera.mjpg - pictures one after another */
                c->mjpeg = 1;
                plen = -2;
            }
            if (plen == -2) {                            /* GET /api/camera.jpg: core 0 takes the picture */
                c->cam_ticket = camera_jpeg_want();
                c->cam_wait = 1;
                c->cam_since = timer_us();
                return 2;
            }
        }
    } else if (!strcmp(path, "/files") || !strcmp(path, "/microscope")) {   /* 0.117: file manager page */
        stream_setup(c, "HTTP/1.0 200 OK\r\nContent-Type: text/html; charset=utf-8\r\nCache-Control: no-store\r\nConnection: close\r\n\r\n",
                     files_page, (u32)strlen(files_page));
        return 3;
    } else if (!strcmp(path, "/update")) {               /* 0.122: kernel update page */
        stream_setup(c, "HTTP/1.0 200 OK\r\nContent-Type: text/html; charset=utf-8\r\nCache-Control: no-store\r\nConnection: close\r\n\r\n",
                     update_page, (u32)strlen(update_page));
        return 3;
    } else if (!strcmp(path, "/alarm")) {                /* 0.120: the alarm page */
        stream_setup(c, "HTTP/1.0 200 OK\r\nContent-Type: text/html; charset=utf-8\r\nCache-Control: no-store\r\nConnection: close\r\n\r\n",
                     alarm_page, (u32)strlen(alarm_page));
        return 3;
    } else if (!strcmp(path, "/lock")) {                 /* 0.153: door access page */
        stream_setup(c, "HTTP/1.0 200 OK\r\nContent-Type: text/html; charset=utf-8\r\nCache-Control: no-store\r\nConnection: close\r\n\r\n",
                     lock_page, (u32)strlen(lock_page));
        return 3;
    } else if (!strcmp(path, "/modem")) {                /* 0.189: modem: numbers, test call, LTE data */
        stream_setup(c, "HTTP/1.0 200 OK\r\nContent-Type: text/html; charset=utf-8\r\nCache-Control: no-store\r\nConnection: close\r\n\r\n",
                     modem_page, (u32)strlen(modem_page));
        return 3;
    } else if (!strcmp(path, "/sms")) {                  /* 0.188: SMS inbox + send (the modem) */
        stream_setup(c, "HTTP/1.0 200 OK\r\nContent-Type: text/html; charset=utf-8\r\nCache-Control: no-store\r\nConnection: close\r\n\r\n",
                     sms_page, (u32)strlen(sms_page));
        return 3;
    } else if (!strcmp(path, "/ambient")) {              /* 0.195: Ambilight calibration + settings */
        stream_setup(c, "HTTP/1.0 200 OK\r\nContent-Type: text/html; charset=utf-8\r\nCache-Control: no-store\r\nConnection: close\r\n\r\n",
                     ambient_page, (u32)strlen(ambient_page));
        return 3;
    } else if (!strcmp(path, "/pca")) {                  /* 0.178: PCA9685 servo / PWM board */
        stream_setup(c, "HTTP/1.0 200 OK\r\nContent-Type: text/html; charset=utf-8\r\nCache-Control: no-store\r\nConnection: close\r\n\r\n",
                     pca_page, (u32)strlen(pca_page));
        return 3;
    } else if (!strcmp(path, "/hue")) {                  /* 0.162: Hue lights for Alexa - settings */
        stream_setup(c, "HTTP/1.0 200 OK\r\nContent-Type: text/html; charset=utf-8\r\nCache-Control: no-store\r\nConnection: close\r\n\r\n",
                     hue_page, (u32)strlen(hue_page));
        return 3;
    } else if (!strcmp(path, "/pins")) {                 /* 0.154: the 40-pin header */
        stream_setup(c, "HTTP/1.0 200 OK\r\nContent-Type: text/html; charset=utf-8\r\nCache-Control: no-store\r\nConnection: close\r\n\r\n",
                     pins_page, (u32)strlen(pins_page));
        return 3;
    } else if (!strcmp(path, "/term")) {                 /* 0.152: web terminal page */
        stream_setup(c, "HTTP/1.0 200 OK\r\nContent-Type: text/html; charset=utf-8\r\nCache-Control: no-store\r\nConnection: close\r\n\r\n",
                     term_page, (u32)strlen(term_page));
        return 3;
    } else if (!strcmp(path, "/door")) {                 /* 0.148: the door intercom page */
        stream_setup(c, "HTTP/1.0 200 OK\r\nContent-Type: text/html; charset=utf-8\r\nCache-Control: no-store\r\nConnection: close\r\n\r\n",
                     door_page, (u32)strlen(door_page));
        return 3;
    } else if (!strcmp(path, "/status")) {               /* 0.168: what is switched on */
        int n = status_page(c->req, HTTP_REQ);
        stream_setup(c, "HTTP/1.0 200 OK\r\nContent-Type: text/html; charset=utf-8\r\nCache-Control: no-store\r\nConnection: close\r\n\r\n", c->req, (u32)n);
        return 3;
    } else if (!strcmp(path, "/cam")) {                  /* 0.194: camera without JavaScript (old tablets): the picture reloads itself */
        char tk[88] = "";
        int ok = query && qparam(query, "token", tk, sizeof(tk)) && tk[0];
        for (int k = 0; ok && tk[k]; k++) {              /* only plain characters go into the page */
            char ch = tk[k];
            if (!((ch >= '0' && ch <= '9') || (ch >= 'a' && ch <= 'z') || (ch >= 'A' && ch <= 'Z') || ch == '.' || ch == '_' || ch == '~' || ch == '-')) ok = 0;
        }
        plen = 0;
        add("HTTP/1.0 200 OK\r\nContent-Type: text/html; charset=utf-8\r\nCache-Control: no-store\r\nConnection: close\r\n\r\n"
            "<!doctype html><html><head><meta charset=\"utf-8\"><meta name=\"viewport\" content=\"width=device-width,initial-scale=1\">");
        if (ok) { add("<meta http-equiv=\"refresh\" content=\"2;url=/cam?token="); add(tk); add("\">"); }
        add("<title>RoboOS camera</title></head><body style=\"margin:0;background:#000;color:#ccc;font-family:sans-serif\">");
        if (ok) {
            char nb[12]; int nn = 0; u32 sec = (u32)(timer_us() / 1000000);
            do nb[nn++] = (char)('0' + sec % 10); while ((sec /= 10) && nn < 11);
            add("<img src=\"/api/camera.jpg?token="); add(tk); add("&amp;n=");
            while (nn) { char one[2] = { nb[--nn], 0 }; add(one); }
            add("\" style=\"width:100%;display:block\" alt=\"no picture: wrong token, no camera or HTTPS is on\">"
                "<p style=\"margin:6px\">The picture reloads every 2 seconds. <a style=\"color:#8cf\" href=\"/cam\">change token</a></p>");
        } else {
            add("<form method=\"get\" action=\"/cam\" style=\"margin:14px\"><p>API token (letters, digits . _ ~ -):</p>"
                "<input name=\"token\" style=\"font-size:18px\"> <input type=\"submit\" value=\"Show\" style=\"font-size:18px\"></form>");
            if (query && query[0]) add("<p style=\"margin:14px\">Token missing or with characters this page cannot carry; use the address /api/camera.jpg?token=... (percent-encode special characters).</p>");
        }
        add("</body></html>\n");
        return 1;
    } else if (!strcmp(path, "/camera")) {
        stream_setup(c, "HTTP/1.0 200 OK\r\nContent-Type: text/html; charset=utf-8\r\nCache-Control: no-store\r\nConnection: close\r\n\r\n",
                     camera_page, (u32)strlen(camera_page));
        return 3;
    } else {
        int n = build_home(c->req, HTTP_REQ);            /* 0.128: the request is complete - its buffer holds the page */
        stream_setup(c, "HTTP/1.0 200 OK\r\nContent-Type: text/html; charset=utf-8\r\nCache-Control: no-store\r\nConnection: close\r\n\r\n", c->req, (u32)n);
        return 3;
    }
    return 1;
}

static err_t http_recv(void *arg, struct tcp_pcb *pcb, struct pbuf *p, err_t err)
{
    struct http_conn *c = arg;
    (void)err;
    if (!p) return http_finish(pcb, c);
    tcp_recved(pcb, p->tot_len);
    if (c && c->upload) { upload_feed_pbuf(p, 0); c->idle = 0; }
    else if (c && !c->done) {
        int n = p->tot_len;
        if (n > HTTP_REQ - c->len) n = HTTP_REQ - c->len;
        pbuf_copy_partial(p, c->req + c->len, (u16_t)n, 0);
        c->len += n;
        c->req[c->len] = 0;
        c->idle = 0;
        int r = http_try(pcb, c);
        if (r == 2) { c->done = 1; pbuf_free(p); return ERR_OK; }   /* the camera answers later (http_cam_tick) */
        if (r == 3) { c->done = 1; pbuf_free(p); return stream_plain(pcb, c); }
        if (r) {
            c->done = 1;
            send_text(pcb, page, plen);
            pbuf_free(p);
            return http_finish(pcb, c);
        }
        if (c->upload) upload_feed_pbuf(p, n);         /* the rest of this segment is body */
    }
    pbuf_free(p);
    return ERR_OK;
}

/* ---- TLS: move bytes between TCP, BearSSL and the request / answer ---- */

static err_t tls_pump(struct tcp_pcb *pcb, struct http_conn *c)
{
    br_ssl_engine_context *e = tls_engine(c->tls);
    for (int guard = 0; guard < 64; guard++) {
        unsigned st = br_ssl_engine_current_state(e);
        int progress = 0;
        if (st & BR_SSL_CLOSED) return http_finish(pcb, c);
        if (st & BR_SSL_SENDREC) {                       /* records to send */
            size_t len;
            u8 *b = br_ssl_engine_sendrec_buf(e, &len);
            u32 room = tcp_sndbuf(pcb);
            if (len > room) len = room;
            if (len > 0xFFFF) len = 0xFFFF;
            if (len && tcp_write(pcb, b, (u16_t)len, TCP_WRITE_FLAG_COPY) == ERR_OK) { br_ssl_engine_sendrec_ack(e, len); progress = 1; }
        } else if (c->closing == 1) {                    /* close_notify is out (2 = the answer still waits) */
            tcp_output(pcb);
            return http_finish(pcb, c);
        }
        if (st & BR_SSL_RECVAPP) {                       /* decrypted request bytes */
            size_t len;
            u8 *b = br_ssl_engine_recvapp_buf(e, &len);
            if (c->upload) {
                upload_feed(b, (int)len);
                br_ssl_engine_recvapp_ack(e, len);
                progress = 1;
            } else {
                int n = (int)len;
                if (n > HTTP_REQ - c->len) n = HTTP_REQ - c->len;
                memcpy(c->req + c->len, b, (size_t)n);
                c->len += n;
                c->req[c->len] = 0;
                int r = c->done ? 0 : http_try(pcb, c);
                if (r == 1) c->done = 1, c->closing = 2;   /* 2 = answer waiting */
                else if (r == 3) c->done = 1, c->closing = 3;   /* 3 = a long answer in pieces */
                else if (r == 2) c->done = 1;            /* the camera: http_cam_tick sets closing 3 */
                else if (c->upload && n < (int)len) upload_feed(b + n, (int)len - n);
                br_ssl_engine_recvapp_ack(e, len);
                progress = 1;
            }
        }
        if ((st & BR_SSL_SENDAPP) && c->closing == 2) {  /* the answer, then close_notify */
            size_t len;
            u8 *b = br_ssl_engine_sendapp_buf(e, &len);
            if ((int)len >= plen) {
                memcpy(b, page, (size_t)plen);
                br_ssl_engine_sendapp_ack(e, (size_t)plen);
                br_ssl_engine_flush(e, 0);
                br_ssl_engine_close(e);
                c->closing = 1;
                progress = 1;
            }
        }
        if ((st & BR_SSL_SENDAPP) && c->closing == 3) {  /* a long answer: as much as fits, close_notify at the end */
            size_t len;
            u8 *b = br_ssl_engine_sendapp_buf(e, &len);
            const u8 *p;
            u32 n = stream_piece(c, &p);
            if (!n && c->mjpeg == 2) {                    /* 0.150: frame out, wait for the next one */
                br_ssl_engine_flush(e, 0);
                mjpeg_next(c);
                c->closing = 0;
                progress = 1;
            } else if (!n) {
                br_ssl_engine_flush(e, 0);
                br_ssl_engine_close(e);
                c->closing = 1;
                progress = 1;
            } else if (len) {
                if (n > len) n = (u32)len;
                memcpy(b, p, n);
                br_ssl_engine_sendapp_ack(e, n);
                stream_ack(c, n);
                if (!stream_piece(c, &p) || n == len) br_ssl_engine_flush(e, 0);
                progress = 1;
            }
        }
        if ((st & BR_SSL_RECVREC) && c->pin) {           /* feed received records */
            size_t len;
            u8 *b = br_ssl_engine_recvrec_buf(e, &len);
            int left = c->pin->tot_len - c->pin_off;
            int n = left < (int)len ? left : (int)len;
            pbuf_copy_partial(c->pin, b, (u16_t)n, c->pin_off);
            br_ssl_engine_recvrec_ack(e, (size_t)n);
            tcp_recved(pcb, (u16_t)n);
            c->pin_off += (u16)n;
            if (c->pin_off >= c->pin->tot_len) { pbuf_free(c->pin); c->pin = 0; c->pin_off = 0; }
            progress = 1;
        }
        if (!progress) break;
    }
    tcp_output(pcb);
    return ERR_OK;
}

/* 0.104: connections waiting for a camera picture (core 0 makes it) */
static void http_cam_tick(void)
{
    for (int i = 0; i < HTTP_CONNS; i++) {
        struct http_conn *c = &hconn[i];
        if (!c->used || !c->cam_wait) continue;
        if (c->cam_wait == 2) {                          /* 0.117: a files job */
            const u8 *fp = 0; u32 fl = 0; int ft = 0, fe = 0;
            int got = files_take(&fp, &fl, &ft, &fe);
            if (!got && timer_us() - c->cam_since < 600000000ULL) continue;
            c->cam_wait = 0;
            char h[360]; int n = 0;
            #define HA(x) do { const char *a_ = (x); while (*a_ && n < 350) h[n++] = *a_++; } while (0)
            if (!got) {
                files_release();
                stream_setup(c, "HTTP/1.0 504 Timeout\r\nContent-Type: application/json\r\nConnection: close\r\n\r\n", "{\"ok\":false,\"error\":\"the card did not answer\"}\n", 44);
            } else {
                if (fe) {
                    HA("HTTP/1.0 "); char t[8]; int k = 0, v = fe; do t[k++] = (char)('0' + v % 10); while ((v /= 10)); while (k) h[n++] = t[--k];
                    HA(" Error\r\nContent-Type: application/json");
                } else if (ft == 2) {
                    const char *pth = files_path(), *nm = pth, *ext = 0;
                    for (const char *q = pth; *q; q++) { if (*q == '/') nm = q + 1; if (*q == '.') ext = q + 1; }
                    char e3[5] = ""; for (int i = 0; ext && i < 4 && ext[i]; i++) e3[i] = (char)(ext[i] | 0x20);
                    HA("HTTP/1.0 200 OK\r\nContent-Type: ");
                    HA(!strcmp(e3, "jpg") || !strcmp(e3, "jpeg") ? "image/jpeg" : !strcmp(e3, "png") ? "image/png" : !strcmp(e3, "bmp") ? "image/bmp" :
                       !strcmp(e3, "avi") ? "video/x-msvideo" : !strcmp(e3, "wav") ? "audio/wav" : !strcmp(e3, "mpg") ? "video/mpeg" :
                       !strcmp(e3, "txt") || !strcmp(e3, "csv") || !strcmp(e3, "bas") ? "text/plain; charset=utf-8" : "application/octet-stream");
                    HA("\r\nContent-Disposition: "); HA(c->fdl ? "attachment" : "inline"); HA("; filename=\""); HA(nm); HA("\"");
                    HA("\r\nContent-Length: "); char t[12]; int k = 0; u32 v = fl; do t[k++] = (char)('0' + v % 10); while ((v /= 10)); while (k) h[n++] = t[--k];
                } else HA("HTTP/1.0 200 OK\r\nContent-Type: application/json");
                HA("\r\nCache-Control: no-store\r\nAccess-Control-Allow-Origin: *\r\nConnection: close\r\n\r\n");
                h[n] = 0;
                stream_setup(c, h, fp, fl);
                c->cam_hold = 2;
            }
            #undef HA
            if (c->tls) { c->closing = 3; tls_pump(c->pcb, c); }
            else stream_plain(c->pcb, c);
            continue;
        }
        const u8 *p = 0; u32 len = 0;
        int r = camera_jpeg_take(c->cam_ticket, &p, &len);
        if (!r && timer_us() - c->cam_since < 8000000ULL) continue;
        c->cam_wait = 0;
        if (r > 0 && c->mjpeg) {                         /* 0.150: one part of the MJPEG stream */
            char h[360]; int n = 0;
            const char *a = c->mjpeg == 1 ? "HTTP/1.0 200 OK\r\nContent-Type: multipart/x-mixed-replace; boundary=frame\r\n"
                                            "Cache-Control: no-store\r\nAccess-Control-Allow-Origin: *\r\nConnection: close\r\n\r\n" : "\r\n";
            while (*a) h[n++] = *a++;
            a = "--frame\r\nContent-Type: image/jpeg\r\nContent-Length: "; while (*a) h[n++] = *a++;
            char t[12]; int k = 0; u32 v = len; do t[k++] = (char)('0' + v % 10); while ((v /= 10)); while (k) h[n++] = t[--k];
            h[n++] = '\r'; h[n++] = '\n'; h[n++] = '\r'; h[n++] = '\n'; h[n] = 0;
            stream_setup(c, h, p, len);
            c->cam_hold = 1;
            c->mjpeg = 2;
        } else if (c->mjpeg == 2) {                      /* the camera stopped answering: end the stream */
            c->mjpeg = 0;
            stream_setup(c, "\r\n--frame--\r\n", "", 0);
        } else if (r > 0) {
            char h[160]; int n = 0;
            const char *a = "HTTP/1.0 200 OK\r\nContent-Type: image/jpeg\r\nCache-Control: no-store\r\nAccess-Control-Allow-Origin: *\r\nContent-Length: ";
            while (*a) h[n++] = *a++;
            char t[12]; int k = 0; u32 v = len; do t[k++] = (char)('0' + v % 10); while ((v /= 10)); while (k) h[n++] = t[--k];
            a = "\r\nConnection: close\r\n\r\n"; while (*a) h[n++] = *a++;
            h[n] = 0;
            stream_setup(c, h, p, len);
            c->cam_hold = 1;
        } else {
            const char *e = r == -1 ? "{\"ok\":false,\"error\":\"no camera found (OV5647 on the CSI cable)\"}\n"
                          : r == -3 ? "{\"ok\":false,\"error\":\"the camera sent no picture\"}\n"
                          : !r ? "{\"ok\":false,\"error\":\"no picture in 8 s (the board is busy with a command?)\"}\n"
                               : "{\"ok\":false,\"error\":\"picture failed\"}\n";
            stream_setup(c, "HTTP/1.0 503 Service Unavailable\r\nContent-Type: application/json\r\nAccess-Control-Allow-Origin: *\r\nConnection: close\r\n\r\n",
                         e, (u32)strlen(e));
        }
        if (c->tls) { c->closing = 3; tls_pump(c->pcb, c); }
        else stream_plain(c->pcb, c);
    }
}

static err_t https_recv(void *arg, struct tcp_pcb *pcb, struct pbuf *p, err_t err)
{
    struct http_conn *c = arg;
    (void)err;
    if (!p) return http_finish(pcb, c);
    if (!c || !c->tls) { tcp_recved(pcb, p->tot_len); pbuf_free(p); return ERR_OK; }
    if (c->pin) return ERR_MEM;                          /* still busy with the last one: lwIP keeps it */
    c->pin = p; c->pin_off = 0; c->idle = 0;
    return tls_pump(pcb, c);
}

static err_t https_sent(void *arg, struct tcp_pcb *pcb, u16_t len)
{
    struct http_conn *c = arg;
    (void)len;
    if (c && c->tls) return tls_pump(pcb, c);
    return ERR_OK;
}

static err_t http_poll(void *arg, struct tcp_pcb *pcb)
{
    struct http_conn *c = arg;
    if (c && c->upload) {                                /* receiving / core 0 writing: no idle timeout */
        if (upl.state == 3) return upload_send(pcb, c);
        if (upl.state == 1 && ++c->idle >= 20) return http_finish(pcb, c);   /* 10 s without data */
        if (upl.state == 2) c->idle = 0;
        return c->tls ? tls_pump(pcb, c) : ERR_OK;
    }
    if (c && c->cam_wait) return ERR_OK;                 /* http_cam_tick gives up after 8 s */
    if (c && c->streaming && !c->tls) { if (++c->idle >= 20) return http_finish(pcb, c); return stream_plain(pcb, c); }
    if (c && ++c->idle >= (c->streaming ? 20 : 10)) return http_finish(pcb, c);   /* 5 s quiet (10 s while sending) */
    if (c && c->tls) return tls_pump(pcb, c);
    return ERR_OK;
}

static struct http_conn *conn_new(struct tcp_pcb *pcb)
{
    struct http_conn *c = 0;
    for (int i = 0; i < HTTP_CONNS; i++) if (!hconn[i].used) { c = &hconn[i]; break; }
    if (!c) {                                            /* all taken: drop the oldest silent one */
        struct http_conn *old = 0;                       /* (browsers open spare connections and wait) */
        for (int i = 0; i < HTTP_CONNS; i++)
            if (hconn[i].len == 0 && !hconn[i].tls && (!old || hconn[i].since < old->since)) old = &hconn[i];
        if (!old) return 0;                              /* all busy with real requests */
        struct tcp_pcb *op = old->pcb;
        tcp_arg(op, 0); tcp_recv(op, 0); tcp_err(op, 0); tcp_poll(op, 0, 0); tcp_sent(op, 0);
        tcp_abort(op);
        conn_free(old);
        c = old;
    }
    c->used = 1; c->len = 0; c->done = 0; c->closing = 0; c->idle = 0; c->req[0] = 0; c->upload = 0;
    c->since = timer_us(); c->pcb = pcb; c->tls = 0; c->pin = 0; c->pin_off = 0;
    c->streaming = 0; c->cam_wait = 0; c->cam_hold = 0; c->sout = 0; c->slen = c->soff = 0; c->shlen = c->shoff = 0;
    c->mjpeg = 0;
    return c;
}

static err_t http_accept(void *arg, struct tcp_pcb *pcb, err_t err)
{
    (void)arg;
    if (err != ERR_OK || !pcb) return ERR_VAL;
    struct http_conn *c = conn_new(pcb);
    if (!c) { tcp_abort(pcb); return ERR_ABRT; }
    tcp_arg(pcb, c);
    tcp_recv(pcb, http_recv);
    tcp_sent(pcb, http_sent);
    tcp_err(pcb, http_err);
    tcp_poll(pcb, http_poll, 1);                         /* every 0.5 s */
    return ERR_OK;
}

static err_t https_accept(void *arg, struct tcp_pcb *pcb, err_t err)
{
    (void)arg;
    if (err != ERR_OK || !pcb) return ERR_VAL;
    struct http_conn *c = conn_new(pcb);
    struct tls_conn *t = c ? tls_open() : 0;
    if (!t) { if (c) conn_free(c); tcp_abort(pcb); return ERR_ABRT; }   /* 4 TLS connections at most */
    c->tls = t;
    tcp_arg(pcb, c);
    tcp_recv(pcb, https_recv);
    tcp_sent(pcb, https_sent);
    tcp_err(pcb, http_err);
    tcp_poll(pcb, http_poll, 1);
    return ERR_OK;
}

static int http_start(void)
{
    if (http_pcb) return 1;
    struct tcp_pcb *p = tcp_new();
    if (!p || tcp_bind(p, IP_ADDR_ANY, 80) != ERR_OK) { if (p) tcp_close(p); return 0; }
    http_pcb = tcp_listen(p);
    tcp_accept(http_pcb, http_accept);
    return 1;
}

static int https_start(void)
{
    if (https_pcb) return 1;
    if (!tls_ready()) return 0;
    struct tcp_pcb *p = tcp_new();
    if (!p || tcp_bind(p, IP_ADDR_ANY, 443) != ERR_OK) { if (p) tcp_close(p); return 0; }
    https_pcb = tcp_listen(p);
    tcp_accept(https_pcb, https_accept);
    return 1;
}

static void https_stop(void)
{
    if (https_pcb) { tcp_close(https_pcb); https_pcb = 0; }
    for (int i = 0; i < HTTP_CONNS; i++)                 /* open TLS connections end */
        if (hconn[i].used && hconn[i].tls) {
            struct tcp_pcb *op = hconn[i].pcb;
            tcp_arg(op, 0); tcp_recv(op, 0); tcp_err(op, 0); tcp_poll(op, 0, 0); tcp_sent(op, 0);
            tcp_abort(op);
            conn_free(&hconn[i]);
        }
}

/* /HTTP.TXT: "on|off [token] [tls]" - read on core 0 in ip_prepare() */
static void load_http(void)
{
    struct fat_file f;
    char b[120];
    int n;
    if (!fat_mounted() || fat_open("/HTTP.TXT", &f) || f.is_dir) return;
    if ((n = fat_read(&f, b, sizeof(b) - 1)) <= 0) return;
    b[n] = 0;
    char *p = b, *w[4];
    int k = 0;
    while (*p && k < 4) {
        while (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n') *p++ = 0;
        if (!*p) break;
        w[k++] = p;
        while (*p && *p != ' ' && *p != '\t' && *p != '\r' && *p != '\n') p++;
    }
    if (k) http_want = !strcmp(w[0], "on");
    for (int i = 1; i < k; i++) {
        if (!strcmp(w[i], "tls")) tls_want = 1;
        else api_set_token(w[i]);                        /* tokens have 8+ characters */
    }
    if (tls_want && !tls_prepare(0, "")) kprintf("HTTPS: %s\n", tls_error());
}

static void save_http(void)
{
    char b[110];
    int n = 0;
    const char *on = http_pcb ? "on" : "off", *t = api_token();
    while (*on) b[n++] = *on++;
    if (*t) { b[n++] = ' '; while (*t && n < 92) b[n++] = *t++; }
    if (tls_want) { b[n++] = ' '; b[n++] = 't'; b[n++] = 'l'; b[n++] = 's'; }
    b[n++] = '\r'; b[n++] = '\n'; b[n] = 0;
    if (!fat_mounted() || fat_write_file("/HTTP.TXT", b, (u32)n))
        kprintf("(not saved: no SD card or write error)\n");
}

static void http_cmd_l(int argc, char **argv)
{
    if (argc > 1 && !strcmp(argv[1], "token")) {
        if (argc > 2 && !strcmp(argv[2], "off")) api_set_token("");
        else if (argc > 2) {
            int l = (int)strlen(argv[2]), ok = l >= 8 && l <= 63;
            for (int i = 0; i < l; i++) if ((u8)argv[2][i] <= ' ' || (u8)argv[2][i] > '~' || argv[2][i] == '"') ok = 0;
            if (!ok) { kprintf("token: 8-63 characters, no spaces or quotes\n"); return; }
            api_set_token(argv[2]);
        }
        if (argc > 2) save_http();
        if (api_token()[0]) kprintf("API token: %s\n", api_token());
        else                kprintf("API off (no token; 'http token <secret>' turns it on)\n");
        return;
    }
    if (!need_net()) return;
    if (argc > 2 && !strcmp(argv[1], "tls")) {
        if (!strcmp(argv[2], "on") || !strcmp(argv[2], "new")) {
            int renew = !strcmp(argv[2], "new");
            if (renew) https_stop();
            if (!tls_prepare(renew, ip_address_str())) { kprintf("HTTPS: %s\n", tls_error()); return; }
            if (!http_pcb) http_start();
            if (!https_start()) { kprintf("cannot open port 443\n"); return; }
            tls_want = 1;
        } else if (!strcmp(argv[2], "off")) {
            https_stop();
            tls_want = 0;
        } else { kprintf("usage: http tls on|off|new\n"); return; }
        save_http();
    } else if (argc > 1 && !strcmp(argv[1], "on")) {
        if (!http_start()) { kprintf("cannot open port 80\n"); return; }
        if (tls_want) https_start();
        save_http();
    } else if (argc > 1 && !strcmp(argv[1], "off")) {
        if (http_pcb) { tcp_close(http_pcb); http_pcb = 0; }
        https_stop();
        save_http();
    } else if (argc > 1) {
        kprintf("usage: http [on|off]   http token [<secret>|off]   http tls on|off|new\n");
        return;
    }
    const char *a = ip_address_str();
    if (http_pcb) kprintf("web page on: http://%s/  (%u requests)\n", a, http_hits);
    else          kprintf("web page off ('http on' starts it, also after reboot)\n");
    if (https_pcb) {
        kprintf("HTTPS on:    https://%s/  (%u requests; the API only here)\n", a, https_hits);
        kprintf("certificate SHA-256 %s\n", tls_fingerprint());
    } else kprintf("HTTPS off ('http tls on')\n");
    if (api_token()[0]) kprintf("JSON API on: %s://%s/api/status  (Authorization: Bearer <token>, 'http token' shows it)\n",
                                https_pcb ? "https" : "http", a);
    else                kprintf("JSON API off ('http token <secret>' turns it on)\n");
}

/* ======================= sockets for programs ======================= */
/*
 * Handles 1..NSOCK. Every socket has a receive ring buffer; TCP data that does
 * not fit is refused (lwIP keeps it and the TCP window stays closed until the
 * program reads), UDP datagrams that do not fit are dropped. Blocking calls
 * (connect, DNS, send when the buffer is full) wait by calling idle(), which
 * must poll the network: con_trygetc() via the program's Ctrl+C check.
 */
#define NSOCK   8
#define SOCK_RX 8192                     /* must be > TCP_WND (5840): lwIP may hand over all it holds in one go */
enum { S_FREE, S_UDP, S_TCP, S_LISTEN };
enum { T_CONNECTING, T_OPEN, T_PEER_CLOSED, T_ERROR };

struct sock {
    u8  type, state;
    struct tcp_pcb *t;
    struct udp_pcb *u;
    ip_addr_t peer;                     /* UDP: where sockWrite sends (fixed, or the last sender) */
    u16 peer_port;
    u8  fixed_peer;
    u16 head, count;                    /* ring buffer */
    u16 udp_left;                       /* bytes left of the datagram being read byte by byte */
    ip_addr_t from;                     /* UDP: sender of the datagram being read */
    u16 from_port;
    u8  queue[NSOCK], nq;               /* LISTEN: accepted connections not yet taken */
    u8  rx[SOCK_RX];
};
static struct sock socks[NSOCK + 1];    /* [0] unused */

const char *sock_error(int e)
{
    switch (e) {
    case -1: return "no network";
    case -2: return "unknown host name";
    case -3: return "no answer / connection refused";
    case -4: return "too many open connections";
    case -5: return "bad handle";
    case -6: return "connection closed";
    case -7: return "out of memory";
    case -8: return "port in use";
    default: return e >= 0 ? "ok" : "error";
    }
}

static struct sock *get(int h, int type)
{
    if (h < 1 || h > NSOCK || socks[h].type == S_FREE) return 0;
    if (type && socks[h].type != type) return 0;
    return &socks[h];
}

static int alloc_sock(int type)
{
    for (int h = 1; h <= NSOCK; h++)
        if (socks[h].type == S_FREE) {
            memset(&socks[h], 0, sizeof(socks[h]) - SOCK_RX);
            socks[h].type = (u8)type;
            return h;
        }
    return -4;
}

static u16 rb_free(struct sock *s) { return (u16)(SOCK_RX - s->count); }

static void rb_put(struct sock *s, const void *d, u16 n)
{
    const u8 *p = d;
    for (u16 i = 0; i < n; i++) s->rx[(s->head + s->count + i) % SOCK_RX] = p[i];
    s->count += n;
}

static u16 rb_get(struct sock *s, void *d, u16 n)
{
    u8 *p = d;
    if (n > s->count) n = s->count;
    for (u16 i = 0; i < n; i++) { if (p) p[i] = s->rx[s->head]; s->head = (s->head + 1) % SOCK_RX; }
    s->count -= n;
    return n;
}

/* ---- TCP callbacks (arg = handle) ---- */

static err_t t_recv(void *arg, struct tcp_pcb *pcb, struct pbuf *p, err_t err)
{
    struct sock *s = &socks[(uintptr_t)arg];
    (void)err;
    if (!p) { s->state = T_PEER_CLOSED; return ERR_OK; }
    if (p->tot_len > rb_free(s)) return ERR_MEM;          /* lwIP offers it again later */
    for (struct pbuf *q = p; q; q = q->next) rb_put(s, q->payload, q->len);
    (void)pcb;
    pbuf_free(p);                                        /* tcp_recved() when the program reads */
    return ERR_OK;
}

static void t_err(void *arg, err_t err)
{
    struct sock *s = &socks[(uintptr_t)arg];
    (void)err;
    s->t = 0;                                            /* lwIP has freed the pcb */
    s->state = T_ERROR;
}

static err_t t_connected(void *arg, struct tcp_pcb *pcb, err_t err)
{
    (void)pcb;
    socks[(uintptr_t)arg].state = err == ERR_OK ? T_OPEN : T_ERROR;
    return ERR_OK;
}

static void t_setup(int h, struct tcp_pcb *pcb)
{
    socks[h].t = pcb;
    tcp_arg(pcb, (void *)(uintptr_t)h);
    tcp_recv(pcb, t_recv);
    tcp_err(pcb, t_err);
}

static err_t t_accept(void *arg, struct tcp_pcb *pcb, err_t err)
{
    struct sock *l = &socks[(uintptr_t)arg];
    if (err != ERR_OK || !pcb) return ERR_VAL;
    int h = alloc_sock(S_TCP);
    if (h < 0 || l->nq >= NSOCK) {
        if (h > 0) socks[h].type = S_FREE;
        tcp_abort(pcb);
        return ERR_ABRT;
    }
    socks[h].state = T_OPEN;
    t_setup(h, pcb);
    l->queue[l->nq++] = (u8)h;
    return ERR_OK;
}

/* ---- UDP callback: record = len(2) addr(4) port(2) data ---- */

static void u_recv(void *arg, struct udp_pcb *pcb, struct pbuf *p, const ip_addr_t *addr, u16_t port)
{
    struct sock *s = &socks[(uintptr_t)arg];
    (void)pcb;
    if (p->tot_len + 8 <= rb_free(s)) {
        u8 h[8];
        u32 a = ip4_addr_get_u32(ip_2_ip4(addr));
        h[0] = (u8)p->tot_len; h[1] = (u8)(p->tot_len >> 8);
        memcpy(h + 2, &a, 4);
        h[6] = (u8)port; h[7] = (u8)(port >> 8);
        rb_put(s, h, 8);
        for (struct pbuf *q = p; q; q = q->next) rb_put(s, q->payload, q->len);
    }
    if (!s->fixed_peer) { ip_addr_copy(s->peer, *addr); s->peer_port = port; }   /* reply goes back */
    pbuf_free(p);
}

/* start reading the next datagram: fills from / from_port, returns its length or -1 */
static int u_next(struct sock *s)
{
    u8 h[8];
    u32 a;
    if (s->count < 8) return -1;
    rb_get(s, h, 8);
    memcpy(&a, h + 2, 4);
    ip_addr_set_ip4_u32(&s->from, a);
    s->from_port = (u16)(h[6] | (h[7] << 8));
    s->udp_left = (u16)(h[0] | (h[1] << 8));
    return s->udp_left;
}

/* ---- API ---- */

static int sock_tcp_connect_l(const char *host, int port, int (*idle)(void))
{
    ip_addr_t a;
    if (!started) return -1;
    int r = resolve(host, &a, idle);
    if (r) return -2;
    int h = alloc_sock(S_TCP);
    if (h < 0) return h;
    struct tcp_pcb *pcb = tcp_new();
    if (!pcb) { socks[h].type = S_FREE; return -7; }
    socks[h].state = T_CONNECTING;
    t_setup(h, pcb);
    if (tcp_connect(pcb, &a, (u16_t)port, t_connected) != ERR_OK) { sock_close(h); return -3; }
    u64 end = timer_us() + 10000000;
    int d = io_release(), stop = 0;
    while (*(volatile u8 *)&socks[h].state == T_CONNECTING && timer_us() < end)
        if (idle()) { stop = 1; break; }
    io_reacquire(d);
    if (stop) { sock_close(h); return -3; }
    if (socks[h].state != T_OPEN) { sock_close(h); return -3; }
    return h;
}

static int sock_tcp_listen_l(int port)
{
    if (!started) return -1;
    int h = alloc_sock(S_LISTEN);
    if (h < 0) return h;
    struct tcp_pcb *p = tcp_new();
    if (!p) { socks[h].type = S_FREE; return -7; }
    if (tcp_bind(p, IP_ADDR_ANY, (u16_t)port) != ERR_OK) { tcp_close(p); socks[h].type = S_FREE; return -8; }
    struct tcp_pcb *l = tcp_listen(p);
    if (!l) { tcp_close(p); socks[h].type = S_FREE; return -7; }
    socks[h].t = l;
    tcp_arg(l, (void *)(uintptr_t)h);
    tcp_accept(l, t_accept);
    return h;
}

static int sock_tcp_accept_l(int h)
{
    struct sock *l = get(h, S_LISTEN);
    if (!l) return -5;
    if (!l->nq) return 0;
    int c = l->queue[0];
    memmove(l->queue, l->queue + 1, --l->nq);
    return c;
}

static int sock_udp_open_l(int lport, const char *host, int rport, int (*idle)(void))
{
    ip_addr_t a;
    if (!started) return -1;
    if (host && host[0] && resolve(host, &a, idle)) return -2;
    int h = alloc_sock(S_UDP);
    if (h < 0) return h;
    struct udp_pcb *u = udp_new();
    if (!u) { socks[h].type = S_FREE; return -7; }
    if (udp_bind(u, IP_ADDR_ANY, (u16_t)lport) != ERR_OK) { udp_remove(u); socks[h].type = S_FREE; return -8; }
    ip_set_option(u, SOF_BROADCAST);
    udp_recv(u, u_recv, (void *)(uintptr_t)h);
    socks[h].u = u;
    if (host && host[0]) { ip_addr_copy(socks[h].peer, a); socks[h].peer_port = (u16)rport; socks[h].fixed_peer = 1; }
    return h;
}

static int udp_out(struct sock *s, const ip_addr_t *to, u16 port, const void *d, int len)
{
    if (len > 1472) len = 1472;
    struct pbuf *p = pbuf_alloc(PBUF_TRANSPORT, (u16_t)len, PBUF_RAM);
    if (!p) return -7;
    memcpy(p->payload, d, len);
    err_t e = udp_sendto(s->u, p, to, port);
    pbuf_free(p);
    return e == ERR_OK ? len : -3;
}

static int sock_write_l(int h, const void *d, int len, int (*idle)(void))
{
    struct sock *s = get(h, 0);
    if (!s || s->type == S_LISTEN) return -5;
    if (s->type == S_UDP) {
        if (!s->peer_port) return -3;                    /* nowhere to send yet */
        return udp_out(s, &s->peer, s->peer_port, d, len);
    }
    const u8 *p = d;
    int done = 0;
    u64 end = timer_us() + 10000000;
    while (done < len) {
        if (!s->t || s->state == T_ERROR) return done ? done : -6;
        int n = tcp_sndbuf(s->t);
        if (n > len - done) n = len - done;
        if (n > 0 && tcp_write(s->t, p + done, (u16_t)n, TCP_WRITE_FLAG_COPY) == ERR_OK) {
            done += n;
            continue;
        }
        tcp_output(s->t);
        if (timer_us() > end) break;
        int dd = io_release(), stop = idle();
        io_reacquire(dd);
        if (stop) break;
        s = get(h, 0);
        if (!s) return -5;
    }
    if (s->t) tcp_output(s->t);
    return done;
}

static int sock_sendto_l(int h, const char *host, int port, const void *d, int len, int (*idle)(void))
{
    ip_addr_t a;
    struct sock *s = get(h, S_UDP);
    if (!s) return -5;
    if (resolve(host, &a, idle)) return -2;
    return udp_out(s, &a, (u16)port, d, len);
}

/* bytes waiting; -1 when a TCP connection is closed and nothing is left */
static int sock_avail_l(int h)
{
    struct sock *s = get(h, 0);
    if (!s) return -5;
    if (s->type == S_LISTEN) return s->nq;
    if (s->type == S_UDP) return s->udp_left ? s->udp_left : s->count >= 8 ? (s->rx[s->head] | (s->rx[(s->head + 1) % SOCK_RX] << 8)) : 0;
    if (!s->count && s->state >= T_PEER_CLOSED) return -1;
    return s->count;
}

static void tcp_consumed(struct sock *s, u16 n)
{
    if (s->t && n) tcp_recved(s->t, n);
}

/* TCP: bytes (0 = nothing yet, -1 closed). UDP: one datagram (-1 = none) */
static int sock_read_l(int h, void *buf, int max)
{
    struct sock *s = get(h, 0);
    if (!s || s->type == S_LISTEN) return -5;
    if (s->type == S_UDP) {
        if (!s->udp_left && u_next(s) < 0) return -1;
        u16 n = s->udp_left < max ? s->udp_left : (u16)max;
        rb_get(s, buf, n);
        rb_get(s, 0, (u16)(s->udp_left - n));           /* the rest of a too long datagram */
        s->udp_left = 0;
        return n;
    }
    if (!s->count) return s->state >= T_PEER_CLOSED ? -1 : 0;
    u16 n = rb_get(s, buf, (u16)(max > 0xFFFF ? 0xFFFF : max));
    tcp_consumed(s, n);
    return n;
}

static int sock_read_from_l(int h, void *buf, int max, char *ip, int *port)
{
    struct sock *s = get(h, S_UDP);
    if (!s) return -5;
    if (!s->udp_left && u_next(s) < 0) return -1;
    if (ip) ip4addr_ntoa_r(ip_2_ip4(&s->from), ip, 16);
    if (port) *port = s->from_port;
    return sock_read(h, buf, max);
}

/* one byte: >= 0, -1 nothing yet, -2 closed */
static int sock_getc_l(int h)
{
    struct sock *s = get(h, 0);
    u8 c;
    if (!s || s->type == S_LISTEN) return -2;
    if (s->type == S_UDP) {
        if (!s->udp_left && u_next(s) < 0) return -1;
        if (!s->udp_left) return -1;                     /* empty datagram */
        rb_get(s, &c, 1);
        s->udp_left--;
        return c;
    }
    if (!s->count) return s->state >= T_PEER_CLOSED ? -2 : -1;
    rb_get(s, &c, 1);
    tcp_consumed(s, 1);
    return c;
}

static void sock_close_l(int h)
{
    struct sock *s = get(h, 0);
    if (!s) return;
    if (s->type == S_UDP && s->u) udp_remove(s->u);
    if (s->type == S_LISTEN) {
        for (int i = 0; i < s->nq; i++) sock_close(s->queue[i]);
        if (s->t) tcp_close(s->t);
    }
    if (s->type == S_TCP && s->t) {
        tcp_arg(s->t, 0); tcp_recv(s->t, 0); tcp_err(s->t, 0);
        if (tcp_close(s->t) != ERR_OK) tcp_abort(s->t);
    }
    s->type = S_FREE;
    s->t = 0; s->u = 0;
}

static void sock_close_all_l(void)
{
    for (int h = 1; h <= NSOCK; h++) sock_close(h);
}

static const char *ip_address_l(void)
{
    static char b[16];
    if (!started) return "0.0.0.0";
    return ip4addr_ntoa_r(netif_ip4_addr(&nif), b, sizeof(b));
}

/* ---- the entry points for core 0: under the io lock ---- */
int sock_tcp_connect(const char *host, int port, int (*idle)(void)) { io_lock(); int r = sock_tcp_connect_l(host, port, idle); io_unlock(); return r; }
int sock_tcp_listen(int port) { io_lock(); int r = sock_tcp_listen_l(port); io_unlock(); return r; }
int sock_tcp_accept(int h) { io_lock(); int r = sock_tcp_accept_l(h); io_unlock(); return r; }
int sock_udp_open(int lport, const char *host, int rport, int (*idle)(void)) { io_lock(); int r = sock_udp_open_l(lport, host, rport, idle); io_unlock(); return r; }
int sock_write(int h, const void *d, int len, int (*idle)(void)) { io_lock(); int r = sock_write_l(h, d, len, idle); io_unlock(); return r; }
int sock_sendto(int h, const char *host, int port, const void *d, int len, int (*idle)(void)) { io_lock(); int r = sock_sendto_l(h, host, port, d, len, idle); io_unlock(); return r; }
int sock_avail(int h) { io_lock(); int r = sock_avail_l(h); io_unlock(); return r; }
int sock_read(int h, void *buf, int max) { io_lock(); int r = sock_read_l(h, buf, max); io_unlock(); return r; }
int sock_read_from(int h, void *buf, int max, char *ip, int *port) { io_lock(); int r = sock_read_from_l(h, buf, max, ip, port); io_unlock(); return r; }
int sock_getc(int h) { io_lock(); int r = sock_getc_l(h); io_unlock(); return r; }
void sock_close(int h) { io_lock(); sock_close_l(h); io_unlock(); }
void sock_close_all(void) { io_lock(); sock_close_all_l(); io_unlock(); }
const char *ip_address(void) { io_lock(); const char *r = ip_address_l(); io_unlock(); return r; }
void ip_cmd(int argc, char **argv) { io_lock(); ip_cmd_l(argc, argv); io_unlock(); }
void ping_cmd(int argc, char **argv) { io_lock(); ping_cmd_l(argc, argv); io_unlock(); }
void http_cmd(int argc, char **argv) { io_lock(); http_cmd_l(argc, argv); io_unlock(); }
