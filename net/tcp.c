#include "inet_int.h"

// ---------------------------------------------------------------------------
// TCP (RFC 9293), sized for a single-user machine.
//
//   - 16 connection blocks, each with a 16 KiB receive and 16 KiB send ring.
//   - Active and passive open (listen/accept, backlog 4), graceful close in both
//     directions, RST handling (RFC 5961 exact-match), TIME-WAIT (2 s here).
//   - Retransmission with an adaptive timeout (Jacobson/Karels, Karn's rule),
//     exponential backoff and go-back-N, fast retransmit on three duplicate
//     ACKs, a simple congestion window (slow start, collapse on loss), and
//     zero-window probing.
//   - MSS option only (no window scaling, SACK or timestamps - so the peer does
//     not use them either). Out-of-order segments are dropped and re-ACKed; the
//     peer resends them in order.
//   - ACKs are deferred to the end of the current receive batch (tcp_flush), so
//     a burst of segments is acknowledged once.
//
// Sequence bookkeeping: tx[] holds every byte from tx_seq (oldest unacked data)
// on; snd_nxt is the next sequence number to send (rewound on retransmission),
// snd_max the highest ever sent. When the app closes, the FIN's sequence number
// is fixed at the end of the buffered data (no more can be added after it).
//
// A block outlives its handle: closing only detaches it, and the FIN / LAST-ACK
// / TIME-WAIT exchange runs on in the background until the block is freed.
// ---------------------------------------------------------------------------

#define RXBUF        16384
#define TXBUF        16384
#define BACKLOG      4
#define RTO_INIT_MS  1000
#define RTO_MIN_MS   200
#define RTO_MAX_MS   16000
#define MAX_RETRIES  8
#define SYN_RETRIES  5
#define TIMEWAIT_US  (2ull * 1000000)
#define LINGER_US    (60ull * 1000000)     // a detached block gives up after this
#define HALFOPEN_US  (30ull * 1000000)     // a SYN_RCVD child gives up after this

enum { DEAD = -1,                           // failed: error kept for the app's handle
       CLOSED = 0, LISTEN, SYN_SENT, SYN_RCVD, ESTABLISHED, FIN_WAIT_1, FIN_WAIT_2,
       CLOSE_WAIT, CLOSING, LAST_ACK, TIME_WAIT };

#define F_FIN 0x01
#define F_SYN 0x02
#define F_RST 0x04
#define F_PSH 0x08
#define F_ACK 0x10

#define SEQ_LT(a, b)  ((int32_t)((a) - (b)) < 0)
#define SEQ_LEQ(a, b) ((int32_t)((a) - (b)) <= 0)
#define SEQ_GT(a, b)  ((int32_t)((a) - (b)) > 0)
#define SEQ_GEQ(a, b) ((int32_t)((a) - (b)) >= 0)

typedef struct {
    int       state;
    int       err;                 // DEAD: the error to report
    int       detached;            // the app closed its handle
    int       parent;              // listener this came from (-1 = none / accepted)
    inet_ip rip;
    uint16_t  rport, lport;

    uint32_t  iss, snd_una, snd_nxt, snd_max;
    uint32_t  snd_wnd, snd_wl1, snd_wl2;
    uint32_t  cwnd;
    uint16_t  mss;                 // peer's maximum segment size
    int       dupacks;

    uint32_t  rcv_nxt;
    uint32_t  adv_wnd;             // window last advertised
    int       ack_now;             // send an ACK at the next flush

    uint8_t   tx[TXBUF];
    int       tx_start, tx_len;
    uint32_t  tx_seq;              // sequence number of tx[tx_start]
    int       fin_queued;
    uint32_t  fin_seq;

    uint8_t   rx[RXBUF];
    int       rx_start, rx_len;
    int       rx_fin;              // the peer's FIN arrived (end of stream once rx drains)

    int       rto_ms, retries;
    int       timer_on;
    uint64_t  timer_at;            // retransmit / persist deadline
    int       srtt, rttvar;        // ms; srtt 0 = no sample yet
    int       rtt_on;
    uint32_t  rtt_seq;
    uint64_t  rtt_t0;
    uint64_t  deadline;            // TIME-WAIT end / linger end / half-open give-up
} tcb;

