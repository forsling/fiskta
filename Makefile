# fiskta Makefile — alternative to zig build for those who prefer make.
# Cross-compilation is not supported; use `zig build release` for that.
#
# Targets:
#   make              Build optimized binary
#   make debug        Build debug binary (-O0 -g)
#   make wrapper      Build library wrapper binary
#   make api-runner   Build API contract runner
#   make fuzz-semantics Run semantic differential/oracle fuzzer
#   make fuzz-api     Run API contract fuzzer
#   make release      Build stripped binary + static library + headers in dist/
#   make test         Run test suite
#   make fuzz         Run fuzzer (100 cases)
#   make clean        Remove build artifacts
#
# Variables:
#   CC=gcc            Override compiler (default: cc)
#   PREFIX=/usr/local Install prefix for headers/libs

CC       ?= cc
PREFIX   ?= /usr/local
VERSION  := $(shell git describe --tags --always --dirty 2>/dev/null || echo dev)
VERSION  := $(patsubst v%,%,$(VERSION))

SRCS_LIB := src/parse.c src/fiskta.c src/engine.c src/fileio.c \
             src/search_literal.c src/regex_vm.c src/regex_prog.c src/util.c \
             src/location.c
SRCS_CLI := src/main.c $(SRCS_LIB)
OBJS_LIB := $(SRCS_LIB:.c=.o)
HEADERS  := src/fiskta.h src/fiskta_types.h src/regex_vm.h src/regex_prog.h src/fileio.h

CFLAGS_COMMON := -std=c11 -Wall -Werror -Wextra -Wconversion -Wshadow \
                 -Wcast-qual -Wpointer-arith -Wbad-function-cast -Wundef \
                 -pedantic -Wcast-align -Wmissing-declarations -Wwrite-strings \
                 -Wstrict-aliasing=2 -D_POSIX_C_SOURCE=199309L \
                 -DFISKTA_VERSION=\"$(VERSION)\"

CFLAGS_OPT   := $(CFLAGS_COMMON) -O3
CFLAGS_DEBUG := $(CFLAGS_COMMON) -O0 -g -DDEBUG
CFLAGS_REL   := $(CFLAGS_COMMON) -O3 -ffunction-sections -fdata-sections \
                -fomit-frame-pointer \
                -fno-unwind-tables -fno-asynchronous-unwind-tables

# Detect OS for platform-specific flags
UNAME_S := $(shell uname -s)
ifeq ($(UNAME_S),Darwin)
    LDFLAGS_REL := -Wl,-dead_strip
    LIB_SHARED  := libfiskta.dylib
else
    LDFLAGS_REL := -Wl,--gc-sections
    LIB_SHARED  := libfiskta.so
endif

.PHONY: all debug wrapper api-runner release test test-location test-regex-vm fuzz fuzz-semantics fuzz-api clean

all: fiskta

fiskta: $(SRCS_CLI)
	$(CC) $(CFLAGS_OPT) $^ -o $@

debug: CFLAGS_OPT := $(CFLAGS_DEBUG)
debug: fiskta

wrapper: fiskta_library_wrapper

fiskta_library_wrapper: tools/fiskta_library_wrapper.c $(SRCS_LIB)
	$(CC) $(CFLAGS_OPT) -Isrc $^ -o $@

api-runner: fiskta_api_contract_runner

fiskta_api_contract_runner: tools/fiskta_api_contract_runner.c $(SRCS_LIB)
	$(CC) $(CFLAGS_OPT) -Isrc $^ -o $@

# Release: stripped binary + static library + headers in dist/
release: dist/bin/fiskta dist/lib/libfiskta.a dist/include/fiskta.h
	@echo ""
	@echo "Release artifacts in dist/:"
	@ls -lh dist/bin/fiskta dist/lib/libfiskta.a
	@echo ""
	@SIZE=$$(stat -c%s dist/bin/fiskta 2>/dev/null || stat -f%z dist/bin/fiskta 2>/dev/null); \
	 if [ "$$SIZE" -gt 153600 ]; then \
	     echo "WARNING: binary is $$(( SIZE / 1024 ))K (target: <150K)"; \
	 else \
	     echo "Binary size: $$(( SIZE / 1024 ))K (OK)"; \
	 fi

dist/bin/fiskta: $(SRCS_CLI) | dist/bin
	$(CC) $(CFLAGS_REL) $(LDFLAGS_REL) -s $^ -o $@

dist/lib/libfiskta.a: $(OBJS_LIB) | dist/lib
	$(AR) rcs $@ $^
	@rm -f $(OBJS_LIB)

# Compile object files for static library
%.o: %.c
	$(CC) $(CFLAGS_REL) -fPIC -c $< -o $@

dist/include/fiskta.h: $(HEADERS) | dist/include
	cp $(HEADERS) dist/include/

dist/bin dist/lib dist/include:
	mkdir -p $@

test_location: tools/test_location.c $(SRCS_LIB)
	$(CC) $(CFLAGS_OPT) -Isrc $^ -o $@

test_regex_vm: tools/test_regex_vm.c $(SRCS_LIB)
	$(CC) $(CFLAGS_OPT) -Isrc $^ -o $@

# Heap-free requirements/build check. Needs GNU ld's --wrap, so Linux only.
test_no_malloc: tools/test_no_malloc.c $(SRCS_LIB)
	$(CC) $(CFLAGS_OPT) -Isrc $^ -Wl,--wrap=malloc,--wrap=calloc,--wrap=realloc -o $@

ifeq ($(UNAME_S),Linux)
TEST_NO_MALLOC := test_no_malloc
endif

test: fiskta test_location test_regex_vm $(TEST_NO_MALLOC)
	@echo "== Location Tests =="
	./test_location --quiet
	@echo ""
	@echo "== Regex VM Tests =="
	./test_regex_vm --quiet
	@echo ""
ifeq ($(UNAME_S),Linux)
	@echo "== No-malloc Tests =="
	./test_no_malloc --quiet
	@echo ""
endif
	@echo "== CLI/Integration Tests =="
	python3 tools/test.py --exe ./fiskta --quiet

fuzz: fiskta
	python3 tools/fuzz.py --fiskta-path ./fiskta --cases 100

fuzz-semantics: fiskta fiskta_library_wrapper
	python3 tools/fuzz_semantics.py --fiskta-path ./fiskta --wrapper-path ./fiskta_library_wrapper --cases 100

fuzz-api: fiskta_api_contract_runner
	python3 tools/fuzz_api_contract.py --runner-path ./fiskta_api_contract_runner --cases 100

clean:
	rm -f fiskta fiskta_library_wrapper fiskta_api_contract_runner test_location test_regex_vm test_no_malloc $(OBJS_LIB)
	rm -rf dist/
