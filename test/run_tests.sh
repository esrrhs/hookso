#!/bin/bash
# Integration tests for hookso. Run from the repository root:
#   ./test/run_tests.sh

set -u

ROOT="$(cd "$(dirname "$0")/.." && pwd)"
HOOKSO="${HOOKSO:-$ROOT/hookso}"
TEST_DIR="${TEST_DIR:-$ROOT/test}"
TEST_BIN="$TEST_DIR/test"
LIBTEST="$TEST_DIR/libtest.so"
LIBTESTNEW="$TEST_DIR/libtestnew.so"
OUT="${TMPDIR:-/tmp}/hookso_target_out.$$"
ERR="${TMPDIR:-/tmp}/hookso_err.$$"
TARGET_PID=""
PASS=0
FAIL=0

pass() {
    echo "PASS: $1"
    PASS=$((PASS + 1))
}

fail() {
    echo "FAIL: $1"
    FAIL=$((FAIL + 1))
}

cleanup() {
    if [ -n "${TARGET_PID:-}" ]; then
        kill "$TARGET_PID" 2>/dev/null || true
        wait "$TARGET_PID" 2>/dev/null || true
        TARGET_PID=""
    fi
    if [ -n "${SIDE_PID:-}" ]; then
        kill "$SIDE_PID" 2>/dev/null || true
        wait "$SIDE_PID" 2>/dev/null || true
        SIDE_PID=""
    fi
    if [ -n "${HOOKSO_PID:-}" ]; then
        kill "$HOOKSO_PID" 2>/dev/null || true
        wait "$HOOKSO_PID" 2>/dev/null || true
        HOOKSO_PID=""
    fi
    rm -f "$OUT" "$ERR" "${ERR:-}.out" "${TMPDIR:-/tmp}/hookso_side_out.$$"
}
trap cleanup EXIT

target_alive() {
    kill -0 "$TARGET_PID" 2>/dev/null
}

wait_log() {
    local pat=$1
    local i
    for i in $(seq 1 50); do
        if grep -q -- "$pat" "$OUT" 2>/dev/null; then
            return 0
        fi
        if ! target_alive; then
            echo "target died while waiting for: $pat" >&2
            cat "$OUT" >&2
            return 1
        fi
        sleep 0.1
    done
    echo "timeout waiting for: $pat" >&2
    tail -30 "$OUT" >&2
    return 1
}

wait_after() {
    local mark=$1
    local pat=$2
    local i
    for i in $(seq 1 50); do
        if tail -n +"$((mark + 1))" "$OUT" | grep -q -- "$pat"; then
            return 0
        fi
        if ! target_alive; then
            echo "target died while waiting for: $pat" >&2
            tail -30 "$OUT" >&2
            return 1
        fi
        sleep 0.1
    done
    echo "timeout waiting for output after mark: $pat" >&2
    tail -30 "$OUT" >&2
    return 1
}

run_timeout() {
    if command -v timeout >/dev/null 2>&1; then
        timeout 20 "$@"
    else
        "$@"
    fi
}

run_hookso() {
    local rc
    run_timeout "$HOOKSO" "$@" >"$ERR.out" 2>"$ERR"
    rc=$?
    if [ $rc -ne 0 ]; then
        echo "hookso failed ($rc): $*" >&2
        cat "$ERR" >&2
        return $rc
    fi
    cat "$ERR.out"
    return 0
}

retry_hookso() {
    local i rc
    for i in 1 2 3 4 5 6 7 8; do
        run_timeout "$HOOKSO" "$@" >"$ERR.out" 2>"$ERR"
        rc=$?
        if [ $rc -eq 0 ]; then
            cat "$ERR.out"
            return 0
        fi
        if grep -q "try again" "$ERR" 2>/dev/null; then
            sleep 0.05
            continue
        fi
        echo "hookso failed ($rc): $*" >&2
        cat "$ERR" >&2
        return $rc
    done
    echo "hookso retries exhausted: $*" >&2
    cat "$ERR" >&2
    return 1
}

assert_eq() {
    local name=$1
    local got=$2
    local want=$3
    if [ "$got" = "$want" ]; then
        pass "$name"
    else
        fail "$name (got '$got' want '$want')"
    fi
}

