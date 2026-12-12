#!/bin/bash
# Downloads for the build, shared by the scripts that fetch pinned sources and tools. Sourced, not run:
#   . tools/fetch.sh
#   fetch_file <url> <file> [sha256]
# - One download is retried for about ten minutes: GitHub's release-asset host has answered 618 for twenty
#   minutes and more at a time (the AppImage's type2-runtime, 2026-12-01), and 618 is not one of curl's own
#   retryable statuses, so --retry alone would give up on the first one.
# - It downloads to <file>.part and renames that to <file> only after it arrived whole (and, with a pinned hash,
#   matched it). A broken file is never left under the real name for the next run's `[ -f ]` to reuse, and no .part
#   is left behind either.
# - A file already there is kept when its sha256 matches; one that doesn't is deleted, and the message names the URL.

# -f: an HTTP error is an error, not a document; -L: GitHub redirects a release asset to its file host.
# --retry 10 --retry-delay 60: the same request up to ten more times, ~10 minutes. A longer bad spell fails the run;
# CI keeps the verified downloads in its cache, so after one good run it doesn't download them at all.
# --retry-all-errors makes 618 (and any status, reset or timeout) retryable. --connect-timeout 30: a stuck connect
# fails and retries instead of hanging the build. --proto '=https': pinned sources over TLS only, redirects included.
# curl 7.71+ for --retry-all-errors: Ubuntu 22.04's container has 7.81, macOS and MSYS2 newer.
FETCH_CURL=(curl -fsSL --proto '=https' --retry 10 --retry-all-errors --retry-delay 60 --connect-timeout 30)

if command -v sha256sum >/dev/null 2>&1; then
    fetch_sha256() { sha256sum "$1" | cut -d' ' -f1; }
else  # (macOS has shasum, not sha256sum)
    fetch_sha256() { shasum -a 256 "$1" | cut -d' ' -f1; }
fi

fetch_file() {  # url file [sha256]
    local url=$1 file=$2 want=${3:-} got
    if [ -f "$file" ]; then
        [ -n "$want" ] || return 0  # (all callers pin a hash; presence alone is the old behaviour)
        got=$(fetch_sha256 "$file")
        if [ "$got" = "$want" ]; then return 0; fi
        echo "fetch: $file has sha256 $got, expected $want - deleting it and fetching $url again" >&2
        rm -f "$file"
    fi
    rm -f "$file.part"  # (leftover from a killed run; curl would overwrite it, this says so)
    if ! "${FETCH_CURL[@]}" -o "$file.part" "$url"; then
        rm -f "$file.part"
        echo "fetch: $url: download failed" >&2
        return 1
    fi
    if [ -n "$want" ]; then
        got=$(fetch_sha256 "$file.part")
        if [ "$got" != "$want" ]; then
            rm -f "$file.part"
            echo "fetch: $url: downloaded sha256 $got, expected $want - not keeping the file" >&2
            return 1
        fi
    fi
    mv "$file.part" "$file"
}
