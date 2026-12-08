#!/bin/sh
set -eu

cd /opt/basalt

if [ "$#" -gt 0 ]; then
    case "$1" in
        qwen4-ctl|basalt|basalt-bench|basalt-probe|basalt-vision|python|python3|sh|bash)
            exec "$@"
            ;;
    esac
fi

exec /opt/basalt/.venv/bin/qwen4-ctl entrypoint -- "$@"
