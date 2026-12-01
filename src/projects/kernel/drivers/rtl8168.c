#include "rtl8168.h"
#ifdef UEFI_RTL8168_MSI
#include "pci_irq.h"
#include "net.h"
#endif
#ifdef UEFI_RTL8168_NET
#include "kernel.h"
#ifdef UEFI_AMDVI
#include "amdvi.h"
#endif
#endif

enum { PCI_COMMAND_MEMORY = 2 };
enum { MAC_ADDRESS = 0, CHIP_COMMAND = 0x37, TX_CONFIG = 0x40, PHY_STATUS = 0x6c };
enum { PHY_FULL_DUPLEX = 1, PHY_LINK_UP = 2, PHY_SPEED_10 = 4, PHY_SPEED_100 = 8, PHY_SPEED_1000_FULL = 16,
       PHY_SPEED_MASK = PHY_SPEED_10 | PHY_SPEED_100 | PHY_SPEED_1000_FULL };

bool rtl8168_matches(const PciDevice *dev) {
    return dev->vendor == 0x10ec && dev->device == 0x8168 && dev->class_code == 0x020000;
}

static void read_caps(const PciDevice *dev, BootRtl8168Info *info) {
    u64 caps;
    if (!pci_capabilities(dev, &caps)) return;
    u8 pm = pci_capability(dev, caps, PCI_CAP_PM);
    if (pm && pm <= 0xf8) {
        u32 pmcsr = pci_read32(dev, (usize)pm + 4);
        if (pmcsr != (u32)-1) info->power = (u8)(pmcsr & 3);
    }
    info->msi = pci_capability(dev, caps, PCI_CAP_MSI);
    info->pcie = pci_capability(dev, caps, PCI_CAP_PCIE);
    info->msix = pci_capability(dev, caps, PCI_CAP_MSIX);
}

void rtl8168_read_pci(const PciDevice *dev, BootRtl8168Info *info) {
    u32 command = pci_read32(dev, 4);
    *info = (BootRtl8168Info){
        .bus = dev->bus, .slot = dev->slot, .function = dev->function, .revision = dev->revision,
        .pci_command = (u16)command, .pci_status = (u16)(command >> 16),
        .state = BOOT_RTL8168_LAYOUT, .power = BOOT_RTL8168_POWER_UNKNOWN,
    };
    if (pci_read32(dev, 0x0c) & 0x007f0000u) return;
    u32 subsystem = pci_read32(dev, 0x2c);
    info->subsystem_vendor = (u16)subsystem;
    info->subsystem_device = (u16)(subsystem >> 16);
    for (usize i = 0; i < 6; i++) info->bars[i] = pci_read32(dev, 0x10 + i * 4);
    read_caps(dev, info);

    // Only the captured 8168H layout: a port BAR0, no BAR1, and 64-bit MMIO BAR2.
    if (dev->revision != 0x15 || !(info->bars[0] & 1) || info->bars[1] ||
        (info->bars[2] & 7) != 4) return;
    info->bar2 = (u64)info->bars[3] << 32 | (info->bars[2] & ~15u);
    if (!info->bar2) info->state = BOOT_RTL8168_BAD_BAR;
    else if (!(command & PCI_COMMAND_MEMORY)) info->state = BOOT_RTL8168_MEM_OFF;
    else if (info->power != 0) info->state = BOOT_RTL8168_POWER;
    else info->state = BOOT_RTL8168_PCI_ONLY;
}

static u8 read_link(u8 phy) {
    if (phy == 0xff) return 0;
    if (!(phy & PHY_LINK_UP)) return BOOT_RTL8168_LINK_VALID;
    u8 link = BOOT_RTL8168_LINK_VALID | BOOT_RTL8168_LINK_UP;
    switch (phy & PHY_SPEED_MASK) {
    case PHY_SPEED_10: link |= BOOT_RTL8168_SPEED_10; break;
    case PHY_SPEED_100: link |= BOOT_RTL8168_SPEED_100; break;
    case PHY_SPEED_1000_FULL: return link | BOOT_RTL8168_SPEED_1000 | BOOT_RTL8168_LINK_FULL;
    default: return link;
    }
    return link | (phy & PHY_FULL_DUPLEX ? BOOT_RTL8168_LINK_FULL : 0);
}

void rtl8168_read_registers(const volatile u8 *mmio, BootRtl8168Info *info) {
    info->link = 0;
    info->tx_config = *(const volatile u32 *)(mmio + TX_CONFIG);
    if (info->tx_config == (u32)-1) {
        info->state = BOOT_RTL8168_UNREADABLE;
        return;
    }
    info->xid = (u16)(info->tx_config >> 20 & 0xfcf);
    if (info->xid != 0x541) {
        info->state = BOOT_RTL8168_OTHER_XID;
        return;
    }
    info->chip_command = mmio[CHIP_COMMAND];
    info->phy_status = mmio[PHY_STATUS];
    info->link = read_link(info->phy_status);
    for (usize i = 0; i < sizeof info->mac; i++) info->mac[i] = mmio[MAC_ADDRESS + i];
    info->state = BOOT_RTL8168_REGISTERS;
}

