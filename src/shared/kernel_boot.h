#ifndef GREENFIELD_KERNEL_BOOT_H
#define GREENFIELD_KERNEL_BOOT_H

/* Temporary ABI for the built-in boot images, not a general process API. */
#define BOOT_WRITE 0
#define BOOT_EXIT 1
#define BOOT_RUN 2
#define BOOT_READ 3
#define BOOT_SHUTDOWN 4
#define BOOT_ERROR 5
#define BOOT_FILE_LIST 6
#define BOOT_FILE_READ 7
#define BOOT_FILE_TOUCH 8
#define BOOT_FILE_REMOVE 9
#define BOOT_VM_RESERVE 10
#define BOOT_VM_COMMIT 11
#define BOOT_VM_DECOMMIT 12
#define BOOT_VM_RELEASE 13
#define BOOT_NET_OPEN 14
#define BOOT_NET_READ 15
#define BOOT_NET_WRITE 16
#define BOOT_NET_IDLE 17
#define BOOT_NET_CONFIG 18
#define BOOT_NET_SET_CONFIG 19
#define BOOT_CPU_ID 20
#define BOOT_START 21
#define BOOT_JOB 22
#define BOOT_NET_BATCH 23
#define BOOT_NET_STATS 24
#define BOOT_NET_TX_PENDING 25
#define BOOT_NET_BIND 26
#define BOOT_QUERY_OPEN 27
#define BOOT_QUERY_SUBMIT 28
#define BOOT_QUERY_WAIT 29
#define BOOT_QUERY_COLLECT 30
#define BOOT_QUERY_CLOSE 31
#define BOOT_QUERY_DONE 32
#define BOOT_BLOCK_SIZE 33
#define BOOT_BLOCK_READ 34
#define BOOT_PCI_INFO 35
#define BOOT_USB_INFO 36
#define BOOT_MEM_INFO 37
#define BOOT_CPU_INFO 38
#define BOOT_CLOCK_SCALE 39
#define BOOT_FILE_STORE 40
#define BOOT_CONSOLE_CLEAR 41
#define BOOT_LOG_READ 42
#define BOOT_UPTIME 43
#define BOOT_REBOOT 44
#define BOOT_NET_INFO 45
#define BOOT_SCHED_SAMPLE 46
#define BOOT_RTL8168_INFO 47
#define BOOT_PROCESSES 48
#define BOOT_SLEEP 49
#define BOOT_RTL8168_TEST 50
#define BOOT_NET_TRAFFIC 51
#define BOOT_RUN_CAPTURE 52
#define BOOT_RANDOM 53
#define BOOT_THREAD_START 54
#define BOOT_WAIT32 55
#define BOOT_WAKE_ONE 56
#define BOOT_WAKE_ALL 57
#define BOOT_NET_QUEUE 58
#define BOOT_BLOCK_SUBMIT 59
#define BOOT_BLOCK_COLLECT 60
#define BOOT_BLOCK_CLAIM 61
#define BOOT_NET_BIND_SHARED 62

#ifndef __ASSEMBLER__
#include "base.h"

#define BOOT_CLOCK_UNIT (1ull << 32)
#ifdef __x86_64__
static inline u64 boot_tsc(void) {
    u32 lo, hi;
    __asm__ volatile("lfence; rdtsc" : "=a"(lo), "=d"(hi) :: "memory");
    return (u64)hi << 32 | lo;
}

/* The boot clock uses a fixed-point ratio of nanoseconds per TSC tick. */
static inline u64 boot_clock_ns(u64 scale) {
    return (u64)(((__uint128_t)boot_tsc() * scale) >> 32);
}
#endif

