/*
 * The network device under lwIP and the RoboOS messages: Ethernet when its
 * cable is in (link up), else WiFi when it is connected. One IP interface; when
 * the device changes, ip.c takes the new MAC address and asks DHCP again.
 */
#include "kernel.h"
#include "usb.h"

static int eth_ok(void) { return eth_present() && !eth_error(0, 0); }

/* 0.140: `net ip wifi` = TCP/IP stays on WiFi while it is joined, even with a cable in (the cable then only
 * carries RoboOS messages, e.g. straight to another board); /LINK.TXT "ip wifi" */
static int ip_on_wifi;
void link_set_ip_wifi(int on) { ip_on_wifi = on; }
int  link_ip_wifi(void) { return ip_on_wifi; }
/* 0.161: `net off` = all traffic stopped (Ethernet and WiFi stay as they are, but nothing is sent or read and
 * lwIP sees the link as down: no DHCP, web, MQTT, time, RoboOS messages); `net on` brings it back; /LINK.TXT "off" */
static int net_off;
void link_set_off(int off) { net_off = off; }
int  link_is_off(void) { return net_off; }
int  link_eth_up(void) { return eth_ok() && eth_link_cached() > 0; }

/* ---- 0.170 LTE data link: PPP over the modem's serial line, shown to lwIP as an "Ethernet" device -----------------
 * lwIP and net.c only know Ethernet frames, so the PPP link is wrapped: outgoing IPv4 frames lose their 14-byte
 * header and go out as PPP packets; ARP requests are answered here (every address "is" one fake MAC, so lwIP can
 * use mask 0.0.0.0 and send everything to the cell network); incoming IP packets get a fake Ethernet header. */
static int lte_mode;                                    /* 0 off, 1 auto (backup), 2 always */
static int lte_open;                                    /* we started PPP for the data call that is up */
static u64 other_since, other_gone;                     /* cable / WiFi up since / down since (timer_us, 0 = n/a) */
static const u8 lte_mac[6] = { 0x02, 0x4c, 0x54, 0x45, 0x00, 0x01 };    /* ours */
static const u8 lte_peer[6] = { 0x02, 0x4c, 0x54, 0x45, 0x00, 0x02 };   /* the "gateway" */
static u8 arp_q[4][60]; static int arp_h, arp_t;

void link_set_lte(int m) { lte_mode = m; }
int  link_lte_mode(void) { return lte_mode; }

static int other_up(void) { return (eth_ok() && eth_link_cached() > 0) || wifi_joined(); }

int link_lte(void)
{
    if (!lte_mode || !lte_open || !ppp_up()) return 0;
    return lte_mode == 2 || !other_up();
}

static void lte_tick(void)
{
    u64 now = timer_us();
    int other = other_up();
    if (other) { if (!other_since) other_since = now; other_gone = 0; }
    else { other_since = 0; if (!other_gone) other_gone = now; }
    int want = 0;
    if (lte_mode == 2) want = 1;
    else if (lte_mode == 1) want = other ? (now - other_since < 10000000ULL && (lte_open || modem_data_state())) : (now - other_gone >= 20000000ULL);
    if (!modem_data_ready()) want = 0;
    modem_data_want(want);
    int ds = modem_data_state();
    if (ds == 2 && !lte_open && want) { ppp_open(modem_apn_user(), modem_apn_pass()); lte_open = 1; }
    if (lte_open && (ds != 2 || ppp_take_failed() || !want || modem_data_pending())) {
        ppp_close();
        lte_open = 0;
        if (ds == 2) modem_data_close();
    }
    if (lte_open && !ppp_up()) { static u8 scratch[64]; ppp_recv(scratch, sizeof(scratch)); }   /* negotiation: only control packets, nothing to hand on */
    if (!lte_open && ds == 2 && !want) modem_data_close();   /* data mode but nobody wants it (settings changed meanwhile) */
}

static int lte_send(const u8 *f, int len)
{
    if (len < 14) return -1;
    if (f[12] == 0x08 && f[13] == 0x06 && len >= 42) {                 /* ARP request -> a reply for any address */
        if (f[21] != 1 || (!f[28] && !f[29] && !f[30] && !f[31])) return 0;
        int n = (arp_h + 1) & 3;
        if (n == arp_t) return 0;
        u8 *r = arp_q[arp_h];
        memset(r, 0, 60);
        memcpy(r, f + 6, 6); memcpy(r + 6, lte_peer, 6); r[12] = 0x08; r[13] = 0x06;
        r[14] = 0; r[15] = 1; r[16] = 8; r[17] = 0; r[18] = 6; r[19] = 4; r[20] = 0; r[21] = 2;
        memcpy(r + 22, lte_peer, 6); memcpy(r + 28, f + 38, 4);        /* sender = the asked address */
        memcpy(r + 32, f + 22, 6); memcpy(r + 38, f + 28, 4);          /* target = the asker */
        arp_h = n;
        return 0;
    }
    if (f[12] == 0x08 && f[13] == 0x00) {
        int tot = (f[16] << 8) | f[17];
        if (tot < 20 || tot > len - 14) return -1;
        return ppp_send(f + 14, tot);
    }
    return 0;
}

