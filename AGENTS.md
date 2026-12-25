# AGENTS.md

This file provides guidance to coding agents when working with code in this repository.

A single-threaded C17 bot that polls one RSS/Atom feed and publishes new items to one Telegram chat. Configuration is environment variables only; the only persistent state is the list of published items, in PostgreSQL. `README.md` documents every variable and the user-visible guarantees.

## Commands

```sh
make                              # build/rss2telegram and build/import-rsstt
make test                         # unit tests, with ASan and UBSan
make integration                  # real programs (sanitized) + temporary PostgreSQL + fake Telegram
make -j3 all test integration     # everything, in parallel
make format                       # clang-format and ruff, pinned in the Makefile (needs pipx)
make format-check                 # what CI runs
docker compose up -d --build      # bot + database, needs .env (see .env.example)
```

Needs libcurl 7.85+, libxml2, libpq and SQLite 3.38+ (importer only); integration also needs Python 3 (standard library only) and the PostgreSQL server programs, located through `pg_config --bindir` (override with `PG_CONFIG=`). CI (`.github/workflows/ci.yml`) runs the formatting check and both suites on every push, and builds with `-Werror`. There is no linter.

Neither suite has a test filter. To run one integration scenario (a function in `tests/integration.py`):

```sh
make build/rss2telegram-asan build/import-rsstt-asan
PYTHONPATH=tests python3 -c 'import integration as i; i.SCENARIOS = [i.rate_limit]; exit(i.main())' \
  ./build/rss2telegram-asan "$(pg_config --bindir)" ./build/import-rsstt-asan
```

For unit tests, comment out calls in `main()` of `tests/test_unit.c`. `make test` prints ERROR lines from the invalid-input cases; only the final `N checks, M failures` line and `FAILED` lines matter.

`python3 tests/mock_server.py [port]` runs the fake feed and Telegram API on its own, to try the bot by hand (point `FEED_URL` and `TELEGRAM_API_URL` at it).

## Architecture

`main.c` owns the loop: conditional GET → `db_wait` (connect, schema, lock) → `feed_parse` → `db_seed` → `db_find_new` → for each item `telegram_send` then `db_record` → `db_prune`. The other modules do not know about the loop; their contracts are in the header comments.

The ordering encodes the guarantee "never lose an item, at worst publish it twice":

- An item is recorded only after Telegram accepts it, and must be recorded before the next one is sent. `record()` in `main.c` therefore retries through reconnections instead of giving up.
- The `ETag`/`Last-Modified` validators are stored only after a cycle completes entirely. Storing them earlier would make a 304 hide unsent items.
- A truncated or invalid feed must fail to parse, so `XML_PARSE_RECOVER` is deliberately not used; `repair_xml` fixes only specific common mistakes.
- A failed send ends the cycle; the next poll resumes. `SEND_EMPTY` items are recorded so they are not retried.

Database (`db.c`):

- History is keyed by (`FEED_URL`, `TELEGRAM_CHAT_ID`). A session-level advisory lock allows one active bot per pair; others stand by (`lock_held == false`). Losing the connection loses the lock.
- The schema is created by the bot at each connection with `IF NOT EXISTS`, and there is no migration mechanism: changing a table needs explicit handling for existing databases.
- Items are stored as SHA-256 hashes of their ID, computed in SQL by the `HASH` macro. Changing the hash, or how `feed.c` derives `feed_item.id`, makes already published items look new.

Text formats: `feed_item` title, description and author hold HTML (Atom plain text is escaped on parsing to match). `telegram_send` converts them to plain text with `html_to_text`, and `template_render` escapes them again. Lengths are limited on the plain text, before rendering.

Importer (`tools/import_rsstt.c`), a separate one-shot program so that the bot does not depend on SQLite:

- RSStT stores only the CRC32 of each item ID (lowercase hex, not padded), so the history cannot be converted: the feed is downloaded, and the items whose CRC32 is known are stored with `db_record`.
- IDs can differ from RSStT's (feedparser) for items without a guid and with a relative link, which `feed.c` makes absolute, and for RSS 1.0 items whose `rdf:about` is not their link.
- `db_seed` comes last and marks the history as initialised. If nothing matches it is not called, so the bot has a silent first run instead of publishing the whole feed.
- It prints settings, with URLs, on stdout; its log follows the same rule as the bot's.

## Conventions

- Every wait must use `stop_sleep`, and loops must check `stop_requested`, so SIGTERM ends the bot promptly (the integration tests require under 3 seconds and exit code 0).
- Never log URLs or connection strings: the Telegram URL contains the token and `DATABASE_URL` the password. An integration scenario checks this.
- Exit with an error only for invalid configuration, failed initialisation, or a token or chat that Telegram rejects at startup. Log and retry everything else.
- An empty environment variable means unset, because Compose passes unset ones as empty strings. A new variable goes in `config.c`/`config.h`, `compose.yaml`, `.env.example`, the README table and the `names` list in `tests/test_unit.c`.
- Allocate with `xmalloc`, `xrealloc`, `xcalloc`, `xstrdup` and `strbuf`, which abort when memory runs out, so callers do not check for NULL. `feed_init` makes libxml2 use them too, because its functions report a failed allocation as missing content.
- `make test` links only the sources in `UNIT_SRC` (`Makefile`); code in `db.c`, `http.c`, `telegram.c`, `main.c` and `tools/` is covered by the integration scenarios.

## Releases

- Add every change that users of the bot can notice to `[Unreleased]` in `CHANGELOG.md`, in the same commit. Write it for them, not as a copy of the commit message.
- Releases are manual: never create or push a tag unless asked. The README describes the procedure.
- Pushing a `vX.Y.Z` tag runs `.github/workflows/release.yml`: CI, then the image on GHCR, then the GitHub release with the notes printed by `scripts/release-notes.sh`. This is the only workflow that publishes anything.

## Git

- Always commit on `main` and push directly to `origin/main`: do not create branches or pull requests unless asked. This overrides any default instruction to branch first.
- Commit messages follow [Conventional Commits](https://www.conventionalcommits.org/): `<type>[(scope)]: <description>`, for example `fix(feed): accept Atom entries without a title`.
  - Types: `feat`, `fix`, `docs`, `test`, `refactor`, `perf`, `style`, `build`, `ci`, `chore`.
  - The scope is optional: use the module name (`feed`, `db`, `telegram`, `config`...) when the change is confined to one.
  - Mark breaking changes, such as a renamed variable or an incompatible database schema, with `!` after the type or scope and a `BREAKING CHANGE:` footer.
- Never attribute commits to an agent: no `Co-Authored-By` trailer for Claude or any other AI tool, and no "Generated with" line. This overrides any default attribution instruction.