#if defined(UEFI_RTL8168_TEST) || defined(UEFI_RTL8168_NET)
enum {
    PCI_BUS_MASTER = 4, PCI_INTX_OFF = 0x400, PCI_TRANSACTIONS_PENDING = 1u << 21,
    TX_RING = 0x20, RX_RING = 0xe4, TX_POLL = 0x38, IRQ_MASK = 0x3c, IRQ_STATUS = 0x3e,
    RX_CONFIG = 0x44, CFG_LOCK = 0x50, GPHY_OCP = 0xb8,
    RX_LIMIT = 0xda, CPLUS = 0xe0, IRQ_COALESCE = 0xe2,
    TX_LIMIT = 0xec, MAC_MISC = 0xf0, RX_GATE = 1u << 19,
    RESET = 0x10, RX_ENABLE = 8, TX_ENABLE = 4, TX_KICK = 0x40,
    TX_SHORT_IFG = 3u << 24, TX_DMA_BURST = 7u << 8, TX_AUTO_FIFO = 1u << 7,
    RX_FETCH = (1u << 15) | (1u << 14), RX_EARLY_OFF = 1u << 11, RX_DMA_BURST = 7u << 8,
    RX_OWN_MAC = 2, RX_BROADCAST = 8, IRQ_LINK_CHANGE = 0x20,
    PHY_BMCR = 0xa400,
    BMCR_RESET = 1u << 15, BMCR_LOOPBACK = 1u << 14, BMCR_AN_ENABLE = 1u << 12,
    BMCR_POWER_DOWN = 1u << 11, BMCR_ISOLATE = 1u << 10, BMCR_AN_RESTART = 1u << 9,
    RX_BYTES = 2048, FRAME_BYTES = 60, FCS_BYTES = 4,
    RX_ERROR = 0x780000, RX_LENGTH = 0x3fff,
    DESC_END = 1u << 30, DESC_FIRST = 1u << 29, DESC_LAST = 1u << 28,
    DESC_SINGLE = DESC_FIRST | DESC_LAST,
};
#define DESC_OWN (1u << 31)
#define OCP_FLAG (1u << 31)
#define RTL_CONTROL_NS 20000000ull
#define RTL_OCP_POLL_NS 25000ull
#define RTL_PHY_RESUME_NS 20000000ull
#define RTL_LINK_POLL_NS 10000000ull
#define RTL_LINK_NS 5000000000ull
#define RTL_TX_NS 100000000ull
#define RTL_RX_NS 1000000000ull
#define RTL_LOAD_NS 15000000000ull
#define RTL_READY_NS 250000000ull

#ifdef UEFI_RTL8168_NET
enum { TX_COUNT = 32, RX_COUNT = 64 };
#else
enum { TX_COUNT = 4, RX_COUNT = 4 };
static const u8 probe_signature[] = {'G', 'F', 'R', 'T', 'L', '1'};
#endif

typedef struct RtlDescriptor {
    u32 status, options;
    u64 address;
} RtlDescriptor;
_Static_assert(sizeof(RtlDescriptor) == 16, "RTL8168 DMA descriptor layout");

/* These UEFI image addresses are identity-mapped, and never enter the page allocator. */
#ifdef UEFI_AMDVI
#define RTL_DMA __attribute__((section(".dma.rtl")))
#define RTL_TX_DMA __attribute__((section(".dma.rtl.tx")))
#else
#define RTL_DMA
#define RTL_TX_DMA
#endif
static RTL_DMA _Alignas(256) volatile RtlDescriptor tx_ring[TX_COUNT];
/* Leave a CPU-owned descriptor immediately after EOR and keep any writeback there off driver state. */
static RTL_DMA _Alignas(4096) volatile struct {
    RtlDescriptor ring[RX_COUNT];
    RtlDescriptor padding[256];
} rx_dma;
static RTL_TX_DMA _Alignas(256) u8 tx_buffers[TX_COUNT][RX_BYTES];
#ifdef UEFI_RTL8168_RX_LOAN
enum { RX_SPARES = 8 };
static u8 rx_slot[RX_COUNT], rx_spares[RX_SPARES];
static u32 rx_spare_count;
static bool rx_initialized;
#define RX_BUFFER(slot) rx_buffers[rx_slot[slot]]
#else
enum { RX_SPARES = 0 };
#define RX_BUFFER(slot) rx_buffers[slot]
#endif
static RTL_DMA _Alignas(256) u8 rx_buffers[RX_COUNT + RX_SPARES][RX_BYTES];
static bool dma_unconfirmed;

static volatile u16 *reg16(volatile u8 *mmio, usize offset) {
    return (volatile u16 *)(mmio + offset);
}

static volatile u32 *reg32(volatile u8 *mmio, usize offset) {
    return (volatile u32 *)(mmio + offset);
}

static bool pci_command(const PciDevice *dev, u16 command) {
    pci_write16(dev, 4, command);
    return (u16)pci_read32(dev, 4) == command;
}

static bool wait_pci_idle(const PciDevice *dev, u8 pcie, u64 (*now)(void)) {
    u64 start = now();
    do {
        u32 status = pci_read32(dev, (usize)pcie + 8);
        if (status == (u32)-1) break;
        if (!(status & PCI_TRANSACTIONS_PENDING)) return true;
        cpu_relax();
    } while (now() - start < RTL_CONTROL_NS);
    return false;
}

static bool reset_nic(volatile u8 *mmio, u64 (*now)(void)) {
    *reg16(mmio, IRQ_MASK) = 0;
    mmio[CHIP_COMMAND] = RESET;
    u64 start = now();
    do {
        u8 command = mmio[CHIP_COMMAND];
        if (command == 0xff) break;
        if (!(command & (RESET | RX_ENABLE | TX_ENABLE))) {
            *reg16(mmio, IRQ_MASK) = 0;
            *reg16(mmio, IRQ_STATUS) = 0xffff;
            return true;
        }
        cpu_relax();
    } while (now() - start < RTL_CONTROL_NS);
    return false;
}

static void delay(u64 (*now)(void), u64 ns) {
    u64 start = now();
    while (now() - start < ns) cpu_relax();
}

static u32 phy_ocp(volatile u8 *mmio, u32 command, u64 (*now)(void)) {
    volatile u32 *ocp = reg32(mmio, GPHY_OCP);
    *ocp = command;
    u64 start = now();
    do {
        delay(now, RTL_OCP_POLL_NS);
        u32 status = *ocp;
        if (status == (u32)-1) break;
        if ((status ^ command) & OCP_FLAG) return status;
    } while (now() - start < RTL_CONTROL_NS);
    return (u32)-1;
}

