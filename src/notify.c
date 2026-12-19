/*
 * notify.c - messages to the owner's phone / mailbox (0.193): Telegram bot + e-mail sent DIRECTLY to the
 * recipient's mail server (the MX record of the address' domain), or through a relay with a login.
 *
 * Who calls it: alarm.c (alarm / armed / disarmed), doorbell.c (ring), `notify test`. notify_event() may be
 * called on ANY core (it only queues); everything that touches the network or the card runs on core 0 from
 * notify_poll() (console.c con_trygetc), one message at a time, up to 3 tries (30 s, 2 min apart).
 *
 *  Telegram: POST https://api.telegram.org/bot<token>/sendMessage {"chat_id":..,"text":..} (fetch_post_ex,
 *            certificate checked, `notify telegram insecure on` skips the check).
 *  E-mail:   DNS MX query over UDP to the DNS server in use (own packet - lwIP has no MX), preference order,
 *            an address without MX falls back to the domain itself (RFC 5321). SMTP: EHLO, STARTTLS when the
 *            server offers it (certificate NOT checked, like MTA to MTA), MAIL FROM, RCPT TO, DATA.
 *            Relay mode (`notify mail relay host[:port] [user pass]`): one connection, AUTH PLAIN only over TLS.
 *  Many providers refuse mail from a home address (port 25 blocked by the ISP, no reverse DNS / SPF): then use
 *  a relay. The error text of the server is printed.
 * Settings: /NOTIFY.TXT (the Telegram token and the relay password are kept in plain text, like the alarm code).
 */
#include "kernel.h"
#include "sd.h"

#define MAXCHAT 4
#define MAXTO   4
#define QN      8

static int loaded, on;
static int ev_alarm = 1, ev_arm, ev_disarm, ev_ring = 1, ev_other = 1;
static char tg_token[96], tg_url[96] = "https://api.telegram.org", tg_chat[MAXCHAT][24];
static int tg_n, tg_insecure;
static char m_from[64], m_to[MAXTO][64], m_helo[64], m_relay[64], m_user[48], m_pass[48];
static int m_to_n, m_port, m_tls = 1;                 /* m_port 0 = 25 (MX) / 587 (relay); m_tls 0 off, 1 when offered, 2 required */

static void scopy(char *d, const char *s, int max) { int i = 0; for (; s[i] && i < max - 1; i++) d[i] = s[i]; d[i] = 0; }
static int num(const char *s) { int v = 0; while (*s >= '0' && *s <= '9') v = v * 10 + (*s++ - '0'); return v; }
static int ieq(const char *a, const char *b) { for (; *a && *b; a++, b++) if ((*a | 32) != (*b | 32)) return 0; return *a == *b; }

/* ---------------- settings ---------------- */

static void save(void)
{
    static char b[1400]; int n = 0;
    #define PUT(s) do { const char *s_ = (s); while (*s_ && n < (int)sizeof(b) - 2) b[n++] = *s_++; } while (0)
    #define NUM(v) do { char t_[12]; int k_ = 0, v_ = (v); do t_[k_++] = (char)('0' + v_ % 10); while ((v_ /= 10)); while (k_) b[n++] = t_[--k_]; } while (0)
    #define FLAG(name, v) do { PUT("\nevent "); PUT(name); PUT((v) ? " on" : " off"); } while (0)
    PUT("state "); PUT(on ? "on" : "off");
    FLAG("alarm", ev_alarm); FLAG("arm", ev_arm); FLAG("disarm", ev_disarm); FLAG("ring", ev_ring); FLAG("other", ev_other);
    if (tg_token[0]) { PUT("\ntelegram_token "); PUT(tg_token); }
    for (int i = 0; i < tg_n; i++) { PUT("\ntelegram_chat "); PUT(tg_chat[i]); }
    if (strcmp(tg_url, "https://api.telegram.org")) { PUT("\ntelegram_url "); PUT(tg_url); }
    if (tg_insecure) PUT("\ntelegram_insecure on");
    if (m_from[0]) { PUT("\nmail_from "); PUT(m_from); }
    for (int i = 0; i < m_to_n; i++) { PUT("\nmail_to "); PUT(m_to[i]); }
    if (m_helo[0]) { PUT("\nmail_helo "); PUT(m_helo); }
    if (m_relay[0]) { PUT("\nmail_relay "); PUT(m_relay); }
    if (m_user[0]) { PUT("\nmail_user "); PUT(m_user); PUT("\nmail_pass "); PUT(m_pass); }
    if (m_port) { PUT("\nmail_port "); NUM(m_port); }
    PUT("\nmail_tls "); PUT(m_tls == 0 ? "off" : m_tls == 2 ? "require" : "auto");
    PUT("\n");
    #undef FLAG
    #undef NUM
    #undef PUT
    if (!fat_mounted() || fat_write_file("/NOTIFY.TXT", b, (u32)n)) kprintf("(not saved: no SD card or write error)\n");
}

