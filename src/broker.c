/*
 * broker.c - a small built-in MQTT 3.1.1 broker (v0.179), so a few devices (Home Assistant, other boards, phones) can talk
 * to the board without installing a broker anywhere else.
 *
 * Supported: CONNECT (user name + password, last will, clean session only), PUBLISH QoS 0 and 1 (QoS 1 is acknowledged and
 * delivered as QoS 0), retained messages, SUBSCRIBE with + and # wildcards (granted QoS 0), UNSUBSCRIBE, PINGREQ, DISCONNECT,
 * keep-alive. QoS 2 is accepted (PUBREC / PUBCOMP, delivered as QoS 0). Not supported: persistent sessions, MQTT 5, TLS, packets over 2 KB (skipped),
 * retained payloads over 640 bytes (delivered, not kept).
 * /BROKER.TXT: state on|off / port 1883 / auth on|off / user <name> <password> (max 4).
 * Login is separate from the broker switch: 'broker auth on' needs a user name + password in every CONNECT; the board's own
 * MQTT client ('mqtt broker local') talks to the broker inside the kernel and needs no login.
 * Everything runs on core 1 (lwIP callbacks, broker_poll from ip_poll); the shell (core 0) takes the io lock.
 */
#ifndef BROKER_HOST_TEST
#include "kernel.h"
#include "sd.h"
#include "lwip/tcp.h"
#endif

#define NC       8
#define NSUB     8
#define FLEN     64
#define RXMAX    2048
#define NRET     48
#define RT_TOPIC 96
#define RT_DATA  640
#define NUSER    4

struct cl {
    struct tcp_pcb *pcb;
    int used, connected, clean_close, keep;
    u64 last_rx, opened;
    char id[24];
    char ip[16];
    char sub[NSUB][FLEN];
    int nsub;
    u32 rnew;                         /* filters whose retained messages still have to be sent */
    int rp;                           /* next retained slot to look at, -1 = none */
    int will_on, will_retain;
    char will_t[RT_TOPIC];
    u8 will_p[128];
    int will_n;
    u8 rx[RXMAX];
    int rxn;
    u32 skip;
};
static struct cl C[NC];

static struct { int used; char t[RT_TOPIC]; u8 p[RT_DATA]; int n; } R[NRET];

static int en, auth, port = 1883, loaded;
static struct { char name[24], pass[40]; } U[NUSER];
static struct tcp_pcb *lpcb;
static u32 n_in, n_out, n_conn, n_bad, n_big;
static u32 fails; static u64 fail_t;
static int cfg_dirty;
static u64 save_at;
static const char *last_prob = "";
static int dbg_on;                                  /* `broker debug on`: every packet to the console */
#define DBG(...) do { if (dbg_on) { con_color(COL_YELLOW); kprintf("[BROKER] "); kprintf(__VA_ARGS__); kprintf("\n"); con_color(COL_DEFAULT); } } while (0)
static u8 tx[RXMAX + 160];

/* ---- hooks into mqtt.c (the board's own client) ---- */
int  mqtt_is_local(void);
void mqtt_local_in(const char *t, int tl, const char *p, int pl);

/* ---------------- topics ---------------- */

static int tmatch(const char *f, const char *t)
{
    if (t[0] == '$' && (f[0] == '+' || f[0] == '#')) return 0;
    for (;;) {
        if (*f == '#') return 1;
        if (!*t && f[0] == '/' && f[1] == '#' && !f[2]) return 1;      /* a/# also matches a */
        if (*f == '+') {
            while (*t && *t != '/') t++;
            f++;
            if (*f == '/' && *t == '/') { f++; t++; continue; }
            return *f == 0 && *t == 0;
        }
        if (*f != *t) return 0;
        if (!*f) return 1;
        f++; t++;
    }
}

static int slen(const char *s) { int n = 0; while (s[n]) n++; return n; }

/* ---------------- sending ---------------- */

static int cwrite(struct cl *c, const u8 *d, int n)
{
    if (!c->pcb || n > (int)tcp_sndbuf(c->pcb) || tcp_sndqueuelen(c->pcb) >= TCP_SND_QUEUELEN - 2) return -1;
    if (tcp_write(c->pcb, d, (u16)n, TCP_WRITE_FLAG_COPY) != ERR_OK) return -1;
    tcp_output(c->pcb);
    return 0;
}