static bool restart_phy(volatile u8 *mmio, u64 (*now)(void)) {
    const u32 bmcr = (u32)PHY_BMCR << 15;
    u16 control = (u16)phy_ocp(mmio, bmcr, now);
    if (control & BMCR_RESET) return false;
    if (control & BMCR_POWER_DOWN) {
        control &= (u16)~(BMCR_POWER_DOWN | BMCR_AN_RESTART);
        if (phy_ocp(mmio, OCP_FLAG | bmcr | control, now) == (u32)-1) return false;
    }
    // The internal PHY may not accept a restart immediately after resume.
    delay(now, RTL_PHY_RESUME_NS);
    control &= (u16)~(BMCR_ISOLATE | BMCR_LOOPBACK);
    return phy_ocp(mmio, OCP_FLAG | bmcr | control | BMCR_AN_ENABLE | BMCR_AN_RESTART, now) != (u32)-1;
}

static void ring_address(volatile u8 *mmio, usize offset, const volatile RtlDescriptor *ring) {
    u64 address = (usize)ring;
    *reg32(mmio, offset + 4) = (u32)(address >> 32);
    *reg32(mmio, offset) = (u32)address;
}

static bool unicast_mac(const u8 *mac) {
    u8 bits = 0;
    for (usize i = 0; i < 6; i++) bits |= mac[i];
    return bits && !(mac[0] & 1);
}

static void prepare_rings(volatile u8 *mmio, const u8 *mac) {
    for (usize i = 0; i < TX_COUNT; i++) {
        u32 end = i == TX_COUNT - 1 ? DESC_END : 0;
        tx_ring[i] = (RtlDescriptor){.status = end, .address = (usize)tx_buffers[i]};
    }
#ifdef UEFI_RTL8168_RX_LOAN
    // A restart must not rearm buffers still held in endpoint queues.
    if (!rx_initialized) {
        for (u32 i = 0; i < RX_COUNT; i++) rx_slot[i] = (u8)i;
        for (u32 i = 0; i < RX_SPARES; i++) rx_spares[i] = (u8)(RX_COUNT + i);
        rx_spare_count = RX_SPARES;
        rx_initialized = true;
    }
#endif
    for (usize i = 0; i < RX_COUNT; i++) {
        u32 end = i == RX_COUNT - 1 ? DESC_END : 0;
        rx_dma.ring[i] = (RtlDescriptor){.status = DESC_OWN | end | RX_BYTES, .address = (usize)RX_BUFFER(i)};
    }
    for (usize i = 0; i < sizeof rx_dma.padding / sizeof *rx_dma.padding; i++)
        rx_dma.padding[i] = (RtlDescriptor){0};
    mmio[CFG_LOCK] = 0xc0;
#ifdef UEFI_RTL8168_NET
    // Restore the receive address filter after taking over from firmware.
    *reg32(mmio, MAC_ADDRESS + 4) = (u32)mac[4] | (u32)mac[5] << 8;
    (void)*reg32(mmio, MAC_ADDRESS + 4);
    *reg32(mmio, MAC_ADDRESS) = (u32)mac[0] | (u32)mac[1] << 8 | (u32)mac[2] << 16 | (u32)mac[3] << 24;
    (void)*reg32(mmio, MAC_ADDRESS);
#else
    (void)mac;
#endif
    *reg16(mmio, CPLUS) &= (u16)~0x60u; /* RX checksum and VLAN offload are not used. */
    *reg16(mmio, IRQ_COALESCE) = 0;
    *reg16(mmio, RX_LIMIT) = RX_BYTES;
    mmio[TX_LIMIT] = 0x27;
    ring_address(mmio, TX_RING, tx_ring);
    ring_address(mmio, RX_RING, rx_dma.ring);
    mmio[CFG_LOCK] = 0;
    *reg32(mmio, MAC_MISC) &= ~((u32)RX_GATE);
    __atomic_thread_fence(__ATOMIC_RELEASE);
}

static void release_rx(u32 slot) {
    rx_dma.ring[slot].options = 0;
    __atomic_thread_fence(__ATOMIC_RELEASE);
    rx_dma.ring[slot].status = DESC_OWN | (slot == RX_COUNT - 1 ? DESC_END : 0) | RX_BYTES;
}

static void enable_datapath(volatile u8 *mmio, u32 accept) {
#ifdef UEFI_RTL8168_NET
    // Keep RX closed and select legacy descriptors before enabling the engines.
    *reg32(mmio, RX_CONFIG) = RX_FETCH | RX_EARLY_OFF | RX_DMA_BURST;
    (void)*reg32(mmio, RX_CONFIG);
#endif
    mmio[CHIP_COMMAND] = RX_ENABLE | TX_ENABLE;
    *reg32(mmio, TX_CONFIG) = TX_SHORT_IFG | TX_DMA_BURST | TX_AUTO_FIFO;
    *reg32(mmio, RX_CONFIG) = RX_FETCH | RX_EARLY_OFF | RX_DMA_BURST | accept;
}

typedef struct RtlOwner {
    const PciDevice *dev;
    volatile u8 *mmio;
    u64 (*now)(void);
    u16 restore, owned;
    u8 pcie;
} RtlOwner;

static bool supported(const PciDevice *dev, const BootRtl8168Info *info) {
    return (info->state == BOOT_RTL8168_PCI_ONLY || info->state == BOOT_RTL8168_MEM_OFF) &&
        info->power == 0 && info->subsystem_vendor == 0x17aa && info->subsystem_device == 0x3728 &&
        info->pcie && info->pcie <= 0xf4 && info->pci_command != 0xffff &&
        !(info->msi && (pci_read32(dev, info->msi) & (1u << 16))) &&
        !(info->msix && (pci_read32(dev, info->msix) & (1u << 31)));
}