static int lte_recv(u8 *buf, int max)
{
    if (arp_t != arp_h) { memcpy(buf, arp_q[arp_t], 60); arp_t = (arp_t + 1) & 3; return 60; }
    if (max < 100) return 0;
    int n = ppp_recv(buf + 14, max - 14);
    if (n <= 0) return 0;
    memcpy(buf, lte_mac, 6); memcpy(buf + 6, lte_peer, 6); buf[12] = 0x08; buf[13] = 0x00;
    return n + 14;
}

void link_lte_status(void)
{
    static const char *pn[] = { "idle", "LCP", "login", "IPCP", "UP" };
    static const char *dn[] = { "not dialed", "dialing", "connected", "leaving data mode" };
    unsigned int st[3];
    unsigned char a[16];
    kprintf("LTE data (PPP over the modem): %s", lte_mode == 2 ? "ALWAYS ('net lte auto' = only without cable and WiFi)" :
            lte_mode == 1 ? "auto - only when cable and WiFi are both gone" : "off ('net lte auto' or 'net lte on')");
    kprintf("\n  call: %s, PPP: %s%s\n", dn[modem_data_state() & 3], pn[ppp_state()], link_lte() ? ", carries the network now" : "");
    if (ppp_addr(a)) kprintf("  address %u.%u.%u.%u, peer %u.%u.%u.%u, DNS %u.%u.%u.%u\n", a[0], a[1], a[2], a[3], a[4], a[5], a[6], a[7], a[8], a[9], a[10], a[11]);
    ppp_stats(st);
    kprintf("  frames in %u, out %u, bad %u; the modem: %s (APN: 'modem apn <name>')\n", st[0], st[1], st[2], modem_data_ready() ? "ready" : "not on ('modem on')");
}

/* 1 = WiFi carries the traffic (2 = LTE) */
int link_wifi(void)
{
    if (link_lte()) return 2;
    if (ip_on_wifi && wifi_joined()) return 1;
    if (eth_ok() && eth_link_cached() > 0) return 0;
    if (wifi_joined()) return 1;
    return !eth_ok() && wifi_up();
}

int link_present(void) { return eth_ok() || wifi_up() || (lte_mode && modem_data_ready()) || lte_open || modem_data_state() == 2; }   /* the last two: still to be shut down after 'net lte off' */
int link_up(void) { if (net_off) return 0; if (link_lte()) return 1; return link_wifi() ? wifi_joined() : (eth_ok() && eth_link_cached() > 0); }
const u8 *link_mac(void) { if (link_lte()) return lte_mac; return link_wifi() ? wifi_mac() : eth_mac(); }
const char *link_name(void) { if (link_lte()) return "LTE"; return link_wifi() ? "WiFi" : "Ethernet"; }

int link_send(const void *f, int len) { if (net_off) return -1; if (link_lte()) return lte_send(f, len); return link_wifi() ? wifi_send(f, len) : eth_send(f, len); }

int link_recv(void *buf, int max)
{
    if (net_off) return 0;
    if (link_lte()) return lte_recv(buf, max);
    if (link_wifi()) return wifi_recv(buf, max, 1);
    if (wifi_up()) wifi_recv(buf, max, 0);                /* only its events (scan, join) */
    return eth_ok() ? eth_recv(buf, max) : 0;
}

/* 0.140: a frame from either device; *src = 0 Ethernet, 1 WiFi (net.c: RoboOS messages from both, TCP/IP only
 * from the link lwIP uses). Both are polled in turn so one busy link does not starve the other. */
int link_recv2(void *buf, int max, int *src)
{
    static int turn;
    if (net_off) return 0;
    lte_tick();
    if (link_lte()) { int n = lte_recv(buf, max); if (n > 0) { *src = 2; return n; } }
    if (eth_ok()) eth_link_poll();                        /* 0.141: before, the link was only looked at while frames were read
                                                             from the cable - on WiFi a cable plugged in was never noticed */
    int w = link_wifi() == 1;
    turn ^= 1;
    for (int k = 0; k < 2; k++) {
        int dev = (turn + k) & 1;
        if (dev == 1 && wifi_up()) {
            int n = wifi_recv(buf, max, w || wifi_joined());
            if (n > 0) { *src = 1; return n; }
        }
        if (dev == 0 && eth_ok() && (!w || eth_link_cached() > 0)) {
            int n = eth_recv(buf, max);
            if (n > 0) { *src = 0; return n; }
        }
    }
    return 0;
}
