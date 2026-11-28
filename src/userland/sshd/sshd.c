#include "ssh_transport.h"
#include "../commands.h"
#include "../net_commands.h"
#include "../shell_args.h"
#include "../../projects/kernel/boot_image.h"
#include "crypto/crypto_util.h"
#include "crypto/sha256.h"

extern const u8 ssh_host_der[], ssh_host_der_end[], ssh_host_blob[], ssh_host_blob_end[];
extern const u8 ssh_authorized_blob[], ssh_authorized_blob_end[];

enum {
    AUTH_ATTEMPTS = 6, CHANNEL_WINDOW = 32768, COMMAND_BYTES = 512, COMMAND_LIMIT = 128,
    MSG_SERVICE_REQUEST = 5, MSG_SERVICE_ACCEPT = 6,
    MSG_AUTH_REQUEST = 50, MSG_AUTH_FAILURE = 51, MSG_AUTH_SUCCESS = 52, MSG_AUTH_PK_OK = 60,
    MSG_GLOBAL_REQUEST = 80, MSG_REQUEST_FAILURE = 82, MSG_OPEN = 90, MSG_OPEN_CONFIRM = 91,
    MSG_OPEN_FAILURE = 92, MSG_WINDOW_ADJUST = 93, MSG_DATA = 94, MSG_EOF = 96, MSG_CLOSE = 97,
    MSG_CHANNEL_REQUEST = 98, MSG_CHANNEL_SUCCESS = 99, MSG_CHANNEL_FAILURE = 100
};
static const char *const remote_commands[] = {
#define PROGRAM(name, build, flags, usage) ((flags) & IMAGE_REMOTE) ? #name : 0,
#include "../../projects/kernel/programs.inc"
#undef PROGRAM
};

static CryptoRsaPrivateKey host_key;
static BootCapture capture;

typedef struct Channel {
    SshTransport *ssh;
    u32 remote, window, max_packet, commands;
    bool open, interactive, skip_lf, overflow;
    char line[COMMAND_BYTES];
    usize len;
} Channel;

static bool authenticate(SshTransport *ssh, SshBytes authorized, const SshRsa *key) {
    SshReader r;
    u8 type;
    if (!ssh_receive(ssh, &r, &type) || type != MSG_SERVICE_REQUEST ||
        !ssh_equal(ssh_string(&r), SSH_TEXT("ssh-userauth")) || !ssh_end(&r)) return false;
    SshWriter reply = ssh_message(MSG_SERVICE_ACCEPT);
    ssh_put_string(&reply, SSH_TEXT("ssh-userauth"));
    if (!ssh_send(ssh, reply)) return false;

    for (u32 attempt = 0; attempt < AUTH_ATTEMPTS; attempt++) {
        if (!ssh_receive(ssh, &r, &type) || type != MSG_AUTH_REQUEST) return false;
        const u8 *request = r.left.data - 1;
        SshBytes user = ssh_string(&r), service = ssh_string(&r), method = ssh_string(&r);
        if (ssh_equal(user, SSH_TEXT("greenfield")) && ssh_equal(service, SSH_TEXT("ssh-connection")) &&
            ssh_equal(method, SSH_TEXT("publickey"))) {
            u8 signed_request = ssh_byte(&r);
            SshBytes algorithm = ssh_string(&r), blob = ssh_string(&r);
            if (!r.failed && ssh_equal(algorithm, SSH_TEXT(SSH_RSA_SHA256)) && ssh_equal(blob, authorized)) {
                if (!signed_request && ssh_end(&r)) {
                    reply = ssh_message(MSG_AUTH_PK_OK);
                    ssh_put_string(&reply, algorithm);
                    ssh_put_string(&reply, blob);
                    if (!ssh_send(ssh, reply)) return false;
                    continue;
                }
                if (signed_request == 1) {
                    usize request_size = (usize)(r.left.data - request);
                    SshReader signature = {ssh_string(&r), false};
                    SshBytes sig_algorithm = ssh_string(&signature), sig = ssh_string(&signature);
                    if (ssh_end(&r) && ssh_end(&signature) && ssh_equal(sig_algorithm, algorithm)) {
                        const u8 length[] = {0, 0, 0, sizeof ssh->session_id};
                        CryptoSha256Context sha;
                        u8 digest[32];
                        crypto_sha256_init(&sha);
                        crypto_sha256_update(&sha, length, sizeof length);
                        crypto_sha256_update(&sha, ssh->session_id, sizeof ssh->session_id);
                        crypto_sha256_update(&sha, request, request_size);
                        crypto_sha256_final(&sha, digest);
                        if (ssh_verify(key, sig, digest))
                            return ssh_send(ssh, ssh_message(MSG_AUTH_SUCCESS));
                    }
                }
            }
        }
        reply = ssh_message(MSG_AUTH_FAILURE);
        ssh_put_string(&reply, SSH_TEXT("publickey"));
        ssh_put_byte(&reply, 0);
        if (!ssh_send(ssh, reply)) return false;
    }
    return false;
}