void notify_boot(void)
{
    loaded = 1;
    static char b[1400];
    struct fat_file f;
    if (!fat_mounted() || fat_open("/NOTIFY.TXT", &f) || f.is_dir) return;
    int n = fat_read(&f, b, sizeof(b) - 1);
    if (n <= 0) return;
    b[n] = 0;
    for (char *l = b; *l; ) {
        char *e = l; while (*e && *e != '\n' && *e != '\r') e++;
        char sv = *e; *e = 0;
        char *v = l; while (*v && *v != ' ' && *v != '=') v++;
        if (*v) { *v++ = 0; while (*v == ' ' || *v == '=') v++; }
        if (!strcmp(l, "state")) on = !strcmp(v, "on");
        else if (!strcmp(l, "event")) {
            char *w = v; while (*w && *w != ' ') w++;
            int val = 0; if (*w) { *w++ = 0; val = !strcmp(w, "on"); }
            if (!strcmp(v, "alarm")) ev_alarm = val; else if (!strcmp(v, "arm")) ev_arm = val;
            else if (!strcmp(v, "disarm")) ev_disarm = val; else if (!strcmp(v, "ring")) ev_ring = val; else if (!strcmp(v, "other")) ev_other = val;
        }
        else if (!strcmp(l, "telegram_token")) scopy(tg_token, v, sizeof(tg_token));
        else if (!strcmp(l, "telegram_chat") && tg_n < MAXCHAT) scopy(tg_chat[tg_n++], v, sizeof(tg_chat[0]));
        else if (!strcmp(l, "telegram_url")) scopy(tg_url, v, sizeof(tg_url));
        else if (!strcmp(l, "telegram_insecure")) tg_insecure = !strcmp(v, "on");
        else if (!strcmp(l, "mail_from")) scopy(m_from, v, sizeof(m_from));
        else if (!strcmp(l, "mail_to") && m_to_n < MAXTO) scopy(m_to[m_to_n++], v, sizeof(m_to[0]));
        else if (!strcmp(l, "mail_helo")) scopy(m_helo, v, sizeof(m_helo));
        else if (!strcmp(l, "mail_relay")) scopy(m_relay, v, sizeof(m_relay));
        else if (!strcmp(l, "mail_user")) scopy(m_user, v, sizeof(m_user));
        else if (!strcmp(l, "mail_pass")) scopy(m_pass, v, sizeof(m_pass));
        else if (!strcmp(l, "mail_port")) m_port = num(v);
        else if (!strcmp(l, "mail_tls")) m_tls = !strcmp(v, "off") ? 0 : !strcmp(v, "require") ? 2 : 1;
        *e = sv;
        l = e; while (*l == '\n' || *l == '\r') l++;
    }
}

static int tg_ready(void) { return tg_token[0] && tg_n > 0; }
static int mail_ready(void) { return m_from[0] && m_to_n > 0; }

/* ---------------- the queue (any core pushes, core 0 sends) ---------------- */

struct job { int kind; char text[132]; u64 when; int tries, tg_ok, ml_ok; u64 next_at; };
static struct job q[QN];
static int qh, qn, qlock, busy;
static u32 sent_n, failed_n;
static char last_err[96], last_ok[40];

static void qlk(void)   { while (__atomic_test_and_set(&qlock, __ATOMIC_ACQUIRE)) ; }
static void qunlk(void) { __atomic_clear(&qlock, __ATOMIC_RELEASE); }

void notify_event(int kind, const char *text)
{
    if (!loaded || !on) return;
    if ((kind == 1 && !ev_alarm) || (kind == 2 && !ev_arm) || (kind == 3 && !ev_disarm) || (kind == 5 && !ev_ring) || (kind >= 6 && !ev_other)) return;
    if (!tg_ready() && !mail_ready()) return;
    qlk();
    if (qn == QN) { qh = (qh + 1) % QN; qn--; }              /* the oldest is dropped */
    struct job *j = &q[(qh + qn) % QN];
    j->kind = kind; scopy(j->text, text, sizeof(j->text)); j->when = clock_now();
    j->tries = 0; j->tg_ok = !tg_ready(); j->ml_ok = !mail_ready(); j->next_at = 0;
    qn++;
    qunlk();
}

/* "<board> HH:MM: text" - like the SMS */
static void compose(const struct job *j, char *m, int max)
{
    int n = 0;
    for (const char *p = net_name(); *p && n < 24; p++) m[n++] = *p;
    if (j->when) { char tb[32]; clock_format(tb, j->when, 0); m[n++] = ' '; for (int i = 11; i < 16 && tb[i]; i++) m[n++] = tb[i]; }
    m[n++] = ':'; m[n++] = ' ';
    for (const char *p = j->text; *p && n < max - 1; p++) m[n++] = *p;
    m[n] = 0;
}

/* ---------------- Telegram ---------------- */

