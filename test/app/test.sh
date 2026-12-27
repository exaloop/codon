#!/bin/bash -l

export arg=$1
export testdir=$(dirname $0)
windows=0
case "$(uname -s)" in
  MINGW*|MSYS*) windows=1 ;;
esac
exe_suffix=""
python=python3
if [ "$windows" -eq 1 ]; then
  exe_suffix=".exe"
  python=python
fi
export codon="$arg/codon$exe_suffix"

# argv test
[ "$($codon run "$testdir/argv.codon" aa bb cc)" == "aa,bb,cc" ] || exit 1

# build test
trace="$arg/test_binary$exe_suffix.trace.json"
profile="$arg/test_binary$exe_suffix.profile.json"
rm -f "$trace" "$profile" || exit 2
"$codon" build -release -compile-trace -compile-profile="$profile" -o "$arg/test_binary$exe_suffix" "$testdir/build.codon" || exit 2
[ "$("$arg/test_binary$exe_suffix")" == "hello" ] || exit 2
"$python" - "$trace" "$profile" <<'PY' || exit 2
import json, sys
with open(sys.argv[1], encoding="utf-8") as f:
    spans = {e["name"] for e in json.load(f)["traceEvents"] if e["ph"] == "X"}
assert {"Codon Parse File", "Codon LLVM"} <= spans, spans
with open(sys.argv[2], encoding="utf-8") as f:
    profile = json.load(f)
for key in ("llvm_opt_passes", "llvm_opt_functions"):
    assert profile[key], key
    for row in profile[key]:
        assert 0 <= row["self_ms"] <= row["ms"], row
assert any(row["self_ms"] < row["ms"] for row in profile["llvm_opt_passes"])
PY

if "$codon" build --pyext --global-ctor=yes --module=hello -o "$arg/test_pyext_ctor.o" - \
    <<< 'print("hello")' 2> "$arg/pyext_ctor_stderr"; then
  echo "Expected --pyext --global-ctor=yes to fail, but the build succeeded" >&2
  exit 2
fi
if ! grep -q -- '--global-ctor=yes is incompatible with --pyext' "$arg/pyext_ctor_stderr"; then
  echo "Missing diagnostic for --pyext --global-ctor=yes; compiler stderr:" >&2
  cat "$arg/pyext_ctor_stderr" >&2
  exit 2
fi

# Release builds keep optimization enabled when emitting debug information.
for mode in release release-with-debug; do
  "$codon" build "-$mode" -llvm -o "$arg/test_$mode.ll" "$testdir/build.codon" || exit 2
done
if grep -q '!DICompileUnit(' "$arg/test_release.ll"; then
  echo "Unexpected debug information in release build" >&2
  exit 2
fi
grep -q '!DICompileUnit(.*isOptimized: true' "$arg/test_release-with-debug.ll" || exit 2
grep -q '!DILocation(line:' "$arg/test_release-with-debug.ll" || exit 2

# The short release pipeline must still lower generators and use release semantics.
quick_result=$("$codon" run -release-quick - <<'EOF'
def squares(n: int):
    for i in range(n):
        yield i * i
print(__debug__, sum(squares(6)))
EOF
) || exit 2
[ "$quick_result" == "0 55" ] || exit 2

if [ "$windows" -eq 0 ]; then
  # A serial program with an explicit marker count should not need an OpenMP region.
  GC_MARKERS=2 "$codon" run - <<'EOF' || exit 2
from C import GC_get_parallel() -> i32
from C import GC_start_mark_threads()
before = GC_get_parallel()
GC_start_mark_threads()
assert GC_get_parallel() == before
EOF
  "$codon" build -release -linker-flags=--pie -o "$arg/test_pie" "$testdir/build.codon" || exit 2
  [[ "$("$arg/test_pie")" == "hello" ]] || exit 2
fi

if [[ "$(uname -s)" == "Darwin" ]]; then
  # matmul calls Accelerate's ILP64 BLAS directly from the generated object.
  "$codon" build -release -o "$arg/test_matmul" - <<'EOF' || exit 2
import numpy as np
a = np.array([[1., 2.], [3., 4.]])
assert (a @ a)[1, 0] == 15.
EOF
  "$arg/test_matmul" || exit 2
fi

