#!/bin/sh
# no_test_suppressions.sh refuses a WILL_FAIL test property (which turns a
# failing test into a pass) unless its line says why with `skip-ok: <reason>`,
# as it does a skipped or disabled gtest.
# usage: no_test_suppressions_selftest.sh <tests dir>
lint="${1:?tests dir}/no_test_suppressions.sh"
root=$(mktemp -d) || exit 1
trap 'rm -rf "$root"' EXIT
mkdir -p "$root/tests" "$root/benchmarks"
echo 'set_tests_properties(T PROPERTIES WILL_FAIL TRUE)' > "$root/tests/CMakeLists.txt"
if sh "$lint" "$root" > /dev/null; then
    echo "FAIL: a WILL_FAIL property passed the lint"
    exit 1
fi
echo 'set_tests_properties(T PROPERTIES WILL_FAIL TRUE)  # skip-ok: the tool must refuse' \
    > "$root/tests/CMakeLists.txt"
if ! sh "$lint" "$root"; then
    echo "FAIL: a WILL_FAIL property with a skip-ok reason was refused"
    exit 1
fi
echo "PASS"