static tcb      g_tcb[TCP_MAX];
unsigned        g_tcp_rto, g_tcp_fastrx, g_tcp_ooo;   // retransmission statistics
static uint16_t g_eport;
static uint8_t  g_seg[IP_MTU];

static uint32_t rx_free(const tcb *t) { return (uint32_t)(RXBUF - t->rx_len); }
static uint32_t data_end(const tcb *t) { return t->tx_seq + (uint32_t)t->tx_len; }
static int fin_acked(const tcb *t) { return t->fin_queued && SEQ_GT(t->snd_una, t->fin_seq); }
static int t_index(const tcb *t) { return (int)(t - g_tcb); }

static void t_init(tcb *t) {
    t->err = 0; t->detached = 0; t->parent = -1;
    t->dupacks = 0; t->ack_now = 0; t->adv_wnd = 0;
    t->tx_start = t->tx_len = 0; t->fin_queued = 0;
    t->rx_start = t->rx_len = 0; t->rx_fin = 0;
    t->rto_ms = RTO_INIT_MS; t->retries = 0;
    t->timer_on = 0; t->srtt = 0; t->rttvar = 0; t->rtt_on = 0;
    t->mss = 536;                                    // RFC default until the SYN says
    t->cwnd = 4 * TCP_MSS;
    t->iss = (uint32_t)(g_now >> 2) + net_rand();
    t->snd_una = t->snd_nxt = t->snd_max = t->iss;
    t->tx_seq = t->iss + 1;
}

static tcb *t_alloc(void) {
    for (int i = 0; i < TCP_MAX; i++)
        if (g_tcb[i].state == CLOSED) { t_init(&g_tcb[i]); return &g_tcb[i]; }
    return 0;
}

static void t_free(tcb *t) { t->state = CLOSED; t->timer_on = 0; }

int tcp_port_in_use(int port) {
    for (int i = 0; i < TCP_MAX; i++)
        if (g_tcb[i].state != CLOSED && g_tcb[i].lport == port) return 1;
    return 0;
}

static int ephemeral_port(void) {
    if (!g_eport) g_eport = (uint16_t)(49152 + net_rand() % 16384);
    for (int n = 0; n < 16384; n++) {
        int p = g_eport;
        g_eport = (uint16_t)(g_eport >= 65535 ? 49152 : g_eport + 1);
        if (!tcp_port_in_use(p)) return p;
    }
    return INET_ERR_NOSLOT;
}

// --- output -------------------------------------------------------------------------
static inet_ip src_for(inet_ip dst) {
    return (inet_is_local(dst) && (dst >> 24) == 127) ? dst : g_ip;
}

static void checksum_and_send(inet_ip dst, uint8_t *s, int len) {
    inet_ip src = src_for(dst);
    wr16(s + 16, 0);
    wr16(s + 16, csum_fold(csum_add(csum_pseudo(src, dst, IP_PROTO_TCP, len), s, len)));
    ip_output(dst, IP_PROTO_TCP, s, len);
}

// One segment carrying `n` bytes from tx[] starting `off` bytes after tx_seq.
static void send_seg(tcb *t, uint32_t seq, int flags, int off, int n) {
    uint8_t *s = g_seg;
    int hl = (flags & F_SYN) ? 24 : 20;
    uint32_t wnd = rx_free(t);
    wr16(s + 0, t->lport);
    wr16(s + 2, t->rport);
    wr32(s + 4, seq);
    wr32(s + 8, (flags & F_ACK) ? t->rcv_nxt : 0);
    s[12] = (uint8_t)((hl / 4) << 4);
    s[13] = (uint8_t)flags;
    wr16(s + 14, wnd > 65535 ? 65535 : wnd);
    wr16(s + 18, 0);                                 // urgent pointer
    if (flags & F_SYN) { s[20] = 2; s[21] = 4; wr16(s + 22, TCP_MSS); }   // MSS option
    for (int i = 0; i < n; i++) s[hl + i] = t->tx[(t->tx_start + off + i) % TXBUF];
    checksum_and_send(t->rip, s, hl + n);
    if (flags & F_ACK) { t->ack_now = 0; t->adv_wnd = wnd; }
}

