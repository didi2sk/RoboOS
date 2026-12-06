/*
 * v0.170 PPP client over the modem's serial line (ATD*99# data mode), plain C with no kernel headers (like wpa.c)
 * so tools/test_ppp.c can run it on a PC against a fake peer.
 *
 * Only what a cellular modem's PPP server needs: HDLC-like async framing (FF 03 header, FCS-16, every control
 * character escaped, so no ACCM negotiation), LCP (accepts MRU / ACCM / magic / PAP, rejects PFC / ACFC and the
 * rest, answers echo requests, sends its own echo every 10 s), PAP (user / password from the config, an empty
 * one is fine for most operators), IPCP (our address + both DNS servers are asked for as 0.0.0.0 and taken from
 * the peer's Nak; the peer's own address is acked). IP packets go in and out as plain IPv4 datagrams.
 *
 * Hooks provided by the caller: ppp_hw_read() (-1 = nothing), ppp_hw_write(), ppp_hw_us().
 */
#include <stdint.h>
#include <stddef.h>

extern int      ppp_hw_read(void);
extern void     ppp_hw_write(const uint8_t *b, int n);
extern uint64_t ppp_hw_us(void);

enum { PPP_DEAD, PPP_LCP, PPP_AUTH, PPP_IPCP, PPP_UP };

#define MAXF 1600
static uint8_t  rxb[MAXF + 8];
static int      rxn, rx_esc, rx_in;
static uint8_t  obuf[2 * MAXF + 16];

static int      phase;
static char     user[40], pass[40];
static uint8_t  lcp_id, ipcp_id, pap_id;
static int      lcp_our_ok, lcp_peer_ok, ipcp_our_ok, ipcp_peer_ok, peer_pap, pap_ok;
static uint8_t  my_ip[4], peer_ip[4], dns1[4], dns2[4];
static int      want_dns1, want_dns2;                  /* still asked for (the peer may Reject them) */
static uint64_t next_try, last_rx, next_echo;
static int      tries, echo_missed, failed;
static uint32_t n_rx, n_tx, n_bad;

static uint16_t fcs_add(uint16_t f, uint8_t c)
{
    f ^= c;
    for (int i = 0; i < 8; i++) f = (uint16_t)((f & 1) ? (f >> 1) ^ 0x8408 : f >> 1);
    return f;
}

static void put_frame(uint16_t proto, const uint8_t *d, int n)
{
    int o = 0;
    uint16_t f = 0xFFFF;
    uint8_t h[4] = { 0xFF, 0x03, (uint8_t)(proto >> 8), (uint8_t)proto };
    obuf[o++] = 0x7E;
#define PUTB(c) do { uint8_t c_ = (uint8_t)(c); f = fcs_add(f, c_); \
        if (c_ < 0x20 || c_ == 0x7D || c_ == 0x7E) { obuf[o++] = 0x7D; obuf[o++] = (uint8_t)(c_ ^ 0x20); } else obuf[o++] = c_; } while (0)
    for (int i = 0; i < 4; i++) PUTB(h[i]);
    for (int i = 0; i < n; i++) PUTB(d[i]);
    f ^= 0xFFFF;
    uint8_t lo = (uint8_t)f, hi = (uint8_t)(f >> 8);
    {   /* FCS bytes are escaped too but are not part of the sum */
        uint8_t b2[2] = { lo, hi };
        for (int i = 0; i < 2; i++) {
            uint8_t c = b2[i];
            if (c < 0x20 || c == 0x7D || c == 0x7E) { obuf[o++] = 0x7D; obuf[o++] = (uint8_t)(c ^ 0x20); } else obuf[o++] = c;
        }
    }
#undef PUTB
    obuf[o++] = 0x7E;
    ppp_hw_write(obuf, o);
    n_tx++;
}

/* LCP / IPCP packet: code id length data */
static void put_cp(uint16_t proto, int code, int id, const uint8_t *d, int n)
{
    static uint8_t b[MAXF];
    if (n > MAXF - 4) n = MAXF - 4;
    b[0] = (uint8_t)code; b[1] = (uint8_t)id; b[2] = (uint8_t)((n + 4) >> 8); b[3] = (uint8_t)(n + 4);
    for (int i = 0; i < n; i++) b[4 + i] = d[i];
    put_frame(proto, b, n + 4);
}

static int zero4(const uint8_t *a) { return !(a[0] | a[1] | a[2] | a[3]); }

static void send_lcp_req(void)
{
    lcp_id++;
    put_cp(0xC021, 1, lcp_id, 0, 0);                   /* no options: the defaults are what we do */
}

