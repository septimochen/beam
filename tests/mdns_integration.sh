#!/usr/bin/env bash
# Paired transfers over real multicast, isolated from the user's Beam state.
set -euo pipefail
beam=$1
root=$(mktemp -d)
root=$(cd "$root" && pwd -P)
pid=
trap 'if [[ -n "$pid" ]]; then kill "$pid" 2>/dev/null || true; wait "$pid" 2>/dev/null || true; fi; rm -rf "$root"' EXIT
cd "$root"
export XDG_CONFIG_HOME="$root/config"
mkdir output
port=$((35000 + $$ % 14000))
for side in sender receiver; do
    "$beam" identity init --state-dir "$root/$side" >"$side.id"
    "$beam" identity export --state-dir "$root/$side" >"$side.pem"
done
pair() {
    "$beam" pair "$2" --state-dir "$root/$1" --cert "$2.pem" --fingerprint "$(awk '/^Fingerprint: / {print $2}' "$2.id")"
}
pair sender receiver
pair receiver sender
name=$("$beam" hostname --state-dir "$root/receiver" | awk '/^Hostname: / {print $2}')
alias="beam-test-$$.local"
"$beam" hostname set "$alias" --state-dir "$root/receiver"
"$beam" peer receiver --endpoint "$name:$port" --state-dir "$root/sender"
transfer() {
    local file=$1
    shift
    printf 'Verified payload for %s\n' "$file" >"$file"
    "$beam" receive --once --state-dir "$root/receiver" --output output --listen "$port" --timeout 12 "$@" >receiver.log 2>&1 &
    pid=$!
    for attempt in {1..500}; do
        if grep -q '^Listening' receiver.log; then break; fi
        if ! kill -0 "$pid" 2>/dev/null; then cat receiver.log; exit 1; fi
        sleep 0.02
    done
    if ! "$beam" send "$file" receiver --state-dir "$root/sender" --timeout 6 >sender.log 2>&1; then
        cat receiver.log sender.log
        exit 1
    fi
    if ! wait "$pid"; then cat receiver.log; exit 1; fi
    pid=
    cmp "$file" "output/$file"
}
transfer generated.bin
"$beam" peer receiver --endpoint "$alias:$port" --state-dir "$root/sender"
transfer alias.bin
"$beam" peer receiver --endpoint "beam-absent-$$.local:$port" --fallback-endpoint "127.0.0.1:$port" --state-dir "$root/sender"
transfer fallback.bin --no-discovery
grep -F "Trying 127.0.0.1:$port" sender.log
echo 'Paired mDNS names and automatic IP fallback passed'
