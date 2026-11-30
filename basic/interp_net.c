#include "interp_net.h"
#include "interp_util.h"
#include "interp_data.h"
#include "interp_lexer.h"
#include "interp_parse.h"
#include "interp_eval.h"
#include "interp_stmt.h"
#include "interp_seed.h"
#include "interp_keyqueue.h"

// ===========================================================================
// BerryBasiC — networking keywords over the platform IP layer (include/inet.h:
// the Pi's own stack, or the host's sockets).
//
//   c = NETCONNECT("example.com", 80)     open a TCP connection -> handle
//   NETPRINT c, "GET / HTTP/1.0"; ...     send text + CR LF (';' suppresses it)
//   NETSEND c, a$                         send bytes as they are
//   l$ = NETLINE$(c)                      one line in, CR/LF stripped
//   r$ = NETRECV$(c)                      whatever has arrived (up to 255 bytes)
//   IF NETEOF(c) THEN ...                 the other end has finished
//   NETCLOSE c
//   s = NETLISTEN(8080) : c = NETACCEPT(s)          a server
//   u = NETUDP(0) : NETSENDTO u, "10.0.0.2", 9, a$  datagrams
//   PRINT NETPING("router"), NETRESOLVE$("pi.dev"), NETIP$, NETPEER$(c)
//   NETSTAT / NETCONFIG DHCP / NETCONFIG "192.168.1.9/24", "192.168.1.1"
//
// Timeouts are optional trailing arguments in centiseconds (like INKEY); by
// default a read waits until something arrives (Ctrl+C always interrupts).
// Failures that mean the program cannot go on (refused, reset, unknown host)
// are BASIC errors, so TRY/CATCH and ERR$ work; "nothing yet" is "" or 0.
// ===========================================================================

#define CONNECT_TIMEOUT_MS 10000
#define RESOLVE_TIMEOUT_MS 5000

static int g_abort_installed;

// The abort predicate for network waits: Ctrl+C stops the program, exactly as
// poll_events does between statements; other keys are kept for GET/INKEY.
static int net_ctrl_c(void) {
    int k;
    while ((k = con_inkey(0)) >= 0) {
        if (k == 3 || ((con_keymods() & 0x002) && (k == 'c' || k == 'C'))) { g_stop = 1; return 1; }
        key_queue_enqueue(k);
    }
    return g_stop;
}

static void hook(void) {
    if (!g_abort_installed) { inet_set_abort(net_ctrl_c); g_abort_installed = 1; }
}

// Every 32nd statement: a statement is ~1 us, so the stack is still serviced
// well under a millisecond apart, while a tight loop pays almost nothing for it.
void net_service(void) {
    static unsigned n;
    if (++n & 31) return;
    hook();
    inet_poll();
}
void net_reset(void)   { inet_close_all(); }
void net_arm_abort(void) { hook(); }

// A BASIC error from a network result. Ctrl+C is not an error: the stop flag
// the abort predicate set ends the program the usual way.
static void net_err(int code) {
    if (code == INET_ERR_ABORTED) { g_stop = 1; return; }
    err(inet_strerror(code));
}

static void cstr(value_t s, char *out, int max) {
    int n = s.len < max - 1 ? s.len : max - 1;
    for (int i = 0; i < n; i++) out[i] = s.str[i];
    out[n] = 0;
}

// An optional ", timeout" (centiseconds) before ')': -1 (no limit) if absent.
static int opt_timeout_ms(int dflt) {
    if (tok != T_COMMA) return dflt;
    lex_next();
    double cs = need_num();
    return cs < 0 ? -1 : (int)(cs * 10);
}

static int need_port(void) {
    double p = need_num();
    if (g_err) return 0;
    if (p < 0 || p > 65535) { err("Bad port number"); return 0; }
    return (int)p;
}

static int resolve(value_t host, inet_ip *ip) {
    char h[256];
    cstr(host, h, sizeof h);
    hook();
    int r = inet_resolve(h, ip, RESOLVE_TIMEOUT_MS);
    if (r < 0) net_err(r);
    return r == 0;
}