static void send_ipcp_req(void)
{
    uint8_t o[18]; int n = 0;
    ipcp_id++;
    o[n++] = 3; o[n++] = 6; for (int i = 0; i < 4; i++) o[n++] = my_ip[i];
    if (want_dns1) { o[n++] = 0x81; o[n++] = 6; for (int i = 0; i < 4; i++) o[n++] = dns1[i]; }
    if (want_dns2) { o[n++] = 0x83; o[n++] = 6; for (int i = 0; i < 4; i++) o[n++] = dns2[i]; }
    put_cp(0x8021, 1, ipcp_id, o, n);
}

static void send_pap(void)
{
    uint8_t b[100]; int n = 0, ul = 0, pl = 0;
    while (user[ul]) ul++;
    while (pass[pl]) pl++;
    pap_id++;
    b[n++] = (uint8_t)ul;
    for (int i = 0; i < ul; i++) b[n++] = (uint8_t)user[i];
    b[n++] = (uint8_t)pl;
    for (int i = 0; i < pl; i++) b[n++] = (uint8_t)pass[i];
    put_cp(0xC023, 1, pap_id, b, n);
}

static void start_ipcp(void)
{
    phase = PPP_IPCP; ipcp_our_ok = ipcp_peer_ok = 0; tries = 0;
    send_ipcp_req();
    next_try = ppp_hw_us() + 3000000;
}

static const char *fail_why = "";
static void failr(const char *why) { if (phase != PPP_DEAD) { static const char *pn[] = { "idle", "LCP", "login", "IPCP", "up" }; static char b[64]; int n = 0; const char *p = pn[phase < 5 ? phase : 0]; while (*p && n < 8) b[n++] = *p++; b[n++] = ':'; b[n++] = ' '; while (*why && n < 62) b[n++] = *why++; b[n] = 0; fail_why = b; } phase = PPP_DEAD; failed = 1; }

static void maybe_up(void)
{
    if (phase == PPP_IPCP && ipcp_our_ok && ipcp_peer_ok && !zero4(my_ip)) {
        phase = PPP_UP;
        next_echo = ppp_hw_us() + 10000000; echo_missed = 0;
    }
}

/* ---------------- LCP ---------------- */
static void lcp_rx(const uint8_t *p, int n)
{
    int code = p[0], id = p[1], len = (p[2] << 8) | p[3];
    if (len > n) len = n;
    const uint8_t *d = p + 4; int dn = len - 4;
    if (code == 1) {                                       /* Configure-Request */
        uint8_t rej[64], nak[64]; int rn = 0, nn = 0, pap = 0;
        for (int i = 0; i + 2 <= dn; ) {
            int t = d[i], l = d[i + 1];
            if (l < 2 || i + l > dn) break;
            int ok = 0;
            if (t == 1 || t == 2 || t == 5) ok = 1;        /* MRU, ACCM, magic number */
            else if (t == 3 && l >= 4) {
                if (d[i + 2] == 0xC0 && d[i + 3] == 0x23) { ok = 1; pap = 1; }
                else if (nn + 4 <= (int)sizeof(nak)) { nak[nn++] = 3; nak[nn++] = 4; nak[nn++] = 0xC0; nak[nn++] = 0x23; ok = 2; }   /* CHAP etc.: ask for PAP */
            }
            if (!ok && rn + l <= (int)sizeof(rej)) { for (int k = 0; k < l; k++) rej[rn + k] = d[i + k]; rn += l; }
            i += l;
        }
        if (rn) put_cp(0xC021, 4, id, rej, rn);
        else if (nn) put_cp(0xC021, 3, id, nak, nn);
        else {
            put_cp(0xC021, 2, id, d, dn);
            lcp_peer_ok = 1; peer_pap = pap;
        }
        if (rn || nn) lcp_peer_ok = 0;
    } else if (code == 2) {
        if (id == lcp_id) lcp_our_ok = 1;
    } else if (code == 3 || code == 4) {
        if (id == lcp_id) send_lcp_req();                  /* we asked for nothing, so just ask again */
    } else if (code == 5) {                                /* Terminate-Request */
        put_cp(0xC021, 6, id, 0, 0);
        failr("the peer ended the link (LCP Terminate)");
    } else if (code == 9) {                                /* Echo-Request -> Echo-Reply with magic 0 */
        uint8_t m[4] = { 0, 0, 0, 0 };
        put_cp(0xC021, 10, id, m, 4);
    } else if (code == 10) {
        echo_missed = 0;
    }
    if (phase == PPP_LCP && lcp_our_ok && lcp_peer_ok) {
        if (peer_pap) { phase = PPP_AUTH; pap_ok = 0; send_pap(); next_try = ppp_hw_us() + 3000000; tries = 0; }
        else start_ipcp();
    }
}

