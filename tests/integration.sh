#!/usr/bin/env bash
set -euo pipefail
beam=$1
openssl=$2
attacker=$3
phase2=$4
discovery_mode=${5:-}
peer_pid=
root=$(mktemp -d)
receiver_pid=
trap 'if [[ -n "$peer_pid" ]]; then kill "$peer_pid" 2>/dev/null || true; wait "$peer_pid" 2>/dev/null || true; fi; if [[ -n "$receiver_pid" ]]; then kill "$receiver_pid" 2>/dev/null || true; wait "$receiver_pid" 2>/dev/null || true; fi; rm -rf "$root"' EXIT
cd "$root"
export XDG_CONFIG_HOME="$(pwd -P)/state"
mkdir output source
"$openssl" req -x509 -newkey rsa:2048 -nodes -keyout ca.key -out ca.pem -days 1 -subj /CN=Beam-Test-CA >/dev/null 2>&1
for peer in server client; do
    "$openssl" req -newkey rsa:2048 -nodes -keyout "$peer.key" -out "$peer.csr" -subj "/CN=$peer" >/dev/null 2>&1
    printf 'basicConstraints=CA:FALSE\nkeyUsage=digitalSignature\nextendedKeyUsage=serverAuth,clientAuth\nsubjectAltName=DNS:localhost,IP:127.0.0.1,IP:::1\n' > extensions
    "$openssl" x509 -req -in "$peer.csr" -CA ca.pem -CAkey ca.key -CAcreateserial -out "$peer.pem" -days 1 -extfile extensions >/dev/null 2>&1
done
# Select a high port per process; every receiver is scoped and waited for.
port=$((30000 + $$ % 20000))
start_receiver() {
    if [[ -n "${receiver_mode:-}" ]]; then
        "$phase2" "$receiver_mode" "127.0.0.1:$port" server.pem server.key ca.pem output >receiver.log 2>&1 &
    else
        local discovery_flags=(--no-discovery)
        if [[ -n "${discovery_name:-}" ]]; then discovery_flags=(--name "$discovery_name"); fi
        SSL_CERT_FILE="${system_ca:-ca.pem}" "$beam" receive --once --listen "$port" --output output --cert "${server_cert:-server.pem}" --key "${server_key:-server.key}" --ca ca.pem --timeout 5 "${discovery_flags[@]}" >receiver.log 2>&1 &
    fi
    receiver_pid=$!
    local attempt
    for attempt in {1..500}; do
        if grep -q '^Listening' receiver.log; then return; fi
        if ! kill -0 "$receiver_pid" 2>/dev/null; then cat receiver.log; wait_receiver || true; exit 1; fi
        sleep 0.01
    done
    echo 'receiver did not become ready'; cat receiver.log; exit 1
}
wait_receiver() {
    local status=0
    wait "$receiver_pid" || status=$?
    receiver_pid=
    return "$status"
}
send() {
    SSL_CERT_FILE="${system_ca:-ca.pem}" "$beam" send "${destination:-127.0.0.1}:$port" "$1" --cert client.pem --key client.key --ca ca.pem --timeout 5 "${@:2}" >sender.log 2>&1
}
for file in empty.bin small.bin large.bin; do
    case "$file" in
        empty.bin) : > "source/$file" ;;
        small.bin) printf 'Beam binary\000content\377\n' > "source/$file" ;;
        large.bin) dd if=/dev/urandom of="source/$file" bs=65536 count=48 2>/dev/null ;;
    esac
    if [[ "$discovery_mode" == discovery && "$file" == empty.bin ]]; then
        discovery_name="Beam-CLI-Test-$$"
        "$beam" hostname set "beam-alias-$$.local"
    fi
    start_receiver
    if [[ -n "${discovery_name:-}" ]]; then
        "$beam" devices --timeout 2 >devices.log 2>devices.err
        # The service must resolve through the generated name. Exercise the
        # independent alias with the explicitly provisioned certificate name.
        generated=$("$beam" hostname | awk '/^Hostname: / { print $2 }')
        grep -F "$generated" devices.log || { cat devices.log receiver.log; exit 1; }
        discovered_endpoint=$(awk -F '\t' -v name="$discovery_name" '$1 == name && $2 !~ /^\[/ {print $2; exit}' devices.log)
        if [[ -z "$discovered_endpoint" ]]; then cat devices.log devices.err receiver.log; exit 1; fi
        if ! "$beam" send "beam-alias-$$.local:$port" "source/$file" --server-name localhost --cert client.pem --key client.key --ca ca.pem --timeout 5 >sender.log 2>&1; then cat sender.log receiver.log; exit 1; fi
        if ! wait_receiver; then cat receiver.log; exit 1; fi
        cmp "source/$file" "output/$file"
        "$beam" devices --timeout 1 >devices.log 2>devices.err
        if awk -F '\t' -v name="$discovery_name" '$1 == name {found=1} END {exit !found}' devices.log; then echo 'exited receiver still advertised'; exit 1; fi
        unset discovery_name
        continue
    fi
    if ! send "source/$file"; then cat sender.log receiver.log; exit 1; fi
    if ! wait_receiver; then cat receiver.log; exit 1; fi
    cmp "source/$file" "output/$file"
