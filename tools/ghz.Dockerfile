# ghz for the computer's own processor. The published image is x86-64 only.
FROM golang:1.26 AS build
RUN CGO_ENABLED=0 go install github.com/bojand/ghz/cmd/ghz@v0.121.0

FROM scratch
COPY --from=build /go/bin/ghz /ghz
ENTRYPOINT ["/ghz"]
