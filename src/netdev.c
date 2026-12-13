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

/* ---- LTE data link: PPP over the modem's serial line (0.170) ------------------------------------------------------
 * 0.171: LTE is its OWN lwIP interface (ip.c nif_lte, raw IP, no ARP), next to the LAN one. The local subnet stays on
 * the cable / WiFi (MQTT broker, Home Assistant, the web page), only the default route moves: to LTE when there is
 * no LAN at all, or when the LAN has no internet (ip.c pings 1.1.1.1 / 8.8.8.8 through the LAN, `inet` below), or
 * always in mode 2. This file decides when the data call is wanted and hands IP packets over. */
static int lte_mode;                                    /* 0 off, 1 auto (backup), 2 always */
static int lte_open;                                    /* we started PPP for the data call that is up */
static u64 other_since, other_gone;                     /* cable / WiFi up since / down since (timer_us, 0 = n/a) */
static u64 bad_since, good_since;                       /* the LAN's internet probe failing / answering since */
static int last_want;
static char close_why[80];                              /* why the last data link closed (shown by `net lte`) */

void link_set_lte(int m) { lte_mode = m; }
const char *link_lte_close_why(void) { return close_why; }
int  link_lte_mode(void) { return lte_mode; }

static int other_up(void) { return (eth_ok() && eth_link_cached() > 0) || wifi_joined(); }

int link_lte_up(void) { return lte_mode && lte_open && ppp_up() && !net_off; }

/* 1 = the default route should be the LTE interface */
int link_lte_default(int lan_usable, int inet)
{
    return link_lte_up() && (lte_mode == 2 || !lan_usable || inet == 0);
}

/* inet: 1 the LAN reaches the internet, 0 it does not, -1 unknown (no probe answered / failed yet) */
void lte_tick(int inet)
{
    u64 now = timer_us();
    int other = other_up();
    if (other) { if (!other_since) other_since = now; other_gone = 0; }
    else { other_since = 0; if (!other_gone) other_gone = now; }
    if (inet == 0) { if (!bad_since) bad_since = now; good_since = 0; }
    else if (inet == 1) { if (!good_since) good_since = now; bad_since = 0; }
    else bad_since = good_since = 0;
    int want = 0;
    if (lte_mode == 2) want = 1;
    else if (lte_mode == 1) {
        if (!other) want = now - other_gone >= 20000000ULL;                 /* no cable, no WiFi */
        else if (inet == 0) want = now - bad_since >= 5000000ULL;           /* LAN up but no internet */
        else if (inet == 1) want = last_want && now - good_since < 10000000ULL;
        else want = last_want;
    }
    if (!modem_data_ready()) want = 0;
    last_want = want;
    modem_data_want(want);
    int ds = modem_data_state();
    if (ds == 2 && !lte_open && want) { ppp_open(modem_apn_user(), modem_apn_pass()); lte_open = 1; }
    if (lte_open) {
        int pf = ppp_take_failed();
        const char *why = pf ? ppp_fail_reason() : ds != 2 ? "the modem left data mode" : !want ? "no longer wanted" : modem_data_pending() ? "an AT job (SMS / call / status) needs the modem" : 0;
        if (why) {
            unsigned st[3]; ppp_stats(st);
            kprintf("\n[LTE] data link closed: %s (frames in %u, out %u, bad %u)\n", why, st[0], st[1], st[2]);
            for (int i = 0; i < 79; i++) { close_why[i] = why[i]; if (!why[i]) break; }
            close_why[79] = 0;
            ppp_close();
            lte_open = 0;
            if (ds == 2) modem_data_close();
        }
    }
    if (lte_open && !ppp_up()) { static u8 scratch[64]; ppp_recv(scratch, sizeof(scratch)); }   /* negotiation: only control packets, nothing to hand on */
    if (!lte_open && ds == 2 && !want) modem_data_close();   /* data mode but nobody wants it (settings changed meanwhile) */
}

int lte_ip_send(const void *ip, int len) { return link_lte_up() ? ppp_send(ip, len) : -1; }
int lte_ip_recv(void *buf, int max) { return link_lte_up() ? ppp_recv(buf, max) : 0; }

void link_lte_status(int lan_usable, int inet)
{
    static const char *pn[] = { "idle", "LCP", "login", "IPCP", "UP" };
    static const char *dn[] = { "not dialed", "dialing", "connected", "leaving data mode" };
    unsigned int st[3];
    unsigned char a[16];
    kprintf("LTE data (PPP over the modem): %s", lte_mode == 2 ? "ALWAYS - internet over LTE, local network stays on cable / WiFi" :
            lte_mode == 1 ? "auto - when there is no cable / WiFi, or the LAN has no internet" : "off ('net lte auto' or 'net lte on')");
    kprintf("\n  call: %s, PPP: %s\n", dn[modem_data_state() & 3], pn[ppp_state()]);
    if (close_why[0]) kprintf("  last data link closed: %s\n", close_why);
    kprintf("  LAN: %s, internet through it: %s\n", lan_usable ? "up" : "down", inet == 1 ? "yes" : inet == 0 ? "NO" : "not known yet");
    kprintf("  internet goes through: %s\n", link_lte_default(lan_usable, inet) ? "LTE" : "the LAN");
    if (ppp_addr(a)) kprintf("  address %u.%u.%u.%u, peer %u.%u.%u.%u, DNS %u.%u.%u.%u\n", a[0], a[1], a[2], a[3], a[4], a[5], a[6], a[7], a[8], a[9], a[10], a[11]);
    ppp_stats(st);
    kprintf("  frames in %u, out %u, bad %u; the modem: %s (APN: 'modem apn <name>')\n", st[0], st[1], st[2], modem_data_ready() ? "ready" : "not on ('modem on')");
}

/* 1 = WiFi carries the traffic (2 = LTE) */
int link_wifi(void)
{
    if (ip_on_wifi && wifi_joined()) return 1;
    if (eth_ok() && eth_link_cached() > 0) return 0;
    if (wifi_joined()) return 1;
    return !eth_ok() && wifi_up();
}

int link_present(void) { return eth_ok() || wifi_up() || (lte_mode && modem_data_ready()) || lte_open || modem_data_state() == 2; }   /* the last two: still to be shut down after 'net lte off' */
int link_up(void) { if (net_off) return 0; return link_wifi() ? wifi_joined() : (eth_ok() && eth_link_cached() > 0); }
const u8 *link_mac(void) { return link_wifi() ? wifi_mac() : eth_mac(); }
const char *link_name(void) { return link_wifi() ? "WiFi" : "Ethernet"; }

int link_send(const void *f, int len) { if (net_off) return -1; return link_wifi() ? wifi_send(f, len) : eth_send(f, len); }

int link_recv(void *buf, int max)
{
    if (net_off) return 0;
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