enum {
    BOOT_ARG_MAX = 8, BOOT_WORD = 65, BOOT_FILE_MAX = 1024, BOOT_FILE_SLOTS = 16,
    BOOT_INVALID = -1, BOOT_NOT_FOUND = -2, BOOT_NO_SPACE = -3, BOOT_NO_MEMORY = -4,
    BOOT_NET_LINK_CHANGED = -5,
    BOOT_BLOCK_ERROR = -6, BOOT_UNSUPPORTED = -7, BOOT_BLOCK_BUSY = -8,
    BOOT_JOB_RUNNING = 256, BOOT_MAX_CPUS = 16, BOOT_BACKGROUND_MAX = 8,
    BOOT_FAULT_BASE = 128, BOOT_INTERRUPTED = 130, BOOT_QUERY_TIMEOUT = 160
};
enum { BOOT_BLOCK_MAX = 64 * 1024, BOOT_RANDOM_MAX = VM_GRANULE };
enum { BOOT_BLOCK_IN, BOOT_BLOCK_OUT, BOOT_BLOCK_FLUSH };
typedef struct BootBlockRead {
    u64 offset;
    void *buffer;
    usize size;
} BootBlockRead;
/* SUBMIT returns a process-owned token, or BUSY if a queue is unavailable. */
typedef struct BootBlockSubmit {
    u64 offset;
    const void *buffer;
    u32 size, kind;
} BootBlockSubmit;
/* COLLECT returns BUSY until done, then the transferred byte count. A null buffer skips read copy-out. */
typedef struct BootBlockCollect {
    u64 token;
    void *buffer;
    usize size;
} BootBlockCollect;

typedef struct BootPciInfo {
    u32 class_code;
    u16 vendor, device;
    u8 bus, slot, function, revision;
    u8 driver;
} BootPciInfo;
enum { BOOT_PCI_UNCLAIMED, BOOT_PCI_XHCI, BOOT_PCI_VIRTIO_NET, BOOT_PCI_VIRTIO_BLOCK,
       BOOT_PCI_RTL8168, BOOT_PCI_RTL8153, BOOT_PCI_NVME };

typedef struct BootUsbInfo {
    u32 route;
    u16 vendor, product;
    u8 port, speed, interface_class, subclass, protocol, reserved[3];
    u8 bus, slot, function;
} BootUsbInfo;

typedef struct BootUsbInput {
    BootUsbInfo keyboard, mouse;
    u64 mouse_reports;
    i64 mouse_x, mouse_y;
    u8 mouse_buttons;
} BootUsbInput;

typedef struct BootMemInfo {
    u64 total_kib, free_kib, high_kib, peak_used_kib, alloc_failures, quarantined_kib;
} BootMemInfo;

typedef struct BootCpuInfo {
    u32 online, firmware, cores, threads_per_core;
    u32 apic_ids[BOOT_MAX_CPUS];
    u64 ap_busy_ticks[BOOT_MAX_CPUS], ap_clock_errors[BOOT_MAX_CPUS];
    u64 bkl_acquisitions[BOOT_MAX_CPUS], bkl_spins[BOOT_MAX_CPUS];
    u64 futex_fast_waits[BOOT_MAX_CPUS], futex_fast_wakes[BOOT_MAX_CPUS];
    u64 futex_native_wakes[BOOT_MAX_CPUS];
    u64 futex_ap_parks[BOOT_MAX_CPUS];
    u64 ap_local_renewals[BOOT_MAX_CPUS], ap_local_switches[BOOT_MAX_CPUS];
    u64 ap_local_stops[BOOT_MAX_CPUS];
    u64 bkl_contended[BOOT_MAX_CPUS], bkl_wait_ticks[BOOT_MAX_CPUS];
    u64 rx_wake_samples[BOOT_MAX_CPUS], rx_wake_ticks[BOOT_MAX_CPUS];
    u64 rx_wake_max[BOOT_MAX_CPUS], rx_wake_preferred[BOOT_MAX_CPUS];
    u64 block_sleeps[BOOT_MAX_CPUS], block_polls[BOOT_MAX_CPUS];
    u64 vm_local_changes[BOOT_MAX_CPUS];
} BootCpuInfo;
#define BOOT_QUERY_SNAPSHOT (64ull << 30)
#define BOOT_THREAD_ANY ((u32)-1)
typedef struct BootThread {
    usize entry, arg;
    u32 cpu, reserved;
} BootThread;
enum { BOOT_QUERY_INPUT_MAX = 1536, BOOT_QUERY_OUTPUT_MAX = 256 };

typedef struct BootQuery {
    u64 offset, length, argument;
    u32 operation, reserved;
    u8 input[BOOT_QUERY_INPUT_MAX];
} BootQuery;