// RST in reply to a segment that has no (usable) connection block.
static void send_rst(inet_ip dst, int sport, int dport, uint32_t seq, uint32_t ack, int with_ack) {
    uint8_t s[20];
    wr16(s + 0, (uint32_t)sport);
    wr16(s + 2, (uint32_t)dport);
    wr32(s + 4, seq);
    wr32(s + 8, ack);
    s[12] = 5 << 4;
    s[13] = (uint8_t)(F_RST | (with_ack ? F_ACK : 0));
    wr16(s + 14, 0);
    wr16(s + 18, 0);
    checksum_and_send(dst, s, 20);
}

static void rst_block(tcb *t) { send_rst(t->rip, t->lport, t->rport, t->snd_nxt, 0, 0); }

static void timer_start(tcb *t) {
    t->timer_on = 1;
    t->timer_at = g_now + (uint64_t)t->rto_ms * 1000;
}

static void advance_nxt(tcb *t, uint32_t by) {
    t->snd_nxt += by;
    if (SEQ_GT(t->snd_nxt, t->snd_max)) t->snd_max = t->snd_nxt;
    if (!t->timer_on) timer_start(t);
}

// Send whatever the windows allow, and a pending ACK. `probe` lets one byte past
// a zero send window (the persist probe).
static void output(tcb *t, int probe) {
    switch (t->state) {
        case SYN_SENT: case SYN_RCVD:
            if (t->snd_nxt == t->iss) {                   // (re)send our SYN
                send_seg(t, t->iss, F_SYN | (t->state == SYN_RCVD ? F_ACK : 0), 0, 0);
                advance_nxt(t, 1);
            } else if (t->ack_now && t->state == SYN_RCVD) {
                send_seg(t, t->iss, F_SYN | F_ACK, 0, 0); // peer resent its SYN
            }
            return;
        case ESTABLISHED: case FIN_WAIT_1: case CLOSE_WAIT: case CLOSING: case LAST_ACK:
            break;
        default:                                          // FIN_WAIT_2, TIME_WAIT: ACKs only
            if (t->ack_now) send_seg(t, t->snd_nxt, F_ACK, 0, 0);
            return;
    }

    int sent = 0;
    for (;;) {
        uint32_t flight = t->snd_nxt - t->snd_una;
        uint32_t wnd = t->snd_wnd < t->cwnd ? t->snd_wnd : t->cwnd;
        int unsent = SEQ_LT(t->snd_nxt, data_end(t)) ? (int)(data_end(t) - t->snd_nxt) : 0;
        int room = flight < wnd ? (int)(wnd - flight) : 0;
        if (probe && room == 0 && flight == 0 && unsent > 0) room = 1;
        int n = unsent < room ? unsent : room;
        if (n > t->mss) n = t->mss;
        if (n > 0) {
            int off = (int)(t->snd_nxt - t->tx_seq);
            int fin = t->fin_queued && n == unsent;      // FIN rides on the last data
            if (!t->rtt_on && t->snd_nxt == t->snd_max) {   // time new data only (Karn)
                t->rtt_on = 1; t->rtt_seq = t->snd_nxt; t->rtt_t0 = g_now;
            }
            send_seg(t, t->snd_nxt, F_ACK | (n == unsent ? F_PSH : 0) | (fin ? F_FIN : 0), off, n);
            advance_nxt(t, (uint32_t)n + (fin ? 1u : 0u));
            sent = 1; probe = 0;
            if (fin) break;
            continue;
        }
        if (unsent == 0 && t->fin_queued && t->snd_nxt == t->fin_seq) {   // a bare FIN
            send_seg(t, t->snd_nxt, F_ACK | F_FIN, 0, 0);
            advance_nxt(t, 1);
            sent = 1;
        }
        break;
    }
    if (!sent && t->ack_now) send_seg(t, t->snd_nxt, F_ACK, 0, 0);
    // Data waiting behind a closed window with nothing in flight: the retransmit
    // timer doubles as the persist timer (tcp_tick probes on expiry).
    if (SEQ_LT(t->snd_nxt, data_end(t)) && t->snd_max == t->snd_una && !t->timer_on)
        timer_start(t);
}

