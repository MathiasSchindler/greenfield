# Minecraft on Greenfield

This is a CC0 port of [mineC-server](https://github.com/MathiasSchindler/mineC-server/tree/475b8d56493a31c49d7d56b25c6b8f4837d75b2e)
for Minecraft Java Edition **26.3** (protocol **777**). It runs as an isolated
Greenfield user process, without Linux, libc, Java, or server assets. It uses
the Greenfield TCP stack on the kernel's Ethernet NIC.

## Run

```sh
make kernel-minecraft-run
```

In QEMU, the shell acquires IPv4 via DHCP and starts the server in the
background. After `minecraft: listening on TCP 25565 (Ethernet)`, use
**Direct Connection** from the host at `127.0.0.1:25565`. The port forward
is restricted to host loopback; set `KERNEL_MINECRAFT_PORT` to change only
the host port.

For the supported physical Lenovo RTL8168H NIC, build the separate UEFI
image:

```sh
make kernel KERNEL_PROFILE=lenovo KERNEL_MINECRAFT=1
```

Boot the resulting `build/kernel/x86_64/uefi/lenovo-xhci/rtl8168-net/minecraft/esp/EFI/BOOT/BOOTX64.EFI`
using your usual boot setup. From another machine on the same LAN, connect
to the Greenfield IPv4 address shown by `netinfo`, on TCP `25565`. If
startup failed because the NIC or its configuration was not ready, bring
up the link, run `dhcp`, then run `minecraft --offline-world &` in the
shell. `help minecraft` lists the options. A manual launch without
`--offline-world` serves only status and ping.

## Offline world

The boot job enables the flat 256 × 256 block creative test world for two
players. It supports login, chunk streaming, movement, chat, block edits,
skylight updates, and per-player hotbars. World and hotbar changes live
only in RAM. The guest has no world-file persistence, worker-thread
options, admin console, or automatic LAN discovery. Player identities are
not verified: use only on a trusted LAN and do not forward to the Internet.

## Verify

`make kernel-minecraft-check` boots the guest with a virtio NIC and uses a
Python 3 client to check DHCP and autostart, status and ping, timeout, login,
25 compressed chunks, and a block edit with a lighting update. It also
checks user XMM state and clean guest shutdown.