/* PUBLISH to one client; 0 = sent */
static int send_pub(struct cl *c, const char *t, const u8 *p, int pn, int retain)
{
    int tl = slen(t), rem = 2 + tl + pn, k = 0;
    if (rem > RXMAX + 100) return -1;
    tx[k++] = (u8)(0x30 | (retain ? 1 : 0));
    int r = rem;
    do { u8 d = (u8)(r % 128); r /= 128; if (r) d |= 0x80; tx[k++] = d; } while (r);
    tx[k++] = (u8)(tl >> 8); tx[k++] = (u8)tl;
    for (int i = 0; i < tl; i++) tx[k++] = (u8)t[i];
    for (int i = 0; i < pn; i++) tx[k++] = p[i];
    if (cwrite(c, tx, k)) return -1;
    n_out++;
    return 0;
}

static int cl_matches(const struct cl *c, const char *t)
{
    for (int i = 0; i < c->nsub; i++) if (tmatch(c->sub[i], t)) return 1;
    return 0;
}

/* a message from a client (from >= 0) or from the board itself (from < 0) */
static void route(int from, const char *t, const u8 *p, int pn, int retain)
{
    n_in++;
    if (retain) {
        int slot = -1, freeslot = -1;
        for (int i = 0; i < NRET; i++) {
            if (R[i].used && !strcmp(R[i].t, t)) { slot = i; break; }
            if (!R[i].used && freeslot < 0) freeslot = i;
        }
        if (pn == 0) { if (slot >= 0) R[slot].used = 0; }
        else if (pn <= RT_DATA && slen(t) < RT_TOPIC) {
            if (slot < 0) slot = freeslot;
            if (slot >= 0) {
                R[slot].used = 1;
                for (int i = 0; i <= slen(t); i++) R[slot].t[i] = t[i];
                for (int i = 0; i < pn; i++) R[slot].p[i] = p[i];
                R[slot].n = pn;
            } else last_prob = "retained table full";
        }
    }
    /* 0.183: "<base>/status" = offline (a board's last will or its own message) - the other retained values under
     * "<base>/" (modem, gps, gpio, ...) are stale now and would show a switched-off board as alive: forget them */
    if (retain && pn == 7 && !memcmp_n(p, "offline", 7)) {
        int tl = slen(t);
        if (tl > 7 && !strcmp(t + tl - 7, "/status")) {
            for (int i = 0; i < NRET; i++)
                if (R[i].used && !strncmp(R[i].t, t, (u32)(tl - 6)) && strcmp(R[i].t, t)) R[i].used = 0;
        }
    }
    int sent = 0;
    for (int i = 0; i < NC; i++) {
        struct cl *c = &C[i];
        if (!c->used || !c->connected || !cl_matches(c, t)) continue;
        sent++;
        send_pub(c, t, p, pn, 0);                         /* QoS 0: dropped when the client is slow */
    }
    DBG("publish \"%s\" %d bytes retain %d -> %d subscriber(s)", t, pn, retain, sent);
    if (from >= 0 && mqtt_is_local()) mqtt_local_in(t, slen(t), (const char *)p, pn);   /* the board's own set/ and cmd/ */
}

/* from mqtt.c: a message the board itself publishes */
void broker_inject(const char *t, const char *p, int pn, int retain)
{
    if (!en) return;
    route(-1, t, (const u8 *)p, pn, retain);
}

/* ---------------- clients ---------------- */

static void say(const char *fmt, const char *a, const char *b)
{
    con_color(COL_CYAN);
    kprintf("\n[BROKER] ");
    kprintf(fmt, a, b);
    kprintf("\n");
    con_color(COL_DEFAULT);
}

static void cl_free(struct cl *c, int abort)
{
    if (c->pcb) {
        tcp_arg(c->pcb, 0); tcp_recv(c->pcb, 0); tcp_err(c->pcb, 0); tcp_sent(c->pcb, 0);
        if (abort) tcp_abort(c->pcb); else if (tcp_close(c->pcb) != ERR_OK) tcp_abort(c->pcb);
        c->pcb = 0;
    }
    int idx = (int)(c - C);
    if (c->used && c->connected && c->will_on && !c->clean_close) {      /* last will */
        int wt = c->will_retain;
        c->used = 0;                                                      /* do not send it back to the dying client */
        route(idx, c->will_t, c->will_p, c->will_n, wt);
    }
    if (c->connected) say("%s disconnected", c->id[0] ? c->id : "client", "");
    c->used = 0; c->connected = 0; c->nsub = 0; c->rxn = 0; c->skip = 0; c->rp = -1;
}