static SshWriter channel_message(const Channel *c, u8 type) {
    SshWriter w = ssh_message(type);
    ssh_put_u32(&w, c->remote);
    return w;
}

static bool channel_data(Channel *c, SshBytes bytes) {
    while (bytes.size) {
        usize len = min_size(bytes.size, min_size(2048, min_size(c->max_packet, c->window)));
        if (!len) return false;
        SshWriter msg = channel_message(c, MSG_DATA);
        ssh_put_string(&msg, (SshBytes){bytes.data, len});
        if (!ssh_send(c->ssh, msg)) return false;
        c->window -= (u32)len;
        bytes.data += len;
        bytes.size -= len;
    }
    return true;
}

static bool channel_finish(Channel *c, u32 status) {
    SshWriter msg = channel_message(c, MSG_CHANNEL_REQUEST);
    ssh_put_string(&msg, SSH_TEXT("exit-status"));
    ssh_put_byte(&msg, 0);
    ssh_put_u32(&msg, status);
    return ssh_send(c->ssh, msg) && ssh_send(c->ssh, channel_message(c, MSG_EOF)) &&
        ssh_send(c->ssh, channel_message(c, MSG_CLOSE));
}

static bool command_error(Channel *c, SshBytes error, u32 code, u32 *status) {
    *status = code;
    return channel_data(c, error);
}

static bool run_command(Channel *c, SshBytes cmd, u32 *status, bool *leave) {
    *status = 0;
    if (++c->commands > COMMAND_LIMIT) {
        *leave = true;
        return command_error(c, SSH_TEXT("sshd: session command limit reached\n"), 1, status);
    }
    if (cmd.size > COMMAND_BYTES)
        return command_error(c, SSH_TEXT("sshd: command too long\n"), 2, status);
    char line[COMMAND_BYTES];
    for (usize i = 0; i < cmd.size; i++) {
        u8 ch = cmd.data[i];
        if (ch == '\t') ch = ' ';
        if (ch < ' ' || ch > '~') return command_error(c, SSH_TEXT("sshd: invalid command input\n"), 2, status);
        line[i] = (char)ch;
    }
    bool background;
    BootArgs *args = &capture.args;
    if (!shell_parse(line, cmd.size, args, &background) || args->output[0] || background)
        return command_error(c, SSH_TEXT("sshd: invalid syntax or unsupported shell operator\n"), 2, status);
    if (!args->count) return true;
    if (args->count == 1 && command_is(args->word[0], "exit")) { *leave = true; return true; }
    if (args->count == 1 && command_is(args->word[0], "help")) {
        if (!channel_data(c, SSH_TEXT("Commands: help exit"))) return false;
        for (usize i = 0; i < sizeof remote_commands / sizeof *remote_commands; i++) {
            const char *name = remote_commands[i];
            if (name && (!channel_data(c, SSH_TEXT(" ")) ||
                !channel_data(c, (SshBytes){(const u8 *)name, command_length(name)}))) return false;
        }
        return channel_data(c, SSH_TEXT("\n"));
    }
    i64 result = boot_call(BOOT_RUN_CAPTURE, (usize)&capture, sizeof capture);
    if (result == BOOT_UNSUPPORTED || result == BOOT_NOT_FOUND)
        return command_error(c, SSH_TEXT("sshd: command unavailable; see help\n"), 127, status);
    if (result < 0)
        return command_error(c, SSH_TEXT("sshd: cannot run command\n"), 1, status);
    *status = (u32)result;
    if (!channel_data(c, (SshBytes){(const u8 *)capture.data, capture.size})) return false;
    return !capture.truncated || command_error(c, SSH_TEXT("\nsshd: command output truncated\n"), 1, status);
}