typedef struct BootQueryResult {
    u64 value;
    u32 status, cpu;
    u32 size;
    u8 output[BOOT_QUERY_OUTPUT_MAX];
} BootQueryResult;
_Static_assert(sizeof(BootQuery) <= 4096, "query command fits on the argument page");
enum { BOOT_JOB_STATUS, BOOT_JOB_WAIT, BOOT_JOB_PREEMPTIONS, BOOT_JOB_NEXT };

enum { BOOT_PROC_MAX = BOOT_MAX_CPUS + BOOT_BACKGROUND_MAX + 4, BOOT_PROC_NAME = 24 };
enum {
    BOOT_PROC_RUNNING, BOOT_PROC_READY, BOOT_PROC_CONSOLE, BOOT_PROC_NET, BOOT_PROC_CHILD,
    BOOT_PROC_JOB, BOOT_PROC_QUERY, BOOT_PROC_SLEEP, BOOT_PROC_WORKER_IDLE, BOOT_PROC_DONE
};
#define BOOT_PROC_NO_CPU ((u32)-1)
typedef struct BootProcess {
    u64 pid, parent, run_ns, private_kib, reserved_kib, shared_kib;
    u64 ready_ns, max_ready_ns, blocked_ns, ap_ticks;
    u32 cpu, state, job, status, preemptions;
    char name[BOOT_PROC_NAME];
} BootProcess;

typedef struct BootProcessList {
    u64 now_ns;
    u64 job_full;
    u32 count, jobs_used, jobs_peak;
    BootProcess rows[BOOT_PROC_MAX];
} BootProcessList;

typedef struct BootSchedSample {
    u64 start, end;
    u32 checksum;
} BootSchedSample;

typedef struct BootSchedResult {
    u64 queued, assigned;
    BootSchedSample sample;
    u32 id, cpu, promoted;
} BootSchedResult;

typedef struct BootArgs {
    u32 count;
    char word[BOOT_ARG_MAX][BOOT_WORD];
    char output[BOOT_WORD];
    bool append;
} BootArgs;

enum { BOOT_CAPTURE_MAX = 8192 };
typedef struct BootCapture {
    BootArgs args;
    usize size;
    bool truncated;
    char data[BOOT_CAPTURE_MAX];
} BootCapture;

typedef struct BootFile {
    char name[BOOT_WORD];
    u8 data[BOOT_FILE_MAX];
} BootFile;

enum { BOOT_NET_DEFAULT, BOOT_NET_STATIC, BOOT_NET_DHCP };
typedef struct BootNetConfig {
    u32 address, mask, gateway, dns, kind, server;
    u64 expires, renew_at, rebind_at;
} BootNetConfig;
enum { BOOT_NET_ABSENT, BOOT_NET_UNSUPPORTED, BOOT_NET_INACTIVE, BOOT_NET_UNKNOWN, BOOT_NET_DOWN, BOOT_NET_UP };
typedef struct BootNetInfo {
    BootNetConfig config;
    u32 state, driver;
} BootNetInfo;

enum { BOOT_LOG_TEXT = 112 };
typedef struct BootLog {
    u64 micros;
    char text[BOOT_LOG_TEXT];
} BootLog;

