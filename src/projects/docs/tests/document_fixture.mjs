export function mixedMarkdown(sections) {
    return Array.from({ length: sections }, (_, i) => [
        `## Section ${i + 1}: Review notes`,
        "",
        "The **review** is pending. [Checklist](/checklist) and <https://example.net/>.",
        "",
        "1. Confirm the result",
        "   - Keep the source readable.",
        "   - Record the Unicode case: caf\u00e9 \u6f22\u5b57 \u{1f642}.",
        "",
        "> Keep unresolved items in the next review.",
        "",
        "```txt",
        "status = pending",
        "```",
        "",
        "![Reference diagram](/diagram.png)",
        "",
        ""
    ].join("\n")).join("");
}

export function nearCapacity(characters) {
    const markdown = mixedMarkdown(40) + "Notes: ";
    return markdown + "x".repeat(characters - Array.from(markdown).length);
}