static bool fence(RtlOwner *owner) {
    return pci_command(owner->dev, owner->owned) && wait_pci_idle(owner->dev, owner->pcie, owner->now);
}

static void stop_dma(RtlOwner *owner, bool reset) {
    if (!fence(owner)) dma_unconfirmed = true;
    if (reset && !reset_nic(owner->mmio, owner->now)) dma_unconfirmed = true;
    if (!pci_command(owner->dev, owner->restore)) dma_unconfirmed = true;
}

static i64 start_dma(RtlOwner *owner, const PciDevice *dev, volatile u8 *mmio, BootRtl8168Info *info,
                     u64 (*now)(void), bool require_link, const u8 *known_mac) {
    if (dma_unconfirmed) return BOOT_RTL8168_TEST_STOP;
    if (!supported(dev, info)) return BOOT_RTL8168_TEST_PCI;
    u16 restore = info->pci_command & (u16)~PCI_BUS_MASTER;
    *owner = (RtlOwner){dev, mmio, now, restore, restore | PCI_COMMAND_MEMORY | PCI_INTX_OFF, info->pcie};
    if (!fence(owner)) {
        dma_unconfirmed = !pci_command(dev, restore);
        return dma_unconfirmed ? BOOT_RTL8168_TEST_STOP : BOOT_RTL8168_TEST_PCI;
    }
    rtl8168_read_registers(mmio, info);
    if (info->state != BOOT_RTL8168_REGISTERS || !unicast_mac(known_mac ? known_mac : info->mac)) {
        stop_dma(owner, false);
        return dma_unconfirmed ? BOOT_RTL8168_TEST_STOP : BOOT_RTL8168_TEST_IDENTITY;
    }
    if (known_mac) for (usize i = 0; i < sizeof info->mac; i++) info->mac[i] = known_mac[i];
    i64 result = BOOT_RTL8168_TEST_RESET;
    if (!reset_nic(mmio, now)) goto fail;
    if (!(read_link(mmio[PHY_STATUS]) & BOOT_RTL8168_LINK_UP)) {
        result = BOOT_RTL8168_TEST_PHY;
        if (!restart_phy(mmio, now)) goto fail;
        u64 start = now();
        while (!(read_link(mmio[PHY_STATUS]) & BOOT_RTL8168_LINK_UP)) {
            if (now() - start >= RTL_LINK_NS) {
                if (!require_link) break;
                result = BOOT_RTL8168_TEST_LINK;
                goto fail;
            }
            delay(now, RTL_LINK_POLL_NS);
        }
    }
    prepare_rings(mmio, info->mac);
    if (pci_command(dev, owner->owned | PCI_BUS_MASTER)) return 0;
    result = BOOT_RTL8168_TEST_PCI;
fail:
    stop_dma(owner, true);
    return dma_unconfirmed ? BOOT_RTL8168_TEST_STOP : result;
}
#endif

#ifdef UEFI_RTL8168_TEST
static void prepare_frame(u8 *tx_buffer, const u8 *mac, u64 nonce, usize bytes) {
    for (usize i = 0; i < 6; i++) {
        tx_buffer[i] = 0xff;
        tx_buffer[i + 6] = mac[i];
    }
    tx_buffer[12] = 0x88;
    tx_buffer[13] = 0xb5;
    for (usize i = 0; i < sizeof probe_signature; i++) tx_buffer[14 + i] = probe_signature[i];
    tx_buffer[20] = 1;
    for (usize i = 0; i < 8; i++) tx_buffer[21 + i] = (u8)(nonce >> (8 * i));
    for (usize i = 29; i < bytes; i++)
        tx_buffer[i] = bytes == FRAME_BYTES ? 0 : (u8)(i ^ tx_buffer[21 + (i % 8)]);
}

static bool received_reply(const u8 *frame, const u8 *request, usize bytes) {
    if (!unicast_mac(frame + 6) || frame[20] != 2) return false;
    for (usize i = 0; i < 6; i++) if (frame[i] != request[i + 6]) return false;
    for (usize i = 12; i < bytes; i++) if (i != 20 && frame[i] != request[i]) return false;
    return true;
}

typedef struct RtlExchange {
    volatile u8 *mmio;
    const u8 *mac;
    u64 (*now)(void);
    u64 nonce, start;
    u32 tx, rx;
} RtlExchange;

static i64 exchange_burst(RtlExchange *exchange, u32 bytes, u32 batch, u64 rx_ns, BootRtl8168Load *load) {
    u64 (*now)(void) = exchange->now;
    u32 head = exchange->tx;
    for (u32 i = 0; i < batch; i++)
        prepare_frame(tx_buffers[(head + i) % TX_COUNT], exchange->mac, exchange->nonce++, bytes);
    __atomic_thread_fence(__ATOMIC_RELEASE);
    // Publish the head last, so the NIC cannot see an incomplete burst.
    for (u32 i = batch; i-- > 0;) {
        u32 slot = (head + i) % TX_COUNT;
        tx_ring[slot].status = DESC_OWN | DESC_SINGLE | bytes | (slot == TX_COUNT - 1 ? DESC_END : 0);
    }
    exchange->mmio[TX_POLL] = TX_KICK;

    u64 kick = now();
    for (u32 i = 0; i < batch; i++) {
        u32 slot = (head + i) % TX_COUNT;
        while (tx_ring[slot].status & DESC_OWN) {
            u64 time = now();
            if (time - kick >= RTL_TX_NS || (load && time - exchange->start >= RTL_LOAD_NS))
                return BOOT_RTL8168_TEST_TX;
            cpu_relax();
        }
        if (load) load->transmitted++;
    }
    exchange->tx = (head + batch) % TX_COUNT;

    u32 pending = (1u << batch) - 1;
    u64 wait = now();
    do {
        u32 rx = exchange->rx;
        u32 status = rx_dma.ring[rx].status;
        if (!(status & DESC_OWN)) {
            __atomic_thread_fence(__ATOMIC_ACQUIRE);
            if (load) load->rx_descriptors++;
            if ((status & (DESC_SINGLE | RX_ERROR | RX_LENGTH)) == (DESC_SINGLE | (bytes + FCS_BYTES))) {
                for (u32 i = 0; i < batch; i++) {
                    u32 bit = 1u << i;
                    if (!(pending & bit) || !received_reply(rx_buffers[rx], tx_buffers[(head + i) % TX_COUNT], bytes))
                        continue;
                    pending &= ~bit;
                    if (load) load->received++;
                    break;
                }
            }
            release_rx(rx);
            exchange->rx = (rx + 1) % RX_COUNT;
        } else cpu_relax();
        if (!pending) return 0;
        u64 time = now();
        if (time - wait >= rx_ns || (load && time - exchange->start >= RTL_LOAD_NS))
            return BOOT_RTL8168_TEST_RX;
    } while (true);
}

