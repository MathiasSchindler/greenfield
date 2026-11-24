#!/bin/sh
set -eu
timeout=$1
shift
umask 077
dir=$(mktemp -d "${TMPDIR:-/tmp}/greenfield-guest-tls.XXXXXX")
trap 'rm -f "$dir/key.pem" "$dir/cert.pem" "$dir/key.der" "$dir/chain.der" "$dir/docs.raw"; rmdir "$dir"' EXIT

"$timeout" 10 openssl req -x509 -newkey rsa:2048 -nodes -days 1 -sha256 \
    -subj '/CN=Greenfield Docs guest test' -addext 'subjectAltName=IP:127.0.0.1' \
    -keyout "$dir/key.pem" -out "$dir/cert.pem" 2>/dev/null
openssl x509 -in "$dir/cert.pem" -outform DER -out "$dir/chain.der"
openssl rsa -in "$dir/key.pem" -traditional -outform DER -out "$dir/key.der" 2>/dev/null
node tests/docs-tls-disk.mjs "$dir/chain.der" "$dir/key.der" "$dir/docs.raw"
if [ "$1" = --load ]; then
    NODE_EXTRA_CA_CERTS="$dir/cert.pem" node tests/network-load-check.mjs docs-https "$2" "$dir/docs.raw"
    exit
fi
NODE_EXTRA_CA_CERTS="$dir/cert.pem" node tests/docs-tls-check.mjs "$dir/docs.raw" "$@"