static void cl_close(struct cl *c, int abort) { cl_free(c, abort); }

static int auth_ok(const char *u, const char *p)
{
    int ok = 0;
    for (int i = 0; i < NUSER; i++) {
        if (!U[i].name[0]) continue;
        int a = !strcmp(u, U[i].name), b = !strcmp(p, U[i].pass);   /* short names / passwords: no timing worries over a LAN */
        if (a && b) ok = 1;
    }
    return ok;
}

static void connack(struct cl *c, int rc)
{
    u8 b[4] = { 0x20, 2, 0, (u8)rc };
    cwrite(c, b, 4);
}

static u16 rd16(const u8 *p) { return (u16)(p[0] << 8 | p[1]); }

static void handle_connect(struct cl *c, const u8 *p, int len)
{
    int k = 0;
    if (len < 10) { cl_close(c, 1); return; }
    int pl = rd16(p);
    if (pl != 4 || p[2] != 'M' || p[3] != 'Q' || p[4] != 'T' || p[5] != 'T') { connack(c, 1); cl_close(c, 0); return; }
    if (p[6] != 4) { connack(c, 1); cl_close(c, 0); n_bad++; last_prob = "only MQTT 3.1.1 (version 4)"; return; }
    int flags = p[7], ka = rd16(p + 8);
    k = 10;
    if (k + 2 > len) { cl_close(c, 1); return; }
    int il = rd16(p + k); k += 2;
    if (k + il > len) { cl_close(c, 1); return; }
    for (int i = 0; i < il && i < 23; i++) c->id[i] = (char)p[k + i];
    c->id[il < 23 ? il : 23] = 0;
    k += il;
    if (!(flags & 2) && il == 0) { connack(c, 2); cl_close(c, 0); return; }
    c->will_on = 0;
    if (flags & 4) {
        if (k + 2 > len) { cl_close(c, 1); return; }
        int tl = rd16(p + k); k += 2;
        if (k + tl + 2 > len) { cl_close(c, 1); return; }
        int tcopy = tl < RT_TOPIC - 1 ? tl : RT_TOPIC - 1;
        for (int i = 0; i < tcopy; i++) c->will_t[i] = (char)p[k + i];
        c->will_t[tcopy] = 0;
        k += tl;
        int wl = rd16(p + k); k += 2;
        if (k + wl > len) { cl_close(c, 1); return; }
        c->will_n = wl < (int)sizeof(c->will_p) ? wl : (int)sizeof(c->will_p);
        for (int i = 0; i < c->will_n; i++) c->will_p[i] = p[k + i];
        k += wl;
        c->will_on = tl <= RT_TOPIC - 1 && wl <= (int)sizeof(c->will_p);
        c->will_retain = (flags >> 5) & 1;
    }
    char user[24] = "", pass[40] = "";
    int have_u = flags & 0x80, have_p = flags & 0x40;
    if (have_u) {
        if (k + 2 > len) { cl_close(c, 1); return; }
        int ul = rd16(p + k); k += 2;
        if (k + ul > len) { cl_close(c, 1); return; }
        for (int i = 0; i < ul && i < 23; i++) user[i] = (char)p[k + i];
        k += ul;
    }
    if (have_p) {
        if (k + 2 > len) { cl_close(c, 1); return; }
        int pl2 = rd16(p + k); k += 2;
        if (k + pl2 > len) { cl_close(c, 1); return; }
        for (int i = 0; i < pl2 && i < 39; i++) pass[i] = (char)p[k + i];
    }
    if (auth) {
        u64 now = timer_us();
        if (now - fail_t > 60000000ULL) fails = 0;
        if (fails >= 8) { connack(c, 5); cl_close(c, 0); last_prob = "too many wrong logins, waiting"; return; }
        if (!have_u || !auth_ok(user, pass)) {
            fails++; fail_t = now; n_bad++;
            last_prob = "wrong user name or password";
            say("login refused from %s", c->ip, "");
            connack(c, have_u ? 4 : 5);
            cl_close(c, 0);
            return;
        }
    }
    for (int i = 0; i < NC; i++) {                                         /* the same client id again: the old one goes */
        struct cl *o = &C[i];
        if (o != c && o->used && o->connected && c->id[0] && !strcmp(o->id, c->id)) { o->clean_close = 1; cl_close(o, 1); }
    }
    c->keep = ka;
    c->connected = 1;
    c->clean_close = 0;
    n_conn++;
    connack(c, 0);
    say("%s connected from %s", c->id[0] ? c->id : "(no id)", c->ip);
}