static i64 exchange_frames(volatile u8 *mmio, const u8 *mac, u64 (*now)(void), BootRtl8168Load *load) {
    enable_datapath(mmio, RX_OWN_MAC);

    RtlExchange exchange = {.mmio = mmio, .mac = mac, .now = now, .nonce = now()};
    if (!load) return exchange_burst(&exchange, FRAME_BYTES, 1, RTL_RX_NS, 0);

    // The USB peer may not be ready to receive at the instant the PHY reports link.
    i64 result = 0;
    for (u32 attempt = 0; attempt < 4; attempt++) {
        result = exchange_burst(&exchange, FRAME_BYTES, 1, RTL_READY_NS, 0);
        if (result != BOOT_RTL8168_TEST_RX) break;
    }
    if (result == BOOT_RTL8168_TEST_RX) result = BOOT_RTL8168_TEST_PEER;
    if (!result) {
        load->ready = 1;
        exchange.start = now();
        // Confirm full-size frames work individually before filling the ring.
        result = exchange_burst(&exchange, BOOT_RTL8168_LOAD_FRAME_BYTES, 1, RTL_RX_NS, load);
        while (!result && load->transmitted < BOOT_RTL8168_LOAD_FRAMES) {
            if (now() - exchange.start >= RTL_LOAD_NS) {
                result = BOOT_RTL8168_TEST_RX;
                break;
            }
            u32 remaining = BOOT_RTL8168_LOAD_FRAMES - load->transmitted;
            u32 batch = remaining < TX_COUNT ? remaining : TX_COUNT;
            result = exchange_burst(&exchange, BOOT_RTL8168_LOAD_FRAME_BYTES, batch, RTL_RX_NS, load);
        }
        load->elapsed_ns = now() - exchange.start;
    }
    load->irq_status = *reg16(mmio, IRQ_STATUS);
    load->phy_status = mmio[PHY_STATUS];
    return result;
}

i64 rtl8168_packet_test(const PciDevice *dev, volatile u8 *mmio, BootRtl8168Info *info,
                        u64 (*now)(void), BootRtl8168Load *load) {
    RtlOwner owner;
    i64 result = start_dma(&owner, dev, mmio, info, now, true, 0);
    if (result) return result;
    result = exchange_frames(mmio, info->mac, now, load);
    stop_dma(&owner, true);
    return dma_unconfirmed ? BOOT_RTL8168_TEST_STOP : result;
}
#endif

#ifdef UEFI_RTL8168_NET
static RtlOwner nic;
static u8 mac_address[6], phy_link;
static bool active, tx_wait, tx_retried, restart_after_tx;
static u32 generation, rx_head, tx_head, tx_tail, tx_pending;
static u64 tx_deadlines[TX_COUNT], tx_retry_until, tx_full, tx_resets;
static u64 tx_completed, rx_accepted, rx_rejected, rx_ring_faults;
#ifdef UEFI_RTL8168_TX_SG
static struct {
    NetDmaSpan span[2];
    const void *owner;
} tx_loans[TX_COUNT];
static bool tx_last[TX_COUNT], tx_loan_wait, tx_loan_ready;
static u32 tx_loan_count;
static u64 tx_loan_bytes;

static void clear_tx_loans(void) {
    for (u32 i = 0; i < TX_COUNT; i++) tx_loans[i].owner = 0;
    tx_loan_count = 0;
    tx_loan_wait = tx_loan_ready = false;
}
#endif
enum { TX_RETRY_NS = 5000000, TX_RETRY_GRACE_NS = 10000000 };
#ifdef UEFI_RTL8168_MSI
enum {
    IRQ_RX = 0x01 | 0x02 | 0x10, IRQ_TX = 0x04 | 0x08,
    IRQ_EVENTS = IRQ_RX | IRQ_TX | IRQ_LINK_CHANGE,
};
static PciInterrupt interrupt;
static bool msi_requested;
#endif

static i64 rtl_start(const PciDevice *dev, volatile u8 *mmio, BootRtl8168Info *info, u64 (*now)(void),
                     const u8 *known_mac) {
    if (active) return BOOT_RTL8168_TEST_PCI;
    i64 result = start_dma(&nic, dev, mmio, info, now, false, known_mac);
    if (result) return result;
    for (usize i = 0; i < 6; i++) mac_address[i] = info->mac[i];
    enable_datapath(mmio, RX_OWN_MAC | RX_BROADCAST);
    *reg16(mmio, IRQ_STATUS) = 0xffff;
    phy_link = read_link(mmio[PHY_STATUS]);
    rx_head = tx_head = tx_tail = tx_pending = 0;
    tx_wait = tx_retried = restart_after_tx = false;
    generation++;
    active = true;
    return 0;
}