done
unset XDG_CONFIG_HOME
# The CLI creates and displays the default Downloads folder, and honors overrides.
mkdir -p test-home/.config/beam configured
printf 'default destination' >source/default.bin
for destination_mode in default configured explicit; do
    receive_args=()
    case "$destination_mode" in
        default) expected_dir="$root/test-home/Downloads" ;;
        configured)
            printf 'receive_folder = "%s/configured"\n' "$root" >test-home/.config/beam/config
            expected_dir="$root/configured" ;;
        explicit) receive_args=(--output output); expected_dir=output ;;
    esac
    # Bash 3.2 treats an empty array as unset under nounset.
    HOME="$root/test-home" SSL_CERT_FILE=ca.pem "$beam" receive --once --listen "$port" ${receive_args[@]+"${receive_args[@]}"} --cert server.pem --key server.key --ca ca.pem --timeout 5 --no-discovery >receiver.log 2>&1 &
    receiver_pid=$!
    for attempt in {1..500}; do
        if grep -q '^Listening' receiver.log; then break; fi
        if ! kill -0 "$receiver_pid" 2>/dev/null; then cat receiver.log; wait_receiver || true; exit 1; fi
        sleep 0.01
    done
    if ! grep -Fxq "Receive directory: $expected_dir" receiver.log || ! grep -q '^Listening' receiver.log; then cat receiver.log; exit 1; fi
    if ! send source/default.bin || ! wait_receiver; then cat sender.log receiver.log; exit 1; fi
    cmp source/default.bin "$expected_dir/default.bin"
done
# Discovery polling remains cancellable without receiver announcements.
if [[ "$discovery_mode" == discovery ]]; then
    "$beam" devices --timeout 60 >devices.log 2>devices.err &
    peer_pid=$!
    sleep 0.2
    kill -INT "$peer_pid"
    status=0
    wait "$peer_pid" || status=$?
    peer_pid=
    if [[ "$status" != 130 ]]; then cat devices.log devices.err; echo 'discovery Ctrl-C failed'; exit 1; fi