void tcp_flush(void) {
    for (int i = 0; i < TCP_MAX; i++)
        if (g_tcb[i].state > LISTEN) output(&g_tcb[i], 0);
}

// --- state changes ------------------------------------------------------------------------
static void enter_time_wait(tcb *t) {
    t->state = TIME_WAIT;
    t->timer_on = 0;
    t->deadline = g_now + TIMEWAIT_US;
}

static void fail(tcb *t, int err) {
    if (t->detached || t->parent >= 0) { t_free(t); return; }   // nobody to tell
    t->state = DEAD;
    t->err = err;
    t->timer_on = 0;
}

// The peer acknowledged everything before `ack`.
static void ack_advance(tcb *t, uint32_t ack) {
    uint32_t new_tx = SEQ_LT(ack, data_end(t)) ? ack : data_end(t);
    if (SEQ_GT(new_tx, t->tx_seq)) {
        int n = (int)(new_tx - t->tx_seq);
        t->tx_start = (t->tx_start + n) % TXBUF;
        t->tx_len -= n;
        t->tx_seq = new_tx;
    }
    t->snd_una = ack;
    if (SEQ_LT(t->snd_nxt, ack)) t->snd_nxt = ack;   // a rewind was overtaken

    if (t->rtt_on && SEQ_GT(ack, t->rtt_seq)) {
        int m = (int)((g_now - t->rtt_t0) / 1000);
        if (m < 1) m = 1;
        if (!t->srtt) { t->srtt = m; t->rttvar = m / 2; }
        else {
            int d = m > t->srtt ? m - t->srtt : t->srtt - m;
            t->rttvar = (3 * t->rttvar + d) / 4;
            t->srtt = (7 * t->srtt + m) / 8;
        }
        int rto = t->srtt + 4 * t->rttvar;
        t->rto_ms = rto < RTO_MIN_MS ? RTO_MIN_MS : rto > RTO_MAX_MS ? RTO_MAX_MS : rto;
        t->rtt_on = 0;
    }
    t->retries = 0;
    t->dupacks = 0;
    if (t->cwnd < TXBUF) t->cwnd += t->mss;           // slow start, capped by the buffer
    if (t->snd_una == t->snd_max) t->timer_on = 0; else timer_start(t);
}

static void parse_mss(tcb *t, const uint8_t *opt, int n) {
    for (int i = 0; i < n;) {
        if (opt[i] == 0) break;                       // end of options
        if (opt[i] == 1) { i++; continue; }           // NOP
        if (i + 1 >= n || opt[i + 1] < 2) break;
        if (opt[i] == 2 && opt[i + 1] == 4 && i + 3 < n) {
            int m = rd16(opt + i + 2);
            if (m > 0) t->mss = (uint16_t)(m < TCP_MSS ? m : TCP_MSS);
        }
        i += opt[i + 1];
    }
}

static int backlog(int li) {
    int n = 0;
    for (int i = 0; i < TCP_MAX; i++)
        if (g_tcb[i].state > LISTEN && g_tcb[i].parent == li) n++;
    return n;
}