assert_has() {
    local name=$1
    local got=$2
    if [ -n "$got" ]; then
        pass "$name"
    else
        fail "$name (empty output)"
    fi
}

if [ ! -x "$HOOKSO" ]; then
    echo "missing $HOOKSO, run ./build.sh first" >&2
    exit 1
fi
if [ ! -x "$TEST_BIN" ]; then
    echo "missing $TEST_BIN, run test/build.sh first" >&2
    exit 1
fi

echo "== usage / invalid input (no attach) =="
if "$HOOKSO" >/dev/null 2>&1; then
    fail "usage no args"
else
    pass "usage no args"
fi
if "$HOOKSO" onlyone >/dev/null 2>&1; then
    fail "usage one arg"
else
    pass "usage one arg"
fi
if "$HOOKSO" help 2>"$ERR" | grep -q "hookso:"; then
    pass "help without pid"
else
    cat "$ERR" >&2
    fail "help without pid"
fi
if "$HOOKSO" --help 2>"$ERR" | grep -q "./hookso maps"; then
    pass "help lists maps"
else
    cat "$ERR" >&2
    fail "help lists maps"
fi
# Must not attach even if a pid-looking argument is present.
if "$HOOKSO" help 1 >/dev/null 2>"$ERR"; then
    fail "help with dummy pid (expected usage exit)"
else
    if grep -Eqi "PTRACE|SEIZE|attach" "$ERR"; then
        cat "$ERR" >&2
        fail "help with dummy pid must not attach"
    else
        pass "help with dummy pid must not attach"
    fi
fi
if "$HOOKSO" maps >/dev/null 2>"$ERR"; then
    fail "maps without pid"
else
    pass "maps without pid"
fi

echo "== start target =="
rm -f "$OUT"
if command -v stdbuf >/dev/null 2>&1; then
    stdbuf -oL "$TEST_BIN" >"$OUT" 2>&1 &
else
    "$TEST_BIN" >"$OUT" 2>&1 &
fi
TARGET_PID=$!
sleep 0.05
if ! wait_log "libtest"; then
    fail "target started"
    echo "PASS=$PASS FAIL=$FAIL"
    exit 1
fi
pass "target started pid=$TARGET_PID"

echo "== invalid command still detaches =="
if "$HOOKSO" notacommand "$TARGET_PID" >/dev/null 2>"$ERR"; then
    fail "invalid command"
else
    pass "invalid command"
fi
if ! target_alive; then
    fail "target alive after invalid command"
else
    pass "target alive after invalid command"
fi

echo "== maps (no ptrace attach) =="
MAPS_OUT=$(run_timeout "$HOOKSO" maps "$TARGET_PID" 2>"$ERR") || true
if echo "$MAPS_OUT" | grep -q "libtest.so"; then
    pass "maps lists libtest.so"
else
    echo "$MAPS_OUT" >&2
    cat "$ERR" >&2
    fail "maps lists libtest.so"
fi
TRACER=$(awk '/^TracerPid:/ {print $2}' "/proc/$TARGET_PID/status" 2>/dev/null || echo "")
if [ "$TRACER" = "0" ]; then
    pass "maps did not leave a tracer"
else
    fail "maps did not leave a tracer (TracerPid=$TRACER)"
fi

echo "== find (file path + soname) =="
FIND_FILE=$(run_hookso find "$TARGET_PID" "$LIBTEST" libtest) || true
assert_has "find by file path" "$FIND_FILE"
LIBTEST_ADDR=$(echo "$FIND_FILE" | awk '{print $2}')
assert_has "find address" "$LIBTEST_ADDR"

FIND_ARGS=$(run_hookso find "$TARGET_PID" "$LIBTEST" libtest_args) || true
assert_has "find libtest_args" "$FIND_ARGS"

# soname-only lookup must succeed via PT_DYNAMIC, even when the cwd cannot open the file.
if FIND_MEM=$(run_timeout "$HOOKSO" find "$TARGET_PID" libtest.so libtest 2>"$ERR"); then
    pass "find by soname (mem path)"
    FIND_MEM_ADDR=$(echo "$FIND_MEM" | awk '{print $2}')
    if [ -n "$LIBTEST_ADDR" ] && [ "$FIND_MEM_ADDR" = "$LIBTEST_ADDR" ]; then
        pass "find by soname addr matches file path"
    else
        fail "find by soname addr matches file path (got '$FIND_MEM_ADDR' want '$LIBTEST_ADDR')"
    fi
