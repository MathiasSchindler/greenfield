const escapeHTML = s => s.replace(/[&<>"]/g, c => (
    { "&": "&amp;", "<": "&lt;", ">": "&gt;", '"': "&quot;" }[c]
));
const asciiPunctuation = /[\x21-\x2f\x3a-\x40\x5b-\x60\x7b-\x7e]/;
const whitespace = c => !c || /[\s\p{Zs}]/u.test(c);
const punctuation = c => !!c && (asciiPunctuation.test(c) || /[\p{P}\p{S}]/u.test(c));
const blank = s => /^[ \t]*$/.test(s);
const entityPattern = /&(?:#[xX][0-9a-fA-F]{1,6}|#[0-9]{1,7}|[A-Za-z][A-Za-z0-9]{1,31});/y;
const escaped = /\\([\x21-\x2f\x3a-\x40\x5b-\x60\x7b-\x7e])|&(?:#[xX][0-9a-fA-F]{1,6}|#[0-9]{1,7}|[A-Za-z][A-Za-z0-9]{1,31});/g;
const htmlName = "[A-Za-z][A-Za-z0-9-]*";
const attrName = "[A-Za-z_:][A-Za-z0-9_.:-]*";
const attrValue = `(?:[^\\x00-\\x20"'=\`<>]+|'[^']*'|"[^"]*")`;
const htmlTag = new RegExp(`^(?:<${htmlName}(?:\\s+${attrName}(?:\\s*=\\s*${attrValue})?)*\\s*/?>|</${htmlName}\\s*>)`);
const inlineHTML = /^(?:<!--(?:>|->|[\s\S]*?-->)|<\?[\s\S]*?\?>|<![A-Z]+[\t\n ][^>]*>|<!\[CDATA\[[\s\S]*?\]\]>)/;
const urlAutolink = /^<([a-z][a-z\d+.-]{1,31}:[^\x00-\x20<>]*)>/i;
const emailAutolink = /^<([a-z\d.!#$%&'*+/=?^_`{|}~-]+@[a-z\d](?:[a-z\d-]{0,61}[a-z\d])?(?:\.[a-z\d](?:[a-z\d-]{0,61}[a-z\d])?)*)>/i;
const maxDepth = 64;

let entityTemplate;
const entityCache = new Map();

function browserEntity(token) {
    if (entityCache.has(token)) return entityCache.get(token);
    entityTemplate ??= document.createElement("template");
    // Only a complete, syntax-checked entity token reaches this attribute.
    entityTemplate.innerHTML = `<i title="${token}"></i>`;
    const result = entityTemplate.content.firstChild.getAttribute("title");
    if (entityCache.size < 512) entityCache.set(token, result);
    return result;
}

function decodeEntity(token, named) {
    if (!token.startsWith("&#")) return named(token);
    const hex = token[2].toLowerCase() === "x";
    const n = Number.parseInt(token.slice(hex ? 3 : 2, -1), hex ? 16 : 10);
    return n === 0 || n > 0x10ffff || (n >= 0xd800 && n <= 0xdfff)
        ? "\uFFFD" : String.fromCodePoint(n);
}

function unescape(s, named) {
    return s.replace(escaped, (match, punct) => punct ?? decodeEntity(match, named));
}

function safeURL(value, image = false) {
    if (/[\u0000-\u001f\u007f]/.test(value)) return null;
    const target = URL.parse(value, "https://docs.invalid/");
    if (!target || !["http:", "https:", ...(image ? [] : ["mailto:"])].includes(target.protocol)) return null;
    const authority = target.hostname.startsWith("[") ?
        /^(?:https?:)?\/\/[^/?#]*/i.exec(value)?.[0] ?? "" : "";
    return authority + value.slice(authority.length)
        .replace(/%(?![\da-f]{2})|[^\u0021-\u007e]|["<>\\`{}^|[\]]/giu, c => encodeURIComponent(c));
}

function indentation(line, at = 0, col = 0) {
    for (; line[at] === " " || line[at] === "\t"; at++)
        col += line[at] === "\t" ? 4 - col % 4 : 1;
    return { col, at };
}

function dedent(line, n) {
    let col = 0, at = 0;
    for (; col < n && (line[at] === " " || line[at] === "\t"); at++)
        col += line[at] === "\t" ? 4 - col % 4 : 1;
    if (n % 4 && col >= n) {
        const rest = indentation(line, at, col);
        return " ".repeat(rest.col - n) + line.slice(rest.at);
    }
    return " ".repeat(Math.max(col - n, 0)) + line.slice(at);
}

function afterSpace(s, i) {
    while (/[ \t\n]/.test(s[i] ?? "")) i++;
    return i;
}

function destination(s, i) {
    if (s[i] === "<") {
        const start = ++i;
        for (; i < s.length && s[i] !== "\n"; i++) {
            if (s[i] === "\\" && asciiPunctuation.test(s[i + 1] ?? "")) i++;
            else if (s[i] === "<") return null;
            else if (s[i] === ">") return { value: s.slice(start, i), end: i + 1 };
        }
        return null;
    }
    const start = i;
    let depth = 0;
    for (; i < s.length && !/[\x00-\x20\x7f]/.test(s[i]); i++) {
        if (s[i] === "\\" && asciiPunctuation.test(s[i + 1] ?? "")) i++;
        else if (s[i] === "(") depth++;
        else if (s[i] === ")" && depth-- === 0) break;
    }
    return depth > 0 ? null : { value: s.slice(start, i), end: i };
}

function title(s, i) {
    const open = s[i], close = open === "(" ? ")" : open;
    if (!["'", '"', "("].includes(open)) return null;
    const start = ++i;
    for (; i < s.length; i++) {
        if (s[i] === "\\" && asciiPunctuation.test(s[i + 1] ?? "")) i++;
        else if (s[i] === close) return { value: s.slice(start, i), end: i + 1 };
        else if (s[i] === "(" && open === "(") return null;
    }
    return null;
}

function label(s, start) {
    for (let i = start + 1; i < s.length && i - start <= 1000; i++) {
        if (s[i] === "\\" && asciiPunctuation.test(s[i + 1] ?? "")) i++;
        else if (s[i] === "[") break;
        else if (s[i] === "]") return { value: s.slice(start + 1, i), end: i + 1 };
    }
    return null;
}

function refKey(s) { return s.trim().replace(/\s+/gu, " ").replace(/\u1e9e/g, "SS").toUpperCase().toLowerCase(); }

function reference(s, named) {
    const start = s.search(/[^ \t]/);
    if (start < 0 || indentation(s).col > 3 || s[start] !== "[") return null;
    const l = label(s, start);
    if (!l || !refKey(l.value) || s[l.end] !== ":") return null;
    const d = destination(s, afterSpace(s, l.end + 1));
    if (!d || (!d.value && s[d.end - 1] !== ">")) return null;
    const eol = i => s[i] === "\n" || i === s.length;
    const hspace = i => {
        while (s[i] === " " || s[i] === "\t") i++;
        return i;
    };
    const rest = hspace(d.end), pos = afterSpace(s, d.end);
    const t = pos > d.end ? title(s, pos) : null;
    const end = t && eol(hspace(t.end)) ? hspace(t.end) : rest;
    if (!eol(end)) return null;
    return {
        key: refKey(l.value), url: unescape(d.value, named),
        title: end !== rest && t ? unescape(t.value, named) : null,
        end: end < s.length ? end + 1 : end
    };
}

function stripReferences(lines, refs, named) {
    const s = lines.join("\n");
    let at = 0, first;
    while ((first = reference(s.slice(at), named))) {
        if (!refs.has(first.key)) refs.set(first.key, first);
        at += first.end;
        if (at >= s.length) return [];
    }
    return at ? s.slice(at).split("\n") : lines;
}

function run(s, i, char) {
    let end = i;
    while (s[end] === char) end++;
    return end;
}

function backticks(s, i) {
    const after = run(s, i, "`");
    for (let at = s.indexOf("`", after); at >= 0; at = s.indexOf("`", at)) {
        const end = run(s, at, "`");
        if (end - at === after - i) {
            let text = s.slice(after, at).replace(/\n/g, " ");
            if (text.startsWith(" ") && text.endsWith(" ") && /[^ ]/.test(text)) text = text.slice(1, -1);
            return { end, text };
        }
        at = end;
    }
    return { end: after };
}

function bracketEnd(s, start) {
    let depth = 1;
    for (let i = start + 1; i < s.length; i++) {
        if (s[i] === "\\" && asciiPunctuation.test(s[i + 1] ?? "")) i++;
        else if (s[i] === "`") i = backticks(s, i).end - 1;
        else if (s[i] === "<") {
            const rest = s.slice(i), match = urlAutolink.exec(rest) ?? emailAutolink.exec(rest) ??
                htmlTag.exec(rest) ?? inlineHTML.exec(rest);
            if (match) i += match[0].length - 1;
        } else if (s[i] === "[") depth++;
        else if (s[i] === "]" && --depth === 0) return i;
    }
    return -1;
}

function linkTarget(s, start, end, refs, named) {
    const after = end + 1;
    if (s[after] === "(") {
        const p = afterSpace(s, after + 1);
        const d = destination(s, p);
        if (d) {
            const next = afterSpace(s, d.end);
            const t = next > d.end ? title(s, next) : null;
            const close = t ? afterSpace(s, t.end) : next;
            if (s[close] === ")") return {
                url: unescape(d.value, named), title: t ? unescape(t.value, named) : null, end: close + 1
            };
        }
    }
    const l = s[after] === "[" ? label(s, after) : null;
    const content = l?.value ? l : label(s, start);
    const ref = content && refs.get(refKey(content.value));
    return ref ? { ...ref, end: l?.end ?? after } : null;
}

function lastCharacter(s, i) {
    if (!i) return "";
    const at = i >= 2 && /[\uDC00-\uDFFF]/.test(s[i - 1]) ? i - 2 : i - 1;
    return String.fromCodePoint(s.codePointAt(at));
}

function delimiter(s, i, end) {
    const before = lastCharacter(s, i), after = end < s.length ? String.fromCodePoint(s.codePointAt(end)) : "";
    const left = !whitespace(after) && (!punctuation(after) || whitespace(before) || punctuation(before));
    const right = !whitespace(before) && (!punctuation(before) || whitespace(after) || punctuation(after));
    const char = s[i];
    return {
        type: "delimiter", char, n: end - i, original: end - i, start: i, end,
        open: left && (char === "*" || !right || punctuation(before)),
        close: right && (char === "*" || !left || punctuation(after))
    };
}

function emphasis(tokens) {
    for (let i = 0; i < tokens.length; i++) {
        const c = tokens[i];
        if (c.type !== "delimiter" || !c.close) continue;
        for (let j = i - 1; j >= 0; j--) {
            const o = tokens[j];
            if (o.type !== "delimiter" || !o.open || o.char !== c.char) continue;
            if ((o.close || c.open) && (o.original + c.original) % 3 === 0 &&
                (o.original % 3 !== 0 || c.original % 3 !== 0)) continue;
            const n = o.n >= 2 && c.n >= 2 ? 2 : 1;
            const node = { type: n === 2 ? "strong" : "em", start: o.end - n, end: c.start + n,
                children: tokens.slice(j + 1, i) };
            o.n -= n; c.n -= n;
            o.end -= n; c.start += n;
            tokens.splice(j, i - j + 1, ...(o.n ? [o] : []), node, ...(c.n ? [c] : []));
            i = j + (o.n ? 1 : 0);
            break;
        }
    }
    return tokens;
}

function containsLink(tokens) {
    return tokens.some(t => t.type === "link" || (t.children && t.type !== "image" && containsLink(t.children)));
}

function inlines(s, refs, named, depth = 0, cache = new Map()) {
    const tokens = [];
    let text = "", spaces = 0, start = 0;
    function flush(end) {
        if (text) tokens.push({ type: "text", text, start, end });
        text = "";
    }
    function push(node, at) {
        flush(at);
        tokens.push(node);
    }
    if (depth === maxDepth) return [{ type: "text", text: s }];
    if (cache.has(s)) return cache.get(s);
    for (let i = 0; i < s.length;) {
        if (!text) start = i;
        const c = s[i], next = s[i + 1];
        const hard = spaces >= 2;
        spaces = c === " " ? spaces + 1 : 0;
        if (c === "\\" && (next === "\n" || asciiPunctuation.test(next ?? ""))) {
            if (next === "\n") push({ type: "break" }, i);
            else text += next;
            i = next === "\n" ? afterSpace(s, i + 2) : i + 2;
        } else if (c === "\n") {
            text = text.replace(/[ \t]+$/, "");
            if (hard) push({ type: "break" }, i);
            else text += "\n";
            i = afterSpace(s, i + 1);
        } else if (c === "`") {
            const span = backticks(s, i);
            if (span.text !== undefined) push({ type: "code", text: span.text }, i);
            else text += s.slice(i, span.end);
            i = span.end;
        } else if (c === "*" || c === "_") {
            const end = run(s, i, c);
            push(delimiter(s, i, end), i);
            i = end;
        } else if (c === "[" || (c === "!" && next === "[")) {
            const image = c === "!", start = i + (image ? 1 : 0), end = bracketEnd(s, start);
            const t = end > start ? linkTarget(s, start, end, refs, named) : null;
            if (t) {
                const children = inlines(s.slice(start + 1, end), refs, named, depth + 1, cache);
                if (image || !containsLink(children)) {
                    push({ type: image ? "image" : "link", ...t, children, start: i,
                        label: s.slice(start + 1, end) }, i);
                    i = t.end;
                    continue;
                }
            }
            text += c;
            i++;
        } else if (c === "<") {
            const rest = s.slice(i), url = urlAutolink.exec(rest), email = url ? null : emailAutolink.exec(rest);
            const tag = url || email ? null : htmlTag.exec(rest) ?? inlineHTML.exec(rest);
            if (url || email) {
                const address = (url ?? email)[1];
                push({ type: "link", url: email ? `mailto:${address}` : address, autolink: address,
                    start: i, end: i + (url ?? email)[0].length,
                    title: null, children: [{ type: "text", text: address }] }, i);
                i += (url ?? email)[0].length;
            } else if (tag) { text += tag[0]; i += tag[0].length; }
            else { text += c; i++; }
        } else if (c === "&") {
            entityPattern.lastIndex = i;
            const entity = entityPattern.exec(s);
            if (entity?.index === i) { text += decodeEntity(entity[0], named); i += entity[0].length; }
            else { text += c; i++; }
        } else { text += c; i++; }
    }
    flush(s.length);
    const result = emphasis(tokens);
    cache.set(s, result);
    return result;
}

const blockTags = /^(?:<\/?(?:address|article|aside|base|basefont|blockquote|body|caption|center|col|colgroup|dd|details|dialog|dir|div|dl|dt|fieldset|figcaption|figure|footer|form|frame|frameset|h[1-6]|head|header|hr|html|iframe|legend|li|link|main|menu|menuitem|nav|noframes|ol|optgroup|option|p|param|search|section|summary|table|tbody|td|tfoot|th|thead|title|tr|track|ul)(?=[\t />]|$))/i;
const thematic = /^(?:\*(?:[ \t]*\*){2,}|-(?:[ \t]*-){2,}|_(?:[ \t]*_){2,})[ \t]*$/;
const atx = /^(#{1,6})(?:[ \t]+|$)(.*)$/;
const fence = /^(?:(`{3,})([^`]*)|(~{3,})(.*))$/;
const setext = /^(=+|-+)[ \t]*$/;
const quote = /^ {0,3}>/;

function htmlBlock(s, interrupt) {
    const special = /^<(script|pre|style|textarea)(?=[\t >]|$)/i.exec(s);
    if (special) return new RegExp(`</${special[1]}>`, "i");
    if (s.startsWith("<!--")) return /-->/;
    if (s.startsWith("<?")) return /\?>/;
    if (s.startsWith("<![CDATA[")) return /\]\]>/;
    if (/^<![A-Z]/.test(s)) return />/;
    if (blockTags.test(s)) return true;
    if (!interrupt) {
        const tag = htmlTag.exec(s);
        if (tag && blank(s.slice(tag[0].length))) return true;
    }
    return null;
}

function marker(line) {
    const { col, at } = indentation(line);
    if (col > 3) return null;
    const m = /^(?:([-+*])|(\d{1,9})([.)]))(?=[ \t]|$)/.exec(line.slice(at));
    if (!m) return null;
    const end = at + m[0].length, base = col + m[0].length;
    let pad = 0, i = end;
    for (; line[i] === " " || line[i] === "\t"; i++)
        pad += line[i] === "\t" ? 4 - (base + pad) % 4 : 1;
    const hasText = i < line.length;
    const width = hasText && pad <= 4 ? pad : 1;
    const content = hasText && pad > 4 ? " ".repeat(pad - 1) + line.slice(i) : line.slice(i);
    return { symbol: m[1] ?? m[3], order: m[2] === undefined ? null : Number(m[2]),
        col, width: base + width, content, hasText };
}

function interrupt(line) {
    const { col, at } = indentation(line);
    if (col > 3) return false;
    const s = line.slice(at), item = marker(line);
    return atx.test(s) || fence.test(s) || thematic.test(s) || s.startsWith(">") ||
        htmlBlock(s, true) || (item?.hasText && (item.order === null || item.order === 1));
}

function tailIsParagraph(nodes) {
    const last = nodes.at(-1);
    if (!last) return false;
    if (last.type === "quote") return tailIsParagraph(last.children);
    if (last.type === "list") return tailIsParagraph(last.items.at(-1) ?? []);
    return last.type === "p";
}

function stripQuote(line) {
    const at = line.indexOf(">") + 1;
    if (line[at] === "\t" || (line[at] === " " && /^[ \t]*\t/.test(line.slice(at)))) {
        const rest = indentation(line, at, at);
        return " ".repeat(rest.col - at - 1) + line.slice(rest.at);
    }
    return line.slice(at + (line[at] === " " ? 1 : 0));
}

function blocks(lines, refs, named, depth = 0, lazySetext = new Set(), lineBase = 0) {
    if (depth === maxDepth) return { nodes: [{ type: "p", text: lines.join("\n") }], loose: false };
    const nodes = [];
    let gap = false, loose = false;
    for (let i = 0; i < lines.length;) {
        const line = lines[i];
        if (blank(line)) { gap = true; i++; continue; }
        const start = i, oldCount = nodes.length;
        if (gap && nodes.length) loose = true;
        gap = false;
        const { col, at } = indentation(line), s = line.slice(at);
        if (col >= 4) {
            const code = [];
            while (i < lines.length && (blank(lines[i]) || indentation(lines[i]).col >= 4))
                code.push(dedent(lines[i++], 4));
            while (code.length && blank(code.at(-1))) code.pop();
            nodes.push({ type: "code", text: code.join("\n") + "\n" });
        } else if (fence.test(s)) {
            const m = fence.exec(s), opener = m[1] ?? m[3], info = (m[2] ?? m[4]).trim().split(/\s/, 1)[0];
            const closing = new RegExp(`^ {0,3}${opener[0]}{${opener.length},}[ \\t]*$`);
            const code = [];
            for (i++; i < lines.length && !closing.test(lines[i]); i++) code.push(dedent(lines[i], col));
            if (i < lines.length) i++;
            nodes.push({ type: "code", text: code.length ? code.join("\n") + "\n" : "", info: unescape(info, named) });
        } else if (atx.test(s)) {
            const [, marks, content] = atx.exec(s);
            nodes.push({ type: "heading", level: marks.length,
                text: content.replace(/(?:^|[ \t]+)#+[ \t]*$/, "").trim() });
            i++;
        } else if (thematic.test(s)) {
            nodes.push({ type: "hr" });
            i++;
        } else if (quote.test(line)) {
            const content = [], lazyLines = new Set();
            let lazy = null;
            for (; i < lines.length; i++) {
                const next = lines[i], q = quote.test(next);
                if (q) { content.push(stripQuote(next)); lazy = null; continue; }
                if (blank(next) || interrupt(next) || blank(content.at(-1))) break;
                lazy ??= tailIsParagraph(blocks(content, new Map(), named, depth + 1, lazyLines).nodes);
                if (!lazy) break;
                lazyLines.add(content.length);
                content.push(next);
            }
            nodes.push({ type: "quote", children: blocks(content, refs, named, depth + 1, lazyLines).nodes });
        } else if (marker(line)) {
            const first = marker(line), items = [], itemLines = [];
            let itemLoose = false;
            for (; i < lines.length;) {
                const current = marker(lines[i]);
                if (!current || current.symbol !== first.symbol ||
                    thematic.test(lines[i].slice(indentation(lines[i]).at))) break;
                const content = [current.content], lazyLines = new Set();
                const start = i;
                let lazy = null;
                for (i++; i < lines.length; i++) {
                    const next = lines[i];
                    if (blank(next)) { content.push(""); lazy = false; continue; }
                    if (!current.hasText && content.length > 1 && content.every(blank)) break;
                    if (indentation(next).col >= current.width) {
                        content.push(dedent(next, current.width)); lazy = null; continue;
                    }
                    if (marker(next) || interrupt(next) || blank(content.at(-1))) break;
                    lazy ??= tailIsParagraph(blocks(content, new Map(), named, depth + 1, lazyLines).nodes);
                    if (!lazy) break;
                    lazyLines.add(content.length);
                    content.push(next);
                }
                const item = blocks(content, refs, named, depth + 1, lazyLines, lineBase + start);
                const after = i < lines.length && marker(lines[i]);
                const nextItem = after && after.symbol === first.symbol &&
                    !thematic.test(lines[i].slice(indentation(lines[i]).at));
                const trailingBlank = i > start + 1 && blank(lines[i - 1]);
                itemLoose ||= item.loose || (trailingBlank && !!nextItem);
                items.push(item.nodes);
                let end = i;
                while (end > start + 1 && blank(lines[end - 1])) end--;
                itemLines.push({ start: lineBase + start, end: lineBase + end });
                if (!nextItem) {
                    while (i > start + 1 && blank(lines[i - 1])) i--;
                    break;
                }
            }
            nodes.push({ type: "list", order: first.order, items, itemLines, loose: itemLoose });
        } else if (htmlBlock(s, false)) {
            const stop = htmlBlock(s, false), raw = [];
            do raw.push(lines[i++]);
            while (i < lines.length && (stop === true ? !blank(lines[i]) : !stop.test(raw.at(-1))));
            nodes.push({ type: "code", text: raw.join("\n") + "\n" });
        } else {
            const content = [line];
            let level = 0;
            for (i++; i < lines.length && !blank(lines[i]); i++) {
                const next = lines[i], indent = indentation(next), markerLine = next.slice(indent.at);
                if (indent.col <= 3 && !lazySetext.has(i) && setext.test(markerLine)) {
                    const stripped = stripReferences(content, refs, named);
                    if (stripped.length) { level = markerLine[0] === "=" ? 1 : 2; i++; break; }
                }
                if (interrupt(next)) break;
                content.push(next);
            }
            const remaining = stripReferences(content, refs, named);
            if (remaining.length) {
                const text = remaining.map(l => l.replace(/^[ \t]+/, "")).join("\n").replace(/[ \t]+$/, "");
                nodes.push({ type: level ? "heading" : "p", level, text });
            }
        }
        if (!depth && nodes.length !== oldCount) {
            nodes.at(-1).firstLine = start;
            nodes.at(-1).lastLine = i;
        }
    }
    return { nodes, loose };
}

function plain(tokens) {
    return tokens.map(t => t.type === "delimiter" ? t.char.repeat(t.n) :
        t.type === "break" ? "\n" : t.children ? plain(t.children) : t.text).join("");
}

function withTitle(value) { return value === null ? "" : ` title="${escapeHTML(value)}"`; }

function inlineHTMLFor(tokens, insideLink = false) {
    return tokens.map(t => {
        switch (t.type) {
        case "text": return escapeHTML(t.text);
        case "delimiter": return t.char.repeat(t.n);
        case "break": return "<br />\n";
        case "code": return `<code>${escapeHTML(t.text)}</code>`;
        case "em": case "strong": return `<${t.type}>${inlineHTMLFor(t.children, insideLink)}</${t.type}>`;
        case "link": {
            const url = safeURL(t.url), content = inlineHTMLFor(t.children, url !== null || insideLink);
            return url === null ? content : `<a href="${escapeHTML(url)}"${withTitle(t.title)}>${content}</a>`;
        }
        case "image": {
            const alt = escapeHTML(plain(t.children)), url = safeURL(t.url, true);
            if (url === null) return alt;
            const attrs = `class="md-image" data-image-src="${escapeHTML(url)}" data-image-alt="${alt}"${withTitle(t.title)}`;
            return insideLink ? `<span ${attrs}>${alt || "Image"}</span>` :
                `<button type="button" ${attrs}>${alt || "Image"}</button>`;
        }
        default: throw new Error(`Unknown Markdown inline: ${t.type}`);
        }
    }).join("");
}

export function enableImagePreview(container) {
    container.addEventListener("click", event => {
        const placeholder = event.target.closest("[data-image-src]");
        if (!placeholder || !container.contains(placeholder)) return;
        const url = safeURL(placeholder.dataset.imageSrc, true);
        if (url === null) return;
        event.preventDefault();
        const image = document.createElement("img");
        image.alt = placeholder.dataset.imageAlt;
        image.title = placeholder.title;
        image.referrerPolicy = "no-referrer";
        image.addEventListener("error", () => {
            placeholder.textContent = image.alt ? `${image.alt} (retry)` : "Retry image";
            image.replaceWith(placeholder);
        }, { once: true });
        placeholder.replaceWith(image);
        image.src = url;
    });
}

export function resourceMarkdown(kind, value, label = "", title = "", original = null) {
    const target = value.trim(), image = kind === "image";
    if (kind === "autolink") {
        const raw = `<${target}>`, email = emailAutolink.exec(raw), url = urlAutolink.exec(raw);
        if (email?.[0] === raw || (url?.[0] === raw && safeURL(target) !== null)) return raw;
        throw new Error("Enter an HTTP(S) URL, a mailto URL, or an email address.");
    }
    if (safeURL(target, image) === null || (image && !target))
        throw new Error(image ? "Enter an HTTP(S) URL or a relative image path." :
            "Enter an HTTP(S) or mailto URL, or a relative link.");
    const escape = s => s.replace(/[\\*_`[<>&~\]]/g, "\\$&");
    const caption = original?.label === label && original?.rawLabel !== undefined ? original.rawLabel : escape(label);
    const hint = title ? ` "${title.replace(/[\\\"&]/g, "\\$&")}"` : "";
    return `${image ? "!" : ""}[${caption}](<${target.replace(/[\\<>&]/g, "\\$&")}>${hint})`;
}

function blockHTMLFor(nodes, refs, named, tight = false) {
    const inline = s => inlineHTMLFor(inlines(s, refs, named));
    return nodes.map(t => {
        switch (t.type) {
        case "p": return tight ? `${inline(t.text)}\n` : `<p>${inline(t.text)}</p>\n`;
        case "heading": return `<h${t.level}>${inline(t.text)}</h${t.level}>\n`;
        case "hr": return "<hr />\n";
        case "code": return `<pre><code${t.info ? ` class="language-${escapeHTML(t.info)}"` : ""}>${escapeHTML(t.text)}</code></pre>\n`;
        case "quote": return `<blockquote>\n${blockHTMLFor(t.children, refs, named)}</blockquote>\n`;
        case "list": {
            const tag = t.order === null ? "ul" : "ol", start = t.order !== null && t.order !== 1 ? ` start="${t.order}"` : "";
            return `<${tag}${start}>\n${t.items.map(item => {
                if (!item.length) return "<li></li>\n";
                const content = blockHTMLFor(item, refs, named, !t.loose);
                const head = t.loose || item[0].type !== "p" ? "<li>\n" : "<li>";
                const body = !t.loose && item.at(-1).type === "p" ? content.slice(0, -1) : content;
                return `${head}${body}</li>\n`;
            }).join("")}</${tag}>\n`;
        }
        default: throw new Error(`Unknown Markdown block: ${t.type}`);
        }
    }).join("");
}

export const MAX_MARKDOWN_UNITS = 32768;

export function renderMarkdown(source, named = browserEntity) {
    if (source.length > MAX_MARKDOWN_UNITS) throw new RangeError("Markdown preview exceeds the editor size limit");
    const refs = new Map(), lines = source.replace(/\r\n?/g, "\n").replace(/\0/g, "\uFFFD").split("\n");
    if (lines.at(-1) === "") lines.pop();
    return blockHTMLFor(blocks(lines, refs, named).nodes, refs, named);
}

export const ITALIC = 1, BOLD = 2;

function literalRun(source, start, end, named, style = 0) {
    let text = "";
    const points = [start];
    for (let i = start; i < end;) {
        let value;
        if (source[i] === "&") {
            entityPattern.lastIndex = i;
            const entity = entityPattern.exec(source)?.[0];
            if (entity && i + entity.length <= end) {
                const decoded = decodeEntity(entity, named);
                if (decoded !== entity) {
                    value = decoded;
                    i += entity.length;
                }
            }
        }
        if (value === undefined) {
            if (source[i] === "\\" && i + 1 < end && asciiPunctuation.test(source[i + 1])) i++;
            value = source[i++];
        }
        text += value;
        for (let j = 0; j < value.length; j++) points.push(i);
    }
    return { text, points, style };
}

function editableInline(source, refs, named) {
    const runs = [];
    function walk(nodes, style) {
        for (const node of nodes) {
            if (node.type === "em" || node.type === "strong") {
                const first = runs.length;
                if (!walk(node.children, style | (node.type === "em" ? ITALIC : BOLD))) return false;
                if (runs.length === first + 1) runs[first].wrapper = [node.start, node.end];
            } else if (node.type === "text" || node.type === "delimiter") {
                const run = node.type === "text" ? literalRun(source, node.start, node.end, named, style) : {
                    text: node.char.repeat(node.n), style,
                    points: Array.from({ length: node.n + 1 }, (_, i) => node.start + i)
                };
                if (node.type === "text" && (run.text !== node.text || new Set(run.points).size !== run.points.length))
                    return false;
                const previous = runs.at(-1);
                if (previous && previous.style === style && !previous.wrapper &&
                    previous.points.at(-1) === run.points[0]) {
                    previous.text += run.text;
                    previous.points.push(...run.points.slice(1));
                } else runs.push(run);
            } else return false;
        }
        return true;
    }
    if (!walk(inlines(source, refs, named), 0)) return null;
    return runs.length ? runs : [literalRun(source, 0, 0, named)];
}

export function inlinePoint(runs, offset, end = false) {
    for (const run of runs) {
        if (offset < run.text.length || (end && offset === run.text.length))
            return run.points[offset];
        offset -= run.text.length;
    }
    return runs.at(-1).points.at(-1);
}

function styleText(groups, order, markers, references) {
    let stack = [], result = "";
    const delimiter = style => markers[style === BOLD ? 1 : 0].repeat(style === BOLD ? 2 : 1);
    const reference = part => `&#${part.char.codePointAt(0)};`;
    for (const group of groups) {
        const next = [...new Set([...stack, ...order])].filter(style => group.style & style);
        let kept = 0;
        while (kept < next.length && stack[kept] === next[kept]) kept++;
        result += stack.slice(kept).reverse().map(delimiter).join("");
        result += next.slice(kept).map(delimiter).join("");
        result += group.parts.map((part, i) => (
            ((references & 1) && i === 0) || ((references & 2) && i === group.parts.length - 1)
                ? reference(part) : part.raw
        )).join("");
        stack = next;
    }
    return result + stack.reverse().map(delimiter).join("");
}

export function inlineParts(body, runs) {
    const parts = [];
    let offset = 0;
    for (const run of runs) {
        let at = 0;
        for (const char of run.text) {
            const next = at + char.length;
            parts.push({ char, at: offset + at, style: run.style,
                raw: body.slice(run.points[at], run.points[next]) });
            at = next;
        }
        offset += at;
    }
    return parts;
}

export function serializeInline(parts, named = browserEntity) {
    const groups = [];
    for (const part of parts) {
        if (groups.at(-1)?.style !== part.style) groups.push({ style: part.style, parts: [] });
        groups.at(-1).parts.push(part);
    }
    for (const references of [0, 1, 2, 3]) {
        for (const order of [[BOLD, ITALIC], [ITALIC, BOLD]]) {
            for (const markers of ["**", "*_", "_*", "__"]) {
                // Character references preserve visible boundary characters when delimiter runs would merge.
                const markdown = styleText(groups, order, markers, references);
                const mapped = editableInline(markdown, new Map(), named);
                if (!mapped) continue;
                let i = 0;
                if (mapped.every(run => [...run.text].every(char => {
                    const part = parts[i++];
                    return part?.char === char && part.style === run.style;
                })) && i === parts.length) {
                    return { markdown, runs: mapped };
                }
            }
        }
    }
    return null;
}

export function toggleInline(body, runs, start, end, style, named = browserEntity) {
    const text = runs.map(run => run.text).join("");
    while (start < end && /\s/.test(text[start])) start++;
    while (start < end && /\s/.test(text[end - 1])) end--;
    if (start >= end) return null;
    const parts = inlineParts(body, runs);
    if (!parts.some(part => part.at === start) ||
        (end !== text.length && !parts.some(part => part.at === end))) return null;
    const add = parts.some(part => part.at >= start && part.at < end && !(part.style & style));
    for (const part of parts) {
        if (part.at >= start && part.at < end)
            part.style = add ? part.style | style : part.style & ~style;
    }
    const result = serializeInline(parts, named);
    return result && { markdown: result.markdown, start: inlinePoint(result.runs, start),
        end: inlinePoint(result.runs, end, true) };
}

export function visualBlocks(source, named = browserEntity) {
    if (source.length > MAX_MARKDOWN_UNITS) throw new RangeError("Visual editor exceeds the source size limit");
    const lines = source.split("\n"), offsets = [];
    let offset = 0;
    for (const line of lines) { offsets.push(offset); offset += line.length + 1; }
    if (lines.at(-1) === "") lines.pop();
    const refs = new Map(), nodes = blocks(lines, refs, named).nodes;
    function resources(body, from) {
        const result = [];
        function visit(tokens) {
            for (const token of tokens) {
                if (token.type === "link" || token.type === "image") {
                    result.push({ kind: token.autolink !== undefined ? "autolink" : token.type,
                        start: from + token.start, end: from + token.end,
                        target: token.autolink ?? token.url, title: token.title ?? "",
                        label: plain(token.children), rawLabel: token.label });
                } else if (token.type === "em" || token.type === "strong") visit(token.children);
            }
        }
        visit(inlines(body, refs, named));
        return result;
    }
    const row = (at, kind, prefix, body) => {
        if (!lines[at].startsWith(prefix + body)) return null;
        const trailing = lines[at].slice(prefix.length + body.length);
        if (!blank(trailing)) return null;
        const runs = editableInline(body, refs, named);
        if (!runs) return null;
        const raw = body + trailing;
        if (trailing) {
            // CommonMark omits this whitespace from the preview, but the caret still needs its source offsets.
            const last = runs.at(-1);
            if (last.style) runs.push(literalRun(raw, body.length, raw.length, named));
            else {
                last.text += trailing;
                for (let i = body.length + 1; i <= raw.length; i++) last.points.push(i);
            }
        }
        return { kind, prefix, body: raw, trailing, runs, start: offsets[at], from: offsets[at] + prefix.length,
            to: offsets[at] + lines[at].length };
    };
    function listItems(node, parent = null) {
        const items = [];
        for (const [i, children] of node.items.entries()) {
            const { start, end } = node.itemLines[i];
            const line = lines[start], indent = /^[ \t]*/.exec(line)[0];
            const own = line.slice(indent.length), m = marker(own);
            const paragraph = children[0]?.type === "p" ? children[0] : null;
            const nested = children.slice(paragraph ? 1 : 0);
            const body = paragraph?.text ?? "";
            const entry = {
                row: null, resources: [], lists: [], parent, previous: items.at(-1),
                start: offsets[start], end: offsets[end] ?? source.length,
                indent, width: indent.length + (m?.width ?? 0),
                order: node.order === null ? null : node.order + i, symbol: m?.symbol
            };
            items.push(entry);
            if (m && nested.every(child => child.type === "list") &&
                (!paragraph || !body.includes("\n")) && own.endsWith(m.content)) {
                const prefix = line.slice(0, line.length - m.content.length);
                entry.row = row(start, "list", prefix, body);
                if (m.content.startsWith(body)) entry.resources = resources(body, offsets[start] + prefix.length);
                if (entry.row) entry.row.item = entry;
            }
            if (nested.every(child => child.type === "list"))
                entry.lists = nested.map(child => listItems(child, entry));
        }
        return items;
    }
    const mapped = nodes.map(node => {
        const html = blockHTMLFor([node], refs, named);
        const start = node.firstLine, count = node.lastLine - start;
        const block = { html, start: offsets[start], end: offsets[node.lastLine] ?? source.length, resources: [] };
        const inlineRow = (kind, prefix) => {
            if (lines[start].startsWith(prefix + node.text))
                block.resources = resources(node.text, block.start + prefix.length);
            return { ...block, rows: [row(start, kind, prefix, node.text)] };
        };
        if (count === 1 && node.type === "p") {
            const prefix = /^[ \t]*/.exec(lines[start])[0];
            return inlineRow("paragraph", prefix);
        }
        if (count === 1 && node.type === "heading") {
            const prefix = /^ {0,3}#{1,6}[ \t]+/.exec(lines[start])?.[0];
            if (prefix) return inlineRow("heading", prefix);
        }
        if (node.type === "list") {
            const items = listItems(node);
            function gather(entries) {
                for (const item of entries) {
                    block.resources.push(...item.resources);
                    item.lists.forEach(gather);
                }
            }
            gather(items);
            return { ...block, items };
        }
        return { ...block, rows: [] };
    });
    const result = [];
    let end = 0;
    function addHidden(next) {
        if (source.slice(end, next).trim())
            result.push({ html: "<p>Link reference definitions</p>", start: end, end: next, rows: [], resources: [] });
    }
    for (const block of mapped) {
        addHidden(block.start);
        result.push(block);
        end = block.end;
    }
    addHidden(source.length);
    return result;
}