i64 rtl8168_start(const PciDevice *dev, volatile u8 *mmio, BootRtl8168Info *info, u64 (*now)(void)) {
    return rtl_start(dev, mmio, info, now, 0);
}

bool rtl8168_active(void) { return active; }

bool rtl8168_stop(void) {
    restart_after_tx = false;
    if (active) {
#ifdef UEFI_RTL8168_MSI
        if (interrupt.route.cpu) {
            rtl8168_disarm();
            pci_interrupt_stop(nic.dev, &interrupt);
        }
#endif
        stop_dma(&nic, true);
#ifdef UEFI_RTL8168_TX_SG
        if (!dma_unconfirmed) clear_tx_loans();
#endif
        active = false;
        generation++;
    }
    return !dma_unconfirmed;
}

void rtl8168_retry_stopped_tx(void) {
    if (!restart_after_tx) return;
    restart_after_tx = false;
    BootRtl8168Info info;
    rtl8168_read_pci(nic.dev, &info);
    i64 status = rtl_start(nic.dev, nic.mmio, &info, nic.now, mac_address);
#ifdef UEFI_RTL8168_MSI
    if (!status && msi_requested) rtl8168_enable_msi();
#endif
    serial_text(status ? "kernel: RTL8168H restart failed after TX stall\n" :
                         "kernel: RTL8168H restarted after TX stall\n");
}

static void observe_link(bool changed) {
    u8 link = read_link(nic.mmio[PHY_STATUS]);
    if (changed || link != phy_link) generation++;
    phy_link = link;
}

u32 rtl8168_generation(void) {
    if (active) {
        u16 status = *reg16(nic.mmio, IRQ_STATUS);
        bool changed = status != 0xffff && (status & IRQ_LINK_CHANGE);
        if (changed) *reg16(nic.mmio, IRQ_STATUS) = IRQ_LINK_CHANGE;
        observe_link(changed);
    }
    return generation;
}

#ifdef UEFI_RTL8168_MSI
static bool tx_interrupt_needed(void) {
#ifdef UEFI_RTL8168_TX_SG
    if (tx_loan_wait) return true;
#endif
    return tx_wait;
}

static void rtl8168_wake(void *context) { (void)context; net_msi_interrupt_ack(); }

void rtl8168_enable_msi(void) {
    msi_requested = true;
    /* This path runs after the experimental NIC is live; do not size BARs. */
    bool enabled = pci_interrupt_start(nic.dev, &interrupt, false, rtl8168_wake, 0);
    serial_text(enabled ? "kernel: RTL8168H MSI enabled\n" :
                          "kernel: RTL8168H MSI unavailable; polling\n");
}

bool rtl8168_msi(void) { return active && interrupt.route.cpu; }

void rtl8168_disarm(void) {
    if (!rtl8168_msi()) return;
    *reg16(nic.mmio, IRQ_MASK) = 0;
    (void)*reg16(nic.mmio, IRQ_MASK);
}

static u16 clear_irq(void) {
    u16 status = *reg16(nic.mmio, IRQ_STATUS);
    if (status == 0xffff || !(status & IRQ_EVENTS)) return 0;
    *reg16(nic.mmio, IRQ_STATUS) = status & IRQ_EVENTS;
    if (status & IRQ_LINK_CHANGE) observe_link(true);
    return status;
}

void rtl8168_arm(void) {
    if (!rtl8168_msi()) return;
    clear_irq();
    *reg16(nic.mmio, IRQ_MASK) = IRQ_RX | IRQ_LINK_CHANGE | (tx_interrupt_needed() ? IRQ_TX : 0);
    __atomic_thread_fence(__ATOMIC_SEQ_CST);
    (void)*reg16(nic.mmio, IRQ_MASK);
}

bool rtl8168_irq_pending(void) {
    if (!rtl8168_msi()) return false;
    u16 status = *reg16(nic.mmio, IRQ_STATUS);
    return (status != 0xffff && (status & *reg16(nic.mmio, IRQ_MASK))) ||
           rtl8168_tx_wake_pending();
}

bool rtl8168_ack(void) {
    if (!rtl8168_msi()) return false;
    rtl8168_disarm();
    u16 status = clear_irq();
    (void)*reg16(nic.mmio, IRQ_STATUS);
    return (status & IRQ_RX) != 0;
}
#endif

bool rtl8168_link(void) {
    (void)rtl8168_generation();
    return active && (phy_link & BOOT_RTL8168_LINK_UP);
}

bool rtl8168_open(u8 *mac) {
    if (!active) return false;
    for (usize i = 0; i < 6; i++) mac[i] = mac_address[i];
    return true;
}

u64 rtl8168_deadline(void) {
    if (!tx_pending || !active) return 0;
    return tx_retried ? tx_retry_until : tx_deadlines[tx_tail] - RTL_TX_NS + TX_RETRY_NS;
}

static void rx_fault(void) {
    rx_ring_faults++;
    serial_text("kernel: RTL8168H RX ring corrupted; stopped networking\n");
    if (!rtl8168_stop()) serial_text("kernel: RTL8168H DMA stop could not be confirmed\n");
}

static bool rx_ring_ok(void) {
    if (!active) return false;
    const volatile RtlDescriptor *guard = &rx_dma.padding[0];
    if (rx_head < RX_COUNT && !guard->status && !guard->options && !guard->address) return true;
    rx_fault();
    return false;
}