else
    cat "$ERR" >&2
    fail "find by soname (mem path)"
fi

echo "== syscall write =="
SYS_OUT=$(run_hookso syscall "$TARGET_PID" 1 i=1 s="HOOKSO_SYSCALL_OK" i=17) || true
assert_eq "syscall write retval" "$SYS_OUT" "17"
if wait_log "HOOKSO_SYSCALL_OK"; then
    pass "syscall write visible in target"
else
    fail "syscall write visible in target"
fi

echo "== call =="
CALL_OUT=$(run_hookso call "$TARGET_PID" "$LIBTEST" libtest i=4242) || true
assert_eq "call libtest retval" "$CALL_OUT" "0"
if wait_log "libtest 4242"; then
    pass "call libtest visible"
else
    fail "call libtest visible"
fi

SUM_OUT=$(run_hookso call "$TARGET_PID" "$LIBTEST" libtest_args i=1 i=2 i=3 i=4 i=5 i=6) || true
assert_eq "call libtest_args sum" "$SUM_OUT" "21"

U64_OUT=$(run_hookso call "$TARGET_PID" "$LIBTEST" libtest_u64) || true
assert_eq "call libtest_u64 (uint64 printf)" "$U64_OUT" "4294967297"

echo "== too many args =="
if "$HOOKSO" call "$TARGET_PID" "$LIBTEST" libtest_args i=1 i=2 i=3 i=4 i=5 i=6 i=7 >/dev/null 2>"$ERR"; then
    fail "too many args rejected"
else
    pass "too many args rejected"
fi
if ! target_alive; then
    fail "target alive after too many args"
else
    pass "target alive after too many args"
fi

if "$HOOKSO" setfuncp "$TARGET_PID" notanumber 1 >/dev/null 2>"$ERR"; then
    fail "invalid number rejected"
else
    pass "invalid number rejected"
fi

echo "== arg / argp (including 4th argument rcx) =="
ARG1=$(retry_hookso arg "$TARGET_PID" "$LIBTEST" libtest 1) || true
assert_has "arg libtest 1" "$ARG1"

ARG4=$(retry_hookso arg "$TARGET_PID" "$LIBTEST" libtest_args 4) || true
assert_eq "arg libtest_args 4 (rcx)" "$ARG4" "40"

ARG6=$(retry_hookso arg "$TARGET_PID" "$LIBTEST" libtest_args 6) || true
assert_eq "arg libtest_args 6" "$ARG6" "60"

ARGP=$(retry_hookso argp "$TARGET_PID" "$LIBTEST_ADDR" 1) || true
assert_has "argp libtest 1" "$ARGP"

echo "== dlopen / dlclose =="
HANDLE=$(run_hookso dlopen "$TARGET_PID" "$LIBTESTNEW") || true
assert_has "dlopen handle" "$HANDLE"
if grep -q "libtestnew.so" "/proc/$TARGET_PID/maps"; then
    pass "dlopen mapped libtestnew.so"
else
    fail "dlopen mapped libtestnew.so"
fi
DCLOSE=$(run_hookso dlclose "$TARGET_PID" "$HANDLE") || true
assert_eq "dlclose handle echoed" "$DCLOSE" "$HANDLE"
if grep -q "libtestnew.so" "/proc/$TARGET_PID/maps"; then
    fail "dlclose unmapped libtestnew.so"
else
    pass "dlclose unmapped libtestnew.so"
fi

echo "== dlopen bad so reports dlerror =="
BADSO="${TMPDIR:-/tmp}/hookso_bad.$$.so"
echo "this is not a shared library" > "$BADSO"
if "$HOOKSO" dlopen "$TARGET_PID" "$BADSO" >/dev/null 2>"$ERR"; then
    fail "dlopen bad so rejected"
else
    if grep -q "dlopen .* fail:" "$ERR" && ! grep -q "dlerror returned empty" "$ERR" &&        grep -Eqi "ELF|shared object|file format|cannot open|too short" "$ERR"; then
        pass "dlopen bad so prints dlerror text"
    else
        cat "$ERR" >&2
        fail "dlopen bad so prints dlerror text"
    fi
