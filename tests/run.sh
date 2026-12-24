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
#   tests/math/Reference.java    prints tests/math/expected.txt from Java's StrictMath,
#                                which libchip/Math.chip must match bit for bit
#   tests/minicraft/script.txt   games/minicraft plays it without a window and must
#                                print tests/minicraft/expected.txt, which is what
#                                the original Java game prints for the same keys
#                                and random seeds
#   tests/fps/script.txt         games/fps plays it without a window and must print
#                                tests/fps/expected.txt, the same on the interpreter
#                                and natively
#   -s                           programs compiled with it have no method or class
#                                names, run the same and call methods #index in errors
#   chipc                        compiles itself to the same bytecode, and gives the
#                                same output as chip compile for every file above,
#                                with and without -s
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

echo "minicraft"
if $CHIP compile games/minicraft/Main.chip -o "$BUILD/minicraft.bin" > "$BUILD/compile.txt" 2>&1; then
	script=$(cat tests/minicraft/script.txt)
	check_output "minicraft" tests/minicraft $CHIP run "$BUILD/minicraft.bin" --test "$script"
	if [ "$NATIVE" = 1 ]; then
		if $NATIVE_COMPILER "$BUILD/minicraft.bin" -o "$BUILD/minicraft.native" > "$BUILD/native.txt" 2>&1; then
			check_output "minicraft (native)" tests/minicraft "$BUILD/minicraft.native" --test "$script"
		else
			fail "minicraft (native)" "chip-native failed"
		fi
	fi
else
	fail "minicraft" "does not compile"
	sed 's/^/        /' "$BUILD/compile.txt" | head -5
fi

echo "fps"
if $CHIP compile games/fps/Main.chip -o "$BUILD/fps.bin" > "$BUILD/compile.txt" 2>&1; then
	script=$(cat tests/fps/script.txt)
	check_output "fps" tests/fps $CHIP run "$BUILD/fps.bin" --test "$script"
	if [ "$NATIVE" = 1 ]; then
		if $NATIVE_COMPILER "$BUILD/fps.bin" -o "$BUILD/fps.native" > "$BUILD/native.txt" 2>&1; then
			check_output "fps (native)" tests/fps "$BUILD/fps.native" --test "$script"
		else
			fail "fps (native)" "chip-native failed"
		fi
	fi
else
	fail "fps" "does not compile"
	sed 's/^/        /' "$BUILD/compile.txt" | head -5
fi

echo "strip"
for name in inheritance generics objects strings; do
	dir=tests/$name
	if ! $CHIP compile "$dir/Main.chip" -o "$BUILD/$name.bin" > /dev/null 2>&1 ||
	   ! $CHIP compile "$dir/Main.chip" -s -o "$BUILD/$name.s.bin" > "$BUILD/compile.txt" 2>&1; then
		fail "$name -s" "does not compile"
		continue
	fi
	# none of the method signatures of the program are left in it
	$CHIP disasm "$BUILD/$name.bin" | sed -n 's/^.*method #[0-9]* \(.*\)  (params.*/\1/p' > "$BUILD/names.txt"
	if grep -aqF -f "$BUILD/names.txt" "$BUILD/$name.s.bin"; then
		fail "$name -s" "method names left: $(grep -aoF -f "$BUILD/names.txt" "$BUILD/$name.s.bin" | head -3 | tr '\n' ' ')"
		continue
	fi
	check_output "$name -s" "$dir" $CHIP run "$BUILD/$name.s.bin"
	if [ "$NATIVE" = 1 ] && $NATIVE_COMPILER "$BUILD/$name.s.bin" -o "$BUILD/$name.s.native" > /dev/null 2>&1; then
		check_output "$name -s (native)" "$dir" "$BUILD/$name.s.native"
	fi
done
$CHIP compile tests/errors/runtime/bad_cast.chip -s -o "$BUILD/bad_cast.s.bin" > /dev/null 2>&1
$CHIP run "$BUILD/bad_cast.s.bin" > "$BUILD/error.txt" 2>&1
if grep -qE '^runtime error: cannot cast #[0-9]+ to #[0-9]+$' "$BUILD/error.txt" &&
   grep -qE '^    in #[0-9]+ at bytecode offset [0-9a-f]+$' "$BUILD/error.txt" &&
   $CHIP disasm "$BUILD/bad_cast.s.bin" > /dev/null; then
	pass "errors and disasm name stripped methods and classes by index"
else
	fail "errors and disasm name stripped methods and classes by index" "$(head -2 "$BUILD/error.txt" | tr '\n' ' ')"
fi

echo "self-hosted compiler"
if [ -f chipc.bin ]; then
	# chipc.bin is chipc as built by the C compiler; built by itself it must not change
	if $CHIP run chipc.bin compiler/Main.chip -o "$BUILD/stage2.bin" && cmp -s chipc.bin "$BUILD/stage2.bin"; then
		pass "chipc compiles itself on the interpreter"
	else
		fail "chipc compiles itself on the interpreter" "output differs from chipc.bin"
	fi
	if $CHIP run "$BUILD/stage2.bin" compiler/Main.chip -o "$BUILD/stage3.bin" && cmp -s "$BUILD/stage2.bin" "$BUILD/stage3.bin"; then
		pass "its output compiles itself again"
	else
		fail "its output compiles itself again" "stage 3 differs from stage 2"
	fi

	CHIPC="$CHIP run chipc.bin"
	if [ "$NATIVE" = 1 ] && [ -x ./chipc ]; then
		CHIPC=./chipc
		if ./chipc compiler/Main.chip -o "$BUILD/stage2n.bin" && cmp -s chipc.bin "$BUILD/stage2n.bin"; then
			pass "native chipc compiles itself"
		else
			fail "native chipc compiles itself" "output differs from chipc.bin"
		fi
	fi

	# chipc stripped with -s still builds the same chipc.bin
	if $CHIPC compiler/Main.chip -s -o "$BUILD/chipc.s.bin" &&
	   $CHIP run "$BUILD/chipc.s.bin" compiler/Main.chip -o "$BUILD/stage2s.bin" && cmp -s chipc.bin "$BUILD/stage2s.bin"; then
		pass "chipc compiled with -s compiles itself"
	else
		fail "chipc compiled with -s compiles itself" "output differs from chipc.bin"
	fi

	# for every test, chipc and chip compile give the same bytecode, errors and status, with and without -s
	same=0
	different=""
	for file in tests/*/Main.chip tests/errors/compile/*.chip tests/errors/runtime/*.chip games/minicraft/Main.chip games/fps/Main.chip; do
		matches=1
		for strip in "" -s; do
			$CHIP compile "$file" $strip -o "$BUILD/c.bin" > "$BUILD/c.txt" 2>&1
			c_status=$?
			$CHIPC "$file" $strip -o "$BUILD/s.bin" > "$BUILD/s.txt" 2>&1
			s_status=$?
			if ! { [ $c_status -eq $s_status ] && cmp -s "$BUILD/c.txt" "$BUILD/s.txt" && { [ $c_status -ne 0 ] || cmp -s "$BUILD/c.bin" "$BUILD/s.bin"; }; }; then
				matches=0
			fi
		done
		if [ $matches = 1 ]; then
			same=$((same + 1))
		else
			different="$different $file"
		fi
	done
	if [ -z "$different" ]; then
		pass "chipc output matches chip compile, with and without -s, for all $same test files"
	else
		fail "chipc output matches chip compile" "differs for$different"
	fi
else
	fail "chipc" "chipc.bin is not built"
fi

echo
echo "$passed passed, $failed failed"
[ $failed -eq 0 ]
