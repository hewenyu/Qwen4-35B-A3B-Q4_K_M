#!/bin/sh
set -eu

cd /opt/basalt

if [ "$#" -gt 0 ]; then
    case "$1" in
        qwen4-gateway|basalt|basalt-bench|basalt-probe|basalt-vision|sh|bash)
            exec "$@"
            ;;
    esac
fi

exec /opt/basalt/bin/qwen4-gateway serve "$@"
