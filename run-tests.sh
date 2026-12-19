#!/bin/sh
set -u

cd "$(dirname "$0")" || exit 1
out=${1:-results}
mkdir -p "$out" || exit 1
out=$(cd "$out" && pwd) || exit 1
module=${SBPIPE_MODULE:-./sbpipe.ko}
negative=${SBPIPE_NEGATIVE_MODULE:-./.negative/sbpipe.ko}
testbin=./tests/sbpipe_test
marker="sbpipe-test-$(date +%s)-$$"
failures=0
owned=0
liveness=1
export SBPIPE_NODE=0

note_failure() {
    printf 'FAIL %s\n' "$*"
    failures=$((failures + 1))
}

cleanup() {
    if [ "$owned" -eq 1 ]; then
        rmmod sbpipe || return 1
        owned=0
    fi
}

load() {
    insmod "$@" || return 1
    owned=1
    [ -c /dev/sbpipe0 ] && [ -c /dev/sbpipe1 ]
}

clean_state() {
    [ ! -e /dev/sbpipe0 ] && [ ! -e /dev/sbpipe1 ] &&
        [ ! -e /sys/class/sbpipe ] && [ ! -e /sys/module/sbpipe ] &&
        ! grep -Eq '[[:space:]]sbpipe$' /proc/devices
}

run_case() {
    id=$1
    seconds=$2
    if load "$module" && timeout -k 2 "$seconds" "$testbin" "$id"; then
        :
    else
        note_failure "$id"
        case "$id" in
            T02|T03|T05|T06|T08|T10|T13) liveness=0 ;;
        esac
    fi
    cleanup
}

dual_stress() {
    load "$module" || return 1
    SBPIPE_NODE=0 timeout -k 3 145 "$testbin" T13 > "$out/node0.log" 2>&1 &
    left=$!
    SBPIPE_NODE=1 timeout -k 3 145 "$testbin" T13 > "$out/node1.log" 2>&1 &
    right=$!
    wait "$left" || { note_failure "T13 node0"; liveness=0; }
    wait "$right" || { note_failure "T13 node1"; liveness=0; }
    for node in 0 1; do
        echo "T13 /dev/sbpipe$node"
        cat "$out/node$node.log"
    done
    cleanup && clean_state
}

extra_checks() {
    for cap in 97 257 1021; do
        load "$module" capacity="$cap" || return 1
        for node in 0 1; do
            for id in T19 T20 T21; do
                if ! SBPIPE_NODE="$node" timeout -k 2 25 "$testbin" "$id"; then
                    note_failure "$id node=$node cap=$cap"
                    liveness=0
                fi
            done
        done
        cleanup && clean_state || return 1
    done
}

test_unload() {
    load "$module" || return 1
    exec 9</dev/sbpipe0
    if rmmod sbpipe 9<&-; then
        owned=0
        exec 9<&-
        return 1
    fi
    if [ ! -d /sys/module/sbpipe ] || [ ! -c /dev/sbpipe0 ]; then
        exec 9<&-
        return 1
    fi
    exec 9<&-
    cleanup && clean_state
}

test_capacity() {
    if insmod "$module" capacity=63; then
        owned=1
        return 1
    fi
    clean_state && load "$module" capacity=257 &&
        [ "$(cat /sys/module/sbpipe/parameters/capacity)" = 257 ] &&
        timeout -k 2 12 "$testbin" T04 && cleanup && clean_state
}

test_fault_variant() {
    load "$negative" || return 1
    if timeout -k 2 12 "$testbin" T02 > "$out/negative.log" 2>&1; then
        negative_status=0
    else
        negative_status=$?
    fi
    cat "$out/negative.log"
    printf 'expected failure of T02, exit=%s\n' "$negative_status"
    [ "$negative_status" -eq 1 ] &&
        grep -q 'blocked read: n=-1 errno=110' "$out/negative.log" && cleanup
}

capture_kernel_log() {
    printf '<6>%s END\n' "$marker" > /dev/kmsg || return 1
    dmesg > "$out/dmesg.log" || return 1
    sed -n "/$marker BEGIN/,/$marker END/p" "$out/dmesg.log" > "$out/dmesg-test.log"
    grep -Fq "$marker BEGIN" "$out/dmesg-test.log" &&
        grep -Fq "$marker END" "$out/dmesg-test.log" || return 1
    if grep -Eina '(^|[^[:alnum:]_])(oops|BUG|WARNING|possible circular locking dependency detected|inconsistent lock state|turning off the locking correctness validator|scheduling while atomic|held lock freed|possible recursive locking detected)([^[:alnum:]_]|$)' \
        "$out/dmesg-test.log"; then
        return 1
    else
        [ "$?" -eq 1 ]
    fi
}

main() {
    printf 'Kernel: '; uname -r
    printf 'Architecture: '; uname -m
    cpus=$(grep -c '^processor[[:space:]]*:' /proc/cpuinfo)
    printf 'Online CPUs: %s\n' "$cpus"
    if [ "$(id -u)" -ne 0 ] || [ "$cpus" -lt 2 ] ||
        [ ! -r "$module" ] || [ ! -r "$negative" ] ||
        [ ! -x "$testbin" ] || ! clean_state; then
        printf '%s\n' 'Need root in a clean SMP guest, both modules, and the test executable.'
        return 1
    fi
    for program in insmod rmmod timeout dmesg sed grep; do
        command -v "$program" >/dev/null || return 1
    done
    trap cleanup EXIT
    trap 'exit 130' INT
    trap 'exit 143' TERM
    printf '<6>%s BEGIN\n' "$marker" > /dev/kmsg || return 1

    for id in T01 T02 T03 T04 T05 T06 T07 T08 T09 T10 T12; do
        run_case "$id" 12 || return 1
    done
    if test_unload; then printf 'PASS T11\n'; else note_failure T11; fi
    cleanup || return 1
    dual_stress || return 1
    extra_checks || return 1
    if [ -r /proc/lockdep_stats ]; then
        cat /proc/lockdep_stats > "$out/lockdep.log"
        grep -Eq "debug_locks:[[:space:]]+0" "$out/lockdep.log" && liveness=0
    fi
    if [ "$liveness" -eq 1 ]; then
        printf 'PASS T14 (wait/wakeup and stress completed without timeout)\n'
    else
        note_failure T14
    fi
    if "$testbin" T16; then :; else note_failure T16; fi
    if test_fault_variant; then printf 'PASS T17\n'; else note_failure T17; fi
    cleanup || return 1
    if test_capacity; then printf 'PASS T18\n'; else note_failure T18; fi
    cleanup || return 1
    if capture_kernel_log; then printf 'PASS T15\n'; else note_failure T15; fi
    printf 'Unexpected failures: %s\n' "$failures"
    [ "$failures" -eq 0 ]
}

if main > "$out/tests.log" 2>&1; then status=0; else status=$?; fi
cat "$out/tests.log"
exit "$status"