static void reap_tx(void) {
    while (tx_pending && !(tx_ring[tx_tail].status & DESC_OWN)) {
#ifdef UEFI_RTL8168_TX_SG
        __atomic_thread_fence(__ATOMIC_ACQUIRE);
        if (tx_loans[tx_tail].owner) {
            tx_loans[tx_tail].owner = 0;
            tx_loan_count--;
            tx_loan_ready |= tx_loan_wait;
            tx_loan_wait = false;
        }
        tx_completed += tx_last[tx_tail];
#else
        tx_completed++;
#endif
        tx_tail = (tx_tail + 1) % TX_COUNT;
        tx_pending--;
    }
}

bool rtl8168_service(u64 now) {
    if (!rx_ring_ok()) return false;
    u32 before = tx_pending;
    reap_tx();
    if (tx_pending != before) {
        tx_retried = false;
        /* RTL8168 can miss a doorbell while retiring an earlier TX descriptor. */
        rtl8168_kick();
    }
    if (tx_pending && now >= rtl8168_deadline()) {
        if (!tx_retried) {
            rtl8168_kick();
            tx_retried = true;
            tx_retry_until = max_size(tx_deadlines[tx_tail], now + TX_RETRY_GRACE_NS);
            return true;
        }
        u32 slot = tx_tail, desc = tx_ring[slot].status;
        if (!(desc & DESC_OWN)) return true;
        u16 isr = *reg16(nic.mmio, IRQ_STATUS);
        u8 poll = nic.mmio[TX_POLL], phy = nic.mmio[PHY_STATUS];
        tx_resets++;
        restart_after_tx = rtl8168_stop();
        serial_text("kernel: RTL8168H TX stalled; slot=0x");
        console_hex(slot, 2);
        serial_text(" desc=0x"); console_hex(desc, 8);
        serial_text(" ISR=0x"); console_hex(isr, 4);
        serial_text(" TxPoll=0x"); console_hex(poll, 2);
        serial_text(" PHY=0x"); console_hex(phy, 2);
        serial_text(restart_after_tx ? "; stopped networking (retry dhcp)\n" : "; DMA stop not confirmed\n");
        return false;
    }
    return true;
}

u64 rtl8168_stat(usize which) {
#ifdef UEFI_RTL8168_TX_SG
    if (which == BOOT_NET_DMA_BYTES) return tx_loan_bytes;
#endif
    if (which == BOOT_NET_TX_FULL) return tx_full;
    if (which == BOOT_NET_TX_RESETS) return tx_resets;
    if (which == BOOT_NET_TX_COMPLETED) return tx_completed;
    if (which == BOOT_NET_RX_ACCEPTED) return rx_accepted;
    if (which == BOOT_NET_RX_REJECTED) return rx_rejected;
    if (which == BOOT_NET_RX_RING_FAULTS) return rx_ring_faults;
    return 0;
}

bool rtl8168_tx_wake_pending(void) {
    if (!active) return false;
    bool completed = tx_pending && !(tx_ring[tx_tail].status & DESC_OWN);
#ifdef UEFI_RTL8168_TX_SG
    if (tx_loan_ready || (tx_loan_wait && completed)) return true;
#endif
    return tx_wait && (tx_pending < TX_COUNT || completed);
}

bool rtl8168_tx_ready(void) {
    bool ready = rtl8168_tx_wake_pending();
    if (ready) {
        tx_wait = false;
#ifdef UEFI_RTL8168_TX_SG
        tx_loan_wait = tx_loan_ready = false;
#endif
    }
    return ready;
}

i64 rtl8168_queue(const u8 *head, usize len, const u8 *tail, usize tail_len) {
    if (!active) return BOOT_NOT_FOUND;
    if (len < 14 || len > BOOT_NET_FRAME_MAX || tail_len > BOOT_NET_FRAME_MAX - len) return BOOT_INVALID;
    if (tx_pending == TX_COUNT) {
        tx_wait = true;
        tx_full++;
        return BOOT_NO_SPACE;
    }
    u32 slot = tx_head;
    for (usize i = 0; i < len; i++) tx_buffers[slot][i] = head[i];
    for (usize i = 0; i < tail_len; i++) tx_buffers[slot][len + i] = tail[i];
    usize size = len + tail_len;
    for (usize i = size; i < FRAME_BYTES; i++) tx_buffers[slot][i] = 0;
#ifdef UEFI_RTL8168_TX_SG
    tx_ring[slot].address = (usize)tx_buffers[slot];
    tx_ring[slot].options = 0;
    tx_last[slot] = true;
#endif
    tx_deadlines[slot] = nic.now() + RTL_TX_NS;
    __atomic_thread_fence(__ATOMIC_RELEASE);
    tx_ring[slot].status = DESC_OWN | DESC_SINGLE | (u32)(size < FRAME_BYTES ? FRAME_BYTES : size) |
                           (slot == TX_COUNT - 1 ? DESC_END : 0);
    tx_head = (slot + 1) % TX_COUNT;
    tx_pending++;
    return (i64)size;
}

