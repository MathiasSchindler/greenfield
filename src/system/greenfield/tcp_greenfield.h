#ifndef GREENFIELD_TCP_GREENFIELD_H
#define GREENFIELD_TCP_GREENFIELD_H

#include "net_greenfield.h"

enum { TCP_AGAIN = -2, TCP_CLOSED = -3 };
typedef struct TcpMetrics {
    u64 pool_bytes, pool_peak, fast_retransmits, timeout_retransmits, reordered_bytes;
    u64 bad_checksums, backlog_full, payload_full, tx_deferrals, older_acks;
    u64 tx_loan_bytes;
    u64 direct_rx_bytes;
    u64 slow_ack_drained, slow_ack_cwnd, slow_ack_window, slow_ack_recovery;
    u64 slow_ack_tx_busy, slow_ack_runnable;
    u64 connection_slots, buffers_used, reclaimed_closes;
    u64 connection_capacity, connection_peak, connection_full, buffer_capacity;
    u64 close_reserve_bytes, retained_closes, retained_in_use;
    u64 awaiting_data, reclaimed_idle, handshake_timeouts, idle_timeouts;
    u64 resets_sent, resets_received, cookie_accepted;
} TcpMetrics;
typedef struct TcpLoop TcpLoop;
TcpLoop *tcp_default_loop(void);
TcpLoop *tcp_loop_create(void);
bool tcp_loop_listen_shared(TcpLoop *loop, unsigned short port, u32 cpu_mask);

TcpMetrics tcp_metrics(void);
TcpMetrics tcp_loop_metrics(TcpLoop *loop);
#ifdef GREENFIELD_DOCS_BENCH_TRACE
extern BootNetLatency tcp_tx_wait_latency, tcp_probe_device_latency;
bool tcp_probe_rx(u64 handle, u64 *delivered, u64 *readable);
bool tcp_loop_probe_rx(TcpLoop *loop, u64 handle, u64 *delivered, u64 *readable);
void tcp_probe_tx(u64 handle);
void tcp_loop_probe_tx(TcpLoop *loop, u64 handle);
#endif

/* For client-first protocols: accept only after receiving request data. */
bool tcp_listen_requests(unsigned short port);
bool tcp_loop_listen_requests(TcpLoop *loop, unsigned short port);
/* For server-first protocols: accept once the TCP handshake is complete. */
bool tcp_listen_connections(unsigned short port);
bool tcp_loop_listen_connections(TcpLoop *loop, unsigned short port);
i64 tcp_connect(Net *net, u32 address, unsigned short port);
i64 tcp_loop_connect(TcpLoop *loop, Net *net, u32 address, unsigned short port);
i64 tcp_connect_until(Net *net, u32 address, unsigned short port, u64 deadline);
i64 tcp_loop_connect_until(TcpLoop *loop, Net *net, u32 address, unsigned short port, u64 end);
i64 tcp_connect6(Net *net, const u8 address[16], unsigned short port);
i64 tcp_loop_connect6(TcpLoop *loop, Net *net, const u8 address[16], unsigned short port);
void tcp_wait(u64 deadline);
void tcp_loop_wait(TcpLoop *loop, u64 deadline);
void tcp_pump(void);
void tcp_loop_pump(TcpLoop *loop);
void tcp_transport_error(i64 status);
void tcp_loop_transport_error(TcpLoop *loop, i64 status);
bool tcp_available(void);
bool tcp_loop_available(TcpLoop *loop);
u64 tcp_deadline(void);
u64 tcp_loop_deadline(TcpLoop *loop);
i64 tcp_accept(void);
i64 tcp_loop_accept(TcpLoop *loop);
i64 tcp_recv(u64 handle, void *buf, usize len);
i64 tcp_loop_recv(TcpLoop *loop, u64 handle, void *buf, usize len);
#ifdef GREENFIELD_TCP_DIRECT_RX
bool tcp_post_read(u64 handle, void *buf, usize len, usize *received);
bool tcp_loop_post_read(TcpLoop *loop, u64 handle, void *buf, usize len, usize *received);
void tcp_end_read(u64 handle);
void tcp_loop_end_read(TcpLoop *loop, u64 handle);
#endif
i64 tcp_send(u64 handle, const void *buf, usize len);
i64 tcp_loop_send(TcpLoop *loop, u64 handle, const void *buf, usize len);
i64 tcp_send_loan(u64 handle, const void *buf, usize len);
i64 tcp_loop_send_loan(TcpLoop *loop, u64 handle, const void *buf, usize len);
i64 tcp_loan_done(u64 handle);
i64 tcp_loop_loan_done(TcpLoop *loop, u64 handle);
void tcp_abort_loan(u64 handle);
void tcp_loop_abort_loan(TcpLoop *loop, u64 handle);
void tcp_finish(u64 handle);
void tcp_loop_finish(TcpLoop *loop, u64 handle);
/* After tcp_finish: zero once the peer acknowledges the data and FIN. */
i64 tcp_finish_status(u64 handle);
i64 tcp_loop_finish_status(TcpLoop *loop, u64 handle);
void tcp_close(u64 handle);
void tcp_loop_close(TcpLoop *loop, u64 handle);

#endif
