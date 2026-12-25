#!/bin/bash
# dropped_rejoin.sh, round "lobby" (see the rounds there). Prints
# DROPPED-REJOIN-E2E-OK.
ROUND=lobby exec "$(dirname "$0")/dropped_rejoin.sh" "$@"
