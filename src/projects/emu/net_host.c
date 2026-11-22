#include "pc.h"

#if defined(__APPLE__)
#include "darwin.h"
#define HOST_CALL darwin_call
enum {
    SOCKET = D_SOCKET, BIND = D_BIND, CONNECT = D_CONNECT, READ = D_READ, WRITE = D_WRITE,
    AGAIN = 35, ADDR_FIRST = 16, ADDR_SECOND = 2, SOCKET_FLAGS = 0,
};
#else
#include "linux.h"
#define HOST_CALL sys6
enum {
    SOCKET = SYS_SOCKET, BIND = SYS_BIND, CONNECT = SYS_CONNECT, READ = SYS_READ, WRITE = SYS_WRITE,
    AGAIN = 11, ADDR_FIRST = 2, ADDR_SECOND = 0, SOCKET_FLAGS = 0x80800,
};
#endif

static bool udp_send(void *arg, const u8 *frame, u32 size) {
    i64 r, fd = *(i64 *)arg;
    do r = HOST_CALL(WRITE, (u64)fd, (usize)frame, size, 0, 0, 0); while (r == -4);
    if (r == -AGAIN) return false;
    if (r < 0) die_os("emu: send loopback Ethernet datagram", (u32)-r);
    if (r != size) die("emu: short loopback Ethernet datagram write");
    return true;
}

static u32 udp_receive(void *arg, u8 *frame) {
    u8 datagram[PC_FRAME_MAX + 1];
    i64 r, fd = *(i64 *)arg;
    do r = HOST_CALL(READ, (u64)fd, (usize)datagram, sizeof datagram, 0, 0, 0); while (r == -4);
    if (r == -AGAIN) return 0;
    if (r < 0) die_os("emu: receive loopback Ethernet datagram", (u32)-r);
    if (r < PC_FRAME_MIN || r > PC_FRAME_MAX) die("emu: invalid loopback Ethernet datagram size");
    memcpy(frame, datagram, (usize)r);
    return (u32)r;
}

static void socket_addr(u64 operation, u64 fd, u16 port, const char *what) {
    u8 address[16] = {ADDR_FIRST, ADDR_SECOND, (u8)(port >> 8), (u8)port, 127, 0, 0, 1};
    i64 r = HOST_CALL(operation, fd, (usize)address, sizeof address, 0, 0, 0);
    if (r < 0) die_os(what, (u32)-r);
}

void pc_attach_udp(Pc *pc, u16 local, u16 peer, i64 *socket) {
    i64 fd = HOST_CALL(SOCKET, 2, 2 | SOCKET_FLAGS, 0, 0, 0, 0);
    if (fd < 0) die_os("emu: open loopback Ethernet socket", (u32)-fd);
#if defined(__APPLE__)
    i64 status = darwin_call(D_FCNTL, (u64)fd, 4, 4, 0, 0, 0); // F_SETFL, O_NONBLOCK.
    if (status < 0) die_os("emu: set loopback socket nonblocking", (u32)-status);
#endif
    socket_addr(BIND, (u64)fd, local, "emu: bind loopback Ethernet socket");
    socket_addr(CONNECT, (u64)fd, peer, "emu: connect loopback Ethernet peer");
    *socket = fd;
    pc_attach_net(pc, udp_send, udp_receive, socket);
}
