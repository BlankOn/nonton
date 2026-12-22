# Nonton

Nonton is a YouTube app for kids, built on GNOME Web (Epiphany 51.3). Kids can only
watch YouTube channels, playlists and videos that a grown-up has put on a
whitelist. It is modelled on
[YouTubeWhitelist](https://github.com/degipe/YouTubeWhitelist) for Android.

## How it works

- **Local page at `https://nonton.blankon.id/`.** Navigations to that address
  never reach the network. The browser answers them with a page bundled into
  the binary, using `webkit_web_view_load_alternate_html()`. The page has a real
  `https` origin, which YouTube's embed player requires, and the address bar
  shows the real address.
- **YouTube-like interface.** The page offers:
  - a home grid with chips for each channel
  - channel pages and playlist pages
  - a watch page with an "Up next" list and autoplay
  - local search
  - "not allowed" and "blocked" screens

  It is a single-page app, so Back and Forward stay inside one document.
- **No API key needed.** Video lists come from YouTube's RSS feeds (about the
  latest 15 videos per channel). Single videos and handles are resolved through
  oEmbed and the channel page. Everything is cached in
  `<profile>/nonton-cache.json`, so the page works offline apart from playback.
- **Older videos.** A video that is not in the feed, for example an old upload
  of a whitelisted channel, is checked against the whitelist through oEmbed
  when someone opens it.
- **The gate** (`ephy_nonton_decide_policy()`, called from `src/ephy-window.c`)
  handles navigations like this:

  | Navigation | Result |
  | --- | --- |
  | `youtube.com`, `m.`, `music.`, `youtu.be`, `youtube-nocookie.com` and `youtubekids.com` links | Rewritten to the matching Nonton page |
  | The embed player inside the Nonton page | May only load whitelisted videos |
  | Any other website | Shows the "blocked" page |

  Set the `nonton-web-policy` setting to `open` to allow other websites.
- **Videos play in power-saver mode.** WebKit treats the desktop's "Power
  Saver" profile as low power mode and then refuses to start any video
  without a click. Laptops switch to Power Saver on their own when the
  battery runs low, which left the player black. Nonton's web-process
  extension (`embed/web-process-extension/nonton-power-profile.c`) gives its
  web processes a power profile monitor that never reports power-saver mode.
  The system profile is not changed.
- **Fast video starts.** There is one YouTube player for the whole session.
  It is warmed up about a second after startup, with an allowed video cued,
  and then reused for every video, so opening a video only switches videos
  in it (about a second). Its iframe never moves in the page (that would
  reload it): it lives in a dock laid over the watch page's player slot and
  parked out of sight elsewhere. The gate also allows the player's frames
  itself: Epiphany would otherwise hold them until the ad blocker's filters
  are ready, which took 17 s on a machine where the filter download fails.
- **Pauses when minimized.** When the window is minimized (or GNOME
  otherwise hides it, for example on another workspace), a playing video is
  paused, and resumed when the window comes back. A video the child paused
  stays paused. The page notices through the page's own visibility (at
  once) and the window's "suspended" state (a few seconds later).
- **Beranda in random order.** "Semua" mixes all channels in a new random
  order each time Beranda is opened; it stays put while new videos arrive.
  Channel and playlist chips keep their own order.
- **Player feedback.** A spinner covers the player while it loads or
  buffers. Videos always autoplay; one that doesn't start is asked again,
  then played muted. Each stage has its own time limit: YouTube's player
  API script 30 s, the embedded player becoming ready 45 s, a video
  starting or buffering 20 s, and a "playing" video must move within 15 s.
  The first time a limit runs out, the player is quietly rebuilt; the
  second time, a message with "Try Again" replaces it. YouTube player
  errors get their own message and error number. These problems are always
  printed as warnings (`Nonton page: …`), even without `NONTON_DEBUG`, so a
  grown-up can see the cause in the terminal or with `journalctl --user`.
- **Hardening.**
  - `javascript:` URLs typed into the address bar do nothing.
  - The web inspector is off by default. Set `NONTON_DEVTOOLS=1` to enable it.
  - Restored tabs of the Nonton page are always generated fresh.
- **Not a general browser.** Nonton is a standalone video app:
  - its own app ID (`id.blankon.Nonton`), name, icon and `nonton` binary
  - no address bar, tab, bookmark or menu buttons in the header bar, only the
    title and the window buttons
  - no keyboard shortcuts for new tabs or windows, the address bar,
    bookmarks, history, preferences, printing, saving or page source
  - it never asks to become the default browser, and its desktop file does not
    register it for web links or HTML files
  - one tab in one window: opening Nonton again (or a link to it) opens a
    fresh tab, with a fresh web process, and closes the old one without
    asking
  - it always starts on Beranda (or the link it was started with), never
    on the last video, not even after a crash
  - a page never opens a new tab or window: links that ask for one (like
    the YouTube logo in the player) load in the same tab, through the gate
  - no right-click menu except in text fields, so there is no "open in new
    tab/window" or "download video"
  - its default profile lives in `~/.local/share/nonton`, so it never shares
    data with an installed GNOME Web

## The whitelist comes from Kancil

The whitelist is kept by **Kancil**, BlankOn's parental controls
(`kancil-service`, 0.2.2 or newer). Parents edit it on the "Nonton" page of
the Kancil Control Center. Nonton asks `kancild` for it on the system D-Bus
with `GetYoutubeAllowList()` (`id.blankonlinux.Kancil`,
`/id/blankonlinux/Kancil`) and asks again when Kancil sends `PolicyChanged`
for the user. The list looks like this:

```json
[
  { "kind": "channel", "id": "@SesameStreet", "title": "Sesame Street" },
  { "kind": "channel", "id": "UCSMOQeBJ2RAnuFungnQOxLg", "title": "" },
  { "kind": "playlist", "id": "PL…", "title": "" },
  { "kind": "video", "id": "aqz-KE-bpKQ", "title": "" }
]
```

**Nonton can't be used without Kancil.** At startup, and then whenever
`kancild` appears or disappears and every 30 seconds, Nonton checks it. If any
of the checks below fails, the whole page is replaced by a lock screen. It
tells the child to ask a grown-up, gives the grown-up the command that fixes
it, and offers "Try Again" and "Close Nonton". Nothing plays, and the gate
refuses every video, until the problem is fixed.

| Check | Lock screen |
| --- | --- |
| `kancil.service` exists | "Kancil isn't installed" |
| `kancil.service` is enabled | "Kancil is turned off" |
| `kancild` is running (it is never started by Nonton) | "Kancil isn't running" |
| `kancild` has `GetYoutubeAllowList()` | "Kancil needs an update" |
| The user has a Kancil policy | "This account isn't set up yet" |
| Any other D-Bus error | "Can't reach Kancil" |

### Development

Builds with a profile (`-Dprofile=Devel`) also accept:

- `KANCIL_BUS=session` to talk to the development daemon (`make run-dev` in
  kancil-service) on the session bus, without the systemd checks.
- `NONTON_WHITELIST=file` to use a local JSON file instead of Kancil. The
  file is watched and reloaded when it changes. See
  `data/nonton-whitelist.example.json`. Besides Kancil's list, the file may
  contain plain strings (YouTube URLs, `@handles`, `UC…` channel ids,
  playlist ids, video ids) or an object with `items`, `channels`,
  `playlists` and `videos` arrays.

Release builds ignore both, so a child can't point Nonton at their own list.

## Building and running

The build needs the usual Epiphany build dependencies (on Debian:
`libgstreamer1.0-dev`, `libportal-gtk4-dev`, `itstool`, …).

```sh
meson setup _build -Dprofile=Devel --prefix="$PWD/_install"
ninja -C _build install
./run-nonton.sh                    # uses ./.profile as the browser profile
meson test -C _build "Nonton test"
```

### Debian package

```sh
./build-deb.sh                     # builds nonton_*.deb here
sudo apt install ./nonton_*.deb
```

The package is a release build (app ID `id.blankon.Nonton`). It depends on
`kancil-service (>= 0.2.2)`. It conflicts with `epiphany-browser`, because
both install files at the same paths (the `org.gnome.epiphany` settings
schema, `/usr/lib/*/epiphany`, the `epiphany` translations).

Development variables:

| Variable | Effect |
| --- | --- |
| `NONTON_WEB_DIR=src/resources/nonton` | Loads the page from the source tree, so page changes need no rebuild (profile builds only) |
| `NONTON_DEBUG=1` | Prints messages from the page |
| `EPHY_LOG_MODULES=ephy-nonton.c` | Logs gate decisions |
| `NONTON_DUMP_PAGE=/tmp/page.html` | Saves the assembled page |
| `KANCIL_BUS=session` | Uses the Kancil development daemon (profile builds only) |
| `NONTON_WHITELIST=file` | Uses a local whitelist file instead of Kancil (profile builds only) |

## Files

| File | Purpose |
| --- | --- |
| `embed/ephy-nonton.[ch]` | Kancil client, whitelist, fetching, cache, the gate, page serving |
| `debian/`, `build-deb.sh` | Debian packaging |
| `src/resources/nonton/` | The page: `index.html`, `nonton.css`, `nonton.js` |
| `tests/ephy-nonton-test.c` | YouTube URL parser tests |

Small hooks were added to these existing files:

- `src/ephy-window.c`: navigation policy, no default-browser dialog, fewer shortcuts
- `src/ephy-header-bar.c`: hidden browser controls
- `src/ephy-shell.c`: fewer shortcuts
- `src/ephy-main.c`, `src/window-commands.c`: app name
- `lib/ephy-file-helpers.c`: default profile folders
- `meson.build`, `src/meson.build`, `data/`: app ID, binary, icon, metainfo
- `embed/ephy-embed-shell.c`: init, shutdown, message handler, sandbox access
  to the library folder for installs outside `/usr`
- `embed/ephy-web-view.c`: browser-started loads, `javascript:` URLs
- `src/ephy-session.c`: restoring tabs
- `embed/ephy-embed-prefs.c`: inspector
- `data/org.gnome.epiphany.gschema.xml`: home page, `nonton-web-policy`
- `po/id.po`: Indonesian translations

## Known limits

- RSS feeds list only about the latest 15 videos of a channel. Older videos
  still play when linked, after the oEmbed check. Listing them all would need
  the YouTube Data API or Invidious.
- Videos whose owners disabled embedding show "can't be played here".
- The GSettings schema is still `org.gnome.Epiphany`, so Nonton cannot be
  installed into the same prefix as GNOME Web. Install it into its own prefix
  until the schema is renamed.
- Kancil is a soft layer: a child with `sudo` can stop it. Use a separate
  Linux account for the child without admin rights.
