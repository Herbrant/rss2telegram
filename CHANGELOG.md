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
