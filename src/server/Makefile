# The lab server. Linux only (epoll), linked against SQLite.
#
#   make          ../../bin/lab-server
#   make debug    build/lab-server, with the address sanitizer
#   make test     build and run test/*.c
#
# SQLite comes from the system if its headers are installed
# (`sudo apt install libsqlite3-dev`), otherwise from the amalgamation in
# ../../builds/sqlite (sqlite3.c and sqlite3.h from sqlite.org/download.html).

CFLAGS = -g -O2 -Wall -Werror
ASAN   = -fsanitize=address

SHARED  := ../noise.c ../monocypher/monocypher.c
HEADERS := $(wildcard *.h) ../noise.h ../monocypher/monocypher.h

# main.c has the program's main(), tests bring their own
LIB_SRC := $(filter-out main.c,$(wildcard *.c)) $(SHARED)

TEST_SRC := $(wildcard test/*.c)
TEST_BIN := $(patsubst test/%.c,build/test/%,$(TEST_SRC))

SQLITE_DIR := ../../builds/sqlite

ifneq ($(wildcard /usr/include/sqlite3.h),)
SQLITE_LIB := -lsqlite3
else
SQLITE_INC := -I$(SQLITE_DIR)
SQLITE_LIB := build/sqlite3.o -lm
SQLITE_DEP := build/sqlite3.o
endif

main: ../../bin/lab-server

debug: build/lab-server

tags: $(LIB_SRC) $(TEST_SRC) main.c *.h
	ctags -R

../../bin/lab-server: main.c $(LIB_SRC) $(HEADERS) $(SQLITE_DEP)
	gcc $(CFLAGS) $(SQLITE_INC) $(LIB_SRC) main.c $(SQLITE_LIB) -o $@

build/lab-server: main.c $(LIB_SRC) $(HEADERS) $(SQLITE_DEP)
	@mkdir -p $(@D)
	gcc $(CFLAGS) $(ASAN) $(SQLITE_INC) $(LIB_SRC) main.c $(SQLITE_LIB) -o $@

# slow to compile and never changes, so built once and without the sanitizer
build/sqlite3.o: $(SQLITE_DIR)/sqlite3.c
	@mkdir -p $(@D)
	gcc -O1 -DSQLITE_OMIT_LOAD_EXTENSION -DSQLITE_THREADSAFE=0 -c $< -o $@

$(SQLITE_DIR)/sqlite3.c:
	@echo "no SQLite: install libsqlite3-dev, or put sqlite3.c and sqlite3.h in $(SQLITE_DIR)"; exit 1

build/test/%: test/%.c $(LIB_SRC) $(HEADERS) $(wildcard test/*.h) $(SQLITE_DEP)
	@mkdir -p $(@D)
	gcc $(CFLAGS) $(ASAN) $(SQLITE_INC) $(LIB_SRC) $< $(SQLITE_LIB) -o $@

# run every test, even after a failure, and fail if any did
test: $(TEST_BIN)
	@failed=0; \
	for t in $(TEST_BIN); do \
		echo "== $$t"; \
		./$$t || { echo "FAILED: $$t"; failed=1; }; \
	done; \
	exit $$failed

clean:
	rm -rf build ../../bin/lab-server

.PHONY: main debug test clean
