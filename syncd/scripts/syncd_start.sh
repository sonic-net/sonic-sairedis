#!/usr/bin/env bash
#
# Script to start syncd using supervisord
#

# Source the file that holds common code for systemd and supervisord
. /usr/bin/syncd_init_common.sh

config_syncd

# Monolithic docker-sonic-vs starts orchagent locally without the host swss.sh producer.
if [[ "$SONIC_ASIC_TYPE" == "vs" && -x /usr/bin/orchagent.sh ]]; then
    exec ${CMD} ${CMD_ARGS}
fi

restart_disabled()
{
    local enabled
    enabled=$(sonic-db-cli STATE_DB hget "$1" enable) || exit 1
    [[ "$enabled" != "true" ]]
}

# Match docker-wait-any-rs: these modes do not trigger SWSS recovery when syncd exits.
all_cold=$(
    restart_disabled "WARM_RESTART_ENABLE_TABLE|system" &&
    restart_disabled "WARM_RESTART_ENABLE_TABLE|syncd" &&
    restart_disabled "FAST_RESTART_ENABLE_TABLE|system" && echo true || echo false
) || exit 1

# Consume readiness on every start, but only wait for SWSS on cold starts.
deadline=$((SECONDS + SWSS_DB_READY_TIMEOUT))
while true; do
    swss_ready=$(sonic-db-cli STATE_DB GETDEL "DB_READY|swss") || exit 1
    if [[ "$swss_ready" == "1" || "$all_cold" != "true" ]]; then
        break
    fi
    if (( SECONDS >= deadline )); then
        echo "Warning: Timed out waiting for SWSS database readiness; starting syncd without synchronization" >&2
        break
    fi
    sleep "$SWSS_DB_READY_POLL_INTERVAL"
done

exec ${CMD} ${CMD_ARGS}

