#!/bin/sh
# Resolve fixtures at run time, never write credentials into CTestTestfile.cmake.
case "$2" in
    tls) url=${WFPG_TEST_SSL_URL:-} ;;
    *) url=${WFPG_TEST_URL:-} ;;
esac
if [ -z "$url" ]; then
    echo "Missing $2 PostgreSQL fixture"
    exit 77
fi
if [ "$2" = scram ] && [ -n "${WFPG_TEST_SSL_URL:-}" ]; then
    exec "$1" "$url" "$WFPG_TEST_SSL_URL"
fi
exe=$1
shift 2
exec "$exe" "$url" "$@"
