// Build-time tables; the converter does not need a Unicode library at runtime.
const alnum = /^[\p{L}\p{N}]$/u;
const mark = /^\p{M}$/u;
const ranges = [], mappings = [];
for (let point = 128; point <= 0x10ffff; point++) {
    const scalar = String.fromCodePoint(point);
    const kind = alnum.test(scalar) ? 1 : mark.test(scalar) ? 2 : 0;
    if (!kind) continue;
    const last = ranges.at(-1);
    if (last && last[1] + 1 === point && last[2] === kind) last[1] = point;
    else ranges.push([point, point, kind]);
    if (kind === 1 && !(point >= 0xac00 && point <= 0xd7a3)) {
        const folded = scalar.normalize("NFD").toLowerCase().replace(/\p{M}/gu, "");
        if (folded !== scalar) {
            const bytes = Buffer.from(folded);
            if (bytes.length > 12) throw new Error("normalization expansion exceeds converter bound");
            mappings.push([point, [...bytes]]);
        }
    }
}
console.log("static const struct { u32 first, last; u8 kind; } unicode_ranges[] = {");
for (const range of ranges) console.log(`{${range}},`);
console.log("};\nstatic const struct { u32 point; u8 size, bytes[12]; } unicode_map[] = {");
for (const [point, bytes] of mappings) console.log(`{${point},${bytes.length},{${bytes}}},`);
console.log("};");

const compose = [];
for (let point = 128; point <= 0x10ffff; point++) {
    if (point >= 0xac00 && point <= 0xd7a3) continue; // Algorithmic Hangul.
    const scalar = String.fromCodePoint(point);
    const parts = [...scalar.normalize("NFD")];
    if (parts.length < 2 || parts.join("").normalize("NFC") !== scalar) continue;
    const initial = [...parts.slice(0, -1).join("").normalize("NFC")];
    if (initial.length === 1) compose.push([initial[0].codePointAt(0), parts.at(-1).codePointAt(0), point]);
}
compose.sort((a, b) => a[0] - b[0] || a[1] - b[1]);
console.log("static const struct { u32 first, second, result; } unicode_pairs[] = {");
for (const pair of compose) console.log(`{${pair}},`);
console.log("};");
