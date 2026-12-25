FROM alpine:3.25 AS build
RUN apk add --no-cache build-base pkgconf curl-dev libxml2-dev libpq-dev
WORKDIR /app
COPY Makefile ./
COPY src src
RUN make CFLAGS="-O2 -D_FORTIFY_SOURCE=2" LDFLAGS="-pie -Wl,-z,relro,-z,now -s"

FROM alpine:3.25
RUN apk add --no-cache ca-certificates-bundle libcurl libxml2 libpq
COPY --from=build /app/build/rss2telegram /usr/local/bin/rss2telegram
USER nobody
ENTRYPOINT ["rss2telegram"]