static void handle_publish(struct cl *c, u8 type, const u8 *p, int len)
{
    int qos = (type >> 1) & 3, retain = type & 1;
    if (len < 2) { cl_close(c, 1); return; }
    int tl = rd16(p), off = 2 + tl;
    if (off > len || tl <= 0 || tl >= RT_TOPIC) { cl_close(c, 1); return; }
    char t[RT_TOPIC];
    for (int i = 0; i < tl; i++) t[i] = (char)p[2 + i];
    t[tl] = 0;
    int id = 0;
    if (qos >= 1) { if (off + 2 > len) { cl_close(c, 1); return; } id = rd16(p + off); off += 2; }
    for (int i = 0; i < tl; i++) if (t[i] == '+' || t[i] == '#') return;
    route((int)(c - C), t, p + off, len - off, retain);
    /* QoS 2: delivered at once (as QoS 0), PUBREC now, PUBCOMP when the PUBREL comes */
    if (qos >= 1) { u8 b[4] = { (u8)(qos == 2 ? 0x50 : 0x40), 2, (u8)(id >> 8), (u8)id }; cwrite(c, b, 4); }
}

static void handle_subscribe(struct cl *c, const u8 *p, int len)
{
    if (len < 5) { cl_close(c, 1); return; }
    int id = rd16(p), k = 2;
    u8 ack[40];
    ack[0] = 0x90; ack[1] = 0; ack[2] = (u8)(id >> 8); ack[3] = (u8)id;
    int an = 4;
    while (k + 3 <= len && an < (int)sizeof(ack)) {
        int fl = rd16(p + k); k += 2;
        if (k + fl + 1 > len) break;
        char f[FLEN];
        int ok = fl > 0 && fl < FLEN;
        if (ok) { for (int i = 0; i < fl; i++) f[i] = (char)p[k + i]; f[fl] = 0; }
        DBG("subscribe \"%s\" (asked QoS %d)", ok ? f : "?", p[k + fl]);
        k += fl + 1;                                      /* + the requested QoS */
        int idx = -1;
        if (ok) {
            for (int i = 0; i < c->nsub; i++) if (!strcmp(c->sub[i], f)) idx = i;
            if (idx < 0 && c->nsub < NSUB) { idx = c->nsub++; for (int i = 0; i <= fl; i++) c->sub[idx][i] = f[i]; }
        }
        if (idx < 0) ack[an++] = 0x80;
        else { ack[an++] = 0; c->rnew |= 1u << idx; c->rp = 0; }
    }
    ack[1] = (u8)(an - 2);
    cwrite(c, ack, an);
}

static void handle_unsubscribe(struct cl *c, const u8 *p, int len)
{
    if (len < 2) { cl_close(c, 1); return; }
    int id = rd16(p), k = 2;
    while (k + 2 <= len) {
        int fl = rd16(p + k); k += 2;
        if (k + fl > len) break;
        for (int i = 0; i < c->nsub; i++)
            if ((int)slen(c->sub[i]) == fl && !memcmp_n(c->sub[i], (const char *)p + k, (size_t)fl)) {
                for (int j = i; j < c->nsub - 1; j++) { for (int q = 0; q < FLEN; q++) c->sub[j][q] = c->sub[j + 1][q]; }
                c->nsub--;
                c->rnew = 0;                              /* indexes moved: no half-done retained delivery */
                break;
            }
        k += fl;
    }
    u8 b[4] = { 0xB0, 2, (u8)(id >> 8), (u8)id };
    cwrite(c, b, 4);
}