fi
rm -f "$BADSO"
if ! target_alive; then
    fail "target alive after bad dlopen"
else
    pass "target alive after bad dlopen"
fi

echo "== dlcall =="
DLCALL=$(run_hookso dlcall "$TARGET_PID" "$LIBTESTNEW" libtestnew i=777) || true
assert_eq "dlcall libtestnew retval" "$DLCALL" "0"
if wait_log "libtestnew 777"; then
    pass "dlcall libtestnew visible"
else
    fail "dlcall libtestnew visible"
fi
DLSUM=$(run_hookso dlcall "$TARGET_PID" "$LIBTESTNEW" libtestnew_sum i=1 i=2 i=3 i=4 i=5 i=6) || true
assert_eq "dlcall libtestnew_sum" "$DLSUM" "21"

echo "== replace plt (puts) + setfunc restore =="
MARK=$(wc -l < "$OUT")
REPL_PUTS=$(retry_hookso replace "$TARGET_PID" "$LIBTEST" puts "$LIBTESTNEW" putsnew) || true
assert_has "replace puts" "$REPL_PUTS"
PUTS_BACKUP=$(echo "$REPL_PUTS" | awk '{print $2}')
if wait_after "$MARK" "putsnew"; then
    pass "replace puts active"
else
    fail "replace puts active"
fi
SET_PUTS=$(run_hookso setfunc "$TARGET_PID" "$LIBTEST" puts "$PUTS_BACKUP") || true
assert_has "setfunc restore puts" "$SET_PUTS"

echo "== replace text (libtest) + setfunc restore =="
MARK=$(wc -l < "$OUT")
REPL_TEXT=$(retry_hookso replace "$TARGET_PID" "$LIBTEST" libtest "$LIBTESTNEW" libtestnew) || true
assert_has "replace libtest" "$REPL_TEXT"
TEXT_BACKUP=$(echo "$REPL_TEXT" | awk '{print $2}')
if wait_after "$MARK" "libtestnew"; then
    pass "replace libtest active"
else
    fail "replace libtest active"
fi
SET_TEXT=$(run_hookso setfunc "$TARGET_PID" "$LIBTEST" libtest "$TEXT_BACKUP") || true
assert_has "setfunc restore libtest" "$SET_TEXT"

echo "== trigger syscall/call/dlcall/dlopen/dlclose =="
TR_SYS=$(retry_hookso trigger "$TARGET_PID" "$LIBTEST" libtest syscall 1 i=1 s="HOOKSO_TRIGGER_OK" i=17) || true
assert_eq "trigger syscall retval" "$TR_SYS" "17"
if wait_log "HOOKSO_TRIGGER_OK"; then
    pass "trigger syscall visible"
else
    fail "trigger syscall visible"
fi

TR_CALL=$(retry_hookso trigger "$TARGET_PID" "$LIBTEST" libtest call "$LIBTEST" libtest @1) || true
assert_eq "trigger call retval" "$TR_CALL" "0"

TR_DLCALL=$(retry_hookso trigger "$TARGET_PID" "$LIBTEST" libtest dlcall "$LIBTESTNEW" libtestnew @1) || true
assert_eq "trigger dlcall retval" "$TR_DLCALL" "0"

TR_DLOPEN=$(retry_hookso trigger "$TARGET_PID" "$LIBTEST" libtest dlopen "$LIBTESTNEW") || true
assert_has "trigger dlopen handle" "$TR_DLOPEN"
if grep -q "libtestnew.so" "/proc/$TARGET_PID/maps"; then
    pass "trigger dlopen mapped"
else
    fail "trigger dlopen mapped"
fi
if [ -n "$TR_DLOPEN" ]; then
    TR_DLCLOSE=$(retry_hookso trigger "$TARGET_PID" "$LIBTEST" libtest dlclose "$TR_DLOPEN") || true
    assert_eq "trigger dlclose" "$TR_DLCLOSE" "$TR_DLOPEN"
else
    fail "trigger dlclose"
fi

