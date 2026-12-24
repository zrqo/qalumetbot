# qalumetbot

A standalone C17 Telegram bot and command-line toolset for fetching live aviation weather (METAR and TAF) for an airport and up to 10 nearby reporting stations within 200 NM.

## Features

- `/near XXXX` — returns the latest METAR and TAF for the requested 4-character ICAO (or 3-character FAA/local code such as `X04` or `NQA`), plus up to 10 nearest reporting stations within 200 NM with distance and compass bearing.
- `/start` or `/help` — prints usage instructions.
- Non-command messages (e.g. bare `FACT`) are ignored.
- Global in-memory METAR CSV and TAF XML cache refreshed from NOAA Aviation Weather Center (`ETag` / `If-None-Match`, ~60s interval), giving sub-millisecond lookups and ~0.2s end-to-end Telegram responses, with automatic fallback to NOAA's JSON API if the cache is unavailable.
- Outbound HTTPS long-polling (`getUpdates`) only — no inbound ports, TLS server certificates, or nginx integration required.

## FreeBSD Dependencies

On both the build host and the target runtime system/jail:

```sh
pkg install -y curl
```

FreeBSD base supplies `cc` (C17), `make`, `zlib` (`-lz`), `libm` (`-lm`), and the system TLS root trust store (`/etc/ssl/certs/`).

If deploying into a minimal FreeBSD jail, verify outbound HTTPS works inside the jail:

```sh
ls /etc/ssl/certs | head
curl -I https://api.telegram.org
```

If `/etc/ssl/certs` is empty in a new jail, populate it with `certctl rehash`.

## Building

```sh
make clean
make
```

This builds:
- `station_import` — imports NOAA AWC station JSON into `AWCSTN1` binary format (`stations.bin`).
- `station_enrich` — enriches NOAA stations with OurAirports metadata and adds non-NOAA 3/4-character airfields and `local_code` aliases (`AWCSTN2`, `stations.enriched.bin`).
- `station_lookup` — CLI lookup tool for testing station catalogues.
- `weather_near` — CLI tool to test nearby METAR/TAF lookups (`./weather_near FACT`).
- `weather_fetch_module/weather_test` — standalone NOAA JSON API test harness.
- `qalumetbot` — Telegram bot daemon.

## Generating the Station Catalogue

Create a `data/` directory and download the upstream NOAA station cache and OurAirports CSV:

```sh
mkdir -p data
curl -fLo data/stations.cache.json.gz \
  "https://aviationweather.gov/data/cache/stations.cache.json.gz"
curl -fLo data/airports.csv \
  "https://davidmegginson.github.io/ourairports-data/airports.csv"
```

Build the binary catalogues:

```sh
gzcat data/stations.cache.json.gz | ./station_import data/stations.bin
./station_enrich data/stations.bin data/airports.csv data/stations.enriched.bin
```

Verify locally with the CLI:

```sh
./station_lookup data/stations.enriched.bin EGLL
./weather_near FACT
```

## Installing as a FreeBSD Service (Host or Jail)

Create a Telegram bot via `@BotFather` and keep its API token handy.

### 1. Create the unprivileged service user and directories

Run as `root` on the target FreeBSD system (or inside the jail):

```sh
pw useradd qalumet -d /nonexistent -s /usr/sbin/nologin -c "qalumet Telegram bot"
install -d -o root -g qalumet -m 0750 /usr/local/etc/telegrambot/qalumet
```

> **Note for other users:** `qalumet` / `qalumetbot` is the example FreeBSD service/user name used here. Register your own bot username with `@BotFather` and place your own token in `bot.token` — `qalumetbot` fetches its active `@username` automatically at startup via `getMe`. You can also override the Unix user and file paths via `sysrc` without editing any source files.

### 2. Install the bot token

Write the raw BotFather token (single line) to `/usr/local/etc/telegrambot/qalumet/bot.token` and restrict permissions so only `qalumet` can read it:

```sh
install -o qalumet -g qalumet -m 0600 /dev/null /usr/local/etc/telegrambot/qalumet/bot.token
# paste your BotFather token into /usr/local/etc/telegrambot/qalumet/bot.token
```

### 3. Install the binary, catalogue, and `rc.d` script

If running on a single FreeBSD host:

```sh
install -o root -g wheel -m 0755 qalumetbot /usr/local/bin/qalumetbot
install -o root -g qalumet -m 0640 data/stations.enriched.bin /usr/local/etc/telegrambot/qalumet/stations.enriched.bin
install -o root -g wheel -m 0555 freebsd/qalumetbot.rc /usr/local/etc/rc.d/qalumetbot
```

If building on a host and deploying into a jail (for example, `bot_jail` mounted at `/usr/local/jails/bot_jail`):

```sh
sudo install -o root -g wheel -m 0755 qalumetbot \
  /usr/local/jails/bot_jail/usr/local/bin/qalumetbot

sudo install -o root -g wheel -m 0555 freebsd/qalumetbot.rc \
  /usr/local/jails/bot_jail/usr/local/etc/rc.d/qalumetbot

sudo install -o root -g wheel -m 0640 data/stations.enriched.bin \
  /usr/local/jails/bot_jail/usr/local/etc/telegrambot/qalumet/stations.enriched.bin.new

sudo jexec bot_jail sh -c '
  chown root:qalumet /usr/local/etc/telegrambot/qalumet/stations.enriched.bin.new &&
  mv /usr/local/etc/telegrambot/qalumet/stations.enriched.bin.new \
     /usr/local/etc/telegrambot/qalumet/stations.enriched.bin
'
```

### 4. Enable and start the service

Inside the target host/jail (as `root`):

```sh
sysrc qalumetbot_enable="YES"
service qalumetbot start
service qalumetbot status
```

Optional `rc.conf` overrides (all settable via `sysrc`):
- `qalumetbot_user` (default: `qalumet`)
- `qalumetbot_catalogue` (default: `/usr/local/etc/telegrambot/qalumet/stations.enriched.bin`)
- `qalumetbot_token_file` (default: `/usr/local/etc/telegrambot/qalumet/bot.token`)
- `qalumetbot_flags` (for example `-p 30` for poll timeout `1..50`)

## Logs and Operations

`daemon(8)` forwards stdout/stderr to syslog with tag `qalumetbot` (`-S -T qalumetbot`), logged in `/var/log/daemon.log` and `/var/log/messages`:

```sh
tail -n 30 /var/log/daemon.log
service qalumetbot restart
service qalumetbot stop
```

## Updating an Existing Binary

```sh
make clean && make
sudo jexec bot_jail service qalumetbot stop
sudo install -o root -g wheel -m 0755 qalumetbot \
  /usr/local/jails/bot_jail/usr/local/bin/qalumetbot
sudo jexec bot_jail service qalumetbot start
```

## Interactive Testing Without Installing

You can test `qalumetbot` directly from the build directory using an environment variable (note: stop any running service instance first, as Telegram only allows one active `getUpdates` poller per token):

```sh
QALUMET_BOT_TOKEN="YOUR_TOKEN" ./qalumetbot -c data/stations.enriched.bin
```

## License

BSD 2-Clause. See `LICENSE`.
