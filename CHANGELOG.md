# Changelog

Notable changes for people who run the bot. The format follows
[Keep a Changelog](https://keepachangelog.com/en/1.1.0/), and versions follow
[Semantic Versioning](https://semver.org/).

## [Unreleased]

### Added

- Publish the new items of an RSS 2.0, RSS 1.0 or Atom feed to a Telegram channel,
  group or forum topic.
- Configuration through environment variables, including the message template.
- History in PostgreSQL: an item is never lost, and at worst published twice after a
  crash. A second bot for the same feed and chat stands by and takes over.
- `import-rsstt`, which imports the history of all the subscriptions of
  RSS-to-Telegram-Bot from its SQLite database and prints the settings for each bot.
- Docker images for amd64 and arm64 at `ghcr.io/herbrant/rss2telegram`.

### Fixed

- Credentials in `FEED_URL` no longer end up in published links when the feed uses
  relative links. Items without an ID in such feeds may be published once more.
- A database password with an unescaped `@` or `/` is reported as an invalid
  `DATABASE_URL`, instead of appearing in part in the log.
- Feeds with bytes that are not UTF-8, forbidden characters or a misplaced byte order
  mark are repaired instead of refused.
- Text after a `<` that is not a tag, as in "I <3 you", is no longer lost, nor are
  accented letters written as entities in RSS 0.91 feeds.
- Relative links with spaces or accented letters are no longer dropped. Items without
  an ID in such feeds may be published once more.
- Stopping the bot while it sends a message no longer publishes it again at the next
  start.
- Items that leave a feed after a long quiet period are remembered for the whole
  `RETENTION_DAYS`.
- An item that Telegram refuses as empty no longer blocks the following ones.
- Messages over Telegram's limit get a shorter description instead of losing the
  template.
- The bot, or its standby, recovers within about a minute if the network connection to
  the database is lost without notice.
- `INITIAL_POSTS` counts an item that the feed lists twice.
- `{author}` uses the author of the whole Atom feed when the entry has none.
