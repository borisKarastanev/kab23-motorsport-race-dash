# Shared by the install.sh tests; source it, don't run it.

failures=0
pass()   { echo "PASS: $1"; }
fail()   { echo "FAIL: $1"; failures=$((failures + 1)); }
check()  { local d="$1"; shift; if "$@"; then pass "$d"; else fail "$d"; fi; }
refute() { local d="$1"; shift; if "$@" 2>/dev/null; then fail "$d"; else pass "$d"; fi; }

# extract_helpers <install.sh> <block> <function> <out>: copy install.sh's
# marked "# --- <block> helpers" section to <out>, checking it defines <function>.
extract_helpers() {
    sed -n "/^# --- $2 helpers/,/^# --- end $2 helpers ---\$/p" "$1" > "$4"
    grep -q "^$3()" "$4" && return 0
    echo "FAIL: could not extract the $2 helpers block from install.sh"
    exit 1
}

finish() {
    echo
    if [ "$failures" -gt 0 ]; then
        echo "$failures check(s) failed"
        exit 1
    fi
    echo "all checks passed"
}
