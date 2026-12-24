#!/bin/sh
#
# Chip test suite, run from the repository root with: make test
#
#   tests/<name>/Main.chip       compiled and run; when tests/<name>/expected.txt
#                                exists, stdout and stderr must match it, on the
#                                interpreter and as a native executable
#   tests/<name>/input.txt       standard input for the program
#   tests/errors/compile/*.chip  must fail to compile with the message in the
#                                first line: // expect: <text>
#   tests/errors/runtime/*.chip  must compile, then stop with the message in the
#                                first line, on the interpreter and natively
#
# CHIP_RANDOM_SEED is fixed so programs using Random give the same output.
# Set NATIVE=0 to skip the native compiler.

CHIP=./chip
NATIVE_COMPILER=./chip-native
NATIVE=${NATIVE:-1}
BUILD=build/tests

CHIP_RANDOM_SEED=1
export CHIP_RANDOM_SEED

mkdir -p "$BUILD"

passed=0
failed=0

pass() {
	passed=$((passed + 1))
	printf '  ok    %s\n' "$1"
}

fail() {
	failed=$((failed + 1))
	printf '  FAIL  %s: %s\n' "$1" "$2"
}

# run_program <label> <executable...>: runs it on input.txt and compares with expected.txt
check_output() {
	label=$1
	dir=$2
	shift 2

	input=/dev/null
	[ -f "$dir/input.txt" ] && input="$dir/input.txt"

	"$@" < "$input" > "$BUILD/actual.txt" 2>&1
	status=$?

	if [ ! -f "$dir/expected.txt" ]; then
		if [ $status -eq 0 ]; then
			pass "$label"
		else
			fail "$label" "exit status $status"
		fi
		return
	fi

	if cmp -s "$dir/expected.txt" "$BUILD/actual.txt"; then
		pass "$label"
	else
		fail "$label" "output differs from $dir/expected.txt"
		diff "$dir/expected.txt" "$BUILD/actual.txt" | head -10 | sed 's/^/        /'
	fi
}

# first line of a test file: // expect: <text>
expectation() {
	sed -n '1s#^// expect: ##p' "$1"
}

echo "programs"
for dir in tests/*/; do
	dir=${dir%/}
	name=${dir#tests/}
	[ -f "$dir/Main.chip" ] || continue

	if ! $CHIP compile "$dir/Main.chip" -o "$BUILD/$name.bin" > "$BUILD/compile.txt" 2>&1; then
		fail "$name" "does not compile"
		sed 's/^/        /' "$BUILD/compile.txt" | head -5
		continue
	fi

	# programs without expected output (servers, programs printing addresses) only have to compile
	if [ ! -f "$dir/expected.txt" ]; then
		pass "$name (compiles)"
		continue
	fi

	check_output "$name" "$dir" $CHIP run "$BUILD/$name.bin"

	if [ "$NATIVE" = 1 ]; then
		if $NATIVE_COMPILER "$BUILD/$name.bin" -o "$BUILD/$name.native" > "$BUILD/native.txt" 2>&1; then
			check_output "$name (native)" "$dir" "$BUILD/$name.native"
		else
			fail "$name (native)" "chip-native failed"
			sed 's/^/        /' "$BUILD/native.txt" | head -5
		fi
	fi
done

echo "compile errors"
for file in tests/errors/compile/*.chip; do
	name=${file#tests/errors/compile/}
	expected=$(expectation "$file")

	if $CHIP compile "$file" -o "$BUILD/error.bin" > "$BUILD/error.txt" 2>&1; then
		fail "$name" "compiled, expected: $expected"
	elif grep -qF -- "$expected" "$BUILD/error.txt"; then
		pass "$name"
	else
		fail "$name" "expected '$expected', got '$(head -1 "$BUILD/error.txt")'"
	fi
done

echo "runtime errors"
for file in tests/errors/runtime/*.chip; do
	name=${file#tests/errors/runtime/}
	expected=$(expectation "$file")

	if ! $CHIP compile "$file" -o "$BUILD/runtime.bin" > "$BUILD/error.txt" 2>&1; then
		fail "$name" "does not compile: $(head -1 "$BUILD/error.txt")"
		continue
	fi

	set -- "interpreter:$CHIP run $BUILD/runtime.bin"
	if [ "$NATIVE" = 1 ] && $NATIVE_COMPILER "$BUILD/runtime.bin" -o "$BUILD/runtime.native" > /dev/null 2>&1; then
		set -- "$@" "native:$BUILD/runtime.native"
	fi

	for target in "$@"; do
		label="$name (${target%%:*})"
		${target#*:} < /dev/null > "$BUILD/error.txt" 2>&1
		status=$?
		if [ $status -ne 1 ]; then
			fail "$label" "exit status $status, expected 1"
		elif grep -qF -- "$expected" "$BUILD/error.txt"; then
			pass "$label"
		else
			fail "$label" "expected '$expected', got '$(grep error "$BUILD/error.txt" | head -1)'"
		fi
	done
done

echo
echo "$passed passed, $failed failed"
[ $failed -eq 0 ]
