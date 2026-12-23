#!/bin/sh
# keepalived's question: does this node trade? /readyz is 200 on a primary with a
# quorum and 503 on every other node. It needs no token.
exec curl -fs -m 1 -o /dev/null "http://127.0.0.1:${OB_ADMIN_PORT:-8080}/readyz"