static bool interactive_data(Channel *c, SshBytes bytes, bool *leave, u32 *status) {
    for (usize i = 0; i < bytes.size; i++) {
        u8 ch = bytes.data[i];
        bool skip = c->skip_lf && ch == '\n';
        c->skip_lf = ch == '\r';
        if (skip) continue;
        if (ch == '\r' || ch == '\n') {
            bool ok = c->overflow ? command_error(c, SSH_TEXT("sshd: command too long\n"), 2, status) :
                run_command(c, (SshBytes){(const u8 *)c->line, c->len}, status, leave);
            if (!ok) return false;
            if (*leave) return true;
            if (!channel_data(c, SSH_TEXT("greenfield-ssh> "))) return false;
            c->len = 0;
            c->overflow = false;
        } else if (ch == 8 || ch == 127) {
            if (c->len && !c->overflow) c->len--;
        } else if (c->len < sizeof c->line) c->line[c->len++] = (char)ch;
        else c->overflow = true;
    }
    SshWriter adjustment = channel_message(c, MSG_WINDOW_ADJUST);
    ssh_put_u32(&adjustment, (u32)bytes.size);
    return !bytes.size || ssh_send(c->ssh, adjustment);
}

static bool open_channel(Channel *c, SshReader r) {
    SshBytes kind = ssh_string(&r);
    u32 remote = ssh_u32(&r), window = ssh_u32(&r), max_packet = ssh_u32(&r);
    if (r.failed) return false;
    if (c->open || !ssh_equal(kind, SSH_TEXT("session"))) {
        SshWriter msg = ssh_message(MSG_OPEN_FAILURE);
        ssh_put_u32(&msg, remote);
        ssh_put_u32(&msg, 1);
        ssh_put_string(&msg, SSH_TEXT("only one session channel is supported"));
        ssh_put_string(&msg, SSH_TEXT(""));
        return ssh_send(c->ssh, msg);
    }
    if (!max_packet || !ssh_end(&r)) return false;
    c->remote = remote;
    c->window = window;
    c->max_packet = max_packet;
    c->open = true;
    SshWriter msg = channel_message(c, MSG_OPEN_CONFIRM);
    ssh_put_u32(&msg, 0);
    ssh_put_u32(&msg, CHANNEL_WINDOW);
    ssh_put_u32(&msg, CHANNEL_WINDOW);
    return ssh_send(c->ssh, msg);
}

static bool channel_request(Channel *c, SshReader r, bool *leave, u32 *status) {
    SshBytes kind = ssh_string(&r);
    u8 reply = ssh_byte(&r);
    if (r.failed || reply > 1) return false;
    bool shell = !c->interactive && ssh_equal(kind, SSH_TEXT("shell"));
    bool exec = !c->interactive && ssh_equal(kind, SSH_TEXT("exec"));
    SshBytes cmd = exec ? ssh_string(&r) : (SshBytes){0};
    bool accepted = (shell || exec) && ssh_end(&r);
    if (reply && !ssh_send(c->ssh, channel_message(c, accepted ? MSG_CHANNEL_SUCCESS : MSG_CHANNEL_FAILURE)))
        return false;
    if (!accepted) return true;
    if (exec) {
        *leave = true;
        return run_command(c, cmd, status, leave);
    }
    c->interactive = true;
    return channel_data(c, SSH_TEXT("Greenfield diagnostic shell. Type help or exit.\ngreenfield-ssh> "));
}