static void handle(struct cl *c, const u8 *p, int len, u8 type)
{
    int t = type >> 4;
    DBG("packet type %d flags %d length %d", t, type & 15, len);
    if (!c->connected && t != 1) { cl_close(c, 1); return; }
    switch (t) {
    case 1: if (c->connected) { cl_close(c, 1); return; } handle_connect(c, p, len); break;
    case 3: handle_publish(c, type, p, len); break;
    case 8: handle_subscribe(c, p, len); break;
    case 10: handle_unsubscribe(c, p, len); break;
    case 12: { u8 b[2] = { 0xD0, 0 }; cwrite(c, b, 2); break; }
    case 14: c->clean_close = 1; c->will_on = 0; cl_close(c, 0); break;
    case 6: if (len >= 2) { u8 b[4] = { 0x70, 2, p[0], p[1] }; cwrite(c, b, 4); } break;   /* PUBREL -> PUBCOMP */
    case 4: break;                                      /* PUBACK of something we never sent QoS 1 */
    default: break;                                     /* PUBREL / PUBREC ...: ignored */
    }
}

/* bytes from the socket: whole packets out of the buffer, too big ones skipped */
static void feed(struct cl *c, const u8 *d, int n)
{
    while (n > 0 && c->used) {
        if (c->skip) {
            u32 s = c->skip < (u32)n ? c->skip : (u32)n;
            c->skip -= s; d += s; n -= (int)s;
            continue;
        }
        int room = RXMAX - c->rxn, m = n < room ? n : room;
        for (int i = 0; i < m; i++) c->rx[c->rxn + i] = d[i];
        c->rxn += m; d += m; n -= m;
        for (;;) {
            if (c->rxn < 2) break;
            u32 len = 0, mul = 1; int k = 1, more = 1;
            while (k < c->rxn && k < 5) { len += (u32)(c->rx[k] & 0x7F) * mul; mul *= 128; if (!(c->rx[k++] & 0x80)) { more = 0; break; } }
            if (more) { if (k >= 5) { cl_close(c, 1); return; } break; }
            u32 total = (u32)k + len;
            if (total > RXMAX) {
                if ((c->rx[0] >> 4) == 1) { cl_close(c, 1); return; }
                n_big++; last_prob = "a packet over 2 KB was skipped";
                c->skip = total - (u32)c->rxn;
                c->rxn = 0;
                break;
            }
            if (c->rxn < (int)total) break;
            u8 type = c->rx[0];
            handle(c, c->rx + k, (int)len, type);
            if (!c->used) return;
            for (int i = 0; i < c->rxn - (int)total; i++) c->rx[i] = c->rx[(int)total + i];
            c->rxn -= (int)total;
        }
    }
}

static err_t b_recv(void *arg, struct tcp_pcb *tp, struct pbuf *pb, err_t err)
{
    struct cl *c = arg;
    (void)err;
    if (!c || !c->used) { if (pb) pbuf_free(pb); return ERR_OK; }
    if (!pb) { DBG("client closed the connection"); cl_free(c, 0); return ERR_OK; }                    /* the client closed */
    c->last_rx = timer_us();
    int n = pb->tot_len;
    if (dbg_on) { u8 h[8]; int hm = n < 8 ? n : 8; pbuf_copy_partial(pb, h, (u16)hm, 0); DBG("rx %d bytes: %x %x %x %x %x %x %x %x", n, hm > 0 ? h[0] : 0, hm > 1 ? h[1] : 0, hm > 2 ? h[2] : 0, hm > 3 ? h[3] : 0, hm > 4 ? h[4] : 0, hm > 5 ? h[5] : 0, hm > 6 ? h[6] : 0, hm > 7 ? h[7] : 0); }
    u8 tmp[256];
    for (int off = 0; off < n; ) {
        int m = n - off < (int)sizeof(tmp) ? n - off : (int)sizeof(tmp);
        pbuf_copy_partial(pb, tmp, (u16)m, (u16)off);
        off += m;
        feed(c, tmp, m);
        if (!c->used) break;
    }
    tcp_recved(tp, (u16)n);
    pbuf_free(pb);
    return c->used ? ERR_OK : ERR_ABRT;
}