// --- input ----------------------------------------------------------------------------------
void tcp_input(inet_ip src, inet_ip dst, const uint8_t *p, int len) {
    if (len < 20) return;
    int hl = (p[12] >> 4) * 4;
    if (hl < 20 || hl > len) return;
    if (csum_fold(csum_add(csum_pseudo(src, dst, IP_PROTO_TCP, len), p, len)) != 0) return;
    int sport = rd16(p), dport = rd16(p + 2);
    uint32_t seq = rd32(p + 4), ack = rd32(p + 8);
    int fl = p[13];
    uint32_t wnd = rd16(p + 14);
    const uint8_t *data = p + hl;
    int dlen = len - hl;

    tcb *t = 0, *lis = 0;
    for (int i = 0; i < TCP_MAX; i++) {
        tcb *c = &g_tcb[i];
        if (c->state <= CLOSED || c->lport != dport) continue;
        if (c->state == LISTEN) { if (!lis) lis = c; continue; }
        if (c->rport == sport && c->rip == src) { t = c; break; }
    }
    if (!t) t = lis;
    if (!t) {                                         // nobody home: answer with RST
        if (fl & F_RST) return;
        if (fl & F_ACK) send_rst(src, dport, sport, ack, 0, 0);
        else send_rst(src, dport, sport, 0,
                      seq + (uint32_t)dlen + ((fl & F_SYN) ? 1u : 0u) + ((fl & F_FIN) ? 1u : 0u), 1);
        return;
    }

    // --- LISTEN: a SYN spawns a child block in SYN_RCVD ---
    if (t->state == LISTEN) {
        if (fl & F_RST) return;
        if (fl & F_ACK) { send_rst(src, dport, sport, ack, 0, 0); return; }
        if (!(fl & F_SYN)) return;
        if (backlog(t_index(t)) >= BACKLOG) return;   // full: the peer will retry
        tcb *c = t_alloc();
        if (!c) return;
        c->state = SYN_RCVD;
        c->parent = t_index(t);
        c->rip = src; c->rport = (uint16_t)sport; c->lport = (uint16_t)dport;
        c->rcv_nxt = seq + 1;
        c->snd_wnd = wnd; c->snd_wl1 = seq; c->snd_wl2 = c->iss;
        parse_mss(c, p + 20, hl - 20);
        c->deadline = g_now + HALFOPEN_US;
        output(c, 0);                                 // SYN-ACK
        return;
    }

    // --- SYN_SENT: waiting for the SYN-ACK ---
    if (t->state == SYN_SENT) {
        int ack_ok = (fl & F_ACK) && ack == t->iss + 1;
        if ((fl & F_ACK) && !ack_ok) {
            if (!(fl & F_RST)) send_rst(src, dport, sport, ack, 0, 0);
            return;
        }
        if (fl & F_RST) { if (ack_ok) fail(t, INET_ERR_REFUSED); return; }
        if (!(fl & F_SYN)) return;
        t->rcv_nxt = seq + 1;
        parse_mss(t, p + 20, hl - 20);
        t->snd_wnd = wnd; t->snd_wl1 = seq; t->snd_wl2 = ack;
        if (ack_ok) {
            t->snd_una = ack;
            t->timer_on = 0; t->retries = 0;
            t->state = ESTABLISHED;
        } else {
            t->state = SYN_RCVD;                      // simultaneous open: resend as SYN-ACK
            t->snd_nxt = t->iss;
        }
        t->ack_now = 1;
        return;
    }

    // --- synchronised states ---
    uint32_t win = rx_free(t);
    if (fl & F_RST) {                                 // RFC 5961: exact match resets,
        if (seq == t->rcv_nxt) {                      // in-window gets a challenge ACK
            // fail() frees a detached block (CLOSING/LAST_ACK/TIME_WAIT always are)
            // or an unaccepted child; otherwise it keeps the error for the app.
            fail(t, t->state == SYN_RCVD ? INET_ERR_REFUSED : INET_ERR_RESET);
        } else if (SEQ_GT(seq, t->rcv_nxt) && SEQ_LT(seq, t->rcv_nxt + (win ? win : 1))) {
            t->ack_now = 1;
        }
        return;
    }

    int syn = (fl & F_SYN) != 0, fin = (fl & F_FIN) != 0;
    int seglen = dlen + syn + fin;
    uint32_t seq0 = seq;
    if (SEQ_LT(seq, t->rcv_nxt)) {                    // starts with bytes we already have
        uint32_t dup = t->rcv_nxt - seq;
        if (syn) { syn = 0; seq++; dup--; }
        if (dup >= (uint32_t)dlen) {                  // all data old
            uint32_t past = dup - (uint32_t)dlen;     // >= 1: the FIN is old too
            if (fin && past >= 1) fin = 0;
            data += dlen; dlen = 0;
            seq = t->rcv_nxt;
        } else {
            data += dup; dlen -= (int)dup; seq = t->rcv_nxt;
        }
        if (seglen > 0 || seq0 == t->rcv_nxt - 1) t->ack_now = 1;   // duplicate / keepalive
    }
    if (seq != t->rcv_nxt && (dlen > 0 || fin)) {     // a gap before it: drop, dup-ACK
        // Immediately, not at the batch flush: the peer needs one duplicate ACK
        // per segment to trigger its fast retransmit (three of them).
        g_tcp_ooo++;
        send_seg(t, t->snd_nxt, F_ACK, 0, 0);
        return;
    }
    if (syn) { t->ack_now = 1; return; }              // SYN inside the window: challenge
    if (!(fl & F_ACK)) return;

    // --- ACK field ---
    if (t->state == SYN_RCVD) {
        if (SEQ_GT(ack, t->snd_una) && SEQ_LEQ(ack, t->snd_max)) {
            t->state = ESTABLISHED;
            t->snd_una = ack;
            t->timer_on = 0; t->retries = 0;
            t->snd_wnd = wnd; t->snd_wl1 = seq; t->snd_wl2 = ack;
        } else {
            send_rst(src, dport, sport, ack, 0, 0);
            return;
        }
    }
    if (SEQ_GT(ack, t->snd_max)) { t->ack_now = 1; return; }   // acks what we never sent
    if (SEQ_GT(ack, t->snd_una)) {
        ack_advance(t, ack);
    } else if (ack == t->snd_una && dlen == 0 && !fin && wnd == t->snd_wnd &&
               t->snd_max != t->snd_una) {               // a duplicate ACK (RFC 5681)
        if (++t->dupacks == 3) {                      // fast retransmit
            g_tcp_fastrx++;
            uint32_t flight = t->snd_max - t->snd_una;
            t->cwnd = flight / 2 > 2u * t->mss ? flight / 2 : 2u * t->mss;
            t->snd_nxt = t->snd_una;
            t->rtt_on = 0;
        }
    }
    if (SEQ_LT(t->snd_wl1, seq) || (t->snd_wl1 == seq && SEQ_LEQ(t->snd_wl2, ack))) {
        t->snd_wnd = wnd; t->snd_wl1 = seq; t->snd_wl2 = ack;
    }
    int our_fin_acked = fin_acked(t);
    if (our_fin_acked) {
        if (t->state == FIN_WAIT_1) t->state = FIN_WAIT_2;
        else if (t->state == CLOSING) { enter_time_wait(t); return; }
        else if (t->state == LAST_ACK) { t_free(t); return; }
    }

    // --- data ---
    if (dlen > 0) {
        if (t->state == ESTABLISHED || t->state == FIN_WAIT_1 || t->state == FIN_WAIT_2) {
            int n = dlen;
            if (t->detached) {                        // nobody will read it: take and drop
                t->rcv_nxt += (uint32_t)n;
            } else {
                if ((uint32_t)n > rx_free(t)) { n = (int)rx_free(t); fin = 0; }   // rest beyond window
                int pos = (t->rx_start + t->rx_len) % RXBUF;
                for (int i = 0; i < n; i++) { t->rx[pos] = data[i]; pos = (pos + 1) % RXBUF; }
                t->rx_len += n;
                t->rcv_nxt += (uint32_t)n;
            }
        }
        t->ack_now = 1;
    }

    // --- FIN ---
    if (fin && t->state >= ESTABLISHED && t->state < CLOSE_WAIT) {
        t->rcv_nxt++;
        t->rx_fin = 1;
        t->ack_now = 1;
        switch (t->state) {
            case ESTABLISHED: t->state = CLOSE_WAIT; break;
            case FIN_WAIT_1:  if (our_fin_acked) enter_time_wait(t); else t->state = CLOSING; break;
            case FIN_WAIT_2:  enter_time_wait(t); break;
        }
        if (t->detached && t->state == CLOSE_WAIT) {  // already closed by the app: finish
            t->fin_queued = 1; t->fin_seq = data_end(t); t->state = LAST_ACK;
        }
    }
}