echo "== replace far text (mysleep in non-PIE exe) + setfunc restore =="
# Same out-of-range layout as replacep: low .text in the executable -> high .so.
# Requires -no-pie test binary and -rdynamic so mysleep is in .dynsym.
MYSLEEP_ADDR=$(grep "MYSLEEP_ADDR=" "$OUT" | head -1 | cut -d= -f2)
assert_has "mysleep addr" "$MYSLEEP_ADDR"
FIND_MYSLEEP=$(run_hookso find "$TARGET_PID" "$TEST_BIN" mysleep) || true
assert_has "find mysleep in test binary" "$FIND_MYSLEEP"
FIND_MYSLEEP_ADDR=$(echo "$FIND_MYSLEEP" | awk '{print $2}')
if [ -n "$FIND_MYSLEEP_ADDR" ] && [ "$FIND_MYSLEEP_ADDR" = "$MYSLEEP_ADDR" ]; then
    pass "find mysleep addr matches MYSLEEP_ADDR"
else
    fail "find mysleep addr matches MYSLEEP_ADDR (got '$FIND_MYSLEEP_ADDR' want '$MYSLEEP_ADDR')"
fi

MARK=$(wc -l < "$OUT")
REPL_FAR=$(retry_hookso replace "$TARGET_PID" "$TEST_BIN" mysleep "$LIBTESTNEW" mysleepnew) || true
assert_has "replace mysleep far" "$REPL_FAR"
FAR_BACKUP=$(echo "$REPL_FAR" | awk '{print $2}')
if wait_after "$MARK" "mysleepnew"; then
    pass "replace mysleep far active"
else
    fail "replace mysleep far active"
fi
SET_FAR=$(run_hookso setfunc "$TARGET_PID" "$TEST_BIN" mysleep "$FAR_BACKUP") || true
assert_has "setfunc restore mysleep" "$SET_FAR"

echo "== replacep + setfuncp + triggerp =="
MARK=$(wc -l < "$OUT")
REPLP=$(retry_hookso replacep "$TARGET_PID" "$MYSLEEP_ADDR" "$LIBTESTNEW" mysleepnew) || true
assert_has "replacep mysleep" "$REPLP"
REPLP_ADDR=$(echo "$REPLP" | awk '{print $2}')
REPLP_BACKUP=$(echo "$REPLP" | awk '{print $3}')
if wait_after "$MARK" "mysleepnew"; then
    pass "replacep mysleep active"
else
    fail "replacep mysleep active"
fi

SETP=$(run_hookso setfuncp "$TARGET_PID" "$REPLP_ADDR" "$REPLP_BACKUP") || true
assert_has "setfuncp restore mysleep" "$SETP"

# Re-apply replacep so triggerp can hit mysleepnew? triggerp waits on original addr.
# After restore, triggerp on mysleep addr should still work.
TRP=$(retry_hookso triggerp "$TARGET_PID" "$MYSLEEP_ADDR" syscall 1 i=1 s="HOOKSO_TRIGGERP_OK" i=18) || true
assert_eq "triggerp syscall retval" "$TRP" "18"
if wait_log "HOOKSO_TRIGGERP_OK"; then
    pass "triggerp syscall visible"
else
    fail "triggerp syscall visible"
fi

echo "== target still alive =="
if target_alive; then
    pass "target still alive"
else
    fail "target still alive"
fi

HIDDEN_BIN="$TEST_DIR/hidden_shdr_target"
THREAD_BIN="$TEST_DIR/thread_wait_target"
OMITFP_BIN="$TEST_DIR/omitfp_target"
SIDE_OUT="${TMPDIR:-/tmp}/hookso_side_out.$$"
SIDE_PID=""

kill_side() {
    if [ -n "${SIDE_PID:-}" ]; then
        kill "$SIDE_PID" 2>/dev/null || true
        wait "$SIDE_PID" 2>/dev/null || true
        SIDE_PID=""
    fi
}

echo "== soname find with unmapped section headers =="
if [ ! -x "$HIDDEN_BIN" ]; then
    fail "hidden_shdr_target missing (run test/build.sh)"