static int tg_send(const char *chat, const char *text, char *err, int emax)
{
    static char url[256], body[512];
    static u8 buf[1536];
    int n = 0;
    #define A(s) do { const char *s_ = (s); while (*s_ && n < (int)sizeof(url) - 1) url[n++] = *s_++; } while (0)
    A(tg_url); A("/bot"); A(tg_token); A("/sendMessage");
    url[n] = 0;
    #undef A
    n = 0;
    #define B(c) do { if (n < (int)sizeof(body) - 3) body[n++] = (c); } while (0)
    for (const char *s = "{\"chat_id\":\""; *s; s++) B(*s);
    for (const char *s = chat; *s; s++) { if (*s == '"' || *s == '\\') B('\\'); B(*s); }
    for (const char *s = "\",\"text\":\""; *s; s++) B(*s);
    for (const char *s = text; *s; s++) {
        if (*s == '"' || *s == '\\') { B('\\'); B(*s); }
        else if (*s == '\n') { B('\\'); B('n'); }
        else if ((u8)*s >= 32 && (u8)*s < 127) B(*s);
    }
    B('"'); B('}');
    #undef B
    body[n] = 0;
    int st = 0;
    long r = fetch_post_ex(url, "Content-Type: application/json\r\n", body, n, buf, sizeof(buf) - 1, &st, 20, tg_insecure);
    if (r < 0) { scopy(err, fetch_err, emax); return -1; }
    buf[r] = 0;
    if (st == 200 && strstr((char *)buf, "\"ok\":true")) return 0;
    const char *d = strstr((char *)buf, "\"description\":\"");
    int k = 0;
    if (d) { d += 15; while (*d && *d != '"' && k < emax - 12) err[k++] = *d++; }
    else { err[k++] = 'H'; err[k++] = 'T'; err[k++] = 'T'; err[k++] = 'P'; err[k++] = ' '; err[k++] = (char)('0' + st / 100 % 10); err[k++] = (char)('0' + st / 10 % 10); err[k++] = (char)('0' + st % 10); }
    err[k] = 0;
    return st >= 400 && st < 500 ? -2 : -1;                  /* -2: the bot / chat is wrong, no use retrying */
}

/* ---------------- DNS: MX records ---------------- */

static int idle_n(void) { return con_break(); }

static int dns_name(const u8 *p, int len, int pos, char *out, int max)      /* reads a (compressed) name; returns the position after it in the record */
{
    int o = 0, end = -1, jumps = 0;
    while (pos < len) {
        int c = p[pos];
        if (c == 0) { pos++; break; }
        if ((c & 0xC0) == 0xC0) { if (pos + 1 >= len || ++jumps > 10) return -1; if (end < 0) end = pos + 2; pos = ((c & 0x3F) << 8) | p[pos + 1]; continue; }
        if (pos + 1 + c > len) return -1;
        if (o && o < max - 1) out[o++] = '.';
        for (int i = 0; i < c && o < max - 1; i++) out[o++] = (char)p[pos + 1 + i];
        pos += 1 + c;
    }
    out[o] = 0;
    return end >= 0 ? end : pos;
}

/* -1 = no network / no answer, -2 = the domain does not exist, -3 = it takes no mail (null MX); else the number of hosts (host 0 = best) */
static int mx_lookup(const char *domain, char hosts[][64], int maxh)
{
    char dns[24];
    if (!ip_dns_server(dns, sizeof(dns))) return -1;
    static u8 pk[300], rs[1200];
    int n = 12;
    u32 id = 0x5252 ^ (u32)timer_us();
    for (int i = 0; i < 12; i++) pk[i] = 0;
    pk[0] = (u8)(id >> 8); pk[1] = (u8)id; pk[2] = 0x01; pk[5] = 1;      /* recursion desired, 1 question */
    for (const char *d = domain; *d; ) {
        int ll = 0;
        const char *s = d; while (*d && *d != '.') { d++; ll++; }
        if (ll == 0 || ll > 63 || n + ll + 6 >= (int)sizeof(pk)) return -2;
        pk[n++] = (u8)ll; for (int i = 0; i < ll; i++) pk[n++] = (u8)s[i];
        if (*d == '.') d++;
    }
    pk[n++] = 0; pk[n++] = 0; pk[n++] = 15; pk[n++] = 0; pk[n++] = 1;
    int h = sock_udp_open(0, dns, 53, idle_n);
    if (h < 0) return -1;
    int len = -1;
    for (int attempt = 0; attempt < 2 && len < 0; attempt++) {
        sock_sendto(h, dns, 53, pk, n, idle_n);
        u64 end = timer_us() + 3000000;
        while (timer_us() < end) {
            char ip[24]; int port;
            int r = sock_read_from(h, rs, sizeof(rs), ip, &port);
            if (r >= 12 && rs[0] == pk[0] && rs[1] == pk[1]) { len = r; break; }
            if (idle_n()) { sock_close(h); return -1; }
            delay_us(1000);
        }
    }
    sock_close(h);
    if (len < 0) return -1;
    if ((rs[3] & 15) == 3) return -2;                        /* NXDOMAIN */
    int qd = (rs[4] << 8) | rs[5], an = (rs[6] << 8) | rs[7];
    int pos = 12; char tmp[64];
    for (int i = 0; i < qd; i++) { pos = dns_name(rs, len, pos, tmp, sizeof(tmp)); if (pos < 0) return -1; pos += 4; }
    int got = 0, pref[8], nul = 0;
    for (int i = 0; i < an && pos > 0 && pos + 10 <= len; i++) {
        pos = dns_name(rs, len, pos, tmp, sizeof(tmp));
        if (pos < 0 || pos + 10 > len) break;
        int type = (rs[pos] << 8) | rs[pos + 1], rl = (rs[pos + 8] << 8) | rs[pos + 9];
        int rd = pos + 10;
        if (type == 15 && rl >= 3 && rd + rl <= len && got < maxh && got < 8) {
            char nm[64];
            int p2 = (rs[rd] << 8) | rs[rd + 1];
            if (dns_name(rs, len, rd + 2, nm, sizeof(nm)) >= 0) {
                if (!nm[0]) nul = 1;
                else { int k = got; while (k > 0 && pref[k - 1] > p2) { pref[k] = pref[k - 1]; scopy(hosts[k], hosts[k - 1], 64); k--; } pref[k] = p2; scopy(hosts[k], nm, 64); got++; }
            }
        }
        pos = rd + rl;
    }
    if (!got && nul) return -3;
    if (!got) { scopy(hosts[0], domain, 64); return 1; }     /* no MX: the domain itself */
    return got;
}

