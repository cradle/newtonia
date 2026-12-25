#!/bin/bash
# dropped_rejoin.sh, round "retry" (see the rounds there). Prints
# DROPPED-REJOIN-E2E-OK.
ROUND=retry exec "$(dirname "$0")/dropped_rejoin.sh" "$@"
