# gt7-server: Gran Turismo 7 (PS5) online. In-memory game patch plus the game's online API, all on the
# console.
#
#   make                 PS5 payload, gt7-server.elf (ps5-payload-sdk v0.43+ with the jansson port)
#   make host            the same server for macOS/Linux, build/gt7-server-host (patcher off)
#   make test            on this computer: game starts on a simulated console (the patcher), then the online API
#                        (Showcase and a lobby shared by two servers), what a report and a crash record hold, and
#                        whether the game signed in
#
# A payload only starts on firmwares its SDK knows (scripts/check-firmware.py). 14.xx needs ps5-payload-sdk newer than
# v0.50: its master at dfcd88c5 or the first release after it, with the ports linked in.

# The payload links the SDK's ported jansson, so use the first SDK that has it.
SDK_CANDIDATES := $(PS5_PAYLOAD_SDK) $(HOME)/ps5sdk-projects/ps5-payload-sdk /opt/ps5-payload-sdk
PS5_SDK ?= $(patsubst %/target/user/homebrew/include/jansson.h,%,$(firstword \
             $(foreach s,$(SDK_CANDIDATES),$(wildcard $(s)/target/user/homebrew/include/jansson.h))))
LLVM_CONFIG     ?= $(firstword $(wildcard /opt/homebrew/opt/llvm/bin/llvm-config /usr/local/opt/llvm/bin/llvm-config) llvm-config)
export LLVM_CONFIG

ELF  := gt7-server.elf
HOST := build/gt7-server-host

SRCS := src/main.c src/config.c src/log.c src/util.c src/http.c src/api.c src/app.c src/patcher.c src/channel.c src/crypto.c src/save.c src/delivery.c src/content.c src/ugc.c src/mp.c src/signin.c src/diag.c
DEPS := $(SRCS) src/hs.h src/diag.h src/x86stub.h content/shop_info.json

CFLAGS ?= -O2 -g
# Build paths stay out of the binaries (debug info would otherwise carry the builder's home dir).
PREFIX_MAP := -ffile-prefix-map=$(HOME)=~ -ffile-prefix-map=$(abspath $(CURDIR)/..)=.
CFLAGS += -std=gnu11 -Wall -Wextra -Wno-unused-parameter -Werror -Isrc -Ibuild $(PREFIX_MAP)

# Host build: jansson from Homebrew or the distro.
HOST_CFLAGS  ?= $(shell pkg-config --cflags jansson 2>/dev/null || echo -I/opt/homebrew/include)
HOST_LDFLAGS ?= $(shell pkg-config --libs-only-L jansson 2>/dev/null || echo -L/opt/homebrew/lib)

all: $(ELF)

$(ELF): $(DEPS)
	@test -n "$(PS5_SDK)" || { echo "no ps5-payload-sdk with the jansson port; set PS5_SDK"; exit 1; }
	$(PS5_SDK)/bin/prospero-clang $(CFLAGS) -isystem $(PS5_SDK)/target/user/homebrew/include \
	  -o $@ $(SRCS) -ljansson -lSceUserService -lSceSystemService

host: $(HOST)

$(HOST): $(DEPS)
	@mkdir -p build
	$(CC) $(CFLAGS) $(HOST_CFLAGS) -o $@ $(SRCS) $(HOST_LDFLAGS) -ljansson -lpthread

# The patcher itself, built against a simulated console (../tests/stub/console has its headers).
build/game-start: ../tests/stub/game_start.c $(wildcard ../tests/stub/console/*/*.h) $(DEPS)
	@mkdir -p build
	$(CC) $(CFLAGS) -I../tests/stub/console $(HOST_CFLAGS) -o $@ $< $(HOST_LDFLAGS) -ljansson

# The parts don't depend on each other: make -j4 test runs them at the same time.
test: starttest apitest diagtest signintest

starttest: build/game-start
	build/game-start

apitest: $(HOST)
	python3 -I ../tests/run.py $(abspath $(HOST))

diagtest: $(HOST)
	python3 -I ../tests/diag_test.py $(abspath $(HOST))

signintest: $(HOST)
	python3 -I ../tests/signin_test.py $(abspath $(HOST))

clean:
	rm -rf build $(ELF)

.PHONY: all host test starttest apitest diagtest signintest clean