/* ---------------- SMTP ---------------- */

static int sh = -1, stls;
static const char *cur_subject = "";
static char rbuf[1024], merr[120];
static u8 ib[600]; static int ib_n, ib_p;

static int s_fill(void)
{
    ib_n = ib_p = 0;
    if (stls) { int r = fetch_tls_read(ib, sizeof(ib)); if (r <= 0) return -1; ib_n = r; return r; }
    u64 end = timer_us() + 30000000;
    for (;;) {
        int r = sock_read(sh, ib, sizeof(ib));
        if (r > 0) { ib_n = r; return r; }
        if (r < 0) return -1;
        if (timer_us() > end || con_break()) return -1;
        delay_us(500);
    }
}
static int s_getc(void) { if (ib_p >= ib_n && s_fill() < 0) return -1; return ib[ib_p++]; }

/* a whole (maybe multi-line) reply into rbuf; returns the code, -1 on a closed line / timeout */
static int s_reply(void)
{
    int k = 0, code = -1;
    for (;;) {
        char l[200]; int n = 0, c;
        while ((c = s_getc()) >= 0 && c != '\n') if (c != '\r' && n < (int)sizeof(l) - 1) l[n++] = (char)c;
        if (c < 0) return -1;
        l[n] = 0;
        for (int i = 0; l[i] && k < (int)sizeof(rbuf) - 2; i++) rbuf[k++] = l[i];
        rbuf[k++] = '\n'; rbuf[k] = 0;
        if (n >= 3 && l[0] >= '0' && l[0] <= '9') code = (l[0] - '0') * 100 + (l[1] - '0') * 10 + (l[2] - '0');
        if (n < 4 || l[3] != '-') return code;
    }
}

static int s_send(const char *s)
{
    int len = (int)strlen(s);
    if (stls) {
        if (fetch_tls_write(s, len) == len) return 0;
        int e = fetch_tls_error(), k = 0;
        for (const char *t = "TLS failed, error "; *t; t++) merr[k++] = *t;
        if (e >= 100) merr[k++] = (char)('0' + e / 100 % 10);
        if (e >= 10) merr[k++] = (char)('0' + e / 10 % 10);
        merr[k++] = (char)('0' + e % 10); merr[k] = 0;
        return -1;
    }
    return sock_write(sh, s, len, idle_n) == len ? 0 : -1;
}

static void err_from_reply(const char *what, int code)
{
    int k = 0;
    for (const char *s = what; *s && k < 40; s++) merr[k++] = *s;
    merr[k++] = ':'; merr[k++] = ' ';
    if (code < 0) { for (const char *s = "no answer / connection closed"; *s; s++) merr[k++] = *s; }
    else for (const char *s = rbuf; *s && *s != '\n' && k < (int)sizeof(merr) - 1; s++) merr[k++] = *s;
    merr[k] = 0;
}

/* send one command, expect a reply of class `want` (2 or 3); 0 ok, -1 temporary, -2 permanent */
static int cmd(const char *line, int want, const char *what)
{
    if (s_send(line) || s_send("\r\n")) { if (!merr[0]) scopy(merr, "write failed", sizeof(merr)); return -1; }
    int c = s_reply();
    if (c / 100 == want) return 0;
    err_from_reply(what, c);
    return c >= 500 ? -2 : -1;
}

