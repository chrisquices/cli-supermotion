#!/usr/bin/env bash
# Build the two private release files from the signed executable.
set -euo pipefail
umask 077
cd "$(dirname "$0")/../.."
mkdir -p .build
binary=dist/supermotion
first=$binary.zip.001
second=$binary.zip.002
[[ -f "$binary" && ! -L "$binary" && -x "$binary" ]] || {
    echo "Build dist/supermotion first." >&2
    exit 1
}
for path in "$first" "$second"; do
    if [[ -L "$path" || ( -e "$path" && ! -f "$path" ) ]]; then
        echo "Unexpected release path $path" >&2
        exit 1
    fi
done

# Serialize replacements so two simultaneous archives cannot mix their parts.
lock=.build/supermotion-archive
mkdir "$lock" || { echo "Another archive is in progress." >&2; exit 1; }
cleanup() {
    rm -f "$lock/a" "$lock/b" "$lock/c" "$lock/previous"
    rmdir "$lock"
}
trap cleanup EXIT
trap 'exit 1' HUP INT TERM

# Stream a single ZIP, keeping each part below GitHub's 2 GiB asset limit.
unset ZIPOPT ZIP
zip -q -1 -X -j - "$binary" | split -b 1900000000 -a 1 - "$lock/"
if [[ ! -s "$lock/a" || ! -s "$lock/b" || -e "$lock/c" ]]; then
    echo "Expected exactly two ZIP parts." >&2
    exit 1
fi
expected=$(openssl dgst -sha256 < "$binary")
actual=$(cat "$lock/a" "$lock/b" | /usr/bin/tar -xOf - supermotion | openssl dgst -sha256)
if [[ "$actual" != "$expected" ]]; then
    echo "Extracted executable differs from dist/supermotion." >&2
    exit 1
fi

# Keep the last working pair if the second rename fails.
if [[ -f "$first" ]]; then ln "$first" "$lock/previous"; fi
trap '' HUP INT TERM
mv -f "$lock/a" "$first"
if ! mv -f "$lock/b" "$second"; then
    if [[ -f "$lock/previous" ]]; then mv -f "$lock/previous" "$first"; else rm -f "$first"; fi
    exit 1
fi
printf 'Verified %s and %s\n' "$first" "$second"