// --- timers ------------------------------------------------------------------------------------
void tcp_tick(void) {
    for (int i = 0; i < TCP_MAX; i++) {
        tcb *t = &g_tcb[i];
        if (t->state <= LISTEN) continue;
        if (t->state == TIME_WAIT) { if (g_now >= t->deadline) t_free(t); continue; }
        if (t->state == SYN_RCVD && t->parent >= 0 && g_now >= t->deadline) { t_free(t); continue; }
        if (t->detached && g_now >= t->deadline) { rst_block(t); t_free(t); continue; }
        if (!t->timer_on || g_now < t->timer_at) continue;
        t->timer_on = 0;

        if (t->snd_max == t->snd_una) {               // nothing in flight: persist probe
            if (SEQ_LT(t->snd_nxt, data_end(t)) && t->snd_wnd == 0) output(t, 1);
            continue;
        }
        // An unanswered window probe is not a failure: the peer is just not reading.
        int probing = t->snd_wnd == 0 && t->snd_max - t->snd_una <= 1;
        int limit = (t->state == SYN_SENT || t->state == SYN_RCVD) ? SYN_RETRIES : MAX_RETRIES;
        if (!probing && ++t->retries > limit) {
            if (t->state != SYN_SENT) rst_block(t);
            fail(t, INET_ERR_TIMEOUT);
            continue;
        }
        g_tcp_rto++;
        t->rto_ms = t->rto_ms * 2 > RTO_MAX_MS ? RTO_MAX_MS : t->rto_ms * 2;
        t->cwnd = t->mss;
        t->rtt_on = 0;
        t->snd_nxt = (t->state == SYN_SENT || t->state == SYN_RCVD) ? t->iss : t->snd_una;
        output(t, probing);
        if (!t->timer_on) timer_start(t);
    }
}