static int b64(const u8 *s, int n, char *d, int max)
{
    static const char t[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    int o = 0;
    for (int i = 0; i < n; i += 3) {
        u32 v = (u32)s[i] << 16 | (i + 1 < n ? (u32)s[i + 1] << 8 : 0) | (i + 2 < n ? s[i + 2] : 0);
        if (o + 4 >= max) break;
        d[o++] = t[v >> 18 & 63]; d[o++] = t[v >> 12 & 63]; d[o++] = i + 1 < n ? t[v >> 6 & 63] : '='; d[o++] = i + 2 < n ? t[v & 63] : '=';
    }
    d[o] = 0;
    return o;
}

/* "Sat, 19 Dec 2026 10:00:00 +0100" from the local ISO time */
static void mail_date(char *d, u64 t)
{
    static const char *mn[] = { "Jan", "Feb", "Mar", "Apr", "May", "Jun", "Jul", "Aug", "Sep", "Oct", "Nov", "Dec" };
    static const char *wd[] = { "Sun", "Mon", "Tue", "Wed", "Thu", "Fri", "Sat" };
    char iso[40];
    if (!t || !clock_format(iso, t, 1)) { d[0] = 0; return; }
    int y = num(iso), m = num(iso + 5), dd = num(iso + 8);
    static const int tt[] = { 0, 3, 2, 5, 0, 3, 5, 1, 4, 6, 2, 4 };
    int yy = m < 3 ? y - 1 : y;
    int w = (yy + yy / 4 - yy / 100 + yy / 400 + tt[(m - 1) % 12] + dd) % 7;
    int k = 0;
    for (const char *s = wd[w]; *s; s++) d[k++] = *s;
    d[k++] = ','; d[k++] = ' ';
    if (dd >= 10) d[k++] = (char)('0' + dd / 10);
    d[k++] = (char)('0' + dd % 10); d[k++] = ' ';
    for (const char *s = mn[(m - 1) % 12]; *s; s++) d[k++] = *s;
    d[k++] = ' ';
    for (int i = 0; i < 4; i++) d[k++] = iso[i];
    d[k++] = ' ';
    for (int i = 11; i < 19; i++) d[k++] = iso[i];
    d[k++] = ' ';
    for (int i = 19; i < 25 && iso[i]; i++) if (iso[i] != ':') d[k++] = iso[i];
    d[k] = 0;
}

static const char *helo_name(void)
{
    static char h[80];
    if (m_helo[0]) return m_helo;
    int k = 0; h[k++] = '[';
    for (const char *s = ip_address_str(); *s && k < 70; s++) h[k++] = *s;
    h[k++] = ']'; h[k] = 0;
    return h;
}

/* one session: the mail for `rcpt[0..nr)` to the server `host`:`port`. 0 ok, -1 temporary failure, -2 permanent (merr says why) */
static int smtp_session(const char *host, int port, const char *rcpt[], int nr, const char *text, u64 when, int verbose, int relay)
{
    merr[0] = 0;
    sh = sock_tcp_connect(host, port, idle_n);
    if (sh < 0) { scopy(merr, sh == -2 ? "name not found (DNS)" : "no connection (port blocked by the provider?)", sizeof(merr)); return -1; }
    stls = 0; ib_n = ib_p = 0;
    int res = -1, c;
    char l[160];
    fetch_set_timeout(30);
    c = s_reply();
    if (c / 100 != 2) { err_from_reply("greeting", c); res = c >= 500 ? -2 : -1; goto out; }
    if (verbose) kprintf("  %s\n", rbuf);
    #define EHLO() do { l[0] = 0; const char *p_ = "EHLO "; int k_ = 0; while (*p_) l[k_++] = *p_++; for (p_ = helo_name(); *p_ && k_ < 150; p_++) l[k_++] = *p_; l[k_] = 0; \
                        res = cmd(l, 2, "EHLO"); if (res) goto out; } while (0)
    EHLO();
    if (m_tls != 0 && strstr(rbuf, "STARTTLS")) {
        res = cmd("STARTTLS", 2, "STARTTLS");
        if (res) goto out;
        fetch_tls_open(sh); stls = 1; ib_n = ib_p = 0;
        if (verbose) kprintf("  TLS started (certificate not checked)\n");
        EHLO();
    } else if (m_tls == 2) { scopy(merr, "the server offers no STARTTLS (mail tls is 'require')", sizeof(merr)); res = -2; goto out; }
    if (relay && m_user[0]) {
        if (!stls) { scopy(merr, "no TLS - not sending the password in clear", sizeof(merr)); res = -2; goto out; }
        u8 pl[120]; int pn = 0;
        pl[pn++] = 0; for (const char *s = m_user; *s && pn < 55; s++) pl[pn++] = (u8)*s;
        pl[pn++] = 0; for (const char *s = m_pass; *s && pn < 115; s++) pl[pn++] = (u8)*s;
        char a[200]; int k = 0; for (const char *s = "AUTH PLAIN "; *s; s++) a[k++] = *s;
        b64(pl, pn, a + k, (int)sizeof(a) - k);
        res = cmd(a, 2, "AUTH");
        if (res) { if (res == -1) res = -2; goto out; }
    }
    { char m[120]; int k = 0; for (const char *s = "MAIL FROM:<"; *s; s++) m[k++] = *s; for (const char *s = m_from; *s && k < 110; s++) m[k++] = *s; m[k++] = '>'; m[k] = 0;
      res = cmd(m, 2, "MAIL FROM"); if (res) goto out; }
    { int ok = 0;
      for (int i = 0; i < nr; i++) {
          char m[120]; int k = 0; for (const char *s = "RCPT TO:<"; *s; s++) m[k++] = *s; for (const char *s = rcpt[i]; *s && k < 110; s++) m[k++] = *s; m[k++] = '>'; m[k] = 0;
          int r = cmd(m, 2, "RCPT TO");
          if (!r) ok++; else if (i == nr - 1 && !ok) { res = r; goto out; }
      }
      if (!ok) { res = -2; goto out; } }
    res = cmd("DATA", 3, "DATA"); if (res) goto out;
    {   /* headers + body, dot-stuffed (the text has no dots at the start of a line, but be safe) */
        static char msg[900]; int n = 0;
        #define M(s) do { const char *s_ = (s); while (*s_ && n < (int)sizeof(msg) - 8) msg[n++] = *s_++; } while (0)
        char dt[48]; mail_date(dt, when);
        M("From: "); M(m_from); M("\r\nTo: ");
        for (int i = 0; i < nr; i++) { if (i) M(", "); M(rcpt[i]); }
        M("\r\nSubject: [RoboOS "); M(net_name()); M("] ");
        { int k = 0; for (const char *s = cur_subject; *s && k < 60; s++, k++) { if (n < (int)sizeof(msg) - 8) msg[n++] = (*s == '\n' || *s == '\r') ? ' ' : *s; } }
        if (dt[0]) { M("\r\nDate: "); M(dt); }
        M("\r\nMessage-ID: <"); { char id[20]; u8 rb[6]; rng_bytes(rb, 6); for (int i = 0; i < 6; i++) { id[i * 2] = "0123456789abcdef"[rb[i] >> 4]; id[i * 2 + 1] = "0123456789abcdef"[rb[i] & 15]; } id[12] = 0; M(id); }
        M("@robos>\r\nMIME-Version: 1.0\r\nContent-Type: text/plain; charset=us-ascii\r\nContent-Transfer-Encoding: 7bit\r\nX-Mailer: RoboOS ");
        M(os_version()); M("\r\n\r\n");
        if (text[0] == '.') M(".");
        for (const char *s = text; *s; s++) { if (*s == '\n') M("\r\n"); else if ((u8)*s >= 32 && (u8)*s < 127) msg[n++] = *s; }
        M("\r\n\r\n-- \r\nRoboOS "); M(os_version()); M(" on "); M(net_name()); M(", "); M(ip_address_str()); M("\r\n.\r\n");
        #undef M
        msg[n] = 0;
        if (s_send(msg)) { scopy(merr, "write failed", sizeof(merr)); res = -1; goto out; }
        c = s_reply();
        if (c / 100 != 2) { err_from_reply("message", c); res = c >= 500 ? -2 : -1; goto out; }
        res = 0;
        if (verbose) kprintf("  %s\n", rbuf);
    }
    s_send("QUIT\r\n");
out:
    if (stls) fetch_tls_close();
    stls = 0;
    sock_close(sh); sh = -1;
    return res;
    #undef EHLO
}

