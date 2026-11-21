import assert from "node:assert/strict";
import { BOLD, ITALIC, renderMarkdown, resourceMarkdown, toggleInline, visualBlocks } from "../client/markdown.mjs";

const named = token => ({ "&copy;": "\u00a9", "&amp;": "&", "&colon;": ":" })[token] ?? token;
const render = source => renderMarkdown(source, named);

assert.equal(render("# Project **notes** ##\n\n> First line  \n> second line"),
    "<h1>Project <strong>notes</strong></h1>\n<blockquote>\n<p>First line<br />\nsecond line</p>\n</blockquote>\n");

assert.equal(render("1. Outer\n   - Nested *example*\n2. `More stuff`"),
    "<ol>\n<li>Outer\n<ul>\n<li>Nested <em>example</em></li>\n</ul>\n</li>\n<li><code>More stuff</code></li>\n</ol>\n");

assert.equal(render("Title\n=====\n\n~~~html\n<mini>&raw;\n~~~~"),
    '<h1>Title</h1>\n<pre><code class="language-html">&lt;mini&gt;&amp;raw;\n</code></pre>\n');

assert.equal(render('[Local  Docs][GUIDE] &copy; &#x1F680; &unknown;\n\n[guide]: /notes "Read more"'),
    '<p><a href="/notes" title="Read more">Local  Docs</a> \u00a9 \u{1f680} &amp;unknown;</p>\n');

assert.equal(render("> Visible\nunmarked follow-up\n==="),
    "<blockquote>\n<p>Visible\nunmarked follow-up\n===</p>\n</blockquote>\n");

assert.equal(render("- Entry\n\n\t\tinside"),
    "<ul>\n<li>\n<p>Entry</p>\n<pre><code>  inside\n</code></pre>\n</li>\n</ul>\n");

assert.equal(render("Look: <b onclick='run()'>bold</b>"),
    "<p>Look: &lt;b onclick='run()'&gt;bold&lt;/b&gt;</p>\n");
assert.equal(render("[bad](java&#x73;cript&colon;alert%281%29) [good](https://example.net/)"),
    '<p>bad <a href="https://example.net/">good</a></p>\n');
assert.equal(render('![A **diagram**](https://example.net/pixel "Sketch")'),
    '<p><button type="button" class="md-image" data-image-src="https://example.net/pixel" data-image-alt="A diagram" title="Sketch">A diagram</button></p>\n');
assert.equal(render("![Letter](mailto:reader@example.net)"), "<p>Letter</p>\n");
const resourceSource = "[**Label**][route]\n\n[route]: /notes\n";
const [resourceBlock, definitions] = visualBlocks(resourceSource, named);
const original = resourceBlock.resources[0];
assert.equal(resourceSource.slice(original.start, original.end), "[**Label**][route]");
assert.equal(resourceSource.slice(definitions.start, definitions.end).trim(), "[route]: /notes");
assert.equal(resourceMarkdown("link", "/next", original.label, "", original), "[**Label**](</next>)");
assert.equal(resourceMarkdown("autolink", "reader@example.net"), "<reader@example.net>");
assert.throws(() => resourceMarkdown("image", "mailto:reader@example.net", "Caption"));

const source = "# Title\n\nA \\* literal and **bold**.\n\n- item\n- next\n\n> locked\n\n[Link](/notes)";
const [heading, paragraph, list, quote, link] = visualBlocks(source, named);
assert.equal(source.slice(heading.rows[0].from, heading.rows[0].to), "Title");
assert.deepEqual(paragraph.rows[0].runs.map(r => [r.text, r.style]),
    [["A * literal and ", 0], ["bold", BOLD], [".", 0]]);
const paragraphRow = paragraph.rows[0], plain = paragraphRow.runs[0];
assert.equal(source.slice(paragraphRow.from + plain.points[2], paragraphRow.from + plain.points[3]), "\\*");
assert.deepEqual(list.items.map(({ row }) => source.slice(row.from, row.to)), ["item", "next"]);
assert.equal(quote.rows.length, 0);
assert.equal(link.rows[0], null);

const [start, next] = visualBlocks("Start\n\nNoch ", named);
assert.equal(start.rows[0].body, "Start");
assert.equal(next.html, "<p>Noch</p>\n");
assert.equal(next.rows[0].body, "Noch ");
assert.deepEqual(next.rows[0].runs, [{ text: "Noch ", style: 0, points: [0, 1, 2, 3, 4, 5] }]);

const decorated = "## Heading \n\n- **List** \t";
const [headingSpace, listSpace] = visualBlocks(decorated, named);
assert.equal(headingSpace.rows[0].body, "Heading ");
const listRow = listSpace.items[0].row;
assert.deepEqual(listRow.runs.map(r => [r.text, r.style]), [["List", BOLD], [" \t", 0]]);
assert.equal(decorated.slice(listRow.from + listRow.runs[1].points[0], listRow.to), " \t");
assert.equal(visualBlocks("## Heading ## ", named)[0].rows[0], null);

const nestedSource = "9. Parent\n   - Child\n     1. Grandchild\n10. Sibling";
const [nestedList] = visualBlocks(nestedSource, named);
const [parent, sibling] = nestedList.items;
const [child] = parent.lists[0];
const [grandchild] = child.lists[0];
assert.deepEqual([parent, child, grandchild, sibling].map(({ row }) => nestedSource.slice(row.from, row.to)),
    ["Parent", "Child", "Grandchild", "Sibling"]);

const mixed = "d**asda**sd";
const formatItalic = (line, start, end) =>
    toggleInline(line, visualBlocks(line, named)[0].rows[0].runs, start, end, ITALIC, named);
const nested = formatItalic(mixed, 2, 5);
assert.equal(render(nested.markdown), "<p>d<strong>a<em>sda</em></strong>sd</p>\n");
assert.equal(nested.markdown.slice(nested.start, nested.end), "sda");
assert.equal(render(formatItalic(nested.markdown, 2, 5).markdown), render(mixed));
const crossing = formatItalic(mixed, 0, 4);
assert.equal(render(crossing.markdown), "<p><em>d<strong>asd</strong></em><strong>a</strong>sd</p>\n");
assert.equal(visualBlocks(crossing.markdown, named)[0].rows[0].runs.map(r => r.text).join(""), "dasdasd");

console.log("docs check: Markdown rendering, safe preview and Visual source mapping OK");