static void serve_channel(SshTransport *ssh) {
    const u64 end = time_ns() + 900 * NET_SECOND;
    Channel c = {.ssh = ssh};
    SshReader r;
    u8 type;
    u32 status = 0;
    for (;;) {
        ssh->deadline = min_size(end, time_ns() + 120 * NET_SECOND);
        if (!ssh_receive(ssh, &r, &type)) return;
        if (type == MSG_GLOBAL_REQUEST) {
            (void)ssh_string(&r);
            u8 reply = ssh_byte(&r);
            if (r.failed || reply > 1 || (reply && !ssh_send(ssh, ssh_message(MSG_REQUEST_FAILURE)))) return;
            continue;
        }
        if (type == MSG_OPEN) {
            if (!open_channel(&c, r)) return;
            continue;
        }
        if (!c.open || ssh_u32(&r) || r.failed) return;
        bool leave = false;
        switch (type) {
        case MSG_WINDOW_ADJUST: {
            u32 add = ssh_u32(&r);
            if (!ssh_end(&r) || add > (u32)-1 - c.window) return;
            c.window += add;
            break;
        }
        case MSG_CHANNEL_REQUEST:
            if (!channel_request(&c, r, &leave, &status)) return;
            break;
        case MSG_DATA: {
            SshBytes bytes = ssh_string(&r);
            if (!ssh_end(&r) || !c.interactive || bytes.size > CHANNEL_WINDOW ||
                !interactive_data(&c, bytes, &leave, &status)) return;
            break;
        }
        case MSG_EOF:
            if (!ssh_end(&r)) return;
            if (c.interactive && (c.len || c.overflow)) {
                bool ok = c.overflow ? command_error(&c, SSH_TEXT("sshd: command too long\n"), 2, &status) :
                    run_command(&c, (SshBytes){(const u8 *)c.line, c.len}, &status, &leave);
                if (!ok) return;
            }
            leave = true;
            break;
        case MSG_CLOSE:
            if (ssh_end(&r)) (void)ssh_send(ssh, channel_message(&c, MSG_CLOSE));
            return;
        default:
            return;
        }
        if (leave) { (void)channel_finish(&c, status); return; }
    }
}

static SshBytes linked_bytes(const u8 *begin, const u8 *end) {
    return (SshBytes){begin, (usize)end - (usize)begin};
}

BOOT_MAIN void _start(const BootArgs *args) {
    u32 port = 2222;
    if (args && (args->count > 2 || (args->count == 2 && !net_number(args->word[1], 65535, &port))))
        die("usage: sshd [PORT]");
    SshBytes der = linked_bytes(ssh_host_der, ssh_host_der_end);
    SshBytes host = linked_bytes(ssh_host_blob, ssh_host_blob_end);
    SshBytes authorized = linked_bytes(ssh_authorized_blob, ssh_authorized_blob_end);
    SshRsa host_pub, user_pub;
    if (!ssh_parse_rsa(host, &host_pub) || host_pub.modulus.size != 256 ||
        !ssh_parse_rsa(authorized, &user_pub) || ssh_equal(host, authorized) ||
        crypto_rsa2048_parse_private_key_der(&host_key, der.data, der.size))
        die("sshd: invalid host or authorized RSA key");
    u8 check[32], signature[256];
    if (crypto_random_bytes(check, sizeof check)) die("sshd: kernel randomness unavailable");
    if (crypto_rsa2048_pkcs1_v15_sha256_sign(signature, check, &host_key) ||
        !ssh_verify(&host_pub, (SshBytes){signature, sizeof signature}, check))
        die("sshd: host key does not match the provisioned public key");
    if (!tcp_listen_connections((u16)port)) die("sshd: cannot listen; check IPv4 configuration and port");
    Out out = {0};
    out_text(&out, "sshd: listening as greenfield on port ");
    out_u64(&out, port);
    out_char(&out, '\n');
    out_flush(&out, 1);
    for (;;) {
        tcp_pump();
        i64 handle = tcp_accept();
        if (handle == TCP_AGAIN) {
            tcp_wait(time_ns() + 10 * NET_SECOND);
            continue;
        }
        SshTransport ssh = {.handle = (u64)handle, .deadline = time_ns() + 10 * NET_SECOND};
        if (ssh_exchange(&ssh, &host_key, host, &host_pub) && authenticate(&ssh, authorized, &user_pub))
            serve_channel(&ssh);
        tcp_close(ssh.handle);
        crypto_secure_bzero(&ssh, sizeof ssh);
    }
}