static const char *domain_of(const char *a) { const char *at = 0, *s = a; for (; *s; s++) if (*s == '@') at = s; return at ? at + 1 : a; }

/* all recipients; 0 ok, -1 temporary, -2 permanent */
static int mail_send(const char *text, u64 when, int verbose)
{
    if (m_relay[0]) {
        char host[64]; int port = m_port ? m_port : 587;
        scopy(host, m_relay, sizeof(host));
        char *c = strchr(host, ':'); if (c) { *c = 0; port = num(c + 1); }
        const char *rc[MAXTO]; for (int i = 0; i < m_to_n; i++) rc[i] = m_to[i];
        if (verbose) kprintf("mail: relay %s:%d\n", host, port);
        return smtp_session(host, port, rc, m_to_n, text, when, verbose, 1);
    }
    int worst = 0, done[MAXTO] = { 0 };
    for (int i = 0; i < m_to_n; i++) {
        if (done[i]) continue;
        const char *dom = domain_of(m_to[i]);
        const char *rc[MAXTO]; int nr = 0;
        for (int k = i; k < m_to_n; k++) if (!done[k] && ieq(domain_of(m_to[k]), dom)) { rc[nr++] = m_to[k]; done[k] = 1; }
        static char hosts[8][64];
        int nh = mx_lookup(dom, hosts, 4);
        if (verbose) { kprintf("mail: MX of %s:", dom); if (nh > 0) for (int k = 0; k < nh; k++) kprintf(" %s", hosts[k]); else kprintf(" %s", nh == -2 ? "no such domain" : nh == -3 ? "takes no mail" : "no answer from the DNS server"); kprintf("\n"); }
        if (nh == -2 || nh == -3) { scopy(merr, nh == -2 ? "the domain does not exist" : "the domain takes no mail", sizeof(merr)); worst = -2; continue; }
        if (nh < 0) { scopy(merr, "MX lookup failed (DNS)", sizeof(merr)); if (worst == 0) worst = -1; continue; }
        int r = -1;
        for (int k = 0; k < nh && r != 0; k++) {
            if (verbose) kprintf("mail: %s:%d ...\n", hosts[k], m_port ? m_port : 25);
            r = smtp_session(hosts[k], m_port ? m_port : 25, rc, nr, text, when, verbose, 0);
            if (r == -2) break;                          /* refused for good - another MX will say the same */
            if (r && verbose) kprintf("  %s\n", merr);
        }
        if (r && (worst == 0 || r == -2)) worst = r;
    }
    return worst;
}