static void b_err(void *arg, err_t err)
{
    struct cl *c = arg;
    (void)err;
    if (c && c->used) { c->pcb = 0; cl_free(c, 0); }                 /* lwIP freed the pcb */
}

static err_t b_accept(void *arg, struct tcp_pcb *np, err_t err)
{
    (void)arg;
    if (err != ERR_OK || !np) return ERR_VAL;
    struct cl *c = 0;
    for (int i = 0; i < NC; i++) if (!C[i].used) { c = &C[i]; break; }
    if (!c) {                                                       /* full: the oldest client that never logged in goes */
        for (int i = 0; i < NC; i++) if (!C[i].connected && (!c || C[i].opened < c->opened)) c = &C[i];
        if (c) cl_close(c, 1); else { last_prob = "all 8 client slots are in use"; tcp_abort(np); return ERR_ABRT; }
    }
    memset(c, 0, sizeof(*c));
    c->used = 1; c->pcb = np; c->rp = -1;
    c->opened = c->last_rx = timer_us();
    ip4addr_ntoa_r(ip_2_ip4(&np->remote_ip), c->ip, sizeof(c->ip));
    tcp_arg(np, c);
    tcp_recv(np, b_recv);
    tcp_err(np, b_err);
    tcp_nagle_disable(np);
    return ERR_OK;
}

/* retained messages for new subscriptions, as the send buffer allows; keep-alive; saving */
void broker_poll(int have_ip)
{
    u64 now = timer_us();
    if (!loaded) return;
    if (en && have_ip && !lpcb) {
        struct tcp_pcb *p = tcp_new();
        if (p && tcp_bind(p, IP_ADDR_ANY, (u16)port) == ERR_OK && (lpcb = tcp_listen(p))) tcp_accept(lpcb, b_accept);
        else { if (p) tcp_close(p); lpcb = 0; last_prob = "cannot listen on the port"; }
    }
    if ((!en || !have_ip) && lpcb) { tcp_close(lpcb); lpcb = 0; }
    if (!en) { for (int i = 0; i < NC; i++) if (C[i].used) cl_close(&C[i], 0); }
    for (int i = 0; i < NC; i++) {
        struct cl *c = &C[i];
        if (!c->used) continue;
        if (!c->connected && now - c->opened > 10000000ULL) { cl_close(c, 1); continue; }
        if (c->connected && c->keep > 0 && now - c->last_rx > (u64)c->keep * 1500000ULL) { say("%s: keep-alive timeout", c->id, ""); cl_close(c, 1); continue; }
        while (c->rp >= 0 && c->rnew) {
            if (c->rp >= NRET) { c->rp = -1; c->rnew = 0; break; }
            int s = c->rp;
            if (R[s].used) {
                int hit = 0;
                for (int f = 0; f < c->nsub; f++) if ((c->rnew >> f & 1) && tmatch(c->sub[f], R[s].t)) hit = 1;
                if (hit && send_pub(c, R[s].t, R[s].p, R[s].n, 1)) break;      /* no room now: again next poll */
            }
            c->rp++;
        }
    }
}

int broker_on(void) { return en; }

/* ---------------- configuration ---------------- */

static void save(void)
{
    static char b[640];
    int n = 0;
    cfg_dirty = 0;
    #define PS(s) do { for (const char *q = (s); *q && n < (int)sizeof(b) - 2; q++) b[n++] = *q; } while (0)
    PS(en ? "state on\r\n" : "state off\r\n");
    PS(auth ? "auth on\r\n" : "auth off\r\n");
    { char t[12]; int k = 0, v = port; do { t[k++] = (char)('0' + v % 10); v /= 10; } while (v); PS("port "); while (k) b[n++] = t[--k]; PS("\r\n"); }
    for (int i = 0; i < NUSER; i++) if (U[i].name[0]) { PS("user "); PS(U[i].name); PS(" "); PS(U[i].pass); PS("\r\n"); }
    if (fat_mounted()) fat_write_file("/BROKER.TXT", b, (u32)n);
}