static value_t addr_port_str(inet_ip ip, int port) {
    char b[24];
    int n = inet_format(ip, b);
    b[n++] = ':';
    char d[8]; int k = 0;
    do { d[k++] = (char)('0' + port % 10); port /= 10; } while (port);
    while (k) b[n++] = d[--k];
    return str_in_scratch(b, n);
}

value_t eval_net_function(int fn) {
    hook();
    switch (fn) {
        // NETCONNECT(host$, port [, timeout]) -> handle
        case KW_NETCONNECT: {
            value_t h = need_str(); if (!expect(T_COMMA)) break;
            int port = need_port();
            int tmo = opt_timeout_ms(CONNECT_TIMEOUT_MS);
            if (g_err) break;
            inet_ip ip;
            if (!resolve(h, &ip)) break;
            int c = inet_tcp_connect(ip, port, tmo);
            if (c < 0) { net_err(c); break; }
            return v_num(c);
        }
        // NETLISTEN(port) -> listening handle
        case KW_NETLISTEN: {
            int port = need_port(); if (g_err) break;
            int l = inet_tcp_listen(port);
            if (l < 0) { net_err(l); break; }
            return v_num(l);
        }
        // NETACCEPT(listener [, timeout]) -> connection handle, 0 if none came
        case KW_NETACCEPT: {
            int l = (int)need_num();
            int tmo = opt_timeout_ms(-1);
            if (g_err) break;
            int c = inet_tcp_accept(l, tmo);
            if (c == INET_ERR_TIMEOUT) return v_num(0);
            if (c < 0) { net_err(c); break; }
            return v_num(c);
        }
        // NETUDP(port) -> datagram handle (port 0 = any free port)
        case KW_NETUDP: {
            int port = need_port(); if (g_err) break;
            int u = inet_udp_open(port);
            if (u < 0) { net_err(u); break; }
            return v_num(u);
        }
        // NETRECV$(c [, timeout]) -> what has arrived (a whole datagram on UDP),
        // "" on timeout or once the stream has ended
        case KW_NETRECVS: {
            int c = (int)need_num();
            int tmo = opt_timeout_ms(-1);
            if (g_err) break;
            char b[MAX_STR];
            int n = inet_recv(c, b, MAX_STR, tmo);
            if (n == INET_ERR_TIMEOUT || n == INET_ERR_CLOSED || n == 0) return v_str(0, 0);
            if (n < 0) { net_err(n); break; }
            return str_in_scratch(b, n);
        }
        // NETLINE$(c [, timeout]) -> the next line without CR/LF ("" at the end;
        // a line longer than 255 characters comes in pieces)
        case KW_NETLINES: {
            int c = (int)need_num();
            int tmo = opt_timeout_ms(-1);
            if (g_err) break;
            char b[MAX_STR + 1];
            int n = inet_recv_line(c, b, MAX_STR + 1, tmo);
            if (n == INET_ERR_TIMEOUT || n == INET_ERR_CLOSED) return v_str(0, 0);
            if (n < 0) { net_err(n); break; }
            return str_in_scratch(b, n);
        }
        // NETEOF(c) -> TRUE once the other end has closed and everything is read
        case KW_NETEOF: {
            int c = (int)need_num(); if (g_err) break;
            int a = inet_avail(c);
            if (a == INET_ERR_BADARG) { err("Bad connection handle"); break; }
            return v_num(a < 0 ? -1.0 : 0.0);
        }
        // NETAVAIL(c) -> bytes ready now (datagram size / pending connections)
        case KW_NETAVAIL: {
            int c = (int)need_num(); if (g_err) break;
            int a = inet_avail(c);
            if (a == INET_ERR_BADARG) { err("Bad connection handle"); break; }
            return v_num(a < 0 ? 0 : a);
        }
        // NETPING(host$ [, timeout]) -> round trip in milliseconds, -1 if no reply
        case KW_NETPING: {
            value_t h = need_str();
            int tmo = opt_timeout_ms(2000);
            if (g_err) break;
            char hs[256]; cstr(h, hs, sizeof hs);
            inet_ip ip;
            if (inet_resolve(hs, &ip, RESOLVE_TIMEOUT_MS) < 0) return v_num(-1);
            int us = inet_ping(ip, tmo);
            if (us == INET_ERR_ABORTED) { g_stop = 1; return v_num(-1); }
            return v_num(us < 0 ? -1.0 : us / 1000.0);
        }
        // NETRESOLVE$(host$) -> "a.b.c.d", or "" if the name is unknown
        case KW_NETRESOLVES: {
            value_t h = need_str(); if (g_err) break;
            char hs[256]; cstr(h, hs, sizeof hs);
            inet_ip ip;
            int r = inet_resolve(hs, &ip, RESOLVE_TIMEOUT_MS);
            if (r == INET_ERR_ABORTED) { g_stop = 1; return v_str(0, 0); }
            if (r < 0) return v_str(0, 0);
            char b[16];
            return str_in_scratch(b, inet_format(ip, b));
        }
        // NETPEER$(c) -> "a.b.c.d:port" of the other end (last sender on UDP)
        case KW_NETPEERS: {
            int c = (int)need_num(); if (g_err) break;
            inet_ip ip; int port;
            if (inet_peer(c, &ip, &port) < 0) { err("Bad connection handle"); break; }
            return addr_port_str(ip, port);
        }
    }
    return v_num(0);
}