if [[ "$(uname -s)" == "Linux" ]]; then
	check_executable() {
		local expected_type=$1 optimization=$2
		shift 2
		"$codon" build "$optimization" "$@" -o "$arg/test_pie" "$testdir/build.codon" || exit 2
		[[ "$("$arg/test_pie")" == "hello" ]] || exit 2
		readelf -hW "$arg/test_pie" | grep -Eq "Type: +$expected_type " || exit 2
		if [[ "$expected_type" == "DYN" ]]; then
			readelf -dW "$arg/test_pie" | grep -Eq 'FLAGS_1.*PIE' || exit 2
			if readelf -dW "$arg/test_pie" | grep -q TEXTREL; then
				exit 2
			fi
		fi
	}
	check_executable EXEC -release
	check_executable EXEC -release --relocation-model=pic
	check_executable DYN -debug --pie
	check_executable DYN -release --pie
	check_executable DYN -release --pie --relocation-model=static
	check_executable DYN -release -linker-flags=-pie
	check_executable DYN -release --relocation-model=pic -linker-flags=-pie
	check_executable DYN -release --relocation-model=static -linker-flags=-pie
	check_executable DYN -release -linker-flags=--pie
	check_executable DYN -release --relocation-model=static -linker-flags=--pie
	check_executable EXEC -release -linker-flags='-pie -no-pie'
	check_executable DYN -release -linker-flags='-no-pie -pie'
	check_executable EXEC -release -linker-flags='--pie -no-pie'
	check_executable DYN -release -linker-flags='-no-pie --pie'
	check_executable DYN -release --pie -linker-flags=-no-pie

	if [[ "$(uname -m)" == "x86_64" ]]; then
		"$codon" build -release -obj --relocation-model=static \
			-o "$arg/test_pie_static.o" "$testdir/build.codon" || exit 2
		if g++ -pie "$arg/test_pie_static.o" -L"$arg" -Wl,-rpath,"$arg" \
			-lcodonrt -lomp -lpthread -ldl -lz -lm -lc -o "$arg/test_pie_static" \
			> "$arg/pie_stdout" 2> "$arg/pie_stderr"; then
			exit 2
		fi
		grep -Eq 'relocation R_X86_64_32S?.*PIE' "$arg/pie_stderr" || exit 2
	fi

	if "$codon" build --pie -obj -o "$arg/test_pie.o" "$testdir/build.codon" \
		> "$arg/pie_stdout" 2> "$arg/pie_stderr"; then
		exit 2
	fi
	grep -q -- '--pie requires executable output' "$arg/pie_stderr" || exit 2
	for flag in -pie --pie; do
		if "$codon" build -lib "-linker-flags=$flag" -o "$arg/test_pie.so" "$testdir/build.codon" \
			> "$arg/pie_stdout" 2> "$arg/pie_stderr"; then
			exit 2
		fi
		grep -q 'PIE is only supported for executables' "$arg/pie_stderr" || exit 2
	done
fi

# library test
if [ "$windows" -eq 1 ]; then
  "$codon" build -release -o "$arg/codon_export_test.dll" \
    "-linker-flags=-Wl,/IMPLIB:$(cygpath -am "$arg/codon_export_test.lib")" "$testdir/export.codon" || exit 3
  clang "$testdir/test.c" "$arg/codon_export_test.lib" -o "$arg/test_binary$exe_suffix" || exit 3
else
  "$codon" build -relocation-model=pic -o "$arg/libcodon_export_test.so" "$testdir/export.codon" || exit 3
  gcc "$testdir/test.c" -L"$arg" -Wl,-rpath,"$arg" -lcodon_export_test -o "$arg/test_binary$exe_suffix" || exit 3
fi
[ "$("$arg/test_binary$exe_suffix")" == "abcabcabc" ] || exit 3

# exit code test
check_exit() {
	local expected_status=$1 expected_message=$2 exit_code
	shift 2
	"$@" > "$arg/exit_stdout" 2> "$arg/exit_stderr"
	exit_code=$?
	[[ $exit_code -eq $expected_status ]] || exit 4
	[[ ! -s "$arg/exit_stdout" ]] || exit 4
	if [ "$windows" -eq 1 ]; then
		expected_message=${expected_message//$'\n'/$'\r\n'}
	fi
	printf '%s' "$expected_message" | cmp - "$arg/exit_stderr" || exit 4
}

for mode in -debug -release; do
	"$codon" build "$mode" -o "$arg/test_exit$exe_suffix" "$testdir/exit.codon" || exit 4
	for invocation in run binary; do
		if [[ "$invocation" == run ]]; then
			command=("$codon" run "$mode" "$testdir/exit.codon")
		else
			command=("$arg/test_exit$exe_suffix")
		fi
		check_exit 42 "" "${command[@]}"
		check_exit 0 "" "${command[@]}" default
		check_exit 0 "" "${command[@]}" integer 0
		check_exit 1 "" "${command[@]}" integer 1
		check_exit 0 "" "${command[@]}" caught "caught message"
		for method in message raise; do
			for message in "input file not found" "" $'line\nbreak' $'caf\xc3\xa9'; do
				check_exit 1 "$message"$'\n' "${command[@]}" "$method" "$message"
			done
		done
	done
done

# input test
[ "$($codon run "$testdir/input.codon" < "$testdir/input.txt")" == "input: aa bb,,cc,X" ] || exit 5

if [ "$windows" -eq 1 ]; then
  python "$testdir/windows_sdk.py" "$arg" || exit 6
fi
