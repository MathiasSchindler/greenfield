#!/bin/sh
set -eu
umask 077
dir=$(mktemp -d "${TMPDIR:-/tmp}/docs-tls.XXXXXX")
trap 'rm -f "$dir/key.pem" "$dir/cert.pem" "$dir/key.der" "$dir/chain.der"; rmdir "$dir"' EXIT

openssl req -x509 -newkey rsa:2048 -nodes -days 1 -sha256 \
    -subj '/CN=Greenfield Docs test' -addext 'subjectAltName=IP:127.0.0.1' \
    -keyout "$dir/key.pem" -out "$dir/cert.pem" 2>/dev/null
openssl x509 -in "$dir/cert.pem" -outform DER -out "$dir/chain.der"
openssl rsa -in "$dir/key.pem" -traditional -outform DER -out "$dir/key.der" 2>/dev/null

NODE_EXTRA_CA_CERTS="$dir/cert.pem" node src/projects/docs/tests/check_tls.mjs "$1" "$dir/chain.der" "$dir/key.der"
NODE_EXTRA_CA_CERTS="$dir/cert.pem" node src/projects/docs/tests/check_sync.mjs "$@" --tls "$dir/chain.der" "$dir/key.der"
NODE_EXTRA_CA_CERTS="$dir/cert.pem" node src/projects/docs/tests/check_concurrent.mjs "$1" "$2" --tls "$dir/chain.der" "$dir/key.der"