// --- API ----------------------------------------------------------------------------------------
static tcb *get(int i) { return (i >= 0 && i < TCP_MAX) ? &g_tcb[i] : 0; }

int tcp_connect(inet_ip ip, int port) {
    if (port <= 0 || port > 65535) return INET_ERR_BADARG;
    int lp = ephemeral_port();
    if (lp < 0) return lp;
    tcb *t = t_alloc();
    if (!t) return INET_ERR_NOSLOT;
    t->state = SYN_SENT;
    t->rip = ip; t->rport = (uint16_t)port; t->lport = (uint16_t)lp;
    t->snd_wnd = TCP_MSS;
    output(t, 0);                                     // SYN
    return t_index(t);
}

int tcp_listen(int port) {
    if (port <= 0 || port > 65535) return INET_ERR_BADARG;
    for (int i = 0; i < TCP_MAX; i++)
        if (g_tcb[i].state == LISTEN && g_tcb[i].lport == port) return INET_ERR_INUSE;
    tcb *t = t_alloc();
    if (!t) return INET_ERR_NOSLOT;
    t->state = LISTEN;
    t->lport = (uint16_t)port;
    return t_index(t);
}

int tcp_pending(int li) {
    int n = 0;
    for (int i = 0; i < TCP_MAX; i++)
        if (g_tcb[i].parent == li && g_tcb[i].state >= ESTABLISHED) n++;
    return n;
}

int tcp_accept(int li) {
    for (int i = 0; i < TCP_MAX; i++) {
        tcb *c = &g_tcb[i];
        if (c->parent == li && c->state >= ESTABLISHED) { c->parent = -1; return i; }
    }
    return -1;
}

