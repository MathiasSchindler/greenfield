import { BOLD, ITALIC, MAX_MARKDOWN_UNITS, enableImagePreview, inlineParts, inlinePoint,
    resourceMarkdown, serializeInline, toggleInline, visualBlocks } from "./markdown.mjs";

function atOffset(element, node, offset) {
    if (!element.contains(node)) return null;
    const range = document.createRange();
    range.selectNodeContents(element);
    range.setEnd(node, offset);
    return range.toString().length;
}

function offsetPoint(element, position) {
    const walker = document.createTreeWalker(element, NodeFilter.SHOW_TEXT);
    let offset = 0;
    for (let node; (node = walker.nextNode());) {
        const to = offset + node.length;
        if (position <= to) return [node, position - offset];
        offset = to;
    }
    return [element, element.childNodes.length];
}

function sourceRange(row, start, end) {
    const choices = row.runs.filter(r => start >= r.offset && end <= r.offset + r.text.length);
    const run = choices.at(-1);
    if (run) {
        return { run, start: row.from + run.points[start - run.offset],
            end: row.from + run.points[end - run.offset] };
    }
    if (start === 0 && end === row.text.length) return { start: row.from, end: row.to };
    return null;
}

function displayOffset(row, source) {
    let best = 0, distance = Infinity;
    for (const run of row.runs) {
        run.points.forEach((point, i) => {
            const next = Math.abs(row.from + point - source);
            if (next < distance) { distance = next; best = run.offset + i; }
        });
    }
    return best;
}

