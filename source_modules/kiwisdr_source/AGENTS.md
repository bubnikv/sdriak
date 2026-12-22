# KiwiSDR Source Notes

## Receiver list and map

KiwiSDR receivers are picked in the core remote-receiver browser
(`core/src/gui/remote/`, plan `doc/todo/remote-receiver-browser.md`), which
lists every networked source's receivers. The menu's **Browse...** opens it
filtered to KiwiSDR; `websdr_view` holds a view of its own with "Add".

The base map is drawn locally by `geomap` from the resources file
`cty/map.json`; no tiles are downloaded. The web is used only for the
directory documents.

The pieces, and what to update together:

- `core/src/gui/remote/providers.cpp` — `parseKiwiSDRDirectory` and the
  KiwiSDR provider (one request per refresh).
- `core/src/gui/remote/directory.{h,cpp}` — the shared fetch thread and
  the cache, `<root>/remote_cache/kiwisdr.com.json` (parsed entries, fetch
  time, ETag/Last-Modified). Refetched when older than 15 min or on
  Refresh; a failure keeps the cached list.
- `core/src/gui/remote/browser.{h,cpp}` — map and list views, filters,
  Test/Connect/Favourite.
- `src/kiwisdr_probe.cpp` — this module's Test: `probeKiwiSDR`.
- `src/main.cpp` — registers the `RemoteHandler` with HTTP and HTTPS support
  and `connectRemote`, which goes
  through `commitServer` and starts playing.
- `core/tests/remote_directory_tests.cpp` — parser tests; `--files` parses
  saved real documents.

## Endpoint

```text
GET http://rx.linkfanel.net/kiwisdr_com.js
```

A mirror of kiwisdr.com/public; it serves no TLS. The response is
JavaScript:

```js
var kiwisdr_com = [
  { ... },
  { ... },
]
;
```

`cleanKiwiJs` extracts the array by literal-token search: the prefix
`var kiwisdr_com =`, the **last** `},\n]\n;` (LF only), and appends `}]`.
This is brittle by design; a changed trailing format fails the fetch and
the cached list stays. The body is capped at 4 MiB. On 2026-11-25 it
parsed to 838 online receivers.

## Per-entry fields

`parseKiwiEntry` drops an entry without `gps`, `name`, `url`, `loc`, `snr`,
`users`, `users_max` or `offline`, or with `offline != "no"`, or with a
URL that is not http(s). E-mail fields are never read.

| Field | Use |
|-------|-----|
| `gps` | `"(lat, lon)"`, parsed with `std::locale::classic()` |
| `name`, `loc` | name and location |
| `url` | target; `https` keeps the session on TLS |
| `bands` | `"lo-hi"` Hz, the served range; a malformed value leaves no range |
| `snr` | first value as `snrDb` |
| `users`, `users_max` | occupancy; `users >= users_max` with `users_max > 0` is full |
| `ext_api` | flag `ext-api` when > 0 (the "KiwiSDR: EXT API only" filter) |
| `antenna`, `sdr_hw`, `sw_version` | panel rows |

Entries are sorted by SNR ascending, so the best stations paint on top.
Receiverbook also lists KiwiSDRs; they merge with these by host:port, this
provider's entry winning.

## The KiwiSDR proxy

The author of KiwiSDR does not permit this application on his proxy
servers (`*.proxy.kiwisdr.com`, `*.proxy2.kiwisdr.com`); the browser page
of a proxied receiver is fine. `KiwiSDRClient::isBlockedHost` covers
`kiwisdr.com` and every name below it. The client checks the host before
the `/VER` request, before each redirect of it, and before each SND and
W/F connection and its redirects, so Play, Test, recent receivers, typed
addresses and `websdr_view` are all covered. A blocked session ends as a
refusal without any request to the host.

The CMake option `OPT_KIWISDR_ALLOW_PROXY` (default `OFF`) defines
`SDRIAK_KIWISDR_ALLOW_PROXY`, which compiles the block out. Enable it only
with the author's permission.

## The owner's limit on apps

`ext_api` is the most app connections a Kiwi admits at a time, 0 for none.
Over the limit the Kiwi goes silent instead of refusing. `KiwiSDRClient`
takes 3 s without a message as a refusal and never opens the web page's
`/kiwi/` path, which is exempt. W/F and SND count as two connections: when
SND gets no answer next to a working W/F, the client closes W/F and opens SND
once more, and the waterfall comes from the local FFT. Background in
`doc/research/kiwisdr-streams.md`, section 1.

## Before connecting: `/status`

After `/VER` the client reads `/status` once (3 s at most) and stays away when
the receiver is offline, full (`users` less `preempt` reaches `users_max`) or
closed to apps (`ext_api=0`), or answers 403. With `ext_api=1` it opens SND only. A missing or
unreadable page is no obstacle: some Kiwi-compatible servers have none. Hosts
on the local network are not asked, because a Kiwi exempts them from both
limits. A receiver at home that is reached by its public name is treated as
public.

## Load on the receiver

The server waterfall defaults to 5 frames/s
(`KiwiWaterfallClient::kDefaultSpeed`), about 5 kB/s; a saved choice is kept.
The IQ window is 10/12 of the rate, ±5 kHz at 12 kS/s: beyond that the
receiver's decimation filter rolls off.

## Test (probe)

`probeKiwiSDR` connects `KiwiSDRClient` using the selected scheme and `host:port`, tunes IQ to the
middle of the served range (14.074 MHz without one), waits up to 5 s for
the first SND samples, and closes. It reports the refusal reason
(`too_busy`, `badp`, ...), the time to first samples, the IQ rate and the
served range. The core registry runs one probe at a time and cancels it
when the module unregisters.