int tcp_established(int i) {
    tcb *t = get(i);
    if (!t || t->state == CLOSED) return INET_ERR_BADARG;
    if (t->state == DEAD) return t->err ? t->err : INET_ERR_CLOSED;
    return (t->state == SYN_SENT || t->state == SYN_RCVD) ? 0 : 1;
}

int tcp_sendable(int i) {
    tcb *t = get(i);
    if (!t || t->state == CLOSED) return INET_ERR_BADARG;
    if (t->state == DEAD) return t->err ? t->err : INET_ERR_CLOSED;
    if ((t->state != ESTABLISHED && t->state != CLOSE_WAIT) || t->fin_queued) return INET_ERR_CLOSED;
    return TXBUF - t->tx_len;
}

int tcp_write(int i, const uint8_t *d, int len) {
    int room = tcp_sendable(i);
    if (room < 0) return room;
    tcb *t = get(i);
    int n = len < room ? len : room;
    int pos = (t->tx_start + t->tx_len) % TXBUF;
    for (int k = 0; k < n; k++) { t->tx[pos] = d[k]; pos = (pos + 1) % TXBUF; }
    t->tx_len += n;
    if (n) output(t, 0);
    return n;
}

int tcp_readable(int i) {
    tcb *t = get(i);
    if (!t || t->state == CLOSED) return INET_ERR_BADARG;
    if (t->rx_len) return t->rx_len;
    if (t->state == DEAD) return t->err ? t->err : INET_ERR_CLOSED;
    return t->rx_fin ? INET_ERR_CLOSED : 0;
}

int tcp_find_byte(int i, uint8_t b) {
    tcb *t = get(i);
    if (!t) return -1;
    for (int k = 0; k < t->rx_len; k++)
        if (t->rx[(t->rx_start + k) % RXBUF] == b) return k;
    return -1;
}

int tcp_read(int i, uint8_t *buf, int max) {
    int r = tcp_readable(i);
    if (r <= 0) return r;
    tcb *t = get(i);
    int n = r < max ? r : max;
    for (int k = 0; k < n; k++) buf[k] = t->rx[(t->rx_start + k) % RXBUF];
    t->rx_start = (t->rx_start + n) % RXBUF;
    t->rx_len -= n;
    // Advertise the reopened window once it has grown enough to matter (no
    // silly-window dribble of one-byte updates).
    uint32_t f = rx_free(t);
    if (f >= t->adv_wnd + 2u * TCP_MSS || (t->adv_wnd < TCP_MSS && f >= TCP_MSS))
        t->ack_now = 1;
    return n;
}

void tcp_close(int i) {
    tcb *t = get(i);
    if (!t || t->state == CLOSED) return;
    if (t->state == DEAD || t->state == SYN_SENT) { t_free(t); return; }
    if (t->state == LISTEN) {                         // drop connections nobody will accept
        for (int k = 0; k < TCP_MAX; k++)
            if (g_tcb[k].parent == i && g_tcb[k].state > LISTEN) { rst_block(&g_tcb[k]); t_free(&g_tcb[k]); }
        t_free(t);
        return;
    }
    t->detached = 1;
    t->deadline = g_now + LINGER_US;
    t->rx_len = 0;                                    // unread data is discarded
    if (t->state == SYN_RCVD || t->state == ESTABLISHED || t->state == CLOSE_WAIT) {
        t->fin_queued = 1;
        t->fin_seq = data_end(t);
        t->state = (t->state == CLOSE_WAIT) ? LAST_ACK : FIN_WAIT_1;
    }
    output(t, 0);
}

void tcp_abort(int i) {
    tcb *t = get(i);
    if (!t || t->state == CLOSED) return;
    if (t->state > LISTEN) rst_block(t);
    t_free(t);
}

void tcp_peer(int i, inet_ip *ip, int *port) {
    tcb *t = get(i);
    if (ip) *ip = t ? t->rip : 0;
    if (port) *port = t ? t->rport : 0;
}

int tcp_local_port(int i) { tcb *t = get(i); return t ? t->lport : INET_ERR_BADARG; }