enum { BOOT_NET_BATCH_MAX = 8, BOOT_NET_FRAME_MAX = 1514 };
enum { BOOT_NET_ICMP = 1, BOOT_NET_TCP = 6, BOOT_NET_UDP = 17, BOOT_NET_ARP = 0x806 };
#define BOOT_NET_ENDPOINT(protocol, id) (((u32)(protocol) << 16) | (u32)(id))
#define BOOT_NET_NO_DEADLINE ((usize)-1)
enum { BOOT_NET_IDLE_DRAIN = 1 };
enum {
    BOOT_NET_DMA_BYTES, BOOT_NET_IRQS, BOOT_NET_TIMER_ARMS, BOOT_NET_IRQ_WAITS,
    BOOT_NET_TX_FULL, BOOT_NET_TX_RESETS, BOOT_NET_TX_PEAK, BOOT_NET_EVENT_IDX,
    BOOT_NET_QUEUE_PUBLISHES, BOOT_NET_RX_KICKS, BOOT_NET_TX_KICKS,
    BOOT_NET_QUEUE_FRAMES, BOOT_NET_ENDPOINT_DROPS, BOOT_NET_TX_COMPLETED,
    BOOT_NET_RX_ACCEPTED, BOOT_NET_RX_REJECTED, BOOT_NET_RX_RING_FAULTS,
    BOOT_NET_USB_TX_TRANSFERS, BOOT_NET_USB_RX_TRANSFERS, BOOT_NET_LINK_MBPS, BOOT_NET_LINK_CHANGES,
    BOOT_NET_GIGABIT, BOOT_NET_LOCAL_WAKES, BOOT_NET_RX_HANDOFFS, BOOT_NET_AP_REPOLLS,
    BOOT_NET_STAT_COUNT
};
enum {
    BOOT_NET_GIGABIT_LOCAL = 1, BOOT_NET_GIGABIT_PEER_VALID = 2,
    BOOT_NET_GIGABIT_PEER = 4, BOOT_NET_GIGABIT_FAULT = 8,
};
typedef struct BootNetFrame {
    u32 len;
    u32 tail_len;
    const u8 *tail;
    u8 bytes[BOOT_NET_FRAME_MAX];
    u64 delivered_ns; /* Trace builds: kernel delivery on RX; TX timing requested if nonzero. */
    u64 device_ns;    /* Trace builds: kernel RX observation or successful TX enqueue. */
} BootNetFrame;

enum {
    BOOT_TRAFFIC_TOTAL, BOOT_TRAFFIC_ARP, BOOT_TRAFFIC_DHCP, BOOT_TRAFFIC_DNS, BOOT_TRAFFIC_ICMP4,
    BOOT_TRAFFIC_TCP4, BOOT_TRAFFIC_UDP4, BOOT_TRAFFIC_IPV4_OTHER, BOOT_TRAFFIC_IPV6, BOOT_TRAFFIC_ETH_OTHER,
    BOOT_TRAFFIC_UNICAST, BOOT_TRAFFIC_MULTICAST, BOOT_TRAFFIC_BROADCAST, BOOT_TRAFFIC_COUNT
};
typedef struct BootTrafficCount {
    u64 frames, bytes;
} BootTrafficCount;
enum { BOOT_NET_LATENCY_BINS = 6 };
typedef struct BootNetLatency {
    u64 count[BOOT_NET_LATENCY_BINS];
} BootNetLatency;
static inline void boot_net_latency_record(BootNetLatency *hist, u64 ns) {
    static const u32 bounds[] = {10000, 50000, 100000, 250000, 1000000};
    usize bin = 0;
    while (bin < sizeof bounds / sizeof *bounds && ns > bounds[bin]) bin++;
    hist->count[bin]++;
}
typedef struct BootNetTraffic {
    BootTrafficCount rx[BOOT_TRAFFIC_COUNT], tx[BOOT_TRAFFIC_COUNT];
    u64 polls, empty_polls, budget_hits, service_ns, timer_waits, irq_waits, interrupts, endpoint_drops;
    u64 rx_endpoint_loans, rx_endpoint_loan_fallbacks;
    u64 timer_wakes, polling_wakes;
    BootNetLatency irq_to_endpoint;
} BootNetTraffic;

#ifdef __x86_64__
static inline i64 boot_call(usize number, usize arg, usize len) {
    i64 result;
    __asm__ volatile("syscall"
                     : "=a"(result), "+D"(arg), "+S"(len)
                     : "a"(number)
                     : "rcx", "rdx", "r8", "r9", "r10", "r11", "cc", "memory");
    return result;
}

#define BOOT_PRINT(text) boot_call(BOOT_WRITE, (usize)(text), sizeof(text) - 1)
#define BOOT_WARN(text) boot_call(BOOT_ERROR, (usize)(text), sizeof(text) - 1)
#define BOOT_MAIN _Noreturn __attribute__((section(".text.start")))

static inline _Noreturn void boot_exit(usize status) {
    boot_call(BOOT_EXIT, status, 0);
    __builtin_trap();
}
#endif
#endif

#endif
