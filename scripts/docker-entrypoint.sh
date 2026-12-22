#!/bin/sh
set -eu

cd /opt/basalt

if [ "$#" -gt 0 ]; then
    case "$1" in
        qwen4-gateway|sh|bash)
            exec "$@"
            ;;
    esac
fi

exec /opt/basalt/bin/qwen4-gateway serve "$@"