function literal(text, row, start) {
    let result = text.replace(/[\\*_`[\]<>&#~]/g, "\\$&");
    // Keep literal leading whitespace from becoming Markdown indentation.
    if ((row.kind === "paragraph" || row.kind === "list") && start === 0 && /^[ \t]/.test(text))
        result = `&#${text.charCodeAt(0)};` + result.slice(1);
    if (row.kind === "paragraph" && ((start === 0 && /^[-+=]/.test(text)) ||
        (/^\d{1,9}$/.test(row.text.slice(0, start)) && /^[.)]/.test(text)))) result = "\\" + result;
    return result;
}

export function visualEditor(surface, toolbar, message, { commit, compose, history }) {
    let source, enabled = false, rows = [], regions = [], composition = null;
    let draftAt = null, renderedDraft = null, needsRender = false;
    let activeEdit = null;
    let byElement = new WeakMap();
    const segmenter = new Intl.Segmenter(undefined, { granularity: "grapheme" });
    const resourceNames = { link: "Link", autolink: "Autolink", image: "Image" };

    enableImagePreview(surface);

    function replaceRange(start, end, value, selectionStart = start + value.length, selectionEnd = selectionStart) {
        const old = Array.from(source.slice(start, end)), next = Array.from(value);
        let i = 0, j = 0;
        while (i < old.length && i < next.length && old[i] === next[i]) i++;
        while (j < old.length - i && j < next.length - i &&
            old[old.length - 1 - j] === next[next.length - 1 - j]) j++;
        commit(start + old.slice(0, i).join("").length, end - old.slice(old.length - j).join("").length,
            next.slice(i, next.length - j).join(""), selectionStart, selectionEnd);
    }

    function button(text, action) {
        const element = document.createElement("button");
        element.type = "button";
        element.textContent = text;
        element.disabled = !enabled;
        element.addEventListener("click", action);
        return element;
    }

    function openEdit(kind, span, location, original, label = "", draft = false, temporary = false, notice = "", pasted = "") {
        if (!enabled || composition || activeEdit) return;
        const form = document.createElement("form");
        const markdown = kind === "markdown";
        const heading = markdown ? "Edit Markdown for this block" : `${original ? "Edit" : "Insert"} ${resourceNames[kind]}`;
        form.className = "visual-edit-form";
        form.contentEditable = "false";
        form.setAttribute("aria-label", heading);
        const error = document.createElement("p");
        error.setAttribute("role", "status");
        error.textContent = notice;
        function field(name, value, multiline = false) {
            const wrapper = document.createElement("label");
            const input = document.createElement(multiline ? "textarea" : "input");
            if (multiline) input.rows = 4;
            input.value = value;
            wrapper.append(name, input);
            form.append(wrapper);
            return input;
        }
        const target = markdown ? field("Markdown", source.slice(span.start, span.end), true) :
            field(kind === "autolink" ? "URL or email address" : "URL", original?.target ?? "");
        if (pasted) field("Text to paste", pasted, true).readOnly = true;
        const caption = !markdown && kind !== "autolink" ?
            field(kind === "image" ? "Alt text" : "Link text", original?.label ?? label) : null;
        const title = caption ? field("Title (optional)", original?.title ?? "") : null;
        const actions = document.createElement("div");
        actions.className = "tools";
        const apply = document.createElement("button");
        apply.type = "submit";
        apply.textContent = markdown || original ? "Save" : "Insert";
        const opened = source;
        const trigger = document.activeElement;
        function close(refresh) {
            form.remove();
            if (temporary) location.remove();
            activeEdit = null;
            setControls();
            if (refresh) editor.render(source);
            if (trigger instanceof HTMLElement && trigger.isConnected) trigger.focus({ preventScroll: true });
        }
        actions.append(apply, button("Cancel", () => close(true)));
        form.append(actions, error);
        form.addEventListener("submit", event => {
            event.preventDefault();
            if (!enabled || source !== opened) return;
            let value;
            try {
                value = markdown ? target.value :
                    resourceMarkdown(kind, target.value, caption?.value, title?.value, original);
            } catch (problem) {
                error.textContent = problem.message;
                return;
            }
            if (source.length - (span.end - span.start) + value.length > MAX_MARKDOWN_UNITS) {
                error.textContent = "This change exceeds the document size limit.";
                return;
            }
            close(false);
            if (draft) commitDraft(span.start, value);
            else replaceRange(span.start, span.end, value);
        });
        activeEdit = { form, apply, error, opened };
        location.append(form);
        setControls();
        target.focus();
    }

    function rowAt(node, offset) {
        const element = node.nodeType === Node.ELEMENT_NODE ? node : node.parentElement;
        const root = element?.closest(".visual-line");
        const row = byElement.get(root);
        if (row) return { row, offset: atOffset(root, node, offset) };
        const child = element?.firstElementChild;
        const attached = byElement.get(child);
        if (attached && node === element && element.childNodes.length === 1)
            return { row: attached, offset: offset === 0 ? 0 : attached.text.length };
        return null;
    }

    function selected() {
        const selection = document.getSelection();
        if (!selection.rangeCount) return null;
        const range = selection.getRangeAt(0);
        const start = rowAt(range.startContainer, range.startOffset);
        const end = rowAt(range.endContainer, range.endOffset);
        return start && end ? { row: start.row, last: end.row, start: start.offset, end: end.offset,
            direction: selection.direction === "backward" ? "backward" : "forward" } : null;
    }

    function editableSelection() {
        const pick = selected();
        if (pick && pick.row === pick.last) return pick;
        if (!document.getSelection().isCollapsed) openAffectedBlocks("This action spans several blocks.", pick);
        return null;
    }

    function openAffectedBlocks(notice, pick, pasted = "") {
        const selection = document.getSelection();
        const range = selection.rangeCount ? selection.getRangeAt(0) : null;
        const affected = regions.filter(({ node }) => pick ?
            node.contains(pick.row.element) || node.contains(pick.last.element) :
            range?.intersectsNode(node));
        if (!affected.length) { message.textContent = notice; return; }
        const first = affected[0], last = affected.at(-1), location = document.createElement("div");
        first.node.after(location);
        openEdit("markdown", { start: first.start, end: last.end }, location, null, "", false, true, notice, pasted);
    }

    function sameParagraphSequence(first, last) {
        const a = rows.indexOf(first), b = rows.indexOf(last);
        if (a < 0 || b < a) return false;
        for (let i = a; i <= b; i++) {
            const row = rows[i];
            if (row.kind !== "paragraph" || row.draft) return false;
            if (i > a) {
                const gap = source.slice(rows[i - 1].to, row.start);
                if (!/^[ \t]*\n[ \t\n]*$/.test(gap)) return false;
            }
        }
        return true;
    }

    function rewriteSelection({ row, last, start, end }, lines, separator = "\n\n") {
        if (row !== last && !sameParagraphSequence(row, last)) return false;
        const head = inlineParts(row.body, row.runs).filter(part => part.at + part.char.length <= start);
        const tail = inlineParts(last.body, last.runs).filter(part => part.at >= end);
        const out = [];
        let caret = row.from;
        for (const [i, line] of lines.entries()) {
            const parts = Array.from(line, char => ({ char, style: 0,
                raw: /[\x21-\x2f\x3a-\x40\x5b-\x60\x7b-\x7e]/.test(char) ? "\\" + char : char }));
            if (!i) parts.unshift(...head);
            const size = parts.reduce((n, part) => n + part.char.length, 0);
            if (i === lines.length - 1) parts.push(...tail);
            // A leading space must not become CommonMark indentation.
            if (/^[ \t]$/.test(parts[0]?.char ?? "")) parts[0].raw = `&#${parts[0].char.charCodeAt(0)};`;
            const segment = serializeInline(parts);
            if (!segment) return false;
            if (i === lines.length - 1) caret += inlinePoint(segment.runs, size, true);
            else caret += segment.markdown.length + separator.length;
            out.push(segment.markdown);
        }
        replaceRange(row.from, last.to, out.join(separator), caret);
        return true;
    }

    function joinBlocks(row, backwards) {
        const adjacent = rows[rows.indexOf(row) + (backwards ? -1 : 1)];
        const first = backwards ? adjacent : row, last = backwards ? row : adjacent;
        if (first && last && rewriteSelection({ row: first, last, start: first.text.length, end: 0 }, [""])) return;
        const index = regions.findIndex(({ node }) => node.contains(row.element));
        const neighbor = regions[index + (backwards ? -1 : 1)];
        if (!neighbor || index < 0) { message.textContent = "There is no adjacent block to join."; return; }
        const region = regions[index], location = document.createElement("div");
        region.node.after(location);
        openEdit("markdown", { start: Math.min(region.start, neighbor.start), end: Math.max(region.end, neighbor.end) },
            location, null, "", false, true, "Review the Markdown before joining these blocks.");
    }

    function selectOffsets(row, start, end = start, last = row, direction = "forward") {
        const firstPoint = offsetPoint(row.element, start), lastPoint = offsetPoint(last.element, end);
        surface.focus({ preventScroll: true });
        if (direction === "backward") document.getSelection().setBaseAndExtent(...lastPoint, ...firstPoint);
        else document.getSelection().setBaseAndExtent(...firstPoint, ...lastPoint);
    }

    function showDraft(at) {
        draftAt = at;
        editor.render(source, at, at);
        const row = rows.find(row => row.draft);
        if (row) selectOffsets(row, 0);
    }

    function commitDraft(at, text) {
        const left = source.slice(0, at), right = source.slice(at);
        const before = !left.trim() || /\n[ \t]*\n$/.test(left) ? "" : left.endsWith("\n") ? "\n" : "\n\n";
        const after = !right.trim() || /^\n[ \t]*\n/.test(right) ? "" : right.startsWith("\n") ? "\n" : "\n\n";
        draftAt = null;
        commit(at, at, before + text + after, at + before.length + text.length);
    }

    function edit(pick, replacement, caret = null) {
        if (replacement.includes("\0")) {
            message.textContent = "NUL characters cannot be inserted.";
            return;
        }
        const { row, last, start, end } = pick;
        const lines = replacement.replace(/\r\n?/g, "\n").split(/\n+/);
        if (lines.length > 1 || row !== last) {
            if (row.draft && row === last) {
                commitDraft(row.from, lines.map(line => literal(line, row, 0)).join("\n\n"));
            } else if (row.kind !== "paragraph" || last.kind !== "paragraph" || !rewriteSelection(pick, lines)) {
                openAffectedBlocks("Review this structured change before saving.", pick, replacement);
            }
            return;
        }
        const range = sourceRange(row, start, end);
        if (row.draft) {
            if (replacement) commitDraft(row.from, literal(replacement, row, start));
            return;
        }
        if (!range) {
            if (!rewriteSelection(pick, lines))
                openAffectedBlocks("This change crosses formatting that could not be preserved automatically.", pick, replacement);
            return;
        }
        const text = literal(replacement, row, start);
        const separator = replacement && row.item && !row.text && !/[ \t]$/.test(row.prefix) ? " " : "";
        if (!replacement && range.run?.wrapper && start === range.run.offset &&
            end === range.run.offset + range.run.text.length) {
            range.start = row.from + range.run.wrapper[0];
            range.end = row.from + range.run.wrapper[1];
        }
        message.textContent = "";
        commit(range.start, range.end, separator + text, caret ?? range.start + separator.length + text.length);
    }

    function listPrefix(indent, order, symbol) {
        return indent + (order === null ? symbol : (order <= 999999999 ? order : 1) + symbol) + " ";
    }

    function changeList(pick, command) {
        const { row, start } = pick, item = row.item;
        if (!item) {
            message.textContent = "Set the caret in a list item first.";
            return;
        }
        let indent = item.indent, order = item.order, symbol = item.symbol, moveAfter = item.end;
        if (command === "indent") {
            if (!item.previous?.row) { message.textContent = "There must be a preceding list item to indent under."; return; }
            indent = " ".repeat(item.previous.width);
            if (order !== null) {
                const list = item.previous.lists.at(-1), last = list?.at(-1);
                order = last?.order != null && last.symbol === symbol ? last.order + 1 : 1;
            }
        } else if (command === "outdent") {
            if (!item.parent?.row) { message.textContent = "This item is already at the top level."; return; }
            indent = item.parent.indent;
            moveAfter = item.parent.end;
            if (order !== null && item.parent.order !== null && item.parent.symbol === symbol)
                order = item.parent.order + 1;
        } else {
            order = command === "ordered" ? 1 : null;
            symbol = order === null ? "-" : ".";
        }
        const prefix = listPrefix(indent, order, symbol);
        if (/\t/.test(row.prefix) || /\t/.test(indent)) {
            openAffectedBlocks("Review the tab-indented list before moving it.", pick);
            return;
        }
        const continuation = source.slice(row.to, item.end).split("\n");
        const shift = prefix.length - item.width;
        for (let i = 1; i < continuation.length; i++) {
            const line = continuation[i];
            if (!line.trim()) continue;
            const leading = /^ */.exec(line)[0].length;
            if (leading < item.width || line[leading] === "\t") {
                openAffectedBlocks("Review where this list continuation belongs before moving it.", pick);
                return;
            }
            continuation[i] = " ".repeat(leading + shift) + line.slice(leading);
        }
        const point = sourceRange(row, start, start)?.start ?? row.from;
        if (moveAfter === item.end && !shift && row.prefix === prefix) return;
        if (moveAfter === item.end && !continuation.slice(1).some(line => line.trim())) {
            commit(row.start, row.from, prefix, row.start + prefix.length + point - row.from);
        } else {
            let between = source.slice(item.end, moveAfter);
            if (between && !between.endsWith("\n")) between += "\n";
            commit(row.start, moveAfter, between + prefix + row.body + continuation.join("\n"),
                row.start + between.length + prefix.length + point - row.from);
        }
        message.textContent = "";
    }

    function enter(pick) {
        const { row, last, start, end } = pick;
        if (row !== last) {
            if (!rewriteSelection(pick, ["", ""])) openAffectedBlocks("Review how these blocks should split.", pick);
            return;
        }
        const range = sourceRange(row, start, end);
        if (!row.item && !row.text) return;
        if (row.kind === "list" && !row.text) {
            if (row.item.lists.length) {
                openAffectedBlocks("Review what should happen to the nested items before splitting.", pick);
                return;
            }
            if (row.item.parent) { changeList(pick, "outdent"); return; }
            const gap = row.start > 0 && source[row.start - 2] !== "\n" ? "\n" : "";
            commit(row.start, row.to, gap);
            return;
        }
        if (!range || (range.run?.style && start < row.text.length)) {
            if (start === 0 && end === 0 && !row.item) { showDraft(row.start); return; }
            const item = row.item;
            const separator = item ? "\n" + listPrefix(item.indent, item.order === null ? null : item.order + 1,
                item.symbol) : "\n\n";
            if (item?.lists.length || !rewriteSelection(pick, ["", ""], separator))
                openAffectedBlocks("Review this formatting before splitting the block.", pick);
            return;
        }
        const from = start === 0 && start === end ? row.from : range.start;
        const to = end === row.text.length ? row.to : range.end;
        const at = start === end && end === row.text.length ? row.to : from;
        if (!row.item) {
            if (start === end && (start === 0 || start === row.text.length))
                showDraft(start === 0 ? row.start : row.to);
            else commit(at, Math.max(at, to), "\n\n");
            return;
        }
        const { indent, order, symbol, end: subtreeEnd } = row.item;
        const prefix = listPrefix(indent, order === null ? null : order + 1, symbol);
        const after = subtreeEnd > row.to && source[subtreeEnd - 1] === "\n" ? subtreeEnd - 1 : subtreeEnd;
        if (start === end && end === row.text.length && after > row.to)
            commit(after, after, "\n" + prefix);
        else commit(at, Math.max(at, to), "\n" + prefix);
    }

    function format(command) {
        if (!enabled || composition || activeEdit) return;
        if (command === "undo" || command === "redo") {
            const applied = history(command === "redo");
            message.textContent = applied ? "" : `Nothing to ${command} in this tab.`;
            return;
        }
        if (command === "append") {
            const last = rows.at(-1);
            if (last && last.to === source.length && last.kind === "paragraph" && !last.text.trim())
                selectOffsets(last, last.text.length);
            else showDraft(source.length);
            return;
        }
        const pick = editableSelection();
        if (!pick) {
            if (document.getSelection().isCollapsed)
                message.textContent = "Set the caret in an editable paragraph, heading, or list item.";
            return;
        }
        const { row, start, end } = pick, range = sourceRange(row, start, end);
        if (Object.hasOwn(resourceNames, command)) {
            if (!range) { openAffectedBlocks("Review the selection before inserting the resource.", pick); return; }
            const location = document.createElement("div");
            const block = row.element.closest("#visual > *");
            block.after(location);
            openEdit(command, range, location, null, row.text.slice(start, end), row.draft, true);
            return;
        }
        if (row.draft && ["heading", "list", "ordered"].includes(command)) {
            commitDraft(row.from, command === "heading" ? "## " : command === "ordered" ? "1. " : "- ");
            return;
        }
        if (command === "indent" || command === "outdent") { changeList(pick, command); return; }
        if (command === "heading" || command === "list" || command === "ordered") {
            const sameList = row.item && (command === "list" && row.item.order === null ||
                command === "ordered" && row.item.order !== null);
            if (row.item && !sameList && command !== "heading") { changeList(pick, command); return; }
            if (row.item && (row.item.parent || row.item.lists.length)) {
                openAffectedBlocks("Review the nested items before changing the list structure.", pick);
                return;
            }
            const prefix = sameList || command === row.kind ? "" : command === "heading" ? "## " :
                command === "ordered" ? "1. " : "- ";
            const caret = range ? range.start + prefix.length - row.prefix.length : row.start + prefix.length;
            if (prefix) {
                commit(row.start, row.from, prefix, caret);
            } else {
                const before = row.start > 1 && source[row.start - 2] !== "\n" ? "\n" : "";
                const after = row.to + 1 < source.length && source[row.to + 1] !== "\n" ? "\n" : "";
                if (after) commit(row.start, row.to, before + row.body + after, caret + before.length);
                else commit(row.start, row.from, before, caret + before.length);
            }
            return;
        }
        if (start === end) { message.textContent = "Select text to format first."; return; }
        const formatted = toggleInline(row.body, row.runs, start, end, command === "bold" ? BOLD : ITALIC);
        if (!formatted) {
            openAffectedBlocks("Review the Markdown to preserve the existing formatting.", pick);
            return;
        }
        message.textContent = "";
        replaceRange(row.from, row.to, formatted.markdown, row.from + formatted.start, row.from + formatted.end);
    }

    surface.addEventListener("beforeinput", event => {
        if (activeEdit || composition || event.isComposing) return;
        event.preventDefault();
        if (!enabled) return;
        const type = event.inputType;
        if (type === "historyUndo" || type === "historyRedo") {
            format(type === "historyUndo" ? "undo" : "redo");
            return;
        }
        if (type === "formatBold" || type === "formatItalic") { format(type === "formatBold" ? "bold" : "italic"); return; }
        if (["insertFromPaste", "deleteByCut"].includes(type)) return;
        const pick = selected();
        if (!pick) { openAffectedBlocks("Edit this block here to preserve its structure.", null, event.data ?? ""); return; }
        if (type === "insertParagraph" || type === "insertLineBreak") { enter(pick); return; }
        if ((type === "insertText" || type === "insertReplacementText") && event.data != null) {
            const target = event.getTargetRanges()[0];
            if (target && pick.row === pick.last) {
                pick.start = atOffset(pick.row.element, target.startContainer, target.startOffset) ?? pick.start;
                pick.end = atOffset(pick.row.element, target.endContainer, target.endOffset) ?? pick.end;
            }
            edit(pick, event.data);
            return;
        }
        if (/^delete(?:Content|Word|SoftLine|HardLine)(Backward|Forward)$/.test(type)) {
            const target = event.getTargetRanges()[0];
            if (target && pick.row === pick.last) {
                pick.start = atOffset(pick.row.element, target.startContainer, target.startOffset) ?? pick.start;
                pick.end = atOffset(pick.row.element, target.endContainer, target.endOffset) ?? pick.end;
            }
            if (pick.row === pick.last && pick.start === pick.end) {
                const cuts = [...segmenter.segment(pick.row.text)].map(s => s.index);
                cuts.push(pick.row.text.length);
                if (type.endsWith("Backward")) pick.start = cuts.findLast(n => n < pick.start) ?? pick.start;
                else pick.end = cuts.find(n => n > pick.end) ?? pick.end;
            }
            if (pick.row !== pick.last || pick.start !== pick.end) edit(pick, "");
            else if (pick.row.draft && type.endsWith("Backward")) {
                draftAt = null;
                editor.render(source, pick.row.from, pick.row.from);
            } else joinBlocks(pick.row, type.endsWith("Backward"));
            return;
        }
        openAffectedBlocks("This browser action needs a Markdown edit. Make the change here.", pick);
    });

    surface.addEventListener("keydown", event => {
        if (activeEdit || event.isComposing || composition || !enabled) return;
        const key = event.key.toLowerCase();
        if (!event.altKey && (event.ctrlKey || event.metaKey) && (key === "z" || key === "y")) {
            event.preventDefault();
            format(key === "y" || event.shiftKey ? "redo" : "undo");
            return;
        }
        if (event.key !== "Tab" || event.altKey || event.ctrlKey || event.metaKey ||
            event.defaultPrevented) return;
        const pick = selected();
        if (!pick?.row.item || pick.row !== pick.last) return;
        const command = event.shiftKey ? "outdent" : "indent";
        if (event.shiftKey ? !pick.row.item.parent?.row : !pick.row.item.previous?.row) return;
        event.preventDefault();
        changeList(pick, command);
    });

    surface.addEventListener("paste", event => {
        if (activeEdit) return;
        event.preventDefault();
        const pick = selected(), text = event.clipboardData.getData("text/plain");
        if (!enabled || !text) return;
        if (pick) edit(pick, text);
        else openAffectedBlocks("Paste into this block without changing its structure.", null, text);
    });
    surface.addEventListener("cut", event => {
        if (activeEdit) return;
        event.preventDefault();
        if (!enabled || document.getSelection().isCollapsed) return;
        const pick = selected();
        if (!pick) { openAffectedBlocks("Review the selected blocks before removing their content."); return; }
        event.clipboardData.setData("text/plain", document.getSelection().toString());
        edit(pick, "");
    });
    surface.addEventListener("drop", event => event.preventDefault());
    surface.addEventListener("click", event => {
        if (!activeEdit && event.target === surface && document.getSelection().isCollapsed) focusEmpty();
    });
    surface.addEventListener("compositionstart", () => {
        if (activeEdit) return;
        composition = selected() ?? {};
        compose(true);
    });
    surface.addEventListener("compositionend", event => {
        if (!composition) return;
        const pick = composition, text = event.data;
        setTimeout(() => {
            composition = null;
            needsRender = true;
            compose(false);
            if (enabled && text) {
                if (pick.row && (pick.row !== pick.last || pick.row.element.textContent !== pick.row.text)) edit(pick, text);
                else if (!pick.row) {
                    editor.render(source);
                    message.textContent = "Select an editable paragraph or use Edit Markdown next to the block.";
                }
            }
            compose(false, true);
        }, 0);
    });
    toolbar.addEventListener("mousedown", event => {
        if (event.target.closest("button")) event.preventDefault();
    });
    toolbar.addEventListener("click", event => {
        const command = event.target.closest("button")?.dataset.format;
        if (command) format(command);
    });

    function setControls() {
        const editable = enabled && !activeEdit;
        surface.contentEditable = editable ? "true" : "false";
        surface.setAttribute("aria-readonly", editable ? "false" : "true");
        for (const button of toolbar.querySelectorAll("button")) button.disabled = !editable;
        for (const button of surface.querySelectorAll(".visual-block-tools > button")) button.disabled = !editable;
        if (activeEdit) activeEdit.apply.disabled = !enabled || source !== activeEdit.opened;
    }

    function setEnabled(value) {
        if (value === enabled) return;
        enabled = value;
        setControls();
    }

    function focusEmpty() {
        if (enabled && source !== undefined && !source.trim() && rows.length) {
            const row = rows.at(-1);
            selectOffsets(row, row.text.length);
        }
    }

    const editor = {
        setEnabled,
        focusEmpty,
        isEditing() { return activeEdit !== null; },
        discardDraft() { draftAt = null; },
        ownsFocus() { return surface.contains(document.activeElement); },
        selection() {
            const pick = selected();
            if (!pick) return null;
            const start = sourceRange(pick.row, pick.start, pick.start);
            const end = sourceRange(pick.last, pick.end, pick.end);
            return start && end ? [start.start, end.end, pick.direction] : null;
        },
        render(text, start = null, end = start, direction = "forward") {
            if (activeEdit && text !== source) {
                source = text;
                needsRender = true;
                activeEdit.apply.disabled = true;
                activeEdit.error.textContent = "The document changed. Copy your draft, then cancel and reopen this editor.";
                return;
            }
            if (activeEdit) return;
            if (!needsRender && source === text && draftAt === renderedDraft) return;
            if (source !== text && draftAt !== null) {
                // The caller has already rebased the caret through the CRDT.
                const keep = selected()?.row.draft && start !== null && start === end &&
                    (start === 0 || start === text.length || text[start] === "\n" || text[start - 1] === "\n");
                draftAt = keep ? start : null;
            }
            needsRender = false;
            const frag = document.createDocumentFragment(), template = document.createElement("template");
            rows = [];
            regions = [];
            byElement = new WeakMap();
            function bind(node, row, own = [...node.childNodes], trim = false) {
                if (!row) {
                    node.classList.add("visual-static");
                    node.contentEditable = "false";
                    return;
                }
                const element = document.createElement("span");
                element.className = "visual-line";
                element.append(...own);
                if (trim && element.lastChild?.nodeType === Node.TEXT_NODE)
                    element.lastChild.data = element.lastChild.data.replace(/\n$/, "");
                if (row.trailing) element.append(row.trailing);
                node.prepend(element);
                let offset = 0;
                row.runs.forEach(run => { run.offset = offset; offset += run.text.length; });
                row.text = row.runs.map(run => run.text).join("");
                row.element = element;
                byElement.set(element, row);
                rows.push(row);
            }
            function bindList(node, items) {
                let direct = true;
                [...node.children].forEach((li, i) => {
                    const item = items[i];
                    if (!item?.row) { bind(li, null); direct = false; return; }
                    const nested = [...li.children].filter(child => child.matches("ul, ol"));
                    const paragraph = li.firstElementChild;
                    if (paragraph?.matches("p")) bind(paragraph, item.row);
                    else {
                        const own = [];
                        for (let child = li.firstChild; child && child !== nested[0]; child = child.nextSibling)
                            own.push(child);
                        bind(li, item.row, own, nested.length > 0);
                    }
                    nested.forEach((list, at) => {
                        if (!bindList(list, item.lists[at])) direct = false;
                    });
                });
                return direct;
            }
            function emptyParagraph(at, whitespace = "", draft = false) {
                const node = document.createElement("p");
                if (whitespace) node.textContent = whitespace;
                const points = Array.from({ length: whitespace.length + 1 }, (_, i) => i);
                bind(node, { kind: "paragraph", prefix: "", start: at, from: at, draft,
                    to: at + whitespace.length, body: whitespace,
                    runs: [{ text: whitespace, style: 0, points }] });
                rows.at(-1).element.dataset.placeholder = "Start writing...";
                frag.append(node);
            }
            const blocks = visualBlocks(text);
            const blankAtCaret = draftAt === null && start !== null && start === end && text[start] === "\n" &&
                (start === 0 || text[start - 1] === "\n") &&
                !blocks.some(block => start >= block.start && start < block.end);
            const emptyAt = draftAt ?? (blankAtCaret ? start : null);
            let added = false;
            for (const block of blocks) {
                if (!added && emptyAt !== null && emptyAt <= block.start) {
                    emptyParagraph(emptyAt, "", draftAt !== null);
                    added = true;
                }
                template.innerHTML = block.html;
                const node = template.content.firstElementChild;
                regions.push({ node, start: block.start, end: block.end });
                const direct = block.items ? bindList(node, block.items) : !!block.rows[0];
                if (!block.items) bind(node, block.rows[0]);
                frag.append(node);
                if (!direct || block.resources.length) {
                    const location = document.createElement("div");
                    location.className = "visual-block-tools";
                    location.contentEditable = "false";
                    if (!direct) location.append(button("Edit Markdown", () => openEdit("markdown", block, location)));
                    for (const resource of block.resources) {
                        const name = "Edit " + resourceNames[resource.kind].toLowerCase();
                        const control = button(name, () => openEdit(resource.kind, resource, location, resource));
                        control.setAttribute("aria-label", `${name}: ${resource.label || resource.target}`);
                        location.append(control);
                    }
                    frag.append(location);
                }
            }
            if (!added && emptyAt !== null) emptyParagraph(emptyAt, "", draftAt !== null);
            const tail = text.lastIndexOf("\n") + 1;
            if (draftAt === null && (tail === 0 || text[tail - 2] === "\n") && /^[ \t]*$/.test(text.slice(tail)))
                emptyParagraph(tail, text.slice(tail));
            surface.replaceChildren(frag);
            source = text;
            renderedDraft = draftAt;
            if (enabled && start !== null) {
                const draft = start === end && draftAt === start && rows.find(row => row.draft);
                if (draft) { selectOffsets(draft, 0); return; }
                const row = rows.find(r => r.from <= start && start <= r.to);
                const last = rows.find(r => r.from <= end && end <= r.to);
                if (row && last) selectOffsets(row, displayOffset(row, start), displayOffset(last, end), last, direction);
                else if (row) selectOffsets(row, displayOffset(row, start));
            }
        }
    };
    return editor;
}