else
    rm -f "$SIDE_OUT"
    if command -v stdbuf >/dev/null 2>&1; then
        stdbuf -oL "$HIDDEN_BIN" "$LIBTEST" >"$SIDE_OUT" 2>&1 &
    else
        "$HIDDEN_BIN" "$LIBTEST" >"$SIDE_OUT" 2>&1 &
    fi
    SIDE_PID=$!
    hidden_ready=0
    i=0
    while [ $i -lt 50 ]; do
        if grep -q "READY" "$SIDE_OUT" 2>/dev/null; then
            hidden_ready=1
            break
        fi
        if ! kill -0 "$SIDE_PID" 2>/dev/null; then
            break
        fi
        sleep 0.1
        i=$((i + 1))
    done
    if [ "$hidden_ready" -ne 1 ] || ! grep -q "SHDR_POISONED" "$SIDE_OUT"; then
        echo "hidden_shdr_target failed to start:" >&2
        cat "$SIDE_OUT" >&2
        fail "hidden_shdr_target started"
    else
        pass "hidden_shdr_target started"
        # Force the memory path: cwd must not contain an openable libtest.so.
        if FIND_HIDDEN=$( ( cd /tmp && run_timeout "$HOOKSO" find "$SIDE_PID" libtest.so libtest ) 2>"$ERR" ); then
            assert_has "find libtest.so after e_shoff poison" "$FIND_HIDDEN"
        else
            cat "$ERR" >&2
            fail "find libtest.so after e_shoff poison"
        fi
        if ! kill -0 "$SIDE_PID" 2>/dev/null; then
            fail "hidden_shdr_target alive after find"
        else
            pass "hidden_shdr_target alive after find"
        fi
    fi
    kill_side
fi

echo "== arg wait aborts if a thread is created mid-wait =="
if [ ! -x "$THREAD_BIN" ]; then
    fail "thread_wait_target missing (run test/build.sh)"
else
    rm -f "$SIDE_OUT"
    if command -v stdbuf >/dev/null 2>&1; then
        stdbuf -oL "$THREAD_BIN" >"$SIDE_OUT" 2>&1 &
    else
        "$THREAD_BIN" >"$SIDE_OUT" 2>&1 &
    fi
    SIDE_PID=$!
    thread_ready=0
    i=0
    while [ $i -lt 50 ]; do
        if grep -q "READY" "$SIDE_OUT" 2>/dev/null; then
            thread_ready=1
            break
        fi
        if ! kill -0 "$SIDE_PID" 2>/dev/null; then
            break
        fi
        sleep 0.1
        i=$((i + 1))
    done
    if [ "$thread_ready" -ne 1 ]; then
        echo "thread_wait_target failed to start:" >&2
        cat "$SIDE_OUT" >&2
        fail "thread_wait_target started"
    else
        pass "thread_wait_target started"
        HOOKSO_TIMEOUT_MS=15000 run_timeout "$HOOKSO" arg "$SIDE_PID" "$THREAD_BIN" hookme 1 >"$ERR.out" 2>"$ERR" &
        HOOKSO_PID=$!
        attached=0
        i=0
        while [ $i -lt 50 ]; do
            TRACER=$(awk '/^TracerPid:/ {print $2}' "/proc/$SIDE_PID/status" 2>/dev/null || echo "")
            if [ -n "$TRACER" ] && [ "$TRACER" != "0" ]; then
                attached=1
                break
            fi
            if ! kill -0 "$HOOKSO_PID" 2>/dev/null; then
                break
            fi
            sleep 0.1
            i=$((i + 1))
        done
        if [ "$attached" -ne 1 ]; then
            echo "hookso did not attach before thread create:" >&2
            cat "$ERR" >&2
            wait "$HOOKSO_PID" 2>/dev/null || true
            fail "hookso attached before pthread_create"
        else
            # Wait until the target is running again (hardware breakpoint armed).
            i=0
            while [ $i -lt 50 ]; do
                ST=$(awk '/^State:/ {print $2}' "/proc/$SIDE_PID/status" 2>/dev/null || echo "")
                case "$ST" in
                    R|R+|S|S+) break ;;
                esac
                sleep 0.05
                i=$((i + 1))
            done
            kill -USR1 "$SIDE_PID"
            i=0
            while [ $i -lt 50 ]; do
                if grep -q "THREAD_CREATED" "$SIDE_OUT" 2>/dev/null; then
                    break
                fi
                sleep 0.1
                i=$((i + 1))
            done
            hookso_rc=0
            wait "$HOOKSO_PID" || hookso_rc=$?
            if [ "$hookso_rc" -eq 0 ]; then
                echo "hookso unexpectedly succeeded:" >&2
                cat "$ERR.out" >&2
                cat "$ERR" >&2
                fail "arg wait rejected mid-wait pthread_create"
            else
                if grep -q "multithreaded target" "$ERR"; then
                    pass "arg wait rejected mid-wait pthread_create"
                else
                    cat "$ERR" >&2
                    fail "arg wait rejected mid-wait pthread_create"
                fi
            fi
        fi
        if ! kill -0 "$SIDE_PID" 2>/dev/null; then
            fail "thread_wait_target alive after reject"
        else
            pass "thread_wait_target alive after reject"
            TRACER=$(awk '/^TracerPid:/ {print $2}' "/proc/$SIDE_PID/status" 2>/dev/null || echo "")
            if [ "$TRACER" = "0" ]; then
                pass "thread_wait_target detached after reject"
            else
                fail "thread_wait_target detached after reject (TracerPid=$TRACER)"
            fi
            # Target should still accept a later attach now that we are not mid-hook.
            # It is multithreaded, so hookso must still refuse, without crashing it.
            if "$HOOKSO" syscall "$SIDE_PID" 1 i=1 s="x" i=1 >/dev/null 2>"$ERR"; then
                fail "syscall refused on leftover multithread target"
            else
                if grep -q "multithreaded target" "$ERR"; then
                    pass "syscall refused on leftover multithread target"
                else
                    cat "$ERR" >&2
                    fail "syscall refused on leftover multithread target"
                fi
            fi
            if ! kill -0 "$SIDE_PID" 2>/dev/null; then
                fail "thread_wait_target alive after later refuse"
            else
                pass "thread_wait_target alive after later refuse"
            fi
        fi
    fi
    kill_side
