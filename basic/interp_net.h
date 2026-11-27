#ifndef INTERP_NET_H
#define INTERP_NET_H

#include "interp_types.h"

/* ==================================================================
 * interp_net.c -- the NET* keywords: TCP/UDP networking from BASIC.
 * ================================================================== */

// The NET* function keywords (NETCONNECT ... NETPEER$), called from
// eval_function after its '(' with the function token already consumed; the
// caller consumes the closing ')'.
value_t eval_net_function (int fn);

// NETIP$ (parenless value): our address, "" while there is none.
value_t eval_net_value (int kw);

// Statements: NETSEND / NETPRINT / NETCLOSE / NETSENDTO / NETSTAT / NETCONFIG.
// Each is entered with tok at its keyword.
void stmt_netsend (void);
void stmt_netprint (void);
void stmt_netclose (void);
void stmt_netsendto (void);
void stmt_netstat (void);
void stmt_netconfig (void);

// Called from poll_events between statements while a program runs: keeps the
// stack serviced (pings answered, TCP timers) and installs the Ctrl+C check
// that lets every network wait be interrupted.
void net_service (void);

// Install the Ctrl+C check for network waits now (before a POD runs, which
// never passes through the statement loop).
void net_arm_abort (void);

// RUN / NEW: close every connection the previous program left open.
void net_reset (void);

#endif /* INTERP_NET_H */