/* ---------------- PAP ---------------- */
static void pap_rx(const uint8_t *p, int n)
{
    (void)n;
    if (phase != PPP_AUTH) return;
    if (p[0] == 2) { pap_ok = 1; start_ipcp(); }
    else if (p[0] == 3) failr("login refused (wrong APN user / password?)");
}

/* ---------------- IPCP ---------------- */
static void ipcp_rx(const uint8_t *p, int n)
{
    int code = p[0], id = p[1], len = (p[2] << 8) | p[3];
    if (len > n) len = n;
    const uint8_t *d = p + 4; int dn = len - 4;
    if (phase != PPP_IPCP && phase != PPP_UP) return;
    if (code == 1) {                                       /* the peer's request: its address */
        uint8_t rej[40]; int rn = 0;
        uint8_t pip[4] = { 0, 0, 0, 0 };
        for (int i = 0; i + 2 <= dn; ) {
            int t = d[i], l = d[i + 1];
            if (l < 2 || i + l > dn) break;
            if (t == 3 && l == 6) { for (int k = 0; k < 4; k++) pip[k] = d[i + 2 + k]; }
            else if (rn + l <= (int)sizeof(rej)) { for (int k = 0; k < l; k++) rej[rn + k] = d[i + k]; rn += l; }
            i += l;
        }
        if (rn) { put_cp(0x8021, 4, id, rej, rn); ipcp_peer_ok = 0; }
        else { put_cp(0x8021, 2, id, d, dn); for (int k = 0; k < 4; k++) peer_ip[k] = pip[k]; ipcp_peer_ok = 1; }
    } else if (code == 2) {
        if (id == ipcp_id) ipcp_our_ok = 1;
    } else if (code == 3) {                                /* Nak: the values the peer wants us to use */
        if (id == ipcp_id) {
            for (int i = 0; i + 2 <= dn; ) {
                int t = d[i], l = d[i + 1];
                if (l < 2 || i + l > dn) break;
                if (l == 6) {
                    if (t == 3) for (int k = 0; k < 4; k++) my_ip[k] = d[i + 2 + k];
                    if (t == 0x81) for (int k = 0; k < 4; k++) dns1[k] = d[i + 2 + k];
                    if (t == 0x83) for (int k = 0; k < 4; k++) dns2[k] = d[i + 2 + k];
                }
                i += l;
            }
            ipcp_our_ok = 0;
            send_ipcp_req();
        }
    } else if (code == 4) {                                /* Reject: it does not hand out DNS servers */
        if (id == ipcp_id) {
            for (int i = 0; i + 2 <= dn; ) {
                int t = d[i], l = d[i + 1];
                if (l < 2) break;
                if (t == 0x81) want_dns1 = 0;
                if (t == 0x83) want_dns2 = 0;
                i += l;
            }
            send_ipcp_req();
        }
    } else if (code == 5) {
        put_cp(0x8021, 6, id, 0, 0);
        failr("the peer ended IPCP");
    }
    maybe_up();
}

static int fcs_ok(const uint8_t *b, int n)
{
    uint16_t f = 0xFFFF;
    for (int i = 0; i < n; i++) f = fcs_add(f, b[i]);
    return f == 0xF0B8;
}

/* one complete frame in rxb[0..n): returns the IP packet length (copied to ip) or 0 */
static int frame_in(int n, uint8_t *ip, int max)
{
    if (n < 4 || !fcs_ok(rxb, n)) { n_bad++; return 0; }
    n -= 2;
    int o = 0;
    if (rxb[0] == 0xFF && rxb[1] == 0x03) o = 2;
    if (n - o < 1) return 0;
    int proto;
    if (rxb[o] & 1) { proto = rxb[o]; o += 1; }           /* protocol field compression (we asked for none, but be liberal) */
    else { if (n - o < 2) return 0; proto = (rxb[o] << 8) | rxb[o + 1]; o += 2; }
    int len = n - o;
    n_rx++;
    if (proto == 0x0021) {
        if (phase != PPP_UP || len < 20 || len > max) return 0;
        for (int i = 0; i < len; i++) ip[i] = rxb[o + i];
        return len;
    }
    if (len < 4) return 0;
    if (proto == 0xC021) lcp_rx(rxb + o, len);
    else if (proto == 0xC023) pap_rx(rxb + o, len);
    else if (proto == 0x8021) ipcp_rx(rxb + o, len);
    else if (proto != 0x80FD && phase >= PPP_IPCP) {       /* unknown protocol: Protocol-Reject (not for the peer's rejects) */
        uint8_t b[40]; int m = len < 36 ? len : 36;
        b[0] = (uint8_t)(proto >> 8); b[1] = (uint8_t)proto;
        for (int i = 0; i < m; i++) b[2 + i] = rxb[o + i];
        put_cp(0xC021, 8, 1, b, m + 2);
    }
    return 0;
}

