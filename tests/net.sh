#!/bin/sh
# Network path test against tests/fake_bjnp.py (no printer needed):
#   id, direct send (with "busy" answers and ignored job requests), and the CUPS relay path
#   through the real CUPS socket backend: normal job, printer off then back, canceled job.
# Usage: tests/net.sh BUILD_DIR
set -eu

build=$1
out=$build/net
port=18611
rm -rf "$out"
mkdir -p "$out"

python3 tests/fake_bjnp.py --port $port --busy 2 --ignore-jobs 3 "$out/received" > "$out/fake.log" 2>&1 &
fake=$!
relay=
trap 'kill $fake ${relay:-} 2>/dev/null || true' EXIT
sleep 1

sample=$build/samples/sample_a4_plain_std.bin

echo "== id"
"$build/mx870-bjnp" id 127.0.0.1:$port

echo "== send (printer ignores the job request 3 times, then answers busy twice)"
"$build/mx870-bjnp" send 127.0.0.1:$port "$sample" "test page"

echo "== relay (as CUPS would use it: socket://127.0.0.1:19870)"
"$build/mx870-bjnp" relay 127.0.0.1:$port 19870 2> "$out/relay.log" &
relay=$!
sleep 1
cups_send() {
  DEVICE_URI=socket://127.0.0.1:19870 exec /usr/libexec/cups/backend/socket 1 user title 1 "" "$1"
}
(cups_send "$sample") 2> "$out/backend.log"

cat "$out/fake.log"
for f in "$out"/received/job-*.bj; do
  cmp "$f" "$sample" && echo "$f identical to sample"
  python3 tools/bjdump.py -q "$f" | grep -E 'page\(s\)|INVALID'
done
test "$(ls "$out"/received/job-*.bj | wc -l)" -eq 2

# Small enough to fit in the socket buffers: CUPS has nothing left to send while it waits.
small=$out/small.bin
head -c 20000 "$sample" > "$small"

echo "== relay, printer off, then back"
kill $fake
wait $fake 2>/dev/null || true
(cups_send "$small") 2> "$out/backend-wait.log" &
job=$!
sleep 8
kill -0 $job 2>/dev/null || { echo "FAILED: CUPS considers the job done, the printer is off"; exit 1; }
python3 tests/fake_bjnp.py --port $port "$out/received-late" > "$out/fake-late.log" 2>&1 &
fake=$!
wait $job
cmp "$out/received-late/job-1.bj" "$small" && echo "printed once the printer was back"

echo "== relay, printer off, job canceled, then printer back"
kill $fake
wait $fake 2>/dev/null || true
(cups_send "$small") 2> "$out/backend-cancel.log" &
job=$!
sleep 2
kill $job
sleep 20
python3 tests/fake_bjnp.py --port $port "$out/received-canceled" > "$out/fake-canceled.log" 2>&1 &
fake=$!
sleep 8
test -z "$(ls "$out/received-canceled")" || { echo "FAILED: a canceled job was printed"; exit 1; }
grep -q "job canceled" "$out/relay.log"
echo "canceled job not printed"
