# ZoneGraph developer workflow.
#
#   make build     configure + compile
#   make test      unit + integration tests
#   make soak      concurrency soak test
#   make bench     path-query benchmark (writes docs/benchmarks.md)
#   make fmt       apply clang-format
#   make lint      clang-tidy + clang-format check
#   make run       start the server on :50051
#   make results   full pipeline -> docs/results.txt
#   make clean     remove build directories

BUILD   ?= build
JOBS    ?= $(shell getconf _NPROCESSORS_ONLN 2>/dev/null || echo 4)
PORT    ?= 50051
VEHICLES?= 50

.PHONY: all configure build test soak bench fmt fmt-check lint run results clean

all: build

configure:
	cmake -S . -B $(BUILD) -DCMAKE_BUILD_TYPE=RelWithDebInfo

build: configure
	cmake --build $(BUILD) -j$(JOBS)

test: build
	ctest --test-dir $(BUILD) -LE "soak|bench" --output-on-failure

soak: build
	ctest --test-dir $(BUILD) -L soak --output-on-failure

bench: build
	ctest --test-dir $(BUILD) -L bench --output-on-failure

fmt:
	tools/format.sh

fmt-check:
	tools/format.sh --check

lint: fmt-check
	tools/lint.sh

run: build
	./$(BUILD)/zonegraph_server --port $(PORT) --vehicles $(VEHICLES)

results:
	tools/run_results.sh

clean:
	rm -rf build build-asan build-tsan build-lint