void broker_boot(void)
{
    static char b[640];
    struct fat_file f;
    loaded = 1;
    if (!fat_mounted() || fat_open("/BROKER.TXT", &f) || f.is_dir) return;
    int n = fat_read(&f, b, sizeof(b) - 1);
    if (n <= 0) return;
    b[n] = 0;
    for (char *p = b; *p; ) {
        char *e = p;
        while (*e && *e != '\n') e++;
        char *nx = *e ? e + 1 : e;
        *e = 0;
        if (e > p && e[-1] == '\r') e[-1] = 0;
        if (!strncmp(p, "state ", 6)) en = !strncmp(p + 6, "on", 2);
        else if (!strncmp(p, "auth ", 5)) auth = !strncmp(p + 5, "on", 2);
        else if (!strncmp(p, "port ", 5)) { int v = 0; for (const char *q = p + 5; *q >= '0' && *q <= '9'; q++) v = v * 10 + (*q - '0'); if (v > 0 && v < 65536) port = v; }
        else if (!strncmp(p, "user ", 5)) {
            char *nm = p + 5, *pw = nm;
            while (*pw && *pw != ' ') pw++;
            if (*pw) *pw++ = 0;
            for (int i = 0; i < NUSER; i++) if (!U[i].name[0] && *nm) {
                int j = 0; for (; nm[j] && j < 23; j++) U[i].name[j] = nm[j]; U[i].name[j] = 0;
                j = 0; for (; pw[j] && j < 39; j++) U[i].pass[j] = pw[j]; U[i].pass[j] = 0;
                break;
            }
        }
        p = nx;
    }
    for (int i = 0; i < NC; i++) C[i].rp = -1;
}

/* core 0 */
void broker_poll0(void)
{
    if (cfg_dirty && timer_us() >= save_at && !io_held()) save();
}

static int word_ok(const char *s)
{
    if (!*s) return 0;
    for (; *s; s++) if ((u8)*s <= 32 || (u8)*s >= 127) return 0;
    return 1;
}

int broker_info(char *o, int max)
{
    int c = 0, r = 0, n = 0;
    for (int i = 0; i < NC; i++) if (C[i].used && C[i].connected) c++;
    for (int i = 0; i < NRET; i++) if (R[i].used) r++;
    const char *s1 = en ? "port " : "off";
    for (; *s1 && n < max - 1; s1++) o[n++] = *s1;
    if (en) { char t[12]; int k = 0, v = port; do { t[k++] = (char)('0' + v % 10); v /= 10; } while (v); while (k) o[n++] = t[--k]; }
    const char *s2 = auth ? ", login on, " : ", no login, ";
    if (en) for (; *s2 && n < max - 1; s2++) o[n++] = *s2;
    if (en) { char t[12]; int k = 0, v = c; do { t[k++] = (char)('0' + v % 10); v /= 10; } while (v); while (k) o[n++] = t[--k]; }
    const char *s3 = " clients, ";
    if (en) for (; *s3 && n < max - 1; s3++) o[n++] = *s3;
    if (en) { char t[12]; int k = 0, v = r; do { t[k++] = (char)('0' + v % 10); v /= 10; } while (v); while (k) o[n++] = t[--k]; }
    const char *s4 = " retained";
    if (en) for (; *s4 && n < max - 1; s4++) o[n++] = *s4;
    o[n] = 0;
    return n;
}

