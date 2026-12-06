/* Host test of src/ppp.c against a fake PPP server (what a modem's ATD*99# data mode talks):
 *   cc -O1 -Wall -o /tmp/test_ppp tools/test_ppp.c src/ppp.c && /tmp/test_ppp */
#include <stdio.h>
#include <string.h>
#include <stdint.h>

int  ppp_state(void);  int ppp_up(void);  int ppp_take_failed(void);
int  ppp_addr(uint8_t out[16]);  int ppp_send(const uint8_t *ip, int len);  int ppp_recv(uint8_t *ip, int max);
void ppp_open(const char *u, const char *p);  void ppp_close(void);

static uint64_t now_us;
uint64_t ppp_hw_us(void) { return now_us; }
static uint8_t to_peer[8192]; static int tp_n;            /* what the board wrote */
static uint8_t to_board[8192]; static int tb_r, tb_w;     /* what the peer wrote */
int ppp_hw_read(void) { return tb_r < tb_w ? to_board[tb_r++] : -1; }
void ppp_hw_write(const uint8_t *b, int n) { memcpy(to_peer + tp_n, b, (size_t)n); tp_n += n; }

static int fails;
#define CHECK(c, m) do { if (!(c)) { printf("FAIL: %s\n", m); fails++; } else printf("ok:   %s\n", m); } while (0)

/* ---- the peer, written separately: table-less RFC 1662 FCS, own escaping ---- */
static uint16_t fcs16(const uint8_t *p, int n)
{
    uint16_t f = 0xFFFF;
    while (n--) { f ^= *p++; for (int i = 0; i < 8; i++) f = (f & 1) ? (f >> 1) ^ 0x8408 : f >> 1; }
    return (uint16_t)~f;
}
static void peer_send(uint16_t proto, const uint8_t *d, int n)
{
    uint8_t b[1700]; int m = 0;
    b[m++] = 0xFF; b[m++] = 3; b[m++] = (uint8_t)(proto >> 8); b[m++] = (uint8_t)proto;
    memcpy(b + m, d, (size_t)n); m += n;
    uint16_t f = fcs16(b, m); b[m++] = (uint8_t)f; b[m++] = (uint8_t)(f >> 8);
    to_board[tb_w++] = 0x7E;
    for (int i = 0; i < m; i++) {
        if (b[i] < 0x20 || b[i] == 0x7D || b[i] == 0x7E) { to_board[tb_w++] = 0x7D; to_board[tb_w++] = b[i] ^ 0x20; }
        else to_board[tb_w++] = b[i];
    }
    to_board[tb_w++] = 0x7E;
}
static void peer_cp(uint16_t proto, int code, int id, const uint8_t *d, int n)
{
    uint8_t b[300]; b[0] = (uint8_t)code; b[1] = (uint8_t)id; b[2] = (uint8_t)((n + 4) >> 8); b[3] = (uint8_t)(n + 4);
    memcpy(b + 4, d, (size_t)n); peer_send(proto, b, n + 4);
}

static int p_rejected, p_mute;
static int p_auth = 1;                    /* the peer asks for PAP */
static int p_lcp_acked, p_ipcp_acked, p_pap_seen, p_ipcp_rounds, p_echo_reply, p_ip_got, p_term;
static uint8_t last_ip[200]; static int last_ip_n;
static int rd;                            /* read position in to_peer */

static void peer_frame(const uint8_t *f, int n)
{
    if (n < 6 || fcs16(f, n - 2) != (uint16_t)(f[n - 2] | f[n - 1] << 8)) { printf("peer: bad FCS from the board\n"); fails++; return; }
    int proto = f[2] << 8 | f[3]; const uint8_t *d = f + 4; int dn = n - 6;
    if (proto == 0xC021 && dn >= 4) {
        int code = d[0], id = d[1];
        if (code == 1) {                                       /* the board's request: it must be empty (we asked nothing) */
            peer_cp(0xC021, 2, id, d + 4, dn - 4); p_lcp_acked = 1;
            /* now our own request, once */
        } else if (code == 2) { /* ack of ours */ }
        else if (code == 9) { p_echo_reply++; peer_cp(0xC021, 10, id, d + 4, dn - 4); }
        else if (code == 5) { peer_cp(0xC021, 6, id, 0, 0); p_term = 1; }
        else if (code == 4) { uint8_t o[] = { 1,4,5,0xDC, 5,6,0x12,0x34,0x56,0x78 }; p_rejected = d[4] == 7; peer_cp(0xC021, 1, id + 1, o, 10); }
    } else if (proto == 0xC023 && dn >= 4 && d[0] == 1) {
        int ul = d[4]; p_pap_seen = 1;
        int pl = d[5 + ul];
        printf("peer: PAP user '%.*s' password '%.*s'\n", ul, d + 5, pl, d + 6 + ul);
        peer_cp(0xC023, 2, d[1], (const uint8_t *)"\x02ok", 3);
    } else if (proto == 0x8021 && dn >= 4) {
        int code = d[0], id = d[1];
        if (code == 1) {                                       /* ip 0.0.0.0 + dns 0 -> Nak with real ones, then Ack */
            int has_dns = 0, ipz = 0;
            for (int i = 4; i + 2 <= dn; i += d[i + 1]) { if (d[i] == 0x81) has_dns = 1; if (d[i] == 3 && !(d[i+2]|d[i+3]|d[i+4]|d[i+5])) ipz = 1; }
            p_ipcp_rounds++;
            if (ipz) {
                static const uint8_t nak[] = { 3,6,10,64,1,5, 0x81,6,8,8,8,8, 0x83,6,8,8,4,4 };
                peer_cp(0x8021, 3, id, nak, has_dns ? 18 : 6);
            } else { peer_cp(0x8021, 2, id, d + 4, dn - 4); p_ipcp_acked = 1; }
        }
    } else if (proto == 0x0021) { memcpy(last_ip, d, (size_t)dn); last_ip_n = dn; p_ip_got++; }
}

