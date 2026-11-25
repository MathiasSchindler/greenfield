#include "../net_commands.h"
#include "tcp_greenfield.h"

static usize read_header(u64 connection, char *request, usize capacity, u64 end) {
    usize used = 0, scan = 0;
    while (used < capacity && time_ns() < end) {
        tcp_pump();
        i64 n = tcp_recv(connection, request + used, capacity - used);
        if (n == TCP_AGAIN) {
            tcp_wait(end);
            continue;
        }
        if (n <= 0) return 0;
        used += (usize)n;
        while (scan + 4 <= used) {
            if (!memcmp(request + scan, "\r\n\r\n", 4)) return scan + 4;
            scan++;
        }
    }
    return 0;
}

BOOT_MAIN void _start(const BootArgs *args) {
    u32 port = 8080;
    if (args->count > 2 || (args->count == 2 && !net_number(args->word[1], 65535, &port))) {
        BOOT_WARN("usage: httpcheck [PORT]\n");
        boot_exit(2);
    }
    if (!tcp_listen_requests((u16)port)) die("httpcheck: cannot listen; run dhcp and check the port");
    Out out = {0};
    out_text(&out, "httpcheck: listening on port ");
    out_u64(&out, port);
    out_text(&out, " for one request\n");
    out_flush(&out, 1);

    i64 connection = TCP_AGAIN;
    u64 end = time_ns() + 60 * NET_SECOND;
    while (time_ns() < end) {
        tcp_pump();
        connection = tcp_accept();
        if (connection != TCP_AGAIN) break;
        tcp_wait(end);
    }
    if (connection < 0) die("httpcheck: no HTTP request received before timeout");
    u64 handle = (u64)connection;
    char request[2048];
    bool get = read_header(handle, request, sizeof request, time_ns() + 5 * NET_SECOND) >= 18 &&
               !memcmp(request, "GET / HTTP/1.", 13) &&
               (request[13] == '0' || request[13] == '1') && !memcmp(request + 14, "\r\n", 2);
    static const char ok[] = "HTTP/1.1 200 OK\r\nContent-Type: text/plain\r\n"
                             "Content-Length: 17\r\nConnection: close\r\n\r\n"
                             "greenfield guest\n";
    static const char invalid[] = "HTTP/1.1 400 Bad Request\r\nContent-Length: 0\r\nConnection: close\r\n\r\n";
    const char *response = get ? ok : invalid;
    usize bytes = get ? sizeof ok - 1 : sizeof invalid - 1;
    if (tcp_send(handle, response, bytes) != (i64)bytes) die("httpcheck: could not queue HTTP response");
    tcp_finish(handle);
    end = time_ns() + 3 * NET_SECOND;
    for (;;) {
        tcp_pump();
        i64 status = tcp_finish_status(handle);
        if (!status) break;
        if (status == TCP_CLOSED) die("httpcheck: TCP connection closed before the response was acknowledged");
        if (time_ns() >= end) die("httpcheck: timed out waiting for the peer to acknowledge the response and FIN");
        tcp_wait(end);
    }
    tcp_close(handle);
    BOOT_PRINT("httpcheck: response sent\n");
    boot_exit(get ? 0 : 1);
}