value_t eval_net_value(int kw) {
    lex_next();
    if (kw == KW_NETIPS) {
        inet_ip ip;
        if (inet_config(&ip, 0, 0, 0) != INET_ST_UP || !ip) return v_str(0, 0);
        char b[16];
        return str_in_scratch(b, inet_format(ip, b));
    }
    return v_num(0);
}

// --- statements --------------------------------------------------------------------
// An output buffer so a NETPRINT line goes out as one segment, not one per item.
static char g_out[1024];
static int  g_out_n;
static int  g_out_h;

static void out_flush(void) {
    if (g_out_n && !g_err) {
        int r = inet_send(g_out_h, g_out, g_out_n, -1);
        if (r < 0) net_err(r);
    }
    g_out_n = 0;
}

static void out_add(const char *s, int n) {
    for (int i = 0; i < n && !g_err; i++) {
        if (g_out_n == (int)sizeof g_out) out_flush();
        g_out[g_out_n++] = s[i];
    }
}

static void out_value(value_t v) {
    if (v.is_str) { out_add(v.str, v.len); return; }
    char b[40];
    out_add(b, svc_fmt_num(v.num, b));
}

static int stmt_handle(void) {
    lex_next();                                   // the keyword
    hook();
    int h = (int)need_num();
    if (g_err) return 0;
    if (inet_avail(h) == INET_ERR_BADARG) { err("Bad connection handle"); return 0; }
    return h;
}

// NETSEND c, item [, item ...] : strings as their bytes, numbers as PRINT shows them.
void stmt_netsend(void) {
    int h = stmt_handle(); if (g_err) return;
    g_out_h = h; g_out_n = 0;
    while (tok == T_COMMA && !g_err) {
        lex_next();
        value_t v = eval_expr();
        if (g_err) return;
        out_value(v);
    }
    out_flush();
}

// NETPRINT c, item [;|, item ...] [;] : like NETSEND, then CR LF unless the
// statement ends with ';'.
void stmt_netprint(void) {
    int h = stmt_handle(); if (g_err) return;
    g_out_h = h; g_out_n = 0;
    int newline = 1;
    while ((tok == T_COMMA || tok == T_SEMI) && !g_err) {
        int sep = tok;
        lex_next();
        if (tok == T_EOL || tok == T_COLON) { if (sep == T_SEMI) newline = 0; break; }
        value_t v = eval_expr();
        if (g_err) return;
        out_value(v);
    }
    if (newline) out_add("\r\n", 2);
    out_flush();
}

// NETCLOSE c : close a connection, listener or datagram handle (0 = all of them).
void stmt_netclose(void) {
    lex_next();
    int h = (int)need_num();
    if (g_err) return;
    if (h == 0) { inet_close_all(); return; }
    if (inet_close(h) < 0) err("Bad connection handle");
}

