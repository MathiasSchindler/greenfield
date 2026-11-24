#include "../net_commands.h"
#include "tcp_greenfield.h"

enum { HEADER_MAX = 4096, TRANSFER_SECONDS = 30 };

typedef struct Url {
    char host[BOOT_WORD];
    const char *path, *authority;
    usize authority_len;
    u32 port;
} Url;

static bool url_parse(const char *text, Url *url) {
    if (memcmp(text, "http://", 7)) return false;
    const char *start = text + 7, *end = start;
    while (*end && *end != '/' && *end != '?') end++;
    if (end == start) return false;
    const char *colon = end;
    for (const char *p = start; *p; p++) {
        u8 c = (u8)*p;
        if (c <= 32 || c >= 127 || c == '#') return false;
        if (p >= end) continue;
        if (c == ':' && colon == end) colon = p;
        else if (!(c >= 'a' && c <= 'z') && !(c >= 'A' && c <= 'Z') &&
                 !(c >= '0' && c <= '9') && c != '.' && c != '-') return false;
    }
    if (colon == start) return false;
    *url = (Url){.path = end, .authority = start, .authority_len = (usize)(end - start), .port = 80};
    memcpy(url->host, start, (usize)(colon - start));
    if (colon != end) {
        char port[BOOT_WORD] = {0};
        memcpy(port, colon + 1, (usize)(end - colon - 1));
        if (!net_number(port, 65535, &url->port)) return false;
    }
    return true;
}

static bool header_name(const char *text, const char *name) {
    for (; *name; name++, text++) {
        char c = *text;
        if (c >= 'A' && c <= 'Z') c = (char)(c + ('a' - 'A'));
        if (c != *name) return false;
    }
    return *text == ':';
}

static u64 content_bytes(const char *header, usize length, bool head) {
    if (length < 16 || memcmp(header, "HTTP/1.", 7) ||
        (header[7] != '0' && header[7] != '1') || header[8] != ' ' ||
        header[9] < '1' || header[9] > '5' || header[10] < '0' || header[10] > '9' ||
        header[11] < '0' || header[11] > '9' || (header[12] != ' ' && header[12] != '\r'))
        die("curl: invalid HTTP status line");
    if (header[9] != '2') {
        BOOT_WARN("curl: HTTP status ");
        write_all(2, header + 9, 3);
        BOOT_WARN("\n");
        boot_exit(1);
    }
    u64 size = (u64)-1;
    const char *line = header;
    for (const char *p = header; p < header + length - 1; p++) {
        u8 c = (u8)*p;
        if (c == '\r' && p[1] == '\n') {
            if (line != header && line != p) {
                const char *colon = line;
                while (colon < p && *colon != ':' && *colon > ' ') colon++;
                if (colon == line || *colon != ':') die("curl: malformed HTTP header");
            }
            line = p + 2;
            p++;
        } else if ((c < 32 && c != '\t') || c == 127) die("curl: malformed HTTP header");
    }
    if (head) {
        write_all(1, header, length);
        return 0;
    }
    if (header[10] == '0' && header[11] == '4') return 0;

    for (usize i = 1; i < length; i++) {
        if (header[i - 1] != '\n') continue;
        if (header[i] == '\r') break;
        if (header_name(header + i, "transfer-encoding"))
            die("curl: HTTP transfer encoding is not supported");
        if (!header_name(header + i, "content-length")) continue;
        const char *p = header + i + sizeof("content-length");
        while (*p == ' ' || *p == '\t') p++;
        if (*p < '0' || *p > '9') die("curl: invalid Content-Length");
        u64 value = 0;
        while (*p >= '0' && *p <= '9') {
            u32 digit = (u32)(*p++ - '0');
            if (value > ((u64)-2 - digit) / 10) die("curl: Content-Length too large");
            value = value * 10 + digit;
        }
        while (*p == ' ' || *p == '\t') p++;
        if (*p != '\r' || (size != (u64)-1 && size != value)) die("curl: invalid Content-Length");
        size = value;
    }
    return size;
}

BOOT_MAIN void _start(const BootArgs *args) {
    bool head = args->count == 3 && text_equal(args->word[1], "-I");
    Url url;
    if ((args->count != 2 && !head) || !url_parse(args->word[head ? 2 : 1], &url)) {
        BOOT_WARN("usage: curl [-I] http://HOST[:PORT][/PATH] (IPv4 HTTP only)\n");
        boot_exit(2);
    }
    Net net;
    u32 dest;
    if (!net_open(&net, true) || !net_target(&net, url.host, &dest)) boot_exit(1);
    i64 connection = tcp_connect(&net, dest, (unsigned short)url.port);
    if (connection < 0) die("curl: TCP connection failed");
    u64 handle = (u64)connection, end = time_ns() + TRANSFER_SECONDS * NET_SECOND;
    char request[2 * BOOT_WORD + 64];
    const char *method = head ? "HEAD " : "GET ";
    usize n = head ? 5 : 4;
    memcpy(request, method, n);
    if (*url.path != '/') request[n++] = '/';
    for (const char *p = url.path; *p; p++) request[n++] = *p;
    static const char host[] = " HTTP/1.0\r\nHost: ", trailer[] = "\r\nConnection: close\r\n\r\n";
    memcpy(request + n, host, sizeof host - 1); n += sizeof host - 1;
    memcpy(request + n, url.authority, url.authority_len); n += url.authority_len;
    memcpy(request + n, trailer, sizeof trailer - 1); n += sizeof trailer - 1;
    for (usize sent = 0; sent < n;) {
        if (time_ns() >= end) die("curl: request timed out");
        i64 wrote = tcp_send(handle, request + sent, n - sent);
        if (wrote == TCP_CLOSED) die("curl: connection reset while sending");
        if (wrote > 0) sent += (usize)wrote;
        tcp_pump();
        if (sent < n) tcp_wait(end);
    }

    static char header[HEADER_MAX];
    usize used = 0;
    bool have_header = false;
    u64 remaining = 0;
    while (time_ns() < end) {
        char data[768];
        tcp_pump();
        i64 got = tcp_recv(handle, data, sizeof data);
        if (got == TCP_AGAIN) { tcp_wait(end); continue; }
        if (got == TCP_CLOSED) die("curl: connection reset");
        if (!got) {
            if (!have_header || remaining != (u64)-1) die("curl: incomplete HTTP response");
            break;
        }
        usize at = 0;
        while (!have_header && at < (usize)got) {
            if (used == sizeof header) die("curl: HTTP headers too large");
            header[used++] = data[at++];
            if (used >= 4 && !memcmp(header + used - 4, "\r\n\r\n", 4)) {
                remaining = content_bytes(header, used, head);
                have_header = true;
            }
        }
        if (have_header) {
            usize size = (usize)got - at;
            if (remaining != (u64)-1) {
                size = min_size(size, remaining);
                remaining -= size;
            }
            if (size) write_all(1, data + at, size);
            if (!remaining) break;
        }
    }
    if (time_ns() >= end) die("curl: response timed out");
    tcp_finish(handle);
    tcp_pump();
    boot_exit(0);
}
