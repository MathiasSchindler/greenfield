#!/bin/sh
set -eu

client=$1
wasm=$2

digest() {
    if command -v sha256sum >/dev/null 2>&1; then
        out=$(sha256sum)
    else
        out=$(shasum -a 256)
    fi
    hash=${out%% *}
    test "${#hash}" -eq 64
    case "$hash" in *[!0-9a-f]*) exit 1 ;; esac
    printf '%s\n' "$hash"
}

app=$(digest <"$client/app.js")
markdown=$(digest <"$client/markdown.mjs")
visual=$(digest <"$client/visual.mjs")
edit=$(digest <"$wasm")
bundle=$(printf '%s\n' "$app" "$markdown" "$visual" "$edit" | digest)

html=$(mktemp)
trap 'rm -f -- "$html"' EXIT
sed "s|src=\"/app.js\"|src=\"/assets/$bundle/app.js\"|" "$client/index.html" >"$html"
etag=$(digest <"$html")
printf '#define ASSET_PREFIX "/assets/%s/"\n#define ASSET_HTML_ETAG "\\"%s\\""\n' "$bundle" "$etag"

embed() {
    printf 'static const u8 asset_%s[] = {\n' "$1"
    xxd -i <"$2"
    printf '};\n'
}

embed html "$html"
embed js "$client/app.js"
embed markdown "$client/markdown.mjs"
embed visual "$client/visual.mjs"
embed wasm "$wasm"
