#!/bin/bash
# nseat_rejoin_sigdrop.sh with verified pilots who share a display name
# (see the TOKENS note there). Prints NSEAT-REJOIN-SIGDROP-OK.
TOKENS=1 exec "$(dirname "$0")/nseat_rejoin_sigdrop.sh" "$@"