void broker_cmd(int argc, char **argv)
{
    if (!loaded) broker_boot();
    int changed = 0;
    io_lock();
    if (argc > 1 && (!strcmp(argv[1], "on") || !strcmp(argv[1], "off"))) { en = argv[1][1] == 'n'; changed = 1; }
    else if (argc > 2 && !strcmp(argv[1], "auth") && (!strcmp(argv[2], "on") || !strcmp(argv[2], "off"))) {
        int on = argv[2][1] == 'n', have = 0;
        for (int i = 0; i < NUSER; i++) if (U[i].name[0]) have = 1;
        if (on && !have) { io_unlock(); kprintf("no user yet: 'broker user add <name> <password>' first\n"); return; }
        auth = on; changed = 1;
        if (!on) fails = 0;
    }
    else if (argc > 2 && !strcmp(argv[1], "port")) {
        int v = 0; for (const char *q = argv[2]; *q >= '0' && *q <= '9'; q++) v = v * 10 + (*q - '0');
        if (v < 1 || v > 65535) { io_unlock(); kprintf("port 1-65535\n"); return; }
        port = v; changed = 1;
        if (lpcb) { tcp_close(lpcb); lpcb = 0; }                   /* listens again on the new port */
    }
    else if (argc > 4 && !strcmp(argv[1], "user") && !strcmp(argv[2], "add")) {
        if (!word_ok(argv[3]) || !word_ok(argv[4]) || slen(argv[3]) > 23 || slen(argv[4]) > 39) { io_unlock(); kprintf("name up to 23, password up to 39 characters, no spaces\n"); return; }
        int slot = -1;
        for (int i = 0; i < NUSER; i++) { if (!strcmp(U[i].name, argv[3])) { slot = i; break; } if (!U[i].name[0] && slot < 0) slot = i; }
        if (slot < 0) { io_unlock(); kprintf("4 users at most ('broker user del <name>')\n"); return; }
        int j = 0; for (; argv[3][j]; j++) U[slot].name[j] = argv[3][j]; U[slot].name[j] = 0;
        j = 0; for (; argv[4][j]; j++) U[slot].pass[j] = argv[4][j]; U[slot].pass[j] = 0;
        changed = 1;
    }
    else if (argc > 3 && !strcmp(argv[1], "user") && !strcmp(argv[2], "del")) {
        int found = 0;
        for (int i = 0; i < NUSER; i++) if (!strcmp(U[i].name, argv[3])) { U[i].name[0] = 0; U[i].pass[0] = 0; found = 1; }
        int left = 0; for (int i = 0; i < NUSER; i++) if (U[i].name[0]) left = 1;
        if (!left) auth = 0;
        if (!found) { io_unlock(); kprintf("no such user\n"); return; }
        changed = 1;
    }
    else if (argc > 1 && !strcmp(argv[1], "debug")) { dbg_on = argc < 3 || !strcmp(argv[2], "on"); kprintf("broker debug %s\n", dbg_on ? "on" : "off"); }
    else if (argc > 2 && !strcmp(argv[1], "retained") && !strcmp(argv[2], "clear")) { for (int i = 0; i < NRET; i++) R[i].used = 0; }
    else if (argc > 2 && !strcmp(argv[1], "kick")) { for (int i = 0; i < NC; i++) if (C[i].used && !strcmp(C[i].id, argv[2])) cl_close(&C[i], 1); }
    else if (argc > 1 && strcmp(argv[1], "status") && strcmp(argv[1], "clients")) {
        io_unlock();
        kprintf("broker                          status, clients\n"
                "broker on | off                 the built-in MQTT broker (port 1883)\n"
                "broker port <n>\n"
                "broker auth on | off            user name + password for connecting (separate switch)\n"
                "broker user add <name> <pass>   up to 4 users; broker user del <name>\n"
                "broker retained clear           forget the retained messages; broker kick <client id>\n"
                "mqtt broker local               the board's own MQTT client talks to this broker (no server needed)\n");
        return;
    }
    if (changed) { cfg_dirty = 1; save_at = timer_us() + 1000000; }
    int nc = 0, nr = 0;
    for (int i = 0; i < NC; i++) if (C[i].used && C[i].connected) nc++;
    for (int i = 0; i < NRET; i++) if (R[i].used) nr++;
    kprintf("MQTT broker: %s, port %d, login %s (%d user%s), %d client%s, %d retained, %u in / %u out%s%s\n",
            en ? (lpcb ? "listening" : "on (waiting for the network)") : "off", port, auth ? "REQUIRED" : "off",
            (U[0].name[0] != 0) + (U[1].name[0] != 0) + (U[2].name[0] != 0) + (U[3].name[0] != 0),
            ((U[0].name[0] != 0) + (U[1].name[0] != 0) + (U[2].name[0] != 0) + (U[3].name[0] != 0)) == 1 ? "" : "s",
            nc, nc == 1 ? "" : "s", nr, n_in, n_out, last_prob[0] ? ", last problem: " : "", last_prob);
    for (int i = 0; i < NC; i++) if (C[i].used && C[i].connected) {
        kprintf("  %-22s %-15s %d filter%s, keep-alive %d s\n", C[i].id[0] ? C[i].id : "(no id)", C[i].ip, C[i].nsub, C[i].nsub == 1 ? "" : "s", C[i].keep);
        for (int j = 0; j < C[i].nsub; j++) kprintf("      %s\n", C[i].sub[j]);
    }
    io_unlock();
}
