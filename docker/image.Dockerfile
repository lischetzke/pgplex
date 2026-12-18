# Prebuilt image: the pinned linuxserver Plex with pgplex in place. Build after ./build.sh:
#   docker build -f docker/image.Dockerfile --build-arg PLEX_IMAGE=... --build-arg PLEX_IMAGE_DIGEST=... .
ARG PLEX_IMAGE
ARG PLEX_IMAGE_DIGEST
FROM ${PLEX_IMAGE}@${PLEX_IMAGE_DIGEST}
ARG PGPLEX_VERSION=dev
ARG PLEX_VERSION
COPY dist/libsqlite3.so /usr/lib/plexmediaserver/lib/libsqlite3.so
COPY dist/pgplex-migrate /usr/local/bin/pgplex-migrate
COPY COPYING COPYING.LESSER THIRD_PARTY.md README.md /usr/share/doc/pgplex/
# linuxserver's VERSION=latest would replace the Plex that pgplex was built for
ENV VERSION=docker
LABEL org.opencontainers.image.title="pgplex" \
      org.opencontainers.image.description="Plex Media Server ${PLEX_VERSION} with its databases in PostgreSQL" \
      org.opencontainers.image.source="https://github.com/lischetzke/pgplex" \
      org.opencontainers.image.licenses="LGPL-3.0-only" \
      org.opencontainers.image.version="${PGPLEX_VERSION}-plex${PLEX_VERSION}"