static void peer_poll(void)
{
    if (p_mute) { rd = tp_n; return; }
    static uint8_t cur[1800]; static int cn, in;
    while (rd < tp_n) {
        uint8_t c = to_peer[rd++];
        if (c == 0x7E) { if (in && cn) peer_frame(cur, cn); cn = 0; in = 1; continue; }
        if (c == 0x7D) { c = to_peer[rd++] ^ 0x20; }
        cur[cn++] = c;
    }
}

static void peer_start(void)
{
    uint8_t o[] = { 1,4,5,0xDC,  5,6,0x12,0x34,0x56,0x78, 7,2, 8,2 };    /* MRU 1500, magic, PFC, ACFC (must be rejected) */
    uint8_t o2[] = { 1,4,5,0xDC,  3,4,0xC0,0x23,  5,6,0x12,0x34,0x56,0x78 };
    peer_cp(0xC021, 1, 7, p_auth ? o2 : o, p_auth ? (int)sizeof(o2) : (int)sizeof(o));
}

static void run(int ms)
{
    uint8_t ip[1600];
    for (int t = 0; t < ms; t += 10) {
        now_us += 10000;
        peer_poll();
        ppp_recv(ip, sizeof(ip));
        peer_poll();
    }
}

int main(void)
{
    uint8_t a[16], ip[1600];
    /* ---- with PAP ---- */
    ppp_open("user1", "secret");
    peer_start();
    run(300);
    CHECK(p_lcp_acked, "peer got our (empty) LCP request");
    CHECK(p_pap_seen, "PAP request sent after LCP (peer asked for it)");
    CHECK(ppp_state() == 3 || ppp_state() == 4, "reached IPCP");
    {   /* the peer also sends its own IPCP request (its address) */
        uint8_t o[] = { 3,6,10,64,0,1 };
        peer_cp(0x8021, 1, 3, o, 6);
    }
    run(500);
    CHECK(p_ipcp_rounds >= 2, "IPCP: Nak round done");
    CHECK(p_ipcp_acked, "peer acked our IPCP request");
    CHECK(ppp_up(), "link UP");
    ppp_addr(a);
    CHECK(!memcmp(a, "\x0a\x40\x01\x05", 4), "our IP 10.64.1.5");
    CHECK(!memcmp(a + 4, "\x0a\x40\x00\x01", 4), "peer IP 10.64.0.1");
    CHECK(!memcmp(a + 8, "\x08\x08\x08\x08", 4) && !memcmp(a + 12, "\x08\x08\x04\x04", 4), "DNS 8.8.8.8 / 8.8.4.4");
    /* IP both ways, with control characters in the data to test escaping */
    {
        uint8_t pk[60]; memset(pk, 0, sizeof(pk)); pk[0] = 0x45; pk[3] = 60; pk[9] = 1;
        for (int i = 20; i < 60; i++) pk[i] = (uint8_t)(i % 7 == 0 ? 0x7E : i % 5 == 0 ? 0x7D : i % 3 == 0 ? 0x11 : i);
        CHECK(ppp_send(pk, 60) == 0, "ppp_send");
        peer_poll();
        CHECK(p_ip_got == 1 && last_ip_n == 60 && !memcmp(last_ip, pk, 60), "peer received the packet intact (escaped bytes)");
        peer_send(0x0021, pk, 60);
        int n = ppp_recv(ip, sizeof(ip));
        CHECK(n == 60 && !memcmp(ip, pk, 60), "board received the peer's packet intact");
    }
    /* echo: the board sends one after 10 s, the peer answers */
    run(11000);
    CHECK(p_echo_reply >= 1, "board sent an LCP echo request");
    /* peer ends the call */
    {
        uint8_t m[1] = {0}; (void)m;
        peer_cp(0xC021, 5, 99, 0, 0);
        run(50);
        CHECK(ppp_state() == 0 && ppp_take_failed() == 1, "peer Terminate-Request -> link down, reported once");
    }
    /* ---- no auth, silent peer after open = gives up ---- */
    tp_n = rd = tb_r = tb_w = 0; p_lcp_acked = p_pap_seen = p_ipcp_acked = p_ipcp_rounds = 0; p_auth = 0;
    ppp_open("", "");
    peer_start();
    run(100);
    { uint8_t o[] = { 3,6,10,64,0,1 }; peer_cp(0x8021, 1, 3, o, 6); }
    run(500);
    CHECK(p_rejected, "PFC / ACFC rejected");
    CHECK(!p_pap_seen && ppp_up(), "no PAP when the peer does not ask: IPCP straight away, link up");
    /* the peer dies: no echo answers for >30 s */
    p_mute = 1;
    run(45000);
    CHECK(ppp_state() == 0 && ppp_take_failed() == 1, "dead peer detected through echo timeouts");
    /* ---- closing from our side ---- */
    p_mute = 0;
    ppp_open("", ""); peer_start(); run(100);
    tp_n = rd = 0; p_term = 0;
    ppp_close(); peer_poll();
    CHECK(p_term, "ppp_close sends Terminate-Request");
    printf(fails ? "\n%d FAILED\n" : "\nall OK\n", fails);
    (void)tb_r;
    return fails != 0;
}
