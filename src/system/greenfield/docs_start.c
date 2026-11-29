#include "kernel_boot.h"
#include "docs_platform.h"
#include "crypto/crypto_util.h"
#include "memory.h"
#include "tcp_greenfield.h"

#ifdef GREENFIELD_DOCS_TLS
const char docs_usage[] = "usage: docs [PORT] [--batch|--adaptive] [--tls]";
const bool docs_tls_timing = true;
#else
const char docs_usage[] = "usage: docs [PORT] [--batch|--adaptive]";
const bool docs_tls_timing = false;
#endif
#ifdef GREENFIELD_DOCS_NVME
const char *const docs_journal_warning = 0;
#else
const char *const docs_journal_warning = "Docs RAM journal: edits are lost when this server exits";
#endif

void docs_tls_paths(int argc, char **argv, int *index, const char **chain, const char **key) {
    (void)argc; (void)argv; (void)index; (void)chain; (void)key;
#ifdef GREENFIELD_DOCS_TLS
    *chain = "docs.chain.der";
    *key = "docs.key.der";
#else
    die("docs: rebuild with KERNEL_DOCS_TLS=1 to enable guest TLS");
#endif
}

void docs_prepare_tls(Ctx *ctx) {
    (void)ctx;
#ifdef GREENFIELD_DOCS_TLS
    u8 random[32];
    if (crypto_random_bytes(random, sizeof random)) die("docs: TLS could not read kernel randomness");
    crypto_secure_bzero(random, sizeof random);
    ctx->scratch[0] = arena_create(SCRATCH_RESERVE, 0);
    if (!ctx->scratch[0]) die("docs: cannot reserve TLS scratch memory");
#endif
}

void docs_platform_health(Out *out) {
    out_text(out, ",\"dma_payload_bytes\":");
    out_u64(out, (u64)boot_call(BOOT_NET_STATS, BOOT_NET_DMA_BYTES, 0));
    out_text(out, ",\"net_interrupts\":");
    out_u64(out, (u64)boot_call(BOOT_NET_STATS, BOOT_NET_IRQS, 0));
}

#ifdef GREENFIELD_DOCS_BENCH_TRACE
static BootNetLatency dispatch_latency;

void docs_platform_dispatch(u64 received_at) {
    boot_net_latency_record(&dispatch_latency, time_ns() - received_at);
}

void docs_platform_probe_header(Out *out, u64 handle, u32 id, u64 received_at, u64 dispatched_at) {
    u64 delivered, readable;
    if (!tcp_probe_rx(handle, &delivered, &readable) || readable > received_at ||
        received_at > dispatched_at) return;
    tcp_probe_tx(handle);
    out_text(out, "X-Greenfield-Timing: ");
    out_u64(out, id);
    const u64 elapsed[] = {readable - delivered, received_at - readable,
                           dispatched_at - received_at, time_ns() - dispatched_at};
    for (usize i = 0; i < sizeof elapsed / sizeof *elapsed; i++) {
        out_text(out, ",");
        out_u64(out, elapsed[i]);
    }
    out_text(out, "\r\n");
}

static void latency_bins(Out *out, const BootNetLatency *hist) {
    for (usize i = 0; i < BOOT_NET_LATENCY_BINS; i++) {
        if (i) out_text(out, ",");
        out_u64(out, hist->count[i]);
    }
}
#endif

