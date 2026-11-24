export function checksum(...parts) {
    let sum = 0;
    for (const p of parts) {
        for (let i = 0; i < p.length; i += 2) sum += (p[i] << 8) | (p[i + 1] ?? 0);
    }
    while (sum >> 16) sum = (sum & 65535) + (sum >>> 16);
    return sum ^ 65535;
}

export function ethernetFrame(to, from, type, data) {
    const frame = Buffer.alloc(18 + data.length);
    frame.writeUInt32BE(frame.length - 4, 0);
    to.copy(frame, 4);
    from.copy(frame, 10);
    frame.writeUInt16BE(type, 16);
    data.copy(frame, 18);
    return frame;
}

export function ipv4Packet(source, dest, proto, data) {
    const ip = Buffer.alloc(20 + data.length);
    ip[0] = 0x45;
    ip.writeUInt16BE(ip.length, 2);
    ip[8] = 64;
    ip[9] = proto;
    ip.writeUInt32BE(source, 12);
    ip.writeUInt32BE(dest, 16);
    ip.writeUInt16BE(checksum(ip.subarray(0, 20)), 10);
    data.copy(ip, 20);
    return ip;
}

export function tcpSegment(source, dest, sport, dport, seq, ack, flags, window, payload, mss, damaged = false) {
    const header = flags & 2 ? 24 : 20;
    const packet = Buffer.alloc(header + payload.length), pseudo = Buffer.alloc(12);
    packet.writeUInt16BE(sport, 0);
    packet.writeUInt16BE(dport, 2);
    packet.writeUInt32BE(seq, 4);
    packet.writeUInt32BE(ack, 8);
    packet[12] = header << 2;
    packet[13] = flags;
    packet.writeUInt16BE(window, 14);
    if (header === 24) { packet[20] = 2; packet[21] = 4; packet.writeUInt16BE(mss, 22); }
    payload.copy(packet, header);
    pseudo.writeUInt32BE(source, 0);
    pseudo.writeUInt32BE(dest, 4);
    pseudo[9] = 6;
    pseudo.writeUInt16BE(packet.length, 10);
    packet.writeUInt16BE(checksum(pseudo, packet) ^ Number(damaged), 16);
    return packet;
}
