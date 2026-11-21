import { MAX_MARKDOWN_UNITS, enableImagePreview, renderMarkdown } from "./markdown.mjs";
import { visualEditor } from "./visual.mjs";

const editor = document.querySelector("#editor");
editor.maxLength = MAX_MARKDOWN_UNITS;
const preview = document.querySelector("#preview");
enableImagePreview(preview);
const status = document.querySelector("#status");
const presence = document.querySelector("#presence");
const offline = document.querySelector("#offline");
const download = document.querySelector("#download");
const documentName = document.querySelector("#document-name").textContent;
const mode = document.querySelector("#mode");
const sourceView = document.querySelector("#source-view");
const visualView = document.querySelector("#visual-view");
const encoder = new TextEncoder();
const decoder = new TextDecoder("utf-8", { fatal: true, ignoreBOM: true });
const replica = new Uint32Array(2);
do crypto.getRandomValues(replica); while (!(replica[0] || replica[1]));
const root = new Uint8Array(16);
const pending = new Map();
let wasm, db, socket, cursor = 0, inflight = null, reconnect;
let loaded = false, online = false, paused = false, composing = false, failure = "";
let connectedEditors = 0;
let editIssue = "";
const undo = [], redo = [];
let view = { text: "", ids: new Uint8Array() };
let previewFrame, previewText = "";
let visualMode = true;
const visual = visualEditor(document.querySelector("#visual"), document.querySelector("#format"),
    document.querySelector("#visual-message"), {
        commit: replaceText,
        history(again) {
            const from = again ? redo : undo, to = again ? undo : redo;
            const change = from.at(-1);
            if (!change) return false;
            const old = again ? change.before : change.after;
            const replacement = again ? change.after : change.before;
            if (view.text.slice(change.start, change.start + old.length) !== old) return false;
            if (!replaceText(change.start, change.start + old.length, replacement,
                             change.start + replacement.length, change.start + replacement.length, false)) return true;
            from.pop();
            to.push(change);
            return true;
        },
        compose(active, refresh = false) {
            composing = active;
            if (refresh) render();
        }
    });

function schedulePreview() {
    if (previewFrame !== undefined) return;
    previewFrame = requestAnimationFrame(() => {
        previewFrame = undefined;
        const source = editor.value;
        if (previewText === source) return;
        previewText = source;
        try {
            const html = renderMarkdown(source);
            if (html) preview.innerHTML = html;
            else preview.textContent = "Markdown preview appears here.";
        } catch (error) {
            console.error("Markdown preview failed", error);
            preview.textContent = "Markdown preview unavailable. The source is unchanged.";
        }
    });
}

function describe() {
    const unsafe = [...pending.values()].some(item => !item.stored);
    const place = paused ? "Offline" : online ? "Connected" : "Connecting";
    const state = unsafe ? "Saving to this browser..." : pending.size
        ? `${pending.size} pending (stored in this browser)` : online ? "Saved on server" : "No pending edits";
    status.textContent = failure ? `Blocked: ${failure}` :
        editIssue ? `Not saved: ${editIssue}` : `${place} — ${state}`;
    presence.hidden = !online || paused || !!failure || !connectedEditors;
    const countLabel = connectedEditors === 1 ? "1 editor connected" : `${connectedEditors} editors connected`;
    if (!presence.hidden && presence.textContent !== countLabel) presence.textContent = countLabel;
    editor.disabled = !loaded;
    editor.readOnly = !!failure;
    offline.disabled = !loaded || !!failure;
    offline.textContent = paused ? "Reconnect" : "Work offline";
    download.disabled = !loaded;
    mode.disabled = !loaded || composing;
    visual.setEnabled(loaded && !failure);
}

function block(error) {
    failure ||= error instanceof Error ? error.message : String(error);
    clearTimeout(reconnect);
    socket?.close();
    describe();
}

function openOutbox() {
    return new Promise((resolve, reject) => {
        const request = indexedDB.open("greenfield-docs-v1", 1);
        request.onupgradeneeded = () => request.result.createObjectStore("outbox");
        request.onsuccess = () => resolve(request.result);
        request.onerror = () => reject(request.error);
        request.onblocked = () => reject(new Error("IndexedDB upgrade blocked by another tab"));
    });
}

function outbox(mode, action) {
    return new Promise((resolve, reject) => {
        const tx = db.transaction("outbox", mode, { durability: "strict" });
        const request = action(tx.objectStore("outbox"));
        tx.oncomplete = () => resolve(request.result);
        tx.onabort = () => reject(tx.error || new Error("IndexedDB transaction aborted"));
    });
}

function packetView(bytes) { return new DataView(bytes.buffer, bytes.byteOffset, bytes.byteLength); }

function key(bytes) {
    return Array.from(bytes.subarray(0, 12), b => b.toString(16).padStart(2, "0")).join("");
}

function memory(at, size) { return new Uint8Array(wasm.memory.buffer, at, size); }

function apply(bytes) {
    if (bytes.length > wasm.edit_max()) return 2;
    memory(wasm.edit_input(), bytes.length).set(bytes);
    return wasm.edit_apply(bytes.length);
}