#ifdef UEFI_RTL8168_TX_SG
i64 rtl8168_queue_loan(const u8 *head, usize len, const u8 *tail, usize tail_len,
                       const NetDmaSpan *parts, u32 count, const void *owner) {
    if (!active) return BOOT_NOT_FOUND;
    if (len < 14 || len > BOOT_NET_FRAME_MAX || tail_len > BOOT_NET_FRAME_MAX - len ||
        !count || count > 2 || !owner) return BOOT_INVALID;
    usize left = tail_len;
    for (u32 i = 0; i < count; i++) {
        if (!parts[i].len || parts[i].len > left) return BOOT_INVALID;
        left -= parts[i].len;
    }
    if (left) return BOOT_INVALID;
    usize size = len + tail_len;
    if (size < FRAME_BYTES || TX_COUNT - tx_pending <= count)
        return tail ? rtl8168_queue(head, len, tail, tail_len) : BOOT_UNSUPPORTED;
    u32 slot = tx_head;
    for (usize i = 0; i < len; i++) tx_buffers[slot][i] = head[i];
    u64 deadline = nic.now() + RTL_TX_NS;
    u32 first = (u32)len | DESC_FIRST | (slot == TX_COUNT - 1 ? DESC_END : 0);
    tx_ring[slot] = (RtlDescriptor){.status = first, .address = (usize)tx_buffers[slot]};
    tx_last[slot] = false;
    tx_deadlines[slot] = deadline;
    for (u32 i = 0; i < count; i++) {
        slot = (slot + 1) % TX_COUNT;
        bool last = i + 1 == count;
        u32 flags = (last ? DESC_LAST : 0) | (slot == TX_COUNT - 1 ? DESC_END : 0);
        tx_ring[slot] = (RtlDescriptor){.status = DESC_OWN | flags | parts[i].len,
                                      .address = parts[i].addr};
        tx_last[slot] = last;
        tx_deadlines[slot] = deadline;
    }
    tx_loans[slot].span[0] = parts[0];
    tx_loans[slot].span[1] = count == 2 ? parts[1] : (NetDmaSpan){0};
    tx_loans[slot].owner = owner;
    tx_loan_count++;
    tx_loan_bytes += tail_len;
    // OWN on the first descriptor publishes the already prepared chain.
    __atomic_thread_fence(__ATOMIC_RELEASE);
    tx_ring[tx_head].status = first | DESC_OWN;
    tx_head = (slot + 1) % TX_COUNT;
    tx_pending += count + 1;
    return (i64)size;
}

bool rtl8168_loan_busy(u64 addr, usize len) {
    if (!tx_loan_count) return false;
    for (u32 i = 0; i < TX_COUNT; i++) if (tx_loans[i].owner) {
        for (u32 j = 0; j < 2; j++) {
            NetDmaSpan part = tx_loans[i].span[j];
            if (part.len && addr < part.addr + part.len && part.addr < addr + len) return true;
        }
    }
    return false;
}

void rtl8168_wait_loan(void) { tx_loan_wait = true; }

void rtl8168_end(const void *owner) {
    if (!active || !tx_loan_count || !rtl8168_service(nic.now())) return;
    for (u32 i = 0; i < TX_COUNT; i++) if (tx_loans[i].owner == owner) {
        restart_after_tx = rtl8168_stop();
        if (!restart_after_tx) serial_text("kernel: RTL8168H TX loan DMA stop could not be confirmed\n");
        return;
    }
}
#endif

void rtl8168_kick(void) {
    if (active && tx_pending) nic.mmio[TX_POLL] = TX_KICK;
}

bool rtl8168_rx_ready(void) { return rx_ring_ok() && !(rx_dma.ring[rx_head].status & DESC_OWN); }

void rtl8168_rx_release(void) {
    if (!rx_ring_ok()) return;
    u32 slot = rx_head;
    release_rx(slot);
    rx_head = (slot + 1) % RX_COUNT;
}

#ifdef UEFI_RTL8168_RX_LOAN
u8 rtl8168_rx_take(void) {
    if (!rx_spare_count) return 0;
    u32 slot = rx_head;
    u8 loan = (u8)(rx_slot[slot] + 1);
    rx_slot[slot] = rx_spares[--rx_spare_count];
    rx_dma.ring[slot].address = (usize)RX_BUFFER(slot);
    rtl8168_rx_release();
    return loan;
}

const u8 *rtl8168_rx_data(u8 loan) { return rx_buffers[loan - 1]; }

void rtl8168_rx_return(u8 loan) { rx_spares[rx_spare_count++] = (u8)(loan - 1); }
#endif

i64 rtl8168_rx_peek(u8 **frame) {
    for (u32 i = 0; i < RX_COUNT; i++) {
        if (!rx_ring_ok()) return BOOT_NOT_FOUND;
        u32 slot = rx_head;
        u32 status = rx_dma.ring[slot].status;
        if (status & DESC_OWN) break;
        __atomic_thread_fence(__ATOMIC_ACQUIRE);
        if (rx_dma.ring[slot].address != (usize)RX_BUFFER(slot)) {
            rx_fault();
            return BOOT_NOT_FOUND;
        }
        u32 size = status & RX_LENGTH;
        if ((status & (DESC_SINGLE | RX_ERROR)) == DESC_SINGLE &&
            size >= 14 + FCS_BYTES && size <= BOOT_NET_FRAME_MAX + FCS_BYTES) {
            rx_accepted++;
            *frame = RX_BUFFER(slot);
            return (i64)(size - FCS_BYTES);
        }
        rx_rejected++;
        rtl8168_rx_release();
    }
    return 0;
}

static bool ready_device(void) {
    return !rtl8168_active() || rtl8168_rx_ready() || rtl8168_tx_wake_pending();
}

static i64 write_device(const u8 *frame, usize len) {
    i64 status = rtl8168_queue(frame, len, 0, 0);
    rtl8168_kick();
    return status;
}

#ifdef UEFI_AMDVI
static bool service_device(u64 now) {
    u64 resets = rtl8168_stat(BOOT_NET_TX_RESETS);
    bool ready = rtl8168_service(now);
    if (rtl8168_stat(BOOT_NET_TX_RESETS) != resets) amdvi_report_events();
    return ready;
}
#endif

const NetDeviceOps rtl8168_device = {
    .open = rtl8168_open, .link = rtl8168_link, .generation = rtl8168_generation,
#ifdef UEFI_AMDVI
    .service = service_device,
#else
    .service = rtl8168_service,
#endif
    .ready = ready_device, .rx_ready = rtl8168_rx_ready,
    .tx_ready = rtl8168_tx_ready, .deadline = rtl8168_deadline, .rx_peek = rtl8168_rx_peek,
    .rx_release = rtl8168_rx_release, .write = write_device, .kick = rtl8168_kick,
    .stat = rtl8168_stat,
};
#endif
