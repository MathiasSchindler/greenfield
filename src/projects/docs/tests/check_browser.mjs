import assert from "node:assert/strict";
import { spawn } from "node:child_process";
import { once } from "node:events";
import { mkdtemp, rm, writeFile } from "node:fs/promises";
import { createServer } from "node:http";
import { tmpdir } from "node:os";
import { join } from "node:path";
import { setTimeout as delay } from "node:timers/promises";
import { launch, splice } from "./sync_test_client.mjs";
import { nearCapacity } from "./document_fixture.mjs";

const binary = process.argv[2];
const executable = process.env.DOCS_CHROME || (process.platform === "darwin" ?
    "/Applications/Google Chrome.app/Contents/MacOS/Google Chrome" : "chromium");
const folder = await mkdtemp(join(tmpdir(), "greenfield-docs-browser-"));
const log = join(folder, "log");
await writeFile(log, "");
let running, chrome, imageServer;

function devtools(child) {
    let id = 0, input = "";
    const calls = new Map();
    child.stdio[4].setEncoding("utf8").on("data", chunk => {
        input += chunk;
        for (let end; (end = input.indexOf("\0")) !== -1;) {
            const message = JSON.parse(input.slice(0, end));
            input = input.slice(end + 1);
            calls.get(message.id)?.(message);
        }
    });
    child.stdio[3].on("error", () => {}); // Request callbacks surface write errors.
    return (method, params = {}, sessionId) => new Promise((resolve, reject) => {
        const seq = ++id;
        const timer = setTimeout(() => {
            calls.delete(seq);
            reject(new Error(`${method}: Chromium did not reply`));
        }, 4000);
        function settle(error, result) {
            clearTimeout(timer);
            calls.delete(seq);
            if (error) reject(new Error(`${method}: ${error.message}`));
            else resolve(result);
        }
        calls.set(seq, message => settle(message.error, message.result));
        child.stdio[3].write(JSON.stringify({ id: seq, method, params, sessionId }) + "\0", error => {
            if (error) settle(error);
        });
    });
}

async function openTab(command, url) {
    const { targetId } = await command("Target.createTarget", { url: "about:blank" });
    const { sessionId } = await command("Target.attachToTarget", { targetId, flatten: true });
    const send = (method, params) => command(method, params, sessionId);
    async function evaluate(expression) {
        const { result, exceptionDetails } = await send("Runtime.evaluate", { expression, returnByValue: true });
        if (exceptionDetails) throw new Error(exceptionDetails.exception?.description || exceptionDetails.text);
        return result.value;
    }
    const navigation = await send("Page.navigate", { url });
    assert.equal(navigation.errorText, undefined);
    return { send, evaluate, targetId };
}

const status = "document.querySelector('#status')?.textContent";
const text = "document.querySelector('#editor').value";
const focused = "document.activeElement?.id === 'visual'";

async function eventually(tab, expression, expected, label) {
    const until = performance.now() + 6000;
    let actual;
    do {
        actual = await tab.evaluate(expression);
        if (actual === expected) return;
        await delay(25);
    } while (performance.now() < until);
    assert.equal(actual, expected, label);
}

async function key(tab, key, windowsVirtualKeyCode, modifiers = 0) {
    await tab.send("Input.dispatchKeyEvent", { type: "keyDown", key, windowsVirtualKeyCode,
        modifiers,
        ...(key === "Enter" ? { text: "\r", unmodifiedText: "\r" } : {}) });
    await tab.send("Input.dispatchKeyEvent", { type: "keyUp", key, windowsVirtualKeyCode });
}

async function type(tab, chars) {
    for (const char of chars)
        await tab.send("Input.dispatchKeyEvent", { type: "char", text: char });
}

