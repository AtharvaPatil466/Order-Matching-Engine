# The TLS sidecar for OrderEngine's order port: stunnel with stunnel.conf.
# docker-compose.yml runs it in the engine's network namespace, so it reaches
# the engine's 127.0.0.1:9001. Mount the certificate directory at
# /etc/stunnel/certs (server.crt, server.key; client-ca.crt for mTLS).
FROM ubuntu:24.04
RUN apt-get update && apt-get install -y --no-install-recommends stunnel4 openssl \
    && rm -rf /var/lib/apt/lists/*
COPY stunnel.conf /etc/stunnel/stunnel.conf
EXPOSE 9443
ENTRYPOINT ["stunnel4", "/etc/stunnel/stunnel.conf"]
