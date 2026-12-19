# Nonton — a kids' browser built on GNOME Web (Epiphany)

Goal: a GNOME Web fork where YouTube is reachable **only** through a YouTube-like page at
`https://nonton.blankon.id`. The browser serves that page from local files and fills it with a
whitelist of channels, videos and playlists, following
[degipe/YouTubeWhitelist](https://github.com/degipe/YouTubeWhitelist).

Out of scope for now: parent mode, PIN, time limits and profiles. These will come from an external
parenting service later. Section 7 lists the seams left for that.

**Decisions (2026-12-19):**
- The whitelist comes from a local JSON file, `~/.config/nonton/whitelist.json`.
- Every website other than nonton.blankon.id is blocked by default (`nonton-only`).
- The interface is in Indonesian with English as fallback, translated through gettext.
- Video lists come only from RSS feeds for the MVP (latest ~15 videos per channel).

**Status (2026-12-19): MVP built.** See `NONTON.md` for usage. The Epiphany tree now sits at the top of this folder (no `epiphany/` subfolder). The work is on branch `nonton` (based on the 51.3 tag; `main` needs libadwaita newer than 1.9) and is not committed yet. Differences from this plan:
- The page is inlined into a single HTML document, so there is no `nonton-app:` URI scheme.
- The cache is a JSON file instead of SQLite.
- The YouTube player is a single-page app, so after the first load the browser never reloads the page.
- WebKit doesn't say which frame a navigation targets. Loads the browser starts itself are tagged as top-level; script-driven loads inside the page count as frame loads.

Source: `epiphany/` (shallow clone of `gitlab.gnome.org/GNOME/epiphany`, v51.2, commit `09e0d02`).
WebKitGTK 6.0 (2.54.2) is installed locally.

---

## 1. Core idea: serve local pages under the real `https://nonton.blankon.id` URL

```
Kid opens https://nonton.blankon.id/…
          │
          ▼
decide_navigation_policy()  (src/ephy-window.c:2411)
  host == nonton.blankon.id ?
     yes → ignore the network request and call
           webkit_web_view_load_alternate_html (view, <local index.html>,
                                                content_uri = "https://nonton.blankon.id/…",
                                                base_uri    = "nonton-app:///")
     no  → the YouTube gate (section 3)
          │
          ▼
Page origin is https://nonton.blankon.id and the URL bar shows that address.
Assets load from nonton-app:/// (GResource, offline).
Whitelist data comes through a JS bridge that only this origin may use.
```

Why this works:

- **`webkit_web_view_load_alternate_html` already serves Epiphany's own pages this way.** Error
  pages are loaded at the URL that failed (`embed/ephy-web-view.c:1821` and `:2379`). We use the
  same call for a normal page.
- **The page needs a real `https` origin.** YouTube's embed player now rejects embeds that carry no
  valid HTTP Referer or origin (player error 153). A custom-scheme page such as `nonton://` or
  `ephy-about:` would hit this. YouTubeWhitelist works around the same problem by loading its
  player with `loadDataWithBaseURL("https://<package>", …)` (`VideoPlayerScreen.kt:491-535`). Our
  page's origin is `https://nonton.blankon.id`, so the embed and its Referer look normal.
- **The domain is BlankOn's own.** Optionally, deploy the same static files at the real
  `nonton.blankon.id` as a fallback. Without the bridge, that copy shows a "use the Nonton
  browser" page. Even if interception failed, nothing unwanted would load.

Details to get right:

| Concern | Approach |
|---|---|
| Assets (JS/CSS/fonts/icons) | Register a `nonton-app` URI scheme in `embed/ephy-embed-shell.c` (next to `ephy-resource` at `:1009`). Mark it `secure` and `cors_enabled` so an https page can load it without mixed-content blocking. Serve the files from a GResource. Also allow `nonton-app:` only when the requesting page's origin is `nonton.blankon.id`, the same guard Epiphany applies to `ephy-resource:` at `:776`. Alternative: inline everything into a single HTML file at build time. |
| Moving between pages | Build the page as a single-page app with `history.pushState` (`/`, `/channel/UC…`, `/watch?v=…`, `/playlist?list=…`, `/search?q=…`). Same-document changes never reach the network. A reload, typed URL or Back after a full load goes through `decide-policy` again and gets re-served. |
| Thumbnails | Load directly from `i.ytimg.com` and `yt3.ggpht.com`. Optionally cache them later. |
| Player | `<iframe src="https://www.youtube-nocookie.com/embed/ID?rel=0&playsinline=1&enablejsapi=1&origin=https://nonton.blankon.id">` with the IFrame API. When a video ends, show our own "next" tiles. |
| Data bridge | `webkit_user_content_manager_register_script_message_handler_with_reply (ucm, "nonton", NULL)` (see the existing handlers at `embed/ephy-embed-shell.c:1464`). In the handler, **reject any message whose frame origin is not `https://nonton.blankon.id`**. Calls: `getWhitelist()`, `getChannelVideos(id, page)`, `search(q)`, `resolve(url)`, `addItem/removeItem` (for the future parenting service). |

---

## 2. Data and metadata (no YouTube API key needed)

The new file `embed/ephy-nonton-manager.{c,h}` is a singleton on `EphyEmbedShell`.

- **Whitelist source, MVP:** a JSON file at `$XDG_CONFIG_HOME/nonton/whitelist.json`, plus a CLI
  option `--nonton-whitelist=PATH`. Later the parenting service supplies it (section 7).
  ```json
  { "items": [
      { "type": "channel",  "id": "UCxxxxxxxxxxxxxxxxxxxxxx" },
      { "type": "channel",  "handle": "@SomeKidsChannel" },
      { "type": "playlist", "id": "PLxxxxxxxx" },
      { "type": "video",    "id": "dQw4w9WgXcQ" } ] }
  ```
- **Cache:** SQLite at `$profile/nonton.db`, using `lib/ephy-sqlite-*`. The schema is ported from
  YouTubeWhitelist's Room entities:
  ```sql
  CREATE TABLE items  (youtube_id TEXT PRIMARY KEY, type TEXT, handle TEXT, title TEXT,
                       thumbnail_url TEXT, channel_title TEXT, refreshed_at INT);
  CREATE TABLE videos (video_id TEXT, source_id TEXT, title TEXT, published_at INT,
                       thumbnail_url TEXT, duration INT, PRIMARY KEY (video_id, source_id));
  ```
- **Fetchers** (libsoup + json-glib + libxml2, all existing dependencies), following
  YouTubeWhitelist's "Strategy E":
  - Channel RSS `https://www.youtube.com/feeds/videos.xml?channel_id=UC…` returns the latest 15
    videos.
  - Playlist RSS `…/feeds/videos.xml?playlist_id=PL…`.
  - oEmbed `https://www.youtube.com/oembed?url=…` returns the title and author of a single video.
  - `@handle` → `UC…` id: fetch `https://www.youtube.com/@handle` once and read
    `<meta itemprop="identifier">` / `"channelId"`. Cache the result.
  - **Older videos (phase 2):** page through the channel's uploads playlist (`UU…`) with an
    optional Data API key or an Invidious instance, as YouTubeWhitelist does.
- Refresh on startup and every N hours in the background. The page always renders from the cache,
  so it works offline apart from playback.

---

## 3. The gate: everything outside nonton.blankon.id

The check goes in `decide_navigation_policy()` (top-level and new-window loads) and in `notify::uri`
on `EphyWebView` (catches same-document changes):

| URL | Action |
|---|---|
| `https://nonton.blankon.id/*` | Serve the local page (section 1) |
| `youtube.com/watch?v=ID`, `youtu.be/ID`, `/shorts/ID`, `/embed/ID` (top-level) | **Rewrite** to `https://nonton.blankon.id/watch?v=ID`. The page shows "not allowed" if the video isn't whitelisted. |
| `youtube.com/@h`, `/channel/UC…`, `/c/…`, `/user/…` | Rewrite to `https://nonton.blankon.id/channel/…` |
| `youtube.com/playlist?list=…` | Rewrite to `https://nonton.blankon.id/playlist?list=…` |
| Any other `youtube.com` / `m.youtube.com` / `music.youtube.com` | Redirect to `https://nonton.blankon.id/` |
| Iframe `youtube-nocookie.com/embed/ID` | Allow only if the parent frame is `nonton.blankon.id` **and** the video is allowed. A non-main-frame navigation action passes through `decide-policy` too. |
| Other websites | Setting `nonton-web-policy`: `nonton-only` (default) / `allowlist` / `open`. This is the hook for the parenting service. |

Subresources (`googlevideo.com`, `ytimg.com`, `ggpht.com`, `/youtubei/`, `/s/player/`) are not
gated, so the player keeps working.

**Is the video allowed?** Yes if it is listed as a video, or appears in `videos` for a whitelisted
channel or playlist. If unknown (for example an old upload missing from RSS), look it up through
oEmbed, compare `author_url` with the whitelisted channels, then cache the answer. The page shows
a spinner while the lookup runs, so no navigation is ever held open.

---

## 4. The YouTube-like page (`nonton-web/`)

Plain HTML/CSS/JS with no framework, so it is small enough to bundle as a GResource. The layout
follows YouTube's so kids find it familiar:

- **Top bar:** logo, search box (searches only the local cache, never YouTube).
- **Left rail / chips:** whitelisted channels with their avatars.
- **Home (`/`):** grid of recent videos from all whitelisted channels and playlists, sorted by date.
  Each card shows the thumbnail, duration, title, channel name and age ("3 days ago").
- **Channel (`/channel/UC…`):** banner, avatar, video grid with infinite scroll from the cache.
- **Watch (`/watch?v=…`):** embed player on the left; on the right, an "Up next" list taken only
  from the whitelist. No comments and no YouTube recommendations.
- **Playlist (`/playlist?list=…`)** and **Search (`/search?q=…`)**.
- **Not allowed (`/watch?v=X` where X is not whitelisted):** a friendly "This video isn't in your
  list" page.

Developing the page on its own: a `dev/mock-bridge.js` fakes `window.webkit.messageHandlers.nonton`,
so the page runs in any browser with `python3 -m http.server`. That gives fast iteration without
rebuilding Epiphany.

---

## 5. Browser chrome changes (small)

- The home page and new tab default to `https://nonton.blankon.id/` (`homepage-url` setting, plus
  the new-tab action in `window-commands.c`).
- New app ID and profile dir (`id.blankon.Nonton`, `~/.local/share/nonton`), so it never touches a
  normal Epiphany profile.
- Kid-friendly defaults through existing lockdown keys: `disable-arbitrary-url` (hides the URL
  entry), `disable-context-menu`, `disable-save-to-disk`, `disable-printing`; developer extras off;
  WebExtensions disabled. These are on by default and the parenting service can toggle them later.
- Optional: start in `--kiosk` (`EPHY_EMBED_SHELL_MODE_KIOSK` already exists).

---

## 6. Milestones

**M0: Fork, rebrand, build (½ day)**
- `meson setup _build && ninja -C _build`, run `_build/src/epiphany`. Change the app ID, name and
  `.desktop`.

**M1: Local page at nonton.blankon.id (1–2 days)**
- `nonton-app` scheme + GResource, interception in `decide_navigation_policy`,
  `load_alternate_html`, a "hello" page.
- **Check early that a YouTube embed plays inside it.** This is the riskiest step.

**M2: Data layer (2 days)**
- `ephy-nonton-manager`: whitelist JSON, SQLite cache, RSS/oEmbed/handle fetchers, JS bridge with
  an origin check.
- Unit tests for the YouTube URL parser (port `YouTubeUrlParser.kt` and its test cases).

**M3: YouTube-like UI (3–4 days)**
- Home, channel, watch, playlist, search and not-allowed views; mock bridge for development.

**M4: Gate + lock-down (1–2 days)**
- YouTube rewrite rules, iframe check, web policy setting, default lockdown keys.

**Phase 2:** older videos through API key or Invidious, thumbnail cache, Flatpak.

---

## 7. Seams for the future parenting service

- `EphyNontonManager` reads the whitelist through a small "source" interface. JSON file now; later
  an HTTP or D-Bus client for the parenting service. The bridge's `addItem` / `removeItem` stay
  disabled until then.
- `nonton-web-policy` and the lockdown keys are plain GSettings the service can set.
- A watch event (`videoStarted`, `videoEnded`, seconds watched) is posted from the page through
  the bridge and kept as a signal on the manager, ready for usage reporting and time limits.

---

## 8. Risks / open questions

- **Does WebKit keep Back/Forward history across `load_alternate_html` loads?** Epiphany uses that
  call for error pages, which may get special history handling. The single-page-app design keeps
  most navigation same-document anyway. M1 must confirm the remaining cases. Fallback: a proper
  `nonton-app:` page that puts the player in an `https://nonton.blankon.id/player` sub-frame
  served the same way.
- **Embed-disabled videos** (player errors 101/150): show "not available here", as
  YouTubeWhitelist does.
- **RSS covers only about 15 recent videos per channel.** Fine for MVP; phase 2 addresses it.
- **YouTube changing its page markup** only affects `@handle` resolution. Channel IDs (`UC…`) in
  the whitelist avoid it.
- **Upstream drift:** keep the code in new files with a few small hooks, all behind
  `ephy_nonton_manager_is_enabled()`.
