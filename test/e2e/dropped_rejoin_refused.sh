#!/bin/bash
# dropped_rejoin.sh, round "refused" (see the rounds there). Prints
# DROPPED-REJOIN-E2E-OK.
ROUND=refused exec "$(dirname "$0")/dropped_rejoin.sh" "$@"
