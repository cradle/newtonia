#!/bin/bash
# dropped_rejoin.sh, round "reclaim" (see the rounds there). Prints
# DROPPED-REJOIN-E2E-OK.
ROUND=reclaim exec "$(dirname "$0")/dropped_rejoin.sh" "$@"