function scalarOffset(text, utf16) {
    let units = 0, count = 0;
    for (const scalar of text) {
        units += scalar.length;
        if (units > utf16) break;
        count++;
    }
    return count;
}

function anchor(snapshot, index) {
    return index > 0 ? snapshot.ids.subarray((index - 1) * 16, index * 16) : root;
}

function caret(anchors, direction) {
    return { anchors, direction };
}

function render(selection) {
    if (composing || failure) return;
    const restoreVisual = selection || visual.ownsFocus();
    if (!selection) {
        const [start, end, direction = editor.selectionDirection] =
            (visualMode && visual.selection()) || [editor.selectionStart, editor.selectionEnd];
        selection = caret([start, end].map(
            offset => anchor(view, scalarOffset(view.text, offset))), direction);
    }
    const n = wasm.edit_render();
    const text = decoder.decode(memory(wasm.edit_text(), n));
    view = { text, ids: memory(wasm.edit_ids(), Array.from(text).length * 16).slice() };
    const offsets = selection.anchors.map(id => {
        memory(wasm.edit_input(), 16).set(id);
        return wasm.edit_position();
    });
    if (editor.value !== text) editor.value = text;
    const first = Math.min(...offsets), last = Math.max(...offsets);
    editor.setSelectionRange(first, last, selection.direction);
    if (visualMode) visual.render(text, restoreVisual ? first : null, restoreVisual ? last : null, selection.direction);
    else schedulePreview();
}

function flush() {
    if (!online || paused || failure || inflight || socket?.readyState !== WebSocket.OPEN) return;
    const next = pending.entries().next().value;
    if (!next || !next[1].stored) return;
    const [id, { bytes }] = next;
    const frame = new Uint8Array(bytes.length + 1);
    frame[0] = 2;
    frame.set(bytes, 1);
    socket.send(frame);
    inflight = id;
}

function committed(id) {
    if (pending.delete(id)) outbox("readwrite", store => store.delete(id)).catch(block);
    if (inflight === id) inflight = null;
}

function replaceText(start, end, replacement, selectionStart = start + replacement.length,
                     selectionEnd = selectionStart, record = true) {
    if (!loaded || failure || composing || start < 0 || end < start || end > view.text.length) return false;
    editor.value = view.text.slice(0, start) + replacement + view.text.slice(end);
    editor.setSelectionRange(selectionStart, selectionEnd);
    return localEdit({ start, end, replacement }, record);
}

function localEdit(range = null, record = true) {
    if (composing || !loaded || failure) return;
    try {
        const updated = editor.value;
        if (updated === view.text) { render(); return; }
        function rejectEdit(message) {
            const at = Math.min(range?.start ?? editor.selectionStart, view.text.length);
            editor.value = view.text;
            editor.setSelectionRange(at, at);
            editIssue = message;
            render();
            describe();
        }
        const a = Array.from(view.text), b = Array.from(updated);
        const selection = [editor.selectionStart, editor.selectionEnd].map(n => scalarOffset(updated, n));
        let begin = 0, removed, addition;
        if (range) {
            begin = scalarOffset(view.text, range.start);
            removed = scalarOffset(view.text, range.end) - begin;
            addition = range.replacement;
        } else {
            let tail = 0;
            while (begin < a.length && begin < selection[0] && a[begin] === b[begin]) begin++;
            while (tail < a.length - begin && tail < b.length - begin &&
                   a[a.length - 1 - tail] === b[b.length - 1 - tail]) tail++;
            removed = a.length - begin - tail;
            addition = b.slice(begin, b.length - tail).join("");
        }
        const inserted = Array.from(addition).length;
        const utf8 = encoder.encode(addition);
        const packetSize = 32 + removed * 16 + utf8.length;
        if (utf8.length > 65535 || removed > 65535 || packetSize > wasm.edit_max()) {
            rejectEdit("This edit is too large; try a smaller change.");
            return;
        }
        const tick = wasm.edit_clock() + 1;
        const bytes = new Uint8Array(packetSize), data = packetView(bytes);
        data.setUint32(0, tick);
        data.setUint32(4, replica[0]);
        data.setUint32(8, replica[1]);
        if (inserted) bytes.set(anchor(view, begin), 12);
        data.setUint16(28, removed);
        data.setUint16(30, utf8.length);
        bytes.set(view.ids.subarray(begin * 16, (begin + removed) * 16), 32);
        bytes.set(utf8, 32 + removed * 16);
        const result = apply(bytes);
        if (result === 4) { rejectEdit("Editing history limit reached."); return; }
        if (result !== 0) throw new Error("Edit rejected by text model");
        if (record) {
            undo.push({ start: a.slice(0, begin).join("").length, before: a.slice(begin, begin + removed).join(""),
                after: addition });
            if (undo.length > 100) undo.shift();
            redo.length = 0;
        }
        editIssue = "";
        const anchors = selection.map(pos => {
            if (pos <= begin) return anchor(view, pos);
            if (pos > begin + inserted) return anchor(view, pos - inserted + removed);
            const id = new Uint8Array(16);
            id.set(bytes.subarray(0, 12));
            packetView(id).setUint32(12, pos - begin);
            return id;
        });
        const id = key(bytes), item = { bytes, stored: false };
        pending.set(id, item);
        render(caret(anchors, editor.selectionDirection));
        describe();
        outbox("readwrite", store => store.put(bytes, id)).then(() => {
            item.stored = true;
            describe();
            flush();
        }).catch(block);
        return true;
    } catch (error) {
        block(error);
    }
}

