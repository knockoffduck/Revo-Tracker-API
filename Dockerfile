FROM ubuntu:24.04 AS build
RUN apt-get update && apt-get install -y --no-install-recommends clang-18 g++ make curl ca-certificates libcpp-httplib-dev nlohmann-json3-dev libxml2-dev libcurl4-openssl-dev libicu-dev libmariadb-dev python3
ARG BLOOD_VERSION=0.0.19
ENV BLOOD_CC=clang-18 PATH="/opt/blood:${PATH}" BLOOD_CPU=generic
RUN set -eu; mkdir /opt/blood; cd /opt/blood; \
    case "$(uname -m)" in \
      x86_64) arch=x86_64; sha=1ed9c1a22f26a5de04901a0cd2ac4e5dc86fc74dc1151231d30cc01f88a1b9c8 ;; \
      aarch64) arch=arm64; sha=248d179c4d42c238a05ab8508b5de2c9ee32782290532274e8056393e46d1e90 ;; \
      *) exit 1 ;; \
    esac; \
    curl --retry 3 -fsSL "https://github.com/anomalyco/blood/releases/download/v${BLOOD_VERSION}/blood-${BLOOD_VERSION}-linux-${arch}.tar.gz" -o blood.tar.gz; \
    echo "$sha  blood.tar.gz" | sha256sum -c -; tar xzf blood.tar.gz
WORKDIR /src
COPY native/ ./
RUN blood check && blood lint && make test

FROM ubuntu:24.04
RUN apt-get update && apt-get install -y --no-install-recommends ca-certificates curl libcpp-httplib0.14t64 libxml2 libcurl4t64 libicu74 libmariadb3 tzdata && rm -rf /var/lib/apt/lists/*
ENV POCKETBASE_URL=https://pb.dvcklab.work TRUST_PROXY=1
WORKDIR /app
COPY --from=build /src/server /src/librevo.so ./
COPY --from=build /src/app/libtracker_io.so ./app/
RUN mkdir -p logs/rollups reports && chown -R 1001:1001 logs reports
USER 1001:1001
EXPOSE 3001
ENTRYPOINT ["/app/server"]
