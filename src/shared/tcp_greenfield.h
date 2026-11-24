#ifndef GREENFIELD_TCP_GREENFIELD_H
#define GREENFIELD_TCP_GREENFIELD_H

#include "net_greenfield.h"

enum { TCP_AGAIN = -2, TCP_CLOSED = -3 };
typedef struct TcpMetrics {
    u64 pool_bytes, pool_peak, fast_retransmits, timeout_retransmits, reordered_bytes;
    u64 bad_checksums, backlog_full, payload_full, tx_deferrals, older_acks;
    u64 connection_slots, buffers_used;
} TcpMetrics;
TcpMetrics tcp_metrics(void);

bool tcp_listen(unsigned short port);
i64 tcp_connect(Net *net, u32 address, unsigned short port);
i64 tcp_connect_until(Net *net, u32 address, unsigned short port, u64 deadline);
void tcp_wait(u64 deadline);
void tcp_pump(void);
u64 tcp_deadline(void);
i64 tcp_accept(void);
i64 tcp_recv(u64 handle, void *buf, usize len);
i64 tcp_send(u64 handle, const void *buf, usize len);
i64 tcp_send_loan(u64 handle, const void *buf, usize len);
i64 tcp_loan_done(u64 handle);
void tcp_abort_loan(u64 handle);
void tcp_finish(u64 handle);
void tcp_close(u64 handle);

#endif