function receive(p) {
    switch (p[0]) {
    case 3: {
        if (p.length < 37) break;
        const next = packetView(p).getUint32(1);
        if (next !== cursor + 1) throw new Error("Server replay cursor is not contiguous");
        const op = p.subarray(5), result = apply(op);
        if (result > 1) throw new Error(`Cannot replay server edit (${result})`);
        if (result === 0) undo.length = redo.length = 0;
        cursor = next;
        committed(key(op));
        if (loaded) render();
        return;
    }
    case 4:
        if (p.length !== 1 || online) break;
        if (!loaded) {
            for (const { bytes } of pending.values()) {
                const result = apply(bytes);
                if (result > 1) throw new Error(`Cannot restore a pending edit (${result})`);
            }
            loaded = true;
            render();
            if (visualMode) {
                visual.setEnabled(true);
                if (document.activeElement === document.body) visual.focusEmpty();
            }
        }
        online = true;
        return;
    case 5:
        if (p.length !== 13) break;
        committed(key(p.subarray(1)));
        return;
    case 6:
        if (p.length !== 2) break;
        throw new Error(({2: "Server rejected an edit", 3: "Edit refers to missing history",
                          4: "Server history limit reached", 5: "Server storage failed"})[p[1]] ||
                        `Server error (${p[1]})`);
    case 7:
        if (!online || p.length !== 2 || !p[1]) break;
        connectedEditors = p[1];
        return;
    }
    throw new Error("Invalid server message");
}

function connect() {
    if (paused || failure) return;
    const ws = new WebSocket(`${location.protocol === "https:" ? "wss:" : "ws:"}//${location.host}/sync`);
    socket = ws;
    ws.binaryType = "arraybuffer";
    ws.onopen = () => {
        if (ws !== socket || paused || failure) { ws.close(); return; }
        const hello = Uint8Array.of(1, 2, 0, 0, 0, 0);
        packetView(hello).setUint32(2, cursor);
        ws.send(hello);
    };
    ws.onmessage = event => {
        if (ws !== socket || paused || failure) return;
        try {
            receive(new Uint8Array(event.data));
            describe();
            flush();
        } catch (error) {
            block(error);
        }
    };
    ws.onclose = () => {
        if (ws !== socket) return;
        online = false;
        connectedEditors = 0;
        inflight = null;
        describe();
        if (!paused && !failure) reconnect = setTimeout(connect, 750);
    };
}

editor.addEventListener("compositionstart", () => { composing = true; });
editor.addEventListener("compositionend", () => {
    // The final input event can follow compositionend.
    setTimeout(() => { composing = false; localEdit(); render(); }, 0);
});
editor.addEventListener("input", () => localEdit());
mode.addEventListener("click", () => {
    if (composing || visual.isEditing()) return;
    if (visualMode) {
        const offsets = visual.selection();
        if (offsets) editor.setSelectionRange(...offsets);
        visual.discardDraft();
    }
    visualMode = !visualMode;
    sourceView.hidden = visualMode;
    visualView.hidden = !visualMode;
    mode.textContent = visualMode ? "Switch to Source" : "Switch to Visual";
    if (visualMode) {
        visual.render(editor.value);
        visual.focusEmpty();
    }
    else { schedulePreview(); editor.focus(); }
});
offline.addEventListener("click", () => {
    paused = !paused;
    clearTimeout(reconnect);
    if (paused) {
        online = false;
        connectedEditors = 0;
        inflight = null;
        socket?.close();
    } else connect();
    describe();
});
download.addEventListener("click", () => {
    const url = URL.createObjectURL(new Blob([editor.value], { type: "text/markdown;charset=utf-8" }));
    const link = document.createElement("a");
    link.href = url;
    link.download = documentName;
    document.body.append(link);
    link.click();
    link.remove();
    setTimeout(() => URL.revokeObjectURL(url), 1000);
});

try {
    const response = await fetch(new URL("./edit.wasm", import.meta.url));
    if (!response.ok) throw new Error(`Cannot load editor (${response.status})`);
    ({ instance: { exports: wasm } } = await WebAssembly.instantiateStreaming(response));
    db = await openOutbox();
    const restored = await outbox("readonly", store => store.getAll());
    restored.sort((a, b) => key(a).localeCompare(key(b)));
    for (const bytes of restored) pending.set(key(bytes), { bytes, stored: true });
    describe();
    connect();
} catch (error) {
    block(error);
}