static void timers(void)
{
    uint64_t t = ppp_hw_us();
    if (phase == PPP_DEAD) return;
    if (phase == PPP_LCP || phase == PPP_AUTH || phase == PPP_IPCP) {
        if (t >= next_try) {
            if (++tries > 10) { failr("no answer from the peer after 10 tries"); return; }
            next_try = t + 3000000;
            if (phase == PPP_LCP) send_lcp_req();
            else if (phase == PPP_AUTH) send_pap();
            else send_ipcp_req();
        }
    } else if (phase == PPP_UP) {
        if (t >= next_echo) {
            uint8_t m[4] = { 0, 0, 0, 0 };
            if (++echo_missed > 3) { failr("no echo reply (link dead)"); return; }     /* 3 echoes of ours with no sign of life */
            next_echo = t + 10000000;
            lcp_id++;
            put_cp(0xC021, 9, lcp_id, m, 4);
        }
    }
}

/* ---------------- API ---------------- */

void ppp_open(const char *u, const char *p)
{
    int i;
    for (i = 0; u && u[i] && i < (int)sizeof(user) - 1; i++) user[i] = u[i];
    user[i] = 0;
    for (i = 0; p && p[i] && i < (int)sizeof(pass) - 1; i++) pass[i] = p[i];
    pass[i] = 0;
    for (i = 0; i < 4; i++) my_ip[i] = peer_ip[i] = dns1[i] = dns2[i] = 0;
    want_dns1 = want_dns2 = 1;
    lcp_our_ok = lcp_peer_ok = ipcp_our_ok = ipcp_peer_ok = peer_pap = pap_ok = 0;
    rxn = rx_esc = rx_in = 0; failed = 0; tries = 0; echo_missed = 0;
    phase = PPP_LCP;
    send_lcp_req();
    next_try = ppp_hw_us() + 3000000;
    last_rx = ppp_hw_us();
}

void ppp_close(void)
{
    if (phase == PPP_UP || phase == PPP_IPCP || phase == PPP_AUTH || phase == PPP_LCP) put_cp(0xC021, 5, ++lcp_id, 0, 0);
    phase = PPP_DEAD;
}

int ppp_state(void) { return phase; }
int ppp_up(void) { return phase == PPP_UP; }
const char *ppp_fail_reason(void) { return fail_why; }
int ppp_take_failed(void) { int f = failed; failed = 0; return f; }

/* ip, peer, dns1, dns2 as 16 bytes */
int ppp_addr(uint8_t out[16])
{
    for (int i = 0; i < 4; i++) { out[i] = my_ip[i]; out[4 + i] = peer_ip[i]; out[8 + i] = dns1[i]; out[12 + i] = dns2[i]; }
    return phase == PPP_UP;
}

void ppp_stats(uint32_t s[3]) { s[0] = n_rx; s[1] = n_tx; s[2] = n_bad; }

int ppp_send(const uint8_t *ip, int len)
{
    if (phase != PPP_UP || len < 20 || len > MAXF - 8) return -1;
    put_frame(0x0021, ip, len);
    return 0;
}

/* run the line: read what the modem sent, answer the control packets, return one IP packet (0 = none) */
int ppp_recv(uint8_t *ip, int max)
{
    if (phase == PPP_DEAD) return 0;
    for (int k = 0; k < 4096; k++) {
        int c = ppp_hw_read();
        if (c < 0) break;
        last_rx = ppp_hw_us();
        if (c == 0x7E) {
            int n = rxn;
            rxn = 0; rx_esc = 0;
            if (rx_in && n > 0) {
                int r = frame_in(n, ip, max);
                rx_in = 1;
                if (r > 0) return r;
            }
            rx_in = 1;
            continue;
        }
        if (!rx_in) continue;
        if (c == 0x7D) { rx_esc = 1; continue; }
        if (rx_esc) { c ^= 0x20; rx_esc = 0; }
        if (rxn < MAXF) rxb[rxn++] = (uint8_t)c; else { rxn = 0; rx_in = 0; }
    }
    timers();
    return 0;
}
