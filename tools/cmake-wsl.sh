#!/usr/bin/env bash
set -eu
translated=()
for argument in "$@"; do
    argument="${argument//\\//}"
    if [[ "$argument" =~ ([A-Za-z]):/ ]]; then
        drive="${BASH_REMATCH[1]}"
        argument="${argument//${drive}:\//\/mnt\/${drive,,}\/}"
    fi
    translated+=("$argument")
done
# Use the caller's VitaSDK; the conventional location is only a fallback.
export VITASDK="${VITASDK:-/usr/local/vitasdk}"
if [[ "${translated[0]:-}" == --ctest ]]; then
    exec ctest --test-dir "$PWD/build-ide-test" "${translated[@]:1}"
fi
exec cmake "${translated[@]}"