// NETSENDTO u, host$, port, data$ : one datagram.
void stmt_netsendto(void) {
    int u = stmt_handle(); if (g_err) return;
    if (!expect(T_COMMA)) return;
    value_t host = need_str(); if (!expect(T_COMMA)) return;
    int port = need_port(); if (!expect(T_COMMA)) return;
    value_t d = need_str(); if (g_err) return;
    char data[MAX_STR];
    int n = d.len;
    for (int i = 0; i < n; i++) data[i] = d.str[i];        // host lookup may reuse scratch
    inet_ip ip;
    if (!resolve(host, &ip)) return;
    int r = inet_udp_send(u, ip, port, data, n);
    if (r < 0) net_err(r);
}

static void put_ip(const char *label, inet_ip a) {
    char b[16];
    con_puts(label);
    if (a) { inet_format(a, b); con_puts(b); } else con_puts("-");
    con_puts("\n");
}

// NETSTAT : the interface and its configuration.
void stmt_netstat(void) {
    lex_next();
    inet_ip ip, mask, gw, dns;
    int st = inet_config(&ip, &mask, &gw, &dns);
    static const char *states[] = { "no network interface", "cable unplugged",
                                    "waiting for an address", "up" };
    con_puts("Network   : "); con_puts(states[st & 3]); con_puts("\n");
    const unsigned char *m = inet_mac();
    if (m) {
        char b[18]; static const char hx[] = "0123456789abcdef";
        for (int i = 0; i < 6; i++) {
            b[i * 3] = hx[m[i] >> 4]; b[i * 3 + 1] = hx[m[i] & 15]; b[i * 3 + 2] = i < 5 ? ':' : 0;
        }
        con_puts("MAC       : "); con_puts(b); con_puts("\n");
    }
    int sp = inet_link_speed();
    if (sp) {
        char b[8]; int n = 0, k = 0; char d[6];
        do { d[k++] = (char)('0' + sp % 10); sp /= 10; } while (sp);
        while (k) b[n++] = d[--k];
        b[n] = 0;
        con_puts("Link      : "); con_puts(b); con_puts(" Mbit/s\n");
    }
    put_ip(inet_dhcp_active() ? "Address   : (DHCP) " : "Address   : (static) ", ip);
    put_ip("Netmask   : ", mask);
    put_ip("Gateway   : ", gw);
    put_ip("DNS       : ", dns);
}

static int parse_ip_arg(value_t v, inet_ip *ip, int *prefix) {
    char b[32];
    cstr(v, b, sizeof b);
    if (prefix) {
        *prefix = -1;
        for (int i = 0; b[i]; i++)
            if (b[i] == '/') {
                b[i] = 0;
                int p = 0;
                for (int k = i + 1; b[k]; k++) {
                    if (b[k] < '0' || b[k] > '9') return 0;
                    p = p * 10 + (b[k] - '0');
                }
                if (p > 32) return 0;
                *prefix = p;
                break;
            }
    }
    return inet_parse(b, ip);
}

// NETCONFIG DHCP  |  NETCONFIG DIAG  |  NETCONFIG "ip[/prefix]" [, "gateway" [, "dns"]]
void stmt_netconfig(void) {
    lex_next();
    if (tok == T_VAR && s_eq(tok_var, "DHCP")) {
        lex_next();
        inet_use_dhcp();
        return;
    }
    if (tok == T_VAR && s_eq(tok_var, "DIAG")) {    // dump NIC/stack state to the boot log
        lex_next();
        inet_diag();
        return;
    }
    value_t a = need_str(); if (g_err) return;
    inet_ip ip, gw = 0, dns = 0;
    int prefix;
    if (!parse_ip_arg(a, &ip, &prefix)) { err("Bad IP address"); return; }
    if (tok == T_COMMA) {
        lex_next();
        value_t g = need_str(); if (g_err) return;
        if (g.len && !parse_ip_arg(g, &gw, 0)) { err("Bad gateway address"); return; }
        if (tok == T_COMMA) {
            lex_next();
            value_t d = need_str(); if (g_err) return;
            if (d.len && !parse_ip_arg(d, &dns, 0)) { err("Bad DNS address"); return; }
        }
    }
    if (prefix < 0) prefix = (ip >> 24) < 128 ? 8 : (ip >> 24) < 192 ? 16 : 24;   // classful guess
    inet_ip mask = prefix ? 0xFFFFFFFFu << (32 - prefix) : 0;
    inet_set_static(ip, mask, gw, dns);
}