bool docs_platform_net_metrics(Out *out, const u8 *path, usize size) {
#ifdef GREENFIELD_DOCS_BENCH_PROFILE
    if (size == sizeof "/net-benchmark" - 1 && !memcmp(path, "/net-benchmark", size)) {
        out_text(out, "{\"benchmark\":\"docs-cable-v1\",\"profile\":\"" GREENFIELD_DOCS_BENCH_PROFILE "\"}\n");
        return true;
    }
#endif
#ifdef GREENFIELD_DOCS_BENCH_TRACE
    if (size == sizeof "/net-latency" - 1 && !memcmp(path, "/net-latency", size)) {
        BootNetTraffic traffic;
        if (boot_call(BOOT_NET_TRAFFIC, (usize)&traffic, sizeof traffic))
            die("docs: kernel network latency counters unavailable");
        out_text(out, "{\"irq_to_tcp_endpoint\":[");
        latency_bins(out, &traffic.irq_to_endpoint);
        out_text(out, "],\"tcp_read_to_http\":[");
        latency_bins(out, &dispatch_latency);
        out_text(out, "],\"tx_deferral_to_progress\":[");
        latency_bins(out, &tcp_tx_wait_latency);
        out_text(out, "],\"probe_rx_to_tx_enqueue\":[");
        latency_bins(out, &tcp_probe_device_latency);
        out_text(out, "]}\n");
        return true;
    }
#endif
    bool health = size == sizeof "/net-health" - 1 && !memcmp(path, "/net-health", size);
    bool load = size == sizeof "/net-load" - 1 && !memcmp(path, "/net-load", size);
    bool stats = size == sizeof "/net-traffic" - 1 && !memcmp(path, "/net-traffic", size);
    bool stalls = size == sizeof "/net-tcp-stalls" - 1 && !memcmp(path, "/net-tcp-stalls", size);
    if (!health && !load && !stats && !stalls) return false;
    TcpMetrics tcp = tcp_metrics();
#define METRIC(name, value) do { out_text(out, ",\"" #name "\":"); out_u64(out, (value)); } while (0)
    if (health) {
        out_text(out, "{\"pool_bytes\":");
        out_u64(out, tcp.pool_bytes);
        METRIC(pool_peak, tcp.pool_peak);
        METRIC(buffer_capacity, tcp.buffer_capacity);
        METRIC(connection_slots, tcp.connection_slots);
        METRIC(connection_capacity, tcp.connection_capacity);
        METRIC(connection_peak, tcp.connection_peak);
        METRIC(buffers_used, tcp.buffers_used);
        METRIC(fast_retransmits, tcp.fast_retransmits);
        METRIC(timeout_retransmits, tcp.timeout_retransmits);
        METRIC(reordered_bytes, tcp.reordered_bytes);
        METRIC(timer_arms, (u64)boot_call(BOOT_NET_STATS, BOOT_NET_TIMER_ARMS, 0));
        METRIC(irq_waits, (u64)boot_call(BOOT_NET_STATS, BOOT_NET_IRQ_WAITS, 0));
        METRIC(tx_full, (u64)boot_call(BOOT_NET_STATS, BOOT_NET_TX_FULL, 0));
        METRIC(tx_resets, (u64)boot_call(BOOT_NET_STATS, BOOT_NET_TX_RESETS, 0));
        METRIC(tx_peak, (u64)boot_call(BOOT_NET_STATS, BOOT_NET_TX_PEAK, 0));
        METRIC(event_idx, (u64)boot_call(BOOT_NET_STATS, BOOT_NET_EVENT_IDX, 0));
        METRIC(queue_publishes, (u64)boot_call(BOOT_NET_STATS, BOOT_NET_QUEUE_PUBLISHES, 0));
        METRIC(queue_frames, (u64)boot_call(BOOT_NET_STATS, BOOT_NET_QUEUE_FRAMES, 0));
        METRIC(rx_kicks, (u64)boot_call(BOOT_NET_STATS, BOOT_NET_RX_KICKS, 0));
        METRIC(tx_kicks, (u64)boot_call(BOOT_NET_STATS, BOOT_NET_TX_KICKS, 0));
        METRIC(tx_loan_bytes, tcp.tx_loan_bytes);
    } else if (load) {
        out_text(out, "{\"bad_checksums\":");
        out_u64(out, tcp.bad_checksums);
        METRIC(backlog_full, tcp.backlog_full);
        METRIC(connection_full, tcp.connection_full);
        METRIC(payload_full, tcp.payload_full);
        METRIC(tx_deferrals, tcp.tx_deferrals);
        METRIC(direct_rx_bytes, tcp.direct_rx_bytes);
        METRIC(older_acks, tcp.older_acks);
        METRIC(reclaimed_closes, tcp.reclaimed_closes);
        METRIC(close_reserve_bytes, tcp.close_reserve_bytes);
        METRIC(retained_closes, tcp.retained_closes);
        METRIC(retained_in_use, tcp.retained_in_use);
        METRIC(awaiting_data, tcp.awaiting_data);
        METRIC(reclaimed_idle, tcp.reclaimed_idle);
        METRIC(handshake_timeouts, tcp.handshake_timeouts);
        METRIC(resets_sent, tcp.resets_sent);
        METRIC(resets_received, tcp.resets_received);
        METRIC(cookie_accepted, tcp.cookie_accepted);
        METRIC(idle_timeouts, tcp.idle_timeouts);
    } else if (stats) {
        BootNetTraffic traffic;
        if (boot_call(BOOT_NET_TRAFFIC, (usize)&traffic, sizeof traffic))
            die("docs: kernel network traffic counters unavailable");
        out_text(out, "{\"rx_udp_frames\":");
        out_u64(out, traffic.rx[BOOT_TRAFFIC_UDP4].frames);
        METRIC(rx_budget_hits, traffic.budget_hits);
        METRIC(rx_endpoint_loans, traffic.rx_endpoint_loans);
        METRIC(rx_endpoint_loan_fallbacks, traffic.rx_endpoint_loan_fallbacks);
        METRIC(tx_dma_loan_bytes, (u64)boot_call(BOOT_NET_STATS, BOOT_NET_DMA_BYTES, 0));
        METRIC(polling_wakes, traffic.polling_wakes);
        METRIC(nic_interrupts, traffic.interrupts);
        METRIC(endpoint_drops, traffic.endpoint_drops);
        METRIC(rx_ring_faults, (u64)boot_call(BOOT_NET_STATS, BOOT_NET_RX_RING_FAULTS, 0));
    } else {
        out_text(out, "{\"slow_ack_drained\":");
        out_u64(out, tcp.slow_ack_drained);
        METRIC(slow_ack_cwnd, tcp.slow_ack_cwnd);
        METRIC(slow_ack_window, tcp.slow_ack_window);
        METRIC(slow_ack_recovery, tcp.slow_ack_recovery);
        METRIC(slow_ack_tx_busy, tcp.slow_ack_tx_busy);
        METRIC(slow_ack_runnable, tcp.slow_ack_runnable);
    }
#undef METRIC
    out_text(out, "}\n");
    return true;
}

BOOT_MAIN void _start(const BootArgs *args) {
    if (!args || args->count > BOOT_ARG_MAX || args->count < 1) boot_exit(2);
    char *argv[BOOT_ARG_MAX + 3] = {"docs", "docs.log"};
    int argc = 2;
    if (args->count == 1 || args->word[1][0] == '-') argv[argc++] = "18443";
    for (u32 i = 1; i < args->count; i++) argv[argc++] = (char *)args->word[i];
    argv[argc] = 0;
    Ctx ctx = {0};
    boot_exit((u32)tool_main(&ctx, argc, argv));
}
