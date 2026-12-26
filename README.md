# rss2telegram

A small bot, written in C, that publishes the news of an RSS or Atom feed to a
Telegram channel or group. It is configured with environment variables and keeps
its only state, the list of items already published, in PostgreSQL.

## Quick start

1. Create a bot with [@BotFather](https://t.me/BotFather) and copy its token.
2. Add the bot to your channel as an administrator allowed to post messages, or to
   your group as a member.
3. Configure and start it:

   ```sh
   cp .env.example .env    # then edit .env
   docker compose up -d
   docker compose logs -f bot
   ```

   This uses the latest [released](https://github.com/Herbrant/rss2telegram/releases)
   image. Add `--build` to compile the sources instead. To upgrade later, run
   `docker compose pull && docker compose up -d`.

The first run publishes nothing: the items already in the feed are marked as
published, and only later ones are sent. Set `INITIAL_POSTS` to publish the latest
few straight away.

## Configuration

| Variable | Default | Meaning |
|---|---|---|
| `TELEGRAM_BOT_TOKEN` | required | Token from @BotFather |
| `TELEGRAM_CHAT_ID` | required | `@channelname`, or a numeric ID such as `-1001234567890` |
| `FEED_URL` | required | RSS 2.0, RSS 1.0 or Atom feed |
| `DATABASE_URL` | required | `postgresql://user:password@host/name`. Alternatively set `PGHOST`, `PGUSER`, `PGPASSWORD` and `PGDATABASE`, as `compose.yaml` does |
| `MESSAGE_TEMPLATE` | `<b>{title}</b>\n\n{link}` | See below |
| `POLL_INTERVAL` | `300` | Seconds between checks |
| `INITIAL_POSTS` | `0` | Latest items to publish on the very first run |
| `DESCRIPTION_MAX_LENGTH` | `300` | Characters kept of `{description}` |
| `RETENTION_DAYS` | `90` | How long to remember items that left the feed |
| `DISABLE_PREVIEW` | `false` | Hide the link preview |
| `DISABLE_NOTIFICATION` | `false` | Send silently |
| `TELEGRAM_THREAD_ID` | none | Topic of a forum group |
| `TELEGRAM_API_URL` | `https://api.telegram.org` | For a self-hosted Bot API server |

### Message template

The template uses [Telegram's HTML](https://core.telegram.org/bots/api#html-style),
with `\n` for a line break and these placeholders: `{title}`, `{link}`,
`{description}`, `{author}`, `{date}` (as written in the feed) and `{feed}` (the
feed's title). Values are converted to plain text and escaped. Blank lines left by
empty values are collapsed. Author, date and feed title are cut to 256 characters, and
the description is shortened further if the message would exceed Telegram's limit.

```
MESSAGE_TEMPLATE=<b>{title}</b>\n{description}\n\n<a href="{link}">Read more</a>
```

If Telegram refuses the HTML, the item is sent as plain text with title and link.

## Several feeds or chats

Run one bot per feed and chat. They can share a database, where each pair of
`FEED_URL` and `TELEGRAM_CHAT_ID` has its own history. Changing either one starts a
new history, so it counts as a first run.

A second bot with the same pair stands by and takes over if the first one stops.

## Moving from RSS-to-Telegram-Bot

`import-rsstt`, included in the image, carries over the publishing history of
[RSS-to-Telegram-Bot](https://github.com/Rongronggg9/RSS-to-Telegram-Bot) from its
SQLite database, for all the active subscriptions at once.

1. Stop RSS-to-Telegram-Bot and back up its `config` folder.
2. Prepare `.env` as in the quick start, but do not start the bot yet. Then run the
   import, giving it the whole folder, because recent changes may be in a second file
   next to the database:

   ```sh
   docker compose run --rm -v /path/to/rsstt/config:/old:ro \
     --entrypoint import-rsstt bot /old/db.sqlite3
   ```

3. The import prints the settings of each subscription. Copy each block into the
   `.env` of its own bot and start the bots. Keep `FEED_URL` and the numeric
   `TELEGRAM_CHAT_ID` exactly as printed: anything else, including `@channelname`,
   starts a new history.

The old database holds only short checksums of the items, so the import downloads each
feed to recognise them. This has some consequences:

- Items that the old bot had not seen yet are published when the new one starts.
- Items that have left the feed are not imported. They would be published again only
  if they came back.
- In rare feeds whose items have no ID and a relative link, those items are not
  recognised and may be published again.
- If no item of a feed is recognised, the bot starts as on a first run and publishes
  only later items.
- If a feed cannot be downloaded, the others are still imported and the command ends
  with an error. Run it again before starting the bot of that feed.

The interval, silent messages and disabled link previews are carried over. Telegraph,
media, hashtags, custom titles and the other formatting options have no equivalent;
see [Message template](#message-template).

If the file is not readable by every user, add `--user` with the ID of its owner.

## Behaviour worth knowing

- An item is recorded only after Telegram accepts it, so failures never lose news.
  In exchange, a crash or a lost reply at that exact moment can publish it twice.
- Items go out in reverse feed order (oldest first), 3 seconds apart to respect
  Telegram's limits.
- Unchanged feeds that support `ETag` or `Last-Modified` cost one small request
  and no database access, except for a full download every 12 hours that keeps the
  history up to date.
- The bot exits with an error if the configuration is invalid or Telegram rejects
  the token or the chat. Other failures are logged and retried.
- The advisory lock needs a direct connection or a session-mode pooler, not
  PgBouncer in transaction mode.

## Without Compose

```sh
docker run -d --restart unless-stopped --env-file bot.env ghcr.io/herbrant/rss2telegram:latest
```

`bot.env` needs `DATABASE_URL` pointing at an existing database whose user may create
a schema in it. All the tables live in the `rss2telegram` schema.

Images are published for amd64 and arm64. Besides `latest` there are tags for each
version, such as `1.2.3` and `1.2`; see the [changelog](CHANGELOG.md). To build your
own, run `docker build -t rss2telegram .`.

## Development

Needs a C17 compiler, make, libcurl 7.85+, libxml2, libpq and SQLite 3.38+. The
integration tests also need Python 3 and the PostgreSQL server programs.

```sh
make               # build/rss2telegram and build/import-rsstt
make test          # unit tests with address and undefined-behaviour sanitizers
make integration   # the real programs, a temporary PostgreSQL and a fake Telegram
make format        # format the C and Python sources
make format-check  # only check the formatting
```

Formatting needs [pipx](https://pipx.pypa.io/), which downloads the right version of
the formatters. GitHub Actions runs the tests and the formatting check on every push.

### Releasing

1. In `CHANGELOG.md`, rename `[Unreleased]` to the new version and date, such as
   `## [1.2.3] - 2027-01-31`, and add an empty `[Unreleased]` section above it. Commit
   and push to `main`.
2. Tag that commit:

   ```sh
   git tag -a v1.2.3 -m v1.2.3
   git push origin v1.2.3
   ```

The tag starts the release workflow: it runs the tests, publishes the Docker image and
creates the GitHub release with the notes of that version. Nothing is published if the
changelog has no notes for it or a test fails. `scripts/release-notes.sh 1.2.3` shows
the notes in advance.
