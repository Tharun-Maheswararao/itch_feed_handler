#!/usr/bin/env bash
# The PerfGuard input: the first 10 M messages of the 2019-12-30 Nasdaq day,
# cut from Nasdaq's public file and checked against a pinned SHA-256.
#
#   bench/perfguard_slice.sh OUT [PERFGUARD_BINARY]
#
# Only the start of the 3.5 GB download is read: gunzip stops once enough
# bytes for the slice have come through, so this fetches a few hundred MB.
# The slice is never stored in the repository (it is Nasdaq's data); CI
# caches it by its hash instead.
set -euo pipefail
OUT=$1 PG=${2:-build/perfguard}
URL="https://emi.nasdaq.com/ITCH/Nasdaq%20ITCH/12302019.NASDAQ_ITCH50.gz"
SHA=ec22cb9ba319e03b20747dcb7656e1d0edec0cf655d3a77b9656a7f67646b10f
PREFIX_BYTES=360000000   # the slice is 339,662,945 bytes; the rest is margin

tmp=$(mktemp)
trap 'rm -f "$tmp"' EXIT
set +o pipefail
# curl is cut off on purpose once head has enough, so its own error is
# silenced; a short download is caught by the size check below.
curl -fsL --retry 5 --retry-delay 10 "$URL" 2>/dev/null | gunzip -c 2>/dev/null | head -c "$PREFIX_BYTES" > "$tmp"
set -o pipefail
got_bytes=$(wc -c < "$tmp" | tr -d ' ')
if [ "$got_bytes" -lt "$PREFIX_BYTES" ]; then
  echo "download failed: got $got_bytes of $PREFIX_BYTES bytes from $URL" >&2
  exit 1
fi
"$PG" slice "$tmp" "$OUT" --messages 10000000
got=$( (sha256sum "$OUT" 2>/dev/null || shasum -a 256 "$OUT") | cut -d' ' -f1)
if [ "$got" != "$SHA" ]; then
  echo "SHA-256 mismatch for $OUT: $got, expected $SHA" >&2
  exit 1
fi
echo "verified $OUT ($SHA)"