/* ---------------- sending a job ---------------- */

static int deliver(struct job *j, int verbose)
{
    char m[170], err[100];
    compose(j, m, sizeof(m));
    cur_subject = j->text;
    if (!j->tg_ok) {
        int fail = 0;
        for (int i = 0; i < tg_n; i++) {
            int r = tg_send(tg_chat[i], m, err, sizeof(err));
            if (verbose) kprintf("telegram %s: %s\n", tg_chat[i], r ? err : "sent");
            if (r) { fail = r; scopy(last_err, err, sizeof(last_err)); }
        }
        if (!fail) j->tg_ok = 1; else if (fail == -2) j->tg_ok = 2;   /* 2 = given up */
    }
    if (!j->ml_ok) {
        int r = mail_send(m, j->when, verbose);
        if (verbose) kprintf("mail: %s\n", r ? merr : "sent");
        if (!r) j->ml_ok = 1; else { scopy(last_err, merr, sizeof(last_err)); if (r == -2) j->ml_ok = 2; }
    }
    return j->tg_ok && j->ml_ok;
}

void notify_poll(void)
{
    static u64 nxt;
    if (!on || busy || qn == 0 || io_held() || !net_online()) return;
    u64 now = timer_us();
    if (now < nxt) return;
    nxt = now + 200000;
    qlk();
    struct job j = q[qh];
    qunlk();
    if (now < j.next_at) return;
    busy = 1;
    int done = deliver(&j, 0);
    j.tries++;
    busy = 0;
    if (j.tg_ok == 1 || j.ml_ok == 1) { sent_n++; clock_format(last_ok, clock_now(), 0); }
    int give_up = j.tries >= 3 || (j.tg_ok && j.ml_ok);
    if (!done && !give_up) { j.next_at = timer_us() + (j.tries == 1 ? 30000000ULL : 120000000ULL); qlk(); q[qh] = j; qunlk(); return; }
    if (!done) { failed_n++; con_color(COL_YELLOW); kprintf("[NOTIFY] gave up: %s\n", last_err); con_color(COL_DEFAULT); }
    qlk(); qh = (qh + 1) % QN; qn--; qunlk();
}

int notify_info(char *b, int max)
{
    int n = 0;
    const char *s = !on ? "off" : tg_ready() && mail_ready() ? "Telegram + e-mail" : tg_ready() ? "Telegram" : mail_ready() ? "e-mail" : "no Telegram / e-mail set";
    while (*s && n < max - 1) b[n++] = *s++;
    b[n] = 0;
    return on && (tg_ready() || mail_ready());
}

/* ---------------- shell ---------------- */

static void status(void)
{
    kprintf("notify: %s", on ? "on" : "off");
    kprintf("   events: alarm %s, arm %s, disarm %s, ring %s, other %s\n", ev_alarm ? "on" : "off", ev_arm ? "on" : "off", ev_disarm ? "on" : "off", ev_ring ? "on" : "off", ev_other ? "on" : "off");
    if (tg_ready()) { kprintf("Telegram: token set, chats:"); for (int i = 0; i < tg_n; i++) kprintf(" %s", tg_chat[i]); kprintf("%s\n", tg_insecure ? "  (certificate NOT checked)" : ""); }
    else kprintf("Telegram: %s\n", tg_token[0] ? "token set, no chat (notify chat add <id>)" : "not set (notify telegram <bot token>)");
    if (mail_ready()) {
        kprintf("e-mail:   from %s to", m_from); for (int i = 0; i < m_to_n; i++) kprintf(" %s", m_to[i]);
        kprintf("\n          %s, TLS %s%s\n", m_relay[0] ? m_relay : "direct to the MX of each address", m_tls == 0 ? "off" : m_tls == 2 ? "required" : "when offered", m_user[0] ? ", login set" : "");
    } else kprintf("e-mail:   not set (notify mail from <addr>, notify mail to add <addr>)\n");
    kprintf("queue %d, sent %u, failed %u%s%s\n", qn, sent_n, failed_n, last_err[0] ? ", last problem: " : "", last_err);
}