try {
    running = await launch(binary, log);
    chrome = spawn(executable, ["--headless", "--no-first-run", "--disable-background-networking",
        `--user-data-dir=${join(folder, "profile")}`, "--remote-debugging-pipe", "about:blank"],
        { stdio: ["ignore", "ignore", "ignore", "pipe", "pipe"] });
    await once(chrome, "spawn", { signal: AbortSignal.timeout(4000) });
    const command = devtools(chrome);
    const writer = await openTab(command, running.origin);
    const presence = "document.querySelector('#presence').textContent";
    await eventually(writer, status, "Connected — Saved on server", "writer startup");
    await eventually(writer, presence, "1 editor connected", "presence counts the current editor");
    const reader = await openTab(command, running.origin);
    await eventually(reader, status, "Connected — Saved on server", "reader startup");
    const transfers = `JSON.stringify(performance.getEntriesByType("resource")
        .filter(entry => new URL(entry.name).pathname.startsWith("/assets/"))
        .map(entry => entry.transferSize))`;
    const cold = JSON.parse(await writer.evaluate(transfers));
    const warm = JSON.parse(await reader.evaluate(transfers));
    assert.equal(cold.length, 4);
    assert(cold.every(bytes => bytes > 0));
    assert.deepEqual(warm, [0, 0, 0, 0], "repeat navigation reuses static assets without transferring them");
    console.log(`docs browser: four cached assets avoided ${cold.reduce((a, b) => a + b)} transfer bytes`);
    await eventually(writer, presence, "2 editors connected", "existing editor sees a new tab");
    await eventually(reader, presence, "2 editors connected", "new editor sees the same count");
    await reader.evaluate("document.querySelector('#offline').click()");
    assert.equal(await reader.evaluate("document.querySelector('#presence').hidden"), true);
    await eventually(writer, presence, "1 editor connected", "offline editor leaves the count");
    await reader.evaluate("document.querySelector('#offline').click()");
    await eventually(writer, presence, "2 editors connected", "reconnect restores the count");
    await eventually(reader, presence, "2 editors connected", "reconnected editor sees the current count");
    await writer.send("Page.bringToFront");
    assert.equal(await writer.evaluate(focused), true, "an empty document should accept typing");

    const sentence = "Noch ein Satz. No dropped characters! ";
    await type(writer, sentence);
    await writer.send("Input.insertText", { text: "\u00e9\u{1f642}\u6f22" });
    const initial = sentence + "\u00e9\u{1f642}\u6f22";
    assert.equal(await writer.evaluate(text), initial, "rapid keyboard and Unicode input");
    await key(writer, "Backspace", 8);
    assert.equal(await writer.evaluate(text), initial.slice(0, -1), "Backspace retained preceding Unicode");
    await key(writer, "Enter", 13);
    assert.equal(await writer.evaluate(text), initial.slice(0, -1), "Enter opened a local paragraph without changing Markdown");
    await type(writer, "    Noch ein Satz");
    const activeLine = "document.getSelection().focusNode?.parentElement?.closest('.visual-line')?.textContent";
    assert.equal(await writer.evaluate(activeLine), "    Noch ein Satz",
        "typing after leading spaces should not drop characters or lose focus");
    const beforeComposition = initial.slice(0, -1) + "\n\n&#32;   Noch ein Satz";
    assert.equal(await writer.evaluate(text), beforeComposition, "leading spaces and subsequent keystrokes are all saved");
    await eventually(writer, status, "Connected — Saved on server", "input is durable before the concurrent edit");
    const collaborator = await running.connect();
    let replayed = 0;
    for (;;) {
        const frame = await collaborator.next();
        if (frame[0] === 4) break;
        assert.equal(frame[0], 3);
        assert.equal(frame.readUInt32BE(1), ++replayed);
    }
    await eventually(writer, presence, "3 editors connected", "v1 peers count without receiving presence frames");

    const composed = " \u6f22\u5b57";
    const remote = "Remote paragraph.\n\n";
    await writer.send("Input.imeSetComposition", { text: composed, selectionStart: 3, selectionEnd: 3 });
    collaborator.submit(splice(replayed + 1, 1, remote));
    await eventually(reader, text, remote + beforeComposition, "remote edit arrives during composition");
    assert.equal(await writer.evaluate(text), beforeComposition, "IME composition remains provisional");
    await writer.send("Input.insertText", { text: composed });
    await eventually(writer, text, remote + beforeComposition + composed, "IME commit inserts each character once");
    await type(writer, " followed by typing");
    const saved = remote + beforeComposition + composed + " followed by typing";
    assert.equal(await writer.evaluate(text), saved, "typing after composition is retained");
    await eventually(writer, status, "Connected — Saved on server", "all edits acknowledged");
    await eventually(reader, text, saved, "peer receives exactly what the writer saved");
    const reopened = await openTab(command, running.origin);
    await eventually(reopened, text, saved, "fresh tab replays the exact saved text");

    await writer.send("Page.bringToFront");
    const [from, to] = await writer.evaluate(`(() => {
        const rows = document.querySelectorAll('.visual-line');
        return [[rows[0], 7], [rows[1], 4]].map(([row, offset]) => {
            const range = document.createRange();
            range.setStart(row.firstChild, offset);
            range.collapse(true);
            const rect = range.getBoundingClientRect();
            return { x: rect.x, y: rect.y + rect.height / 2 };
        });
    })()`);
    await writer.send("Input.dispatchMouseEvent", { type: "mousePressed", button: "left", clickCount: 1, ...from });
    await writer.send("Input.dispatchMouseEvent", { type: "mouseMoved", button: "left", buttons: 1, ...to });
    await writer.send("Input.dispatchMouseEvent", { type: "mouseReleased", button: "left", clickCount: 1, ...to });
    const selected = "document.getSelection().toString().replace(/\\s+/g, ' ')";
    assert.equal(await writer.evaluate(selected), "paragraph. Noch", "mouse selection crosses paragraphs");
    await writer.evaluate("document.querySelector('#mode').click()");
    assert.equal(await writer.evaluate(`(() => {
        const el = document.querySelector('#editor');
        return el.value.slice(el.selectionStart, el.selectionEnd).replace(/\\s+/g, ' ');
    })()`), "paragraph. Noch", "Source retains the selection across paragraphs");

    await writer.evaluate(`(() => {
        const el = document.querySelector('#editor');
        el.value = 'Parent';
        el.setSelectionRange(el.value.length, el.value.length);
        el.dispatchEvent(new Event('input'));
        document.querySelector('#mode').click();
        const row = document.querySelector('#visual .visual-line');
        document.querySelector('#visual').focus();
        document.getSelection().collapse(row.firstChild, row.textContent.length);
        document.querySelector('[data-format=list]').click();
    })()`);
    await key(writer, "Enter", 13);
    await type(writer, "Child");
    await key(writer, "Tab", 9);
    assert.equal(await writer.evaluate(text), "- Parent\n  - Child", "Tab nests a bullet under its previous sibling");
    await key(writer, "Enter", 13);
    await type(writer, "Second");
    assert.equal(await writer.evaluate(text), "- Parent\n  - Child\n  - Second", "Enter continues a nested bullet list");
    await key(writer, "Tab", 9, 8);
    assert.equal(await writer.evaluate(text), "- Parent\n  - Child\n- Second", "Shift+Tab lifts a nested bullet");
    await writer.evaluate("document.querySelector('[data-format=ordered]').click()");
    await key(writer, "Enter", 13);
    await type(writer, "Third");
    assert.equal(await writer.evaluate(text), "- Parent\n  - Child\n1. Second\n2. Third", "Enter advances the ordered marker");
    await key(writer, "Tab", 9);
    const listed = "- Parent\n  - Child\n1. Second\n   1. Third";
    assert.equal(await writer.evaluate(text), listed, "Tab nests and restarts numbering");
    assert.equal(await writer.evaluate(`document.querySelector('#visual ul ul .visual-line')?.textContent`), "Child");
    assert.equal(await writer.evaluate(`document.querySelector('#visual ol ol .visual-line')?.textContent`), "Third");
    await eventually(writer, status, "Connected — Saved on server", "list edits are durable");
    await eventually(reader, text, listed, "list edits survive sync");

    await writer.evaluate(`(() => {
        document.querySelector('#mode').click();
        const el = document.querySelector('#editor');
        el.value = '- Anchor\\n- Parent\\n  1. Leaf';
        el.setSelectionRange(el.value.length, el.value.length);
        el.dispatchEvent(new Event('input'));
        document.querySelector('#mode').click();
        const row = [...document.querySelectorAll('#visual .visual-line')].find(row => row.textContent === 'Parent');
        document.querySelector('#visual').focus();
        document.getSelection().collapse(row.firstChild, row.textContent.length);
    })()`);
    await key(writer, "Tab", 9);
    assert.equal(await writer.evaluate(text), "- Anchor\n  - Parent\n    1. Leaf", "indenting a parent moves its child list");
    await key(writer, "Tab", 9, 8);
    assert.equal(await writer.evaluate(text), "- Anchor\n- Parent\n  1. Leaf", "outdenting a parent keeps its child list");

    const spaced = "First  \n\n\nSecond\n";
    await writer.evaluate(`(() => {
        document.querySelector('#mode').click();
        const el = document.querySelector('#editor');
        el.value = ${JSON.stringify(spaced)};
        el.setSelectionRange(el.value.length, el.value.length);
        el.dispatchEvent(new Event('input'));
        document.querySelector('#mode').click();
    })()`);
    await eventually(writer, status, "Connected — Saved on server", "original whitespace is durable");
    const commits = async () => (await (await fetch(running.origin + "/health", {
        signal: AbortSignal.timeout(3000)
    })).json()).edits;
    const beforeDraft = await commits();
    await writer.evaluate("document.querySelector('[data-format=append]').click()");
    await key(writer, "Enter", 13);
    await writer.evaluate(`(() => {
        const mode = document.querySelector('#mode');
        for (let i = 0; i < 3; i++) { mode.click(); mode.click(); }
    })()`);
    assert.equal(await writer.evaluate(text), spaced, "abandoned paragraphs and mode switches preserve Markdown exactly");
    assert.equal(await commits(), beforeDraft, "the preview-only draft was never journaled");
    assert.equal(await writer.evaluate("document.querySelectorAll('#visual .visual-line').length"), 2,
        "the empty draft is discarded on leaving Visual");

    await writer.evaluate(`(() => {
        const row = document.querySelector('#visual .visual-line');
        document.querySelector('#visual').focus();
        document.getSelection().collapse(row.lastChild, row.lastChild.length);
    })()`);
    await key(writer, "Enter", 13);
    assert.equal(await writer.evaluate(text), spaced, "an empty paragraph between blocks does not alter their separators");
    await type(writer, "Between");
    const drafted = "First  \n\nBetween\n\n\nSecond\n";
    assert.equal(await writer.evaluate(text), drafted, "typing saves the draft and preserves existing whitespace");
    await writer.evaluate(`(() => {
        const row = [...document.querySelectorAll('#visual .visual-line')].at(-1);
        document.getSelection().collapse(row.firstChild, 3);
    })()`);
    await key(writer, "Enter", 13);
    const split = "First  \n\nBetween\n\n\nSec\n\nond\n";
    assert.equal(await writer.evaluate(text), split, "Enter inside text still splits it immediately");
    await eventually(reader, text, split, "the peer receives the exact whitespace after real edits");
    await writer.evaluate("document.querySelector('[data-format=append]').click()");
    await writer.send("Input.imeSetComposition", { text: "\u6f22", selectionStart: 1, selectionEnd: 1 });
    assert.equal(await writer.evaluate(text), split, "composing in an empty draft does not save separators");
    await writer.send("Input.insertText", { text: "\u6f22" });
    await eventually(reader, text, split + "\n\u6f22", "IME commits the draft with one missing separator");

    async function visualFixture(markdown) {
        await writer.evaluate(`(() => {
            document.querySelector('#mode').click();
            const el = document.querySelector('#editor');
            el.value = ${JSON.stringify(markdown)};
            el.setSelectionRange(el.value.length, el.value.length);
            el.dispatchEvent(new Event('input'));
            document.querySelector('#mode').click();
        })()`);
    }

    async function selectVisual(first, start, last = first, end = start) {
        await writer.evaluate(`(() => {
            const rows = document.querySelectorAll('#visual .visual-line');
            function point(row, offset) {
                const walk = document.createTreeWalker(row, NodeFilter.SHOW_TEXT);
                for (let node; (node = walk.nextNode());) {
                    if (offset <= node.length) return [node, offset];
                    offset -= node.length;
                }
                throw new Error('test selection is outside the row');
            }
            document.querySelector('#visual').focus();
            document.getSelection().setBaseAndExtent(...point(rows[${first}], ${start}), ...point(rows[${last}], ${end}));
        })()`);
    }

    await visualFixture("Alpha\n\nBeta\n\nGamma");
    await selectVisual(0, 2, 1, 2);
    await type(writer, "X");
    assert.equal(await writer.evaluate(text), "AlXta\n\nGamma", "typing replaces a cross-paragraph selection");
    await selectVisual(0, 5);
    await writer.evaluate(`(() => {
        const data = new DataTransfer();
        data.setData('text/plain', ' one\\nTwo');
        document.querySelector('#visual').dispatchEvent(new ClipboardEvent('paste', { clipboardData: data, bubbles: true }));
    })()`);
    assert.equal(await writer.evaluate(text), "AlXta one\n\nTwo\n\nGamma", "multiline paste inserts paragraphs in Visual");

    await visualFixture("**Alpha**");
    await selectVisual(0, 2);
    await key(writer, "Enter", 13);
    assert.equal(await writer.evaluate(text), "**Al**\n\n**pha**", "splitting bold text keeps both sides bold");
    await selectVisual(1, 0);
    await key(writer, "Backspace", 8);
    assert.equal(await writer.evaluate(text), "**Alpha**", "joining paragraphs keeps their formatting");
    await writer.evaluate("document.querySelector('[data-format=undo]').click()");
    assert.equal(await writer.evaluate(text), "**Al**\n\n**pha**", "Visual undo restores the local split");
    await writer.evaluate("document.querySelector('[data-format=redo]').click()");
    assert.equal(await writer.evaluate(text), "**Alpha**", "Visual redo restores the join");
    await eventually(reader, text, "**Alpha**", "the direct Visual changes sync exactly");
    collaborator.submit(splice(900, 1, "Peer paragraph.\n\n"));
    await eventually(writer, text, "Peer paragraph.\n\n**Alpha**", "collaborator's edit arrives before undo");
    await writer.evaluate("document.querySelector('[data-format=undo]').click()");
    assert.equal(await writer.evaluate(text), "Peer paragraph.\n\n**Alpha**", "undo never rewinds a peer edit");

    await visualFixture("- Parent\n  - Child");
    await selectVisual(0, 0);
    await writer.evaluate("document.querySelector('[data-format=heading]').click()");
    assert.equal(await writer.evaluate("document.querySelector('.visual-edit-form textarea').value"),
        "- Parent\n  - Child", "ambiguous list changes open the exact Markdown in place");
    assert.equal(await writer.evaluate("document.querySelector('#source-view').hidden"), true);
    await writer.evaluate("[...document.querySelectorAll('.visual-edit-form button')].find(b => b.textContent === 'Cancel').click()");
    assert.equal(await writer.evaluate(text), "- Parent\n  - Child", "cancel leaves the list unchanged");

    await writer.evaluate(`(() => {
        document.querySelector('#mode').click();
        const el = document.querySelector('#editor');
        el.value = 'Label\\n\\n> Quoted text\\n\\n\`\`\`txt\\noriginal\\n\`\`\`\\n';
        el.setSelectionRange(0, 0);
        el.dispatchEvent(new Event('input'));
        document.querySelector('#mode').click();
        const row = document.querySelector('#visual .visual-line');
        document.querySelector('#visual').focus();
        document.getSelection().setBaseAndExtent(row.firstChild, 0, row.firstChild, 5);
        document.querySelector('[data-format=link]').click();
    })()`);
    async function submit(values) {
        await writer.evaluate(`(() => {
            const form = document.querySelector('.visual-edit-form');
            [...form.querySelectorAll('input, textarea')].forEach((input, i) => {
                if (i < ${values.length}) input.value = ${JSON.stringify(values)}[i];
            });
            form.requestSubmit();
        })()`);
    }
    await submit(["/notes"]);
    assert.equal(await writer.evaluate("document.querySelector('#visual a').getAttribute('href')"), "/notes");
    await writer.evaluate("document.querySelector('[aria-label=\"Edit link: Label\"]').click()");
    await submit(["/other-notes"]);
    assert.equal(await writer.evaluate(text), "[Label](</other-notes>)\n\n> Quoted text\n\n```txt\noriginal\n```\n");

    await writer.evaluate(`(() => {
        document.querySelector('[data-format=append]').click();
        document.querySelector('[data-format=autolink]').click();
    })()`);
    await submit(["reader@example.net"]);
    assert.equal(await writer.evaluate("document.querySelector('#visual a[href^=mailto]').textContent"), "reader@example.net");

    let imageLoads = 0;
    const pixel = Buffer.from("iVBORw0KGgoAAAANSUhEUgAAAAEAAAABCAQAAAC1HAwCAAAAC0lEQVR42mP8/x8AAwMCAO+jR1sAAAAASUVORK5CYII=", "base64");
    imageServer = createServer((request, response) => {
        imageLoads++;
        response.writeHead(200, { "Content-Type": "image/png" }).end(pixel);
    });
    imageServer.listen(0, "127.0.0.1");
    await once(imageServer, "listening", { signal: AbortSignal.timeout(3000) });
    await writer.evaluate(`(() => {
        document.querySelector('[data-format=append]').click();
        document.querySelector('[data-format=image]').click();
    })()`);
    const imageURL = `http://127.0.0.1:${imageServer.address().port}/image.png`;
    await submit([imageURL, "A diagram"]);
    assert.equal(await writer.evaluate("document.querySelector('#visual .md-image').textContent"), "A diagram");
    assert.equal(imageLoads, 0, "rendering an image must not make a request");
    await writer.evaluate("document.querySelector('#visual .md-image').click()");
    await eventually(writer, "document.querySelector('#visual img')?.naturalWidth", 1, "click loads the inline image");
    assert.equal(imageLoads, 1, "only the clicked preview loads the image");

    await writer.evaluate("document.querySelector('#visual blockquote + div > button').click()");
    await submit(["> Updated quote\n"]);
    assert.equal(await writer.evaluate("document.querySelector('#visual blockquote').textContent.trim()"), "Updated quote");
    await writer.evaluate("document.querySelector('#visual pre + div > button').click()");
    await submit(["```txt\nchanged code\n```\n"]);
    assert.equal(await writer.evaluate("document.querySelector('#visual pre code').textContent.trim()"), "changed code");
    const rich = await writer.evaluate(text);
    await eventually(reader, text, rich, "the browser peer receives the exact link, image and block edits");
    await writer.evaluate(`(() => {
        document.querySelector('#visual pre + div > button').click();
        document.querySelector('.visual-edit-form textarea').value = 'My unsaved draft';
    })()`);
    collaborator.submit(splice(1000, 1, "Concurrent paragraph.\n\n"));
    await eventually(reader, text, "Concurrent paragraph.\n\n" + rich, "another client updates the open document");
    await eventually(writer, "document.querySelector('.visual-edit-form button[type=submit]').disabled", true,
        "saving an out-of-date Markdown block is disabled");
    assert.equal(await writer.evaluate("document.querySelector('.visual-edit-form textarea').value"), "My unsaved draft");
    console.log("docs browser check: editing, sync, opt-in images, resource controls and in-place block editing OK");

    await running.stop();
    const longLog = join(folder, "long.log");
    await writeFile(longLog, "");
    running = await launch(binary, longLog);
    const longWriter = await openTab(command, running.origin);
    const longReader = await openTab(command, running.origin);
    await eventually(longWriter, status, "Connected — Saved on server", "large writer startup");
    await eventually(longReader, status, "Connected — Saved on server", "large reader startup");
    await longWriter.send("Page.bringToFront");
    const long = nearCapacity(15600);
    await longWriter.evaluate(`(() => {
        document.querySelector('#mode').click();
        const el = document.querySelector('#editor');
        el.value = ${JSON.stringify(long)};
        el.setSelectionRange(el.value.length, el.value.length);
        el.dispatchEvent(new Event('input'));
        document.querySelector('#mode').click();
        const line = document.querySelector('#visual h2 .visual-line');
        document.querySelector('#visual').focus();
        document.getSelection().collapse(line.firstChild, line.textContent.length);
    })()`);
    await eventually(longReader, text, long, "large document syncs exactly");
    await type(longWriter, " updated");
    const revised = long.replace("Review notes", "Review notes updated");
    await eventually(longReader, text, revised, "Visual typing works in the large document");
    assert.equal(await longReader.evaluate("document.querySelectorAll('#visual .md-image').length"), 40);

    await longWriter.evaluate(`(() => {
        document.querySelector('#offline').click();
        document.querySelector('#mode').click();
        const el = document.querySelector('#editor');
        el.value += '\\n\\nOffline note.';
        el.setSelectionRange(el.value.length, el.value.length);
        el.dispatchEvent(new Event('input'));
    })()`);
    assert.equal(await longReader.evaluate(text), revised, "offline change is not yet visible to the peer");
    await longWriter.evaluate("document.querySelector('#offline').click()");
    const final = revised + "\n\nOffline note.";
    await eventually(longReader, text, final, "large document survives offline editing and reconnect");
    await eventually(longWriter, status, "Connected — Saved on server", "large document is durable");
    await longWriter.evaluate(`(() => {
        const el = document.querySelector('#editor');
        el.value += 'z'.repeat(1024);
        el.setSelectionRange(el.value.length, el.value.length);
        el.dispatchEvent(new Event('input'));
    })()`);
    assert.equal(await longWriter.evaluate(status), "Not saved: Editing history limit reached.");
    assert.equal(await longWriter.evaluate(text), final, "rejected edit does not replace the saved document");
    await running.stop();
    running = await launch(binary, longLog);
    const afterRestart = await openTab(command, running.origin);
    await eventually(afterRestart, text, final, "large Markdown document restarts byte-for-byte");
    console.log("docs browser check: 15,600-character mixed Markdown, Visual editing, offline sync, overflow and restart OK");
} finally {
    try {
        imageServer?.close();
        if (chrome?.pid && chrome.exitCode === null && chrome.signalCode === null) {
            const exit = once(chrome, "exit", { signal: AbortSignal.timeout(4000) });
            chrome.kill();
            await exit;
        }
    } finally {
        await running?.stop();
        await rm(folder, { recursive: true, force: true });
    }
}
