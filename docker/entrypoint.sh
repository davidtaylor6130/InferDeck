#!/bin/sh
# Creates the configuration on the first start, then becomes the gateway process.
set -eu

config=/data/config/gateway.yml
if ! mkdir -p /data/config /data/state /data/logs /models/store /models/archive; then
    echo "User $(id -u) cannot write to /data or /models. Give a mounted folder to it: sudo chown -R $(id -u) <folder>" >&2
    exit 1
fi
if [ ! -f "$config" ]; then
    token="$(od -An -N32 -tx1 /dev/urandom | tr -d ' \n')"
    origin="${INFERDECK_ORIGIN:+\n    - \"$INFERDECK_ORIGIN\"}"
    (umask 077 && sed -e "s/CONTROL_TOKEN/$token/" -e "s/PUBLISHED_PORT/${INFERDECK_PORT:-11434}/" \
        -e "s|^  origins:|&$origin|" /opt/inferdeck/docker/gateway.yml > "$config")
    echo "Created $config. The dashboard token is the value of control.token in that file."
fi
# The gateway reads its price and bundle lists from data/ in the working folder.
ln -sfn /opt/inferdeck/data /data/data
cd /data
exec /opt/inferdeck/inferdeck-gateway -c "$config" "$@"
