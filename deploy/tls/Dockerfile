# The TLS sidecar for OrderEngine: stunnel with stunnel.conf (the order port,
# 9443) and stunnel-admin.conf (the admin port, 8443). docker-compose.yml runs
# it in the engine's network namespace, so it reaches the engine's
# 127.0.0.1:9001 and :8080. Mount the certificate directory at
# /etc/stunnel/certs (server.crt, server.key; client-ca.crt for mTLS).
#
# The replication link's two ends (stunnel-replication-*.conf) are in the image
# too; compose's `standby` profile runs each by naming it as the entrypoint's
# argument, with that node's own certificate directory.
#
# It runs as uid 10001, not root, so that uid must be able to read server.key
# (docs/Runbook.md section 8, "Who owns the key").
FROM ubuntu:24.04
RUN apt-get update && apt-get install -y --no-install-recommends stunnel4 openssl \
    && rm -rf /var/lib/apt/lists/*
COPY stunnel.conf stunnel-admin.conf stunnel-replication-primary.conf stunnel-replication-standby.conf \
    /etc/stunnel/
RUN cat /etc/stunnel/stunnel-admin.conf >> /etc/stunnel/stunnel.conf \
    && useradd --system --uid 10001 --user-group --no-create-home --shell /usr/sbin/nologin obtls
USER obtls
EXPOSE 9443 8443
ENTRYPOINT ["stunnel4", "/etc/stunnel/stunnel.conf"]
