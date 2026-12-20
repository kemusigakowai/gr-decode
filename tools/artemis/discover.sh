#!/usr/bin/env bash
# Resolve the E593 GR publisher and replace this process, preserving signals.
set -euo pipefail
cli=${REDIS_CLI:-$(command -v redis-cli || true)}
[[ -n $cli ]] || { echo "Use --endpoint or install redis-cli." >&2; exit 1; }
redis_read() {
        timeout 6 "$cli" -h "${E593_REDIS_HOST:-vmeserver1}" -p "${E593_REDIS_PORT:-6379}" -n 0 --raw "$@"
}
# TStreamingEventStoreV1::GetZmqUri uses SCAN *<device>*<channel>*<subchannel>, HGET address.
while :; do
    keys=$(redis_read --scan --pattern '*GR_FS*dqm*0' | LC_ALL=C sort -u)
    [[ -z $keys ]] || break
    echo "Waiting for GR_FS/dqm/0..." >&2
    sleep 2
done
[[ $keys != *$'\n'* ]] || { echo "Ambiguous GR_FS/dqm/0. Specify --endpoint." >&2; exit 1; }
addr=$(redis_read HGET "$keys" address)
[[ $addr =~ ^tcp://[^[:space:]]+:[0-9]+$ ]] ||
    { echo "No usable TCP address for GR_FS/dqm/0. Specify --endpoint." >&2; exit 1; }
exec "$@" --endpoint "$addr"
