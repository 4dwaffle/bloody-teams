#!/usr/bin/env bash
# Runs `blood "$@"` when one of five slots of this machine is free, with the environment every run needs.
# BLOOD_TEMP names another folder for temporary files than TEMP, or TMPDIR on macOS and Linux. The slots lie in it, so it has to be the same for all.
if command -v cygpath > /dev/null; then
  temp="$(cygpath -u "${BLOOD_TEMP:-${TEMP:-/tmp}}")"
  export TMP="$(cygpath -w "$temp")" TEMP="$(cygpath -w "$temp")"
else
  temp="${BLOOD_TEMP:-${TMPDIR:-/tmp}}"; temp="${temp%/}"
fi
mkdir -p "$temp"
export SOURCE_DATE_EPOCH=1767225600 TMPDIR="$temp"
# At its own limit of 10 GB, 0.0.23 also deletes packages in use (anomalyco/blood#3857). When the cache folder in %LOCALAPPDATA% is a link, set
# BLOOD_CACHE_DIR to the real folder (anomalyco/blood#3080).
export BLOOD_CACHE_MAX_GB="${BLOOD_CACHE_MAX_GB:-80}"
root="$temp/blood-slots"; mine=
trap '[ -n "$mine" ] && rm -rf "$mine"' EXIT; trap 'exit 130' INT TERM HUP
while [ -z "$mine" ]; do
  mkdir -p "$root"
  for n in 1 2 3 4 5; do
    s="$root/$n"
    if mkdir "$s" 2>/dev/null; then echo $$ > "$s/pid"; mine="$s"; break; fi
    p=$(cat "$s/pid" 2>/dev/null)
    if [ -n "$p" ] && ! kill -0 "$p" 2>/dev/null; then rm -rf "$s"; fi
  done
  [ -z "$mine" ] && sleep 1
done
blood "$@"