fi

echo "== replace detects RIP in 8-byte window without frame pointers =="
if [ ! -x "$OMITFP_BIN" ]; then
    fail "omitfp_target missing (run test/build.sh)"
else
    rm -f "$SIDE_OUT"
    if command -v stdbuf >/dev/null 2>&1; then
        stdbuf -oL "$OMITFP_BIN" >"$SIDE_OUT" 2>&1 &
    else
        "$OMITFP_BIN" >"$SIDE_OUT" 2>&1 &
    fi
    SIDE_PID=$!
    omit_ready=0
    i=0
    while [ $i -lt 50 ]; do
        if grep -q "READY" "$SIDE_OUT" 2>/dev/null; then
            omit_ready=1
            break
        fi
        if ! kill -0 "$SIDE_PID" 2>/dev/null; then
            break
        fi
        sleep 0.1
        i=$((i + 1))
    done
    HOLD_ADDR=$(grep "HOLD_ADDR=" "$SIDE_OUT" 2>/dev/null | head -1 | cut -d= -f2)
    if [ "$omit_ready" -ne 1 ] || [ -z "$HOLD_ADDR" ]; then
        echo "omitfp_target failed to start:" >&2
        cat "$SIDE_OUT" >&2
        fail "omitfp_target started"
    else
        pass "omitfp_target started"
        # Replace with another function in the same omit-fp .so so the RIP check
        # is reached via a near jump, independent of PIE far-jump range.
        if "$HOOKSO" replacep "$SIDE_PID" "$HOLD_ADDR" "$TEST_DIR/libomitfp.so" hold_replacement >/dev/null 2>"$ERR"; then
            cat "$ERR" >&2
            fail "replacep hold_at_entry refused while RIP in window"
        else
            if grep -q "is running, try again" "$ERR"; then
                pass "replacep hold_at_entry refused while RIP in window"
            else
                cat "$ERR" >&2
                fail "replacep hold_at_entry refused while RIP in window"
            fi
        fi
        if ! kill -0 "$SIDE_PID" 2>/dev/null; then
            fail "omitfp_target alive after running-func reject"
        else
            pass "omitfp_target alive after running-func reject"
        fi
    fi
    kill_side
fi

rm -f "$SIDE_OUT"

echo
echo "PASS=$PASS FAIL=$FAIL"
if [ "$FAIL" -ne 0 ]; then
    echo "target log:" >&2
    tail -50 "$OUT" >&2
    exit 1
fi
exit 0