fi
# Exercise IPv6 numeric endpoint parsing, TLS SAN verification, and UDP connectivity.
cp source/small.bin source/ipv6.bin
destination='[::1]'
start_receiver
if ! send source/ipv6.bin; then cat sender.log receiver.log; exit 1; fi
if ! wait_receiver; then cat receiver.log; exit 1; fi
cmp source/ipv6.bin output/ipv6.bin
unset destination
# Existing destination: both processes fail, original bytes remain intact.
start_receiver
if send source/small.bin; then echo 'overwrite accepted'; exit 1; fi
if wait_receiver; then echo 'receiver accepted overwrite'; exit 1; fi
cmp source/small.bin output/small.bin
# Use a new basename so TLS tests cannot pass through an unrelated overwrite rejection.
cp source/small.bin source/tls.bin
# Server name mismatch and untrusted client certificate fail during TLS.
start_receiver
if send source/tls.bin --server-name wrong.invalid; then echo 'wrong TLS name accepted'; exit 1; fi
if wait_receiver; then echo 'receiver accepted failed TLS'; exit 1; fi
"$openssl" req -x509 -newkey rsa:2048 -nodes -keyout stranger.key -out stranger.pem -days 1 -subj /CN=Stranger >/dev/null 2>&1
system_ca=stranger.pem
start_receiver
if "$beam" send "127.0.0.1:$port" source/tls.bin --cert stranger.pem --key stranger.key --ca ca.pem --timeout 5 >sender.log 2>&1; then echo 'untrusted client accepted'; exit 1; fi
if wait_receiver; then echo 'receiver accepted untrusted client'; exit 1; fi
# A root in the default TLS store must not authorize a server outside --ca.
"$openssl" req -newkey rsa:2048 -nodes -keyout stranger-server.key -out stranger-server.csr -subj /CN=localhost >/dev/null 2>&1
"$openssl" x509 -req -in stranger-server.csr -CA stranger.pem -CAkey stranger.key -CAcreateserial -out stranger-server.pem -days 1 -extfile extensions >/dev/null 2>&1
server_cert=stranger-server.pem
server_key=stranger-server.key
start_receiver
if send source/tls.bin; then echo 'default-root server accepted outside explicit CA'; exit 1; fi
if wait_receiver; then echo 'receiver accepted server trust failure'; exit 1; fi
unset system_ca server_cert server_key
if [[ -e output/tls.bin ]]; then echo 'unauthorized TLS file published'; exit 1; fi
# Invalid numeric address must fail even when credentials are otherwise valid.
if "$beam" send "invalid:$port" source/small.bin --cert client.pem --key client.key --ca ca.pem --timeout 1 >sender.log 2>&1; then exit 1; fi
for mode in checksum truncated oversized wrong-id interrupted invalid-name invalid-version wrong-state wrong-direction; do
    start_receiver
    "$attacker" "$mode" "127.0.0.1:$port" client.pem client.key ca.pem unused >attacker.log 2>&1 || { cat attacker.log receiver.log; exit 1; }
    if wait_receiver; then echo "receiver accepted $mode"; exit 1; fi
    case "$mode" in
        checksum) expected='SHA-256 integrity verification failed' ;;
        truncated) expected='payload smaller than offered size' ;;
        oversized) expected='payload exceeds offered size' ;;
        wrong-id) expected='payload transfer id mismatch' ;;
        interrupted) expected='peer: connection failed' ;;
        invalid-name) expected='unsafe offered filename' ;;
        invalid-version) expected='unsupported protocol version' ;;
        wrong-state) expected='expected transfer offer' ;;
        wrong-direction) expected='unexpected QUIC stream direction' ;;
    esac
    if ! grep -q "$expected" receiver.log; then cat receiver.log attacker.log; exit 1; fi
    if [[ -e output/attack.bin || -e evil ]]; then echo "published invalid $mode transfer"; exit 1; fi
    if compgen -G 'output/.beam-*' >/dev/null; then echo "temporary file leaked for $mode"; exit 1; fi
done
# A second payload stream after restored stream credit must not deadlock teardown.
start_receiver
"$attacker" duplicate-stream "127.0.0.1:$port" client.pem client.key ca.pem unused >attacker.log 2>&1 || { cat attacker.log receiver.log; exit 1; }
if wait_receiver; then echo 'receiver accepted duplicate stream'; exit 1; fi
grep -q 'connection failed' receiver.log
printf abc >expected.bin
cmp expected.bin output/attack.bin
rm output/attack.bin
# A listener with no sender expires instead of hanging indefinitely.
"$beam" receive --once --listen "$port" --output output --cert server.pem --key server.key --ca ca.pem --timeout 1 --no-discovery >receiver.log 2>&1 && exit 1
if "$beam" receive --once --listen "$port" --output missing-directory --cert server.pem --key server.key --ca ca.pem --timeout 1 >receiver.log 2>&1; then exit 1; fi
grep -q 'open receive directory' receiver.log
# Phase 2: progress callbacks on both sides, including zero-sized payloads.
for file in empty.bin small.bin large.bin; do
    rm "output/$file"
    receiver_mode=progress-receive
    start_receiver
    if ! "$phase2" progress-send "127.0.0.1:$port" client.pem client.key ca.pem "source/$file" >sender.log 2>&1; then cat sender.log receiver.log; exit 1; fi
    if ! wait_receiver; then cat receiver.log; exit 1; fi
    cmp "source/$file" "output/$file"
done
unset receiver_mode
# Pre-cancelled and hashing-cancelled calls never need a network peer.
for mode in cancel-before cancel-hash; do
    "$phase2" "$mode" "127.0.0.1:$port" client.pem client.key ca.pem source/large.bin
done
cp source/large.bin source/cancel.bin
# Sender cancellation after the first payload buffer cleans the receiver's file.
start_receiver
"$phase2" cancel-send "127.0.0.1:$port" client.pem client.key ca.pem source/cancel.bin
if wait_receiver; then echo 'receiver accepted cancelled sender'; exit 1; fi
grep -q 'peer: cancelled' receiver.log
# Receiver cancellation while writing/verifying and callback errors reach a busy sender.
for receiver_mode in cancel-receive cancel-verify callback-error; do
    start_receiver
    if send source/cancel.bin; then echo 'sender accepted cancelled/failed receiver'; exit 1; fi
    if ! wait_receiver; then cat receiver.log; exit 1; fi
    case "$receiver_mode" in
        callback-error) grep -q 'file I/O failed' sender.log ;;
        *) grep -q 'peer: cancelled' sender.log ;;
    esac
    if [[ -e output/cancel.bin ]] || compgen -G 'output/.beam-*' >/dev/null; then echo 'cancellation leaked a partial file'; exit 1; fi
