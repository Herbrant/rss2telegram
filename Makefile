CC       ?= cc
CFLAGS   ?= -O2 -g
PKG_CONFIG ?= pkg-config
PG_CONFIG  ?= pg_config

# Pinned, because the output of formatters changes between versions.
CLANG_FORMAT ?= pipx run clang-format==23.1.8
RUFF         ?= pipx run ruff==0.17.8

WARNINGS := -Wall -Wextra -Wpedantic -Wshadow -Wstrict-prototypes -Wformat=2
HARDEN   := -fstack-protector-strong -fPIE
SANITIZE := -fsanitize=address,undefined -fno-omit-frame-pointer

# libpq is often missing from the pkg-config path (Homebrew), so fall back to
# pg_config, and to each library's own script.
CURL_CFLAGS := $(shell $(PKG_CONFIG) --cflags libcurl 2>/dev/null || curl-config --cflags)
CURL_LIBS   := $(shell $(PKG_CONFIG) --libs libcurl 2>/dev/null || curl-config --libs)
XML_CFLAGS  := $(shell $(PKG_CONFIG) --cflags libxml-2.0 2>/dev/null || xml2-config --cflags)
XML_LIBS    := $(shell $(PKG_CONFIG) --libs libxml-2.0 2>/dev/null || xml2-config --libs)
PQ_CFLAGS   := $(shell $(PKG_CONFIG) --cflags libpq 2>/dev/null || echo "-I`$(PG_CONFIG) --includedir`")
PQ_LIBS     := $(shell $(PKG_CONFIG) --libs libpq 2>/dev/null || echo "-L`$(PG_CONFIG) --libdir` -lpq")
# Only for the importer.
SQLITE_CFLAGS := $(shell $(PKG_CONFIG) --cflags sqlite3 2>/dev/null)
SQLITE_LIBS   := $(shell $(PKG_CONFIG) --libs sqlite3 2>/dev/null || echo -lsqlite3)

ALL_CFLAGS := -std=c17 -D_DEFAULT_SOURCE -D_DARWIN_C_SOURCE -Isrc $(WARNINGS) $(HARDEN) \
              $(CURL_CFLAGS) $(XML_CFLAGS) $(PQ_CFLAGS)
LIBS       := $(CURL_LIBS) $(XML_LIBS) $(PQ_LIBS)

SRC      := $(wildcard src/*.c)
HDR      := $(wildcard src/*.h)
OBJ      := $(SRC:src/%.c=build/%.o)
UNIT_SRC := tests/test_unit.c src/feed.c src/text.c src/util.c src/config.c
# The importer shares the bot's modules, except the ones that publish.
IMPORT_SRC := tools/import_rsstt.c $(filter-out src/main.c src/telegram.c,$(SRC))
C_FILES  := $(SRC) $(HDR) $(wildcard tests/*.c tools/*.c)

.PHONY: all test integration format format-check clean

all: build/rss2telegram build/import-rsstt

build/rss2telegram: $(OBJ)
	$(CC) $(CFLAGS) $(LDFLAGS) -o $@ $(OBJ) $(LIBS)

build/import-rsstt: $(IMPORT_SRC) $(HDR) Makefile | build
	$(CC) $(CPPFLAGS) $(ALL_CFLAGS) $(SQLITE_CFLAGS) $(CFLAGS) $(LDFLAGS) -o $@ $(IMPORT_SRC) $(LIBS) $(SQLITE_LIBS)

build/%.o: src/%.c $(HDR) Makefile | build
	$(CC) $(CPPFLAGS) $(ALL_CFLAGS) $(CFLAGS) -c -o $@ $<

build/test_unit: $(UNIT_SRC) $(HDR) Makefile | build
	$(CC) $(ALL_CFLAGS) -O1 -g $(SANITIZE) -o $@ $(UNIT_SRC) $(LIBS)

build/rss2telegram-asan: $(SRC) $(HDR) Makefile | build
	$(CC) $(ALL_CFLAGS) -O1 -g $(SANITIZE) -o $@ $(SRC) $(LIBS)

build/import-rsstt-asan: $(IMPORT_SRC) $(HDR) Makefile | build
	$(CC) $(ALL_CFLAGS) $(SQLITE_CFLAGS) -O1 -g $(SANITIZE) -o $@ $(IMPORT_SRC) $(LIBS) $(SQLITE_LIBS)

build:
	mkdir -p build

# Parser, text and configuration tests.
test: build/test_unit
	./build/test_unit

# The real programs against a temporary PostgreSQL and a fake Telegram.
integration: build/rss2telegram-asan build/import-rsstt-asan
	python3 tests/integration.py ./build/rss2telegram-asan "`$(PG_CONFIG) --bindir`" ./build/import-rsstt-asan

# Rewrites the C and Python sources in the project style.
format:
	$(CLANG_FORMAT) -i $(C_FILES)
	$(RUFF) format tests

# Fails if "make format" would change anything.
format-check:
	$(CLANG_FORMAT) --dry-run -Werror $(C_FILES)
	$(RUFF) format --diff tests

clean:
	rm -rf build