void notify_cmd(int argc, char **argv)
{
    if (!loaded) notify_boot();
    if (argc < 2) { status(); return; }
    const char *c = argv[1];
    if (ieq(c, "on") || ieq(c, "off")) { on = ieq(c, "on"); save(); status(); return; }
    if (ieq(c, "telegram") && argc >= 3) {
        if (ieq(argv[2], "off")) { tg_token[0] = 0; tg_n = 0; }
        else if (ieq(argv[2], "insecure") && argc >= 4) tg_insecure = ieq(argv[3], "on");
        else if (ieq(argv[2], "url") && argc >= 4) scopy(tg_url, argv[3], sizeof(tg_url));
        else { scopy(tg_token, argv[2], sizeof(tg_token)); if (argc >= 4 && tg_n < MAXCHAT) scopy(tg_chat[tg_n++], argv[3], sizeof(tg_chat[0])); }
        save(); kprintf("saved. (the chat id: write to your bot first, then notify chat add <id>; @userinfobot tells the id)\n"); return;
    }
    if (ieq(c, "chat") && argc >= 4) {
        if (ieq(argv[2], "add") && tg_n < MAXCHAT) scopy(tg_chat[tg_n++], argv[3], sizeof(tg_chat[0]));
        else if (ieq(argv[2], "del")) for (int i = 0; i < tg_n; i++) if (!strcmp(tg_chat[i], argv[3])) { for (int k = i; k + 1 < tg_n; k++) scopy(tg_chat[k], tg_chat[k + 1], sizeof(tg_chat[0])); tg_n--; break; }
        save(); status(); return;
    }
    if (ieq(c, "mail") && argc >= 3) {
        const char *s = argv[2];
        if (ieq(s, "from") && argc >= 4) scopy(m_from, argv[3], sizeof(m_from));
        else if (ieq(s, "to") && argc >= 5) {
            if (ieq(argv[3], "add") && m_to_n < MAXTO) scopy(m_to[m_to_n++], argv[4], sizeof(m_to[0]));
            else if (ieq(argv[3], "del")) for (int i = 0; i < m_to_n; i++) if (!strcmp(m_to[i], argv[4])) { for (int k = i; k + 1 < m_to_n; k++) scopy(m_to[k], m_to[k + 1], sizeof(m_to[0])); m_to_n--; break; }
        }
        else if (ieq(s, "helo") && argc >= 4) scopy(m_helo, ieq(argv[3], "auto") ? "" : argv[3], sizeof(m_helo));
        else if (ieq(s, "relay") && argc >= 4) {
            if (ieq(argv[3], "off")) { m_relay[0] = 0; m_user[0] = 0; m_pass[0] = 0; }
            else { scopy(m_relay, argv[3], sizeof(m_relay)); if (argc >= 6) { scopy(m_user, argv[4], sizeof(m_user)); scopy(m_pass, argv[5], sizeof(m_pass)); } }
        }
        else if (ieq(s, "port") && argc >= 4) m_port = ieq(argv[3], "auto") ? 0 : num(argv[3]);
        else if (ieq(s, "tls") && argc >= 4) m_tls = ieq(argv[3], "off") ? 0 : ieq(argv[3], "require") ? 2 : 1;
        else { kprintf("usage: notify mail from <addr> | to add|del <addr> | helo <name>|auto | relay <host[:port]> [user pass]|off | port <n>|auto | tls off|auto|require\n"); return; }
        save(); status(); return;
    }
    if (ieq(c, "event") && argc >= 4) {
        int v = ieq(argv[3], "on");
        if (ieq(argv[2], "alarm")) ev_alarm = v; else if (ieq(argv[2], "arm")) ev_arm = v; else if (ieq(argv[2], "disarm")) ev_disarm = v;
        else if (ieq(argv[2], "ring")) ev_ring = v; else if (ieq(argv[2], "other")) ev_other = v;
        else { kprintf("events: alarm arm disarm ring other\n"); return; }
        save(); status(); return;
    }
    if (ieq(c, "mx") && argc >= 3) {
        static char hosts[8][64];
        int n = mx_lookup(argv[2], hosts, 8);
        if (n > 0) { for (int i = 0; i < n; i++) kprintf("  %s\n", hosts[i]); }
        else kprintf("%s\n", n == -2 ? "no such domain" : n == -3 ? "this domain takes no mail" : "no answer (DNS server? network?)");
        return;
    }
    if (ieq(c, "send") && argc >= 3) {                      /* queue a message like an event (kind other) */
        char t[132]; int k = 0;
        for (int i = 2; i < argc; i++) { if (i > 2 && k < 130) t[k++] = ' '; for (const char *p = argv[i]; *p && k < 130; p++) t[k++] = *p; }
        t[k] = 0;
        if (!on) { kprintf("notify is off (notify on)\n"); return; }
        notify_event(6, t); kprintf("queued (%d)\n", qn);
        return;
    }
    if (ieq(c, "test")) {
        if (!net_online()) { kprintf("no network\n"); return; }
        struct job j; j.kind = 6; scopy(j.text, "test message", sizeof(j.text)); j.when = clock_now(); j.tries = 0;
        int which = argc >= 3 ? (ieq(argv[2], "telegram") ? 1 : ieq(argv[2], "mail") ? 2 : 0) : 0;
        j.tg_ok = !tg_ready() || which == 2; j.ml_ok = !mail_ready() || which == 1;
        if (j.tg_ok && j.ml_ok) { kprintf("nothing to test (set Telegram or e-mail first)\n"); return; }
        busy = 1; int d = deliver(&j, 1); busy = 0;
        kprintf(d ? "ok\n" : "failed (see above)\n");
        return;
    }
    kprintf("usage: notify [on|off] | telegram <bot token> [chat id]|off|insecure on|off|url <u> | chat add|del <id> |\n"
            "       mail from|to|helo|relay|port|tls ... | event alarm|arm|disarm|ring|other on|off | mx <domain> | test [telegram|mail] | send <text>\n");
}