done
unset receiver_mode
wait_marker() {
    local log=$1 pid=$2 attempt
    for attempt in {1..300}; do
        if grep -q '^Paused' "$log"; then return; fi
        if ! kill -0 "$pid" 2>/dev/null; then cat "$log"; exit 1; fi
        sleep 0.01
    done
    cat "$log"; echo 'peer did not pause'; exit 1
}
assert_cancelled_receiver() {
    local status=0
    kill -INT "$receiver_pid"
    wait_receiver || status=$?
    if [[ "$status" != 130 ]]; then cat receiver.log; echo "cancellation exit $status, expected 130"; exit 1; fi
    grep -q 'transfer cancelled locally' receiver.log
}
# Ctrl-C works while listening and while blocked on payload or final acknowledgement.
start_receiver
assert_cancelled_receiver
for mode in hold-payload hold-ack; do
    start_receiver
    "$phase2" "$mode" "127.0.0.1:$port" client.pem client.key ca.pem unused >peer.log 2>&1 &
    peer_pid=$!
    wait_marker peer.log "$peer_pid"
    assert_cancelled_receiver
    if ! wait "$peer_pid"; then cat peer.log receiver.log; exit 1; fi
    peer_pid=
    if compgen -G 'output/.beam-*' >/dev/null; then echo 'signal leaked temporary file'; exit 1; fi
    if [[ "$mode" == hold-payload && -e output/held.bin ]]; then echo 'signal published partial file'; exit 1; fi
    if [[ "$mode" == hold-ack ]]; then
        printf abc >expected.bin
        cmp expected.bin output/held.bin
    fi
done
# Ctrl-C wakes a sender waiting for acceptance or blocked by payload backpressure.
for receiver_mode in hold-accept hold-read; do
    start_receiver
    "$beam" send "127.0.0.1:$port" source/cancel.bin --cert client.pem --key client.key --ca ca.pem --timeout 5 >sender.log 2>&1 &
    peer_pid=$!
    wait_marker receiver.log "$receiver_pid"
    # The unread payload exhausts the bounded flow-control window.
    if [[ "$receiver_mode" == hold-read ]]; then sleep 0.1; fi
    kill -INT "$peer_pid"
    status=0
    wait "$peer_pid" || status=$?
    peer_pid=
    if [[ "$status" != 130 ]]; then cat sender.log; exit 1; fi
    if ! wait_receiver; then cat receiver.log; exit 1; fi
done
# Invalid responses must not advance the sender's state machine.
for receiver_mode in wrong-response-id wrong-response-state; do
    start_receiver
    if send source/cancel.bin; then echo 'sender accepted invalid response'; exit 1; fi
    if ! wait_receiver; then cat receiver.log; exit 1; fi
    grep -q 'invalid protocol' sender.log
done
unset receiver_mode
# Changing the source after hashing fails with context and cleans the destination.
for mode in grow-source shrink-source; do
    cp source/large.bin source/changed.bin
    start_receiver
    "$phase2" "$mode" "127.0.0.1:$port" client.pem client.key ca.pem source/changed.bin
    if wait_receiver; then echo 'receiver accepted changed source'; exit 1; fi
    grep -q 'peer: input file changed' receiver.log
    if [[ -e output/changed.bin ]] || compgen -G 'output/.beam-*' >/dev/null; then echo 'changed source leaked output'; exit 1; fi
done
# Quiet progress still prints verified success and useful typed rejection errors.
cp source/small.bin source/quiet.bin
start_receiver
if ! send source/quiet.bin --no-progress; then cat sender.log; exit 1; fi
if ! wait_receiver; then cat receiver.log; exit 1; fi
if grep -Eq '^(Hashing|Transferring|Complete)' sender.log; then echo 'quiet progress was printed'; exit 1; fi
grep -q 'Sent and verified by peer' sender.log
start_receiver
if send source/quiet.bin; then exit 1; fi
if wait_receiver; then exit 1; fi
grep -q 'peer: destination exists' sender.log
# The listener timeout has an explicit category.
"$beam" receive --once --listen "$port" --output output --cert server.pem --key server.key --ca ca.pem --timeout 1 --no-discovery >receiver.log 2>&1 && exit 1
grep -q 'timed out' receiver.log
echo 'Phase 2: callback progress, cancellation, Ctrl-C, typed errors and cleanup verified'
echo 'QUIC integration: binary/empty/large success; overwrite, TLS, malicious and interrupted transfers rejected'
