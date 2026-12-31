# Builds the lab's native programs. Statically linked, no dependencies beyond
# libc (and, on Windows, the system DLLs).
#
#   make            everything that can be built with the compilers installed
#   make test       check the Noise handshake, then the server, an agent and `lab` together
#   make clean
#
# Outputs:
#   ../bin/reflector                  the commander's reflector, for this machine
#   ../bin/lab-server                 the lab server (built by server/Makefile)
#   ../agents/linux-<arch>/lab-agent          the device agent, one per CPU architecture
#   ../agents/windows-x86_64/lab-agent.exe    the device agent for Windows
#   ../agents/android-aarch64/lab-agent       the device agent for Android
#
# The agent is cross-compiled for architectures other than this machine's, which
# needs the matching compiler, e.g. `sudo apt install gcc-x86-64-linux-gnu`.
# The Windows agent needs MinGW: `sudo apt install gcc-mingw-w64-x86-64`.
# The Android agent is the Linux one linked against musl instead of glibc, so
# it needs nothing from the phone's C library: `sudo apt install musl-tools`.
# musl-gcc only builds for this machine's architecture. The app that carries
# the agent is built separately, by android/build.sh.

ARCHES  := aarch64 x86_64
NATIVE  := $(shell uname -m)
CFLAGS  ?= -O2 -Wall -Wextra -std=c11 -D_GNU_SOURCE
LDFLAGS := -static

COMMON     := proto.h reflect.h net.h reflect.c

# The agent's encrypted connection to the lab server: the Noise handshake and
# the client's side of the framing. Monocypher is the one outside dependency,
# vendored as a single file.
CHAN_SRC   := chan.c noise.c monocypher/monocypher.c
CHAN_HDRS  := chan.h noise.h net.h monocypher/monocypher.h

AGENT_ANY  := agent/main.c agent/probe.c agent/util.c agent/connect.c agent/stream.c reflect.c $(CHAN_SRC)
AGENT_HDRS := agent/agent.h proto.h reflect.h $(CHAN_HDRS)
AGENT_SRC  := $(AGENT_ANY) $(wildcard agent/linux/*.c)
AGENT_DEPS := $(AGENT_SRC) $(AGENT_HDRS)
AGENTS     := $(foreach a,$(ARCHES),../agents/linux-$(a)/lab-agent)

WIN_CC     := x86_64-w64-mingw32-gcc
WIN_SRC    := $(AGENT_ANY) $(wildcard agent/windows/*.c)
WIN_DEPS   := $(WIN_SRC) $(AGENT_HDRS) agent/windows/win.h
WIN_LIBS   := -lws2_32 -lbcrypt -lntdll
WIN_AGENT  := ../agents/windows-x86_64/lab-agent.exe

ANDROID_CC    := musl-gcc
ANDROID_AGENT := ../agents/android-$(NATIVE)/lab-agent

# The compiler for one architecture: $(CC) for this machine, a cross gcc otherwise.
cc_for = $(if $(filter $(1),$(NATIVE)),$(CC),$(1)-linux-gnu-gcc)

all: ../bin/reflector server $(AGENTS) $(WIN_AGENT) $(ANDROID_AGENT)

server:
	$(MAKE) -C server

../build/noise_test: test/noise_test.c noise.c noise.h monocypher/monocypher.c
	@mkdir -p $(@D)
	$(CC) $(CFLAGS) -fsanitize=address,undefined -o $@ test/noise_test.c noise.c monocypher/monocypher.c

# An agent from the future, for testing what the server makes of one.
../build/lab-agent-next: $(AGENT_DEPS)
	@mkdir -p $(@D)
	$(CC) $(CFLAGS) $(LDFLAGS) -DLAB_PROTOCOL=99 -o $@ $(AGENT_SRC)

# And one from before the newest protocol.
../build/lab-agent-prev: $(AGENT_DEPS)
	@mkdir -p $(@D)
	$(CC) $(CFLAGS) $(LDFLAGS) -DLAB_PROTOCOL=1 -o $@ $(AGENT_SRC)

test: all ../build/noise_test ../build/lab-agent-next ../build/lab-agent-prev
	$(MAKE) -C server debug
	../build/noise_test
	test/e2e.sh

../bin/reflector: reflector.c $(COMMON)
	$(CC) $(CFLAGS) $(LDFLAGS) -o $@ reflector.c reflect.c

# A missing cross compiler skips that architecture instead of failing the build.
../agents/linux-%/lab-agent: $(AGENT_DEPS)
	@cc="$(call cc_for,$*)"; \
	if ! command -v $$cc >/dev/null 2>&1; then \
		echo "skipping linux-$*: $$cc not found (sudo apt install gcc-$(subst _,-,$*)-linux-gnu)"; \
	else \
		mkdir -p $(@D) && \
		echo "$$cc $(CFLAGS) $(LDFLAGS) -o $@ $(AGENT_SRC)" && \
		$$cc $(CFLAGS) $(LDFLAGS) -o $@ $(AGENT_SRC); \
	fi

$(WIN_AGENT): $(WIN_DEPS)
	@if ! command -v $(WIN_CC) >/dev/null 2>&1; then \
		echo "skipping windows-x86_64: $(WIN_CC) not found (sudo apt install gcc-mingw-w64-x86-64)"; \
	else \
		mkdir -p $(@D) && \
		echo "$(WIN_CC) $(CFLAGS) $(LDFLAGS) -o $@ $(WIN_SRC) $(WIN_LIBS)" && \
		$(WIN_CC) $(CFLAGS) $(LDFLAGS) -o $@ $(WIN_SRC) $(WIN_LIBS); \
	fi

$(ANDROID_AGENT): $(AGENT_DEPS)
	@if ! command -v $(ANDROID_CC) >/dev/null 2>&1; then \
		echo "skipping android-$(NATIVE): $(ANDROID_CC) not found (sudo apt install musl-tools)"; \
	else \
		mkdir -p $(@D) && \
		echo "$(ANDROID_CC) $(CFLAGS) $(LDFLAGS) -o $@ $(AGENT_SRC)" && \
		$(ANDROID_CC) $(CFLAGS) $(LDFLAGS) -o $@ $(AGENT_SRC); \
	fi

clean:
	rm -f ../bin/reflector ../build/noise_test $(AGENTS) $(WIN_AGENT) $(ANDROID_AGENT)
	$(MAKE) -C server clean

.PHONY: all server test clean
