/* -*- Mode: C; tab-width: 2; indent-tabs-mode: nil; c-basic-offset: 2 -*- */
/*
 *  Nonton: a YouTube channel whitelist for kids, served as a local page at
 *  https://nonton.blankon.id/.
 *
 *  This file is part of Nonton, a fork of GNOME Web.
 *
 *  This program is free software: you can redistribute it and/or modify
 *  it under the terms of the GNU General Public License as published by
 *  the Free Software Foundation, either version 3 of the License, or
 *  (at your option) any later version.
 *
 *  How it works
 *  ------------
 *  - Any navigation to https://nonton.blankon.id/… is answered locally with
 *    webkit_web_view_load_alternate_html(), using that URL as the document
 *    URL. The page therefore has a real https origin, which YouTube's embed
 *    player requires, and the address bar shows the real address.
 *  - The page is a single-page app: after the first load all navigation is
 *    history.pushState(), so Back/Forward stay inside one document.
 *  - The whitelist of channels, playlists and videos comes from the Kancil
 *    parental controls service (kancild, package kancil-service) over the
 *    system D-Bus, and is re-read when Kancil says the policy changed. While
 *    Kancil is missing, disabled, stopped or has no list for this user,
 *    nothing can be watched and the page shows why. Video metadata comes
 *    from YouTube's RSS feeds and oEmbed, without an API key, and is cached
 *    in the profile directory.
 *  - Every other navigation is gated: YouTube URLs are rewritten into the
 *    local page, the embed player may only load whitelisted videos, and all
 *    other websites are blocked (setting "nonton-web-policy").
 */

#include "config.h"
#include "ephy-nonton.h"

#include "ephy-debug.h"
#include "ephy-embed-utils.h"
#include "ephy-file-helpers.h"
#include "ephy-json-utils.h"
#include "ephy-prefs.h"
#include "ephy-settings.h"
#include "ephy-user-agent.h"

#include <glib/gi18n.h>
#include <json-glib/json-glib.h>
#include <libsoup/soup.h>
#include <libxml/parser.h>
#include <libxml/tree.h>
#include <string.h>

#define RESOURCE_PREFIX       "/org/gnome/epiphany/page-templates/nonton/"
#define REFRESH_INTERVAL_SECS (60 * 60)
#define CHANNEL_META_MAX_AGE  (7 * 24 * 60 * 60)
#define CACHE_VERSION         1

#define KANCIL_BUS_NAME       "id.blankonlinux.Kancil"
#define KANCIL_OBJECT_PATH    "/id/blankonlinux/Kancil"
#define KANCIL_INTERFACE      "id.blankonlinux.Kancil1"
#define KANCIL_UNIT           "kancil.service"
#define KANCIL_POLL_SECS      30

/* A Nonton page whose web process ended is reloaded, unless that already
 * happened this recently (then the crash page shows, so it can't loop). */
#define RELOAD_AFTER_TERMINATION_MIN_SECS 60
/* The page may ask for a fresh web process this often at most. */
#define RESTART_WEB_PROCESS_MIN_SECS      120

typedef enum {
  KANCIL_CHECKING,   /* first check still running */
  KANCIL_OK,
  KANCIL_MISSING,    /* kancil-service is not installed */
  KANCIL_DISABLED,   /* kancil.service is disabled or masked */
  KANCIL_INACTIVE,   /* kancild is not running */
  KANCIL_OUTDATED,   /* kancild has no GetYoutubeAllowList() */
  KANCIL_UNMANAGED,  /* this user has no Kancil policy */
  KANCIL_ERROR,      /* anything else */
} KancilState;

static const char * const kancil_state_names[] = {
  "checking", "ok", "missing", "disabled", "inactive", "outdated", "unmanaged", "error",
};

/* ------------------------------------------------------------------------ */
/* Data model                                                               */
/* ------------------------------------------------------------------------ */

typedef struct {
  char *source;      /* the whitelist entry it came from (cache key) */
  char *id;          /* UC… channel id, NULL until resolved */
  char *handle;      /* handle without @, may be NULL */
  char *title;
  char *avatar;
  gint64 meta_fetched;
} Channel;

typedef struct {
  char *id;
  char *title;
  char *channel_title;
  gboolean failed;
} Playlist;

typedef struct {
  char *id;
  char *title;
  char *channel_id;
  char *channel_title;
  char *description;
  char *thumbnail;
  gint64 published;   /* unix seconds, 0 if unknown */
  gint64 views;       /* -1 if unknown */
  gboolean is_short;
  GPtrArray *sources; /* channel ids, playlist ids, or "video:<id>" */
  GArray *positions;  /* parallel to sources; position in a playlist or -1 */
} Video;

typedef struct {
  GPtrArray *channels;     /* Channel* */
  GPtrArray *playlists;    /* Playlist* */
  GPtrArray *video_items;  /* char* video ids whitelisted directly */
  GHashTable *videos;      /* id -> Video* */
  GHashTable *denied;      /* id set, in-memory only */
  GHashTable *lookups;     /* id -> GPtrArray of WebKitScriptMessageReply* */

  char *whitelist_path;    /* development only: a local file instead of Kancil */
  char *cache_path;
  char *whitelist_error;
  gboolean refresh_failed;

  SoupSession *session;
  GFileMonitor *monitor;
  guint monitor_timeout_id;
  guint refresh_timer_id;
  guint save_id;
  guint push_id;

  KancilState kancil_state;
  char *kancil_detail;     /* error message for KANCIL_ERROR */
  char *kancil_list;       /* last list JSON from kancild */
  GBusType kancil_bus;
  GDBusConnection *kancil_conn;
  GCancellable *kancil_cancellable;
  guint kancil_watch_id;
  guint kancil_signal_id;
  guint kancil_poll_id;
  gboolean kancil_running;

  gboolean refreshing;
  gboolean refresh_again;
  int outstanding;
  int failures;
  gint64 updated;

  GList *views;            /* WebKitWebView*, weak */
  GPtrArray *ucms;         /* WebKitUserContentManager*, weak */
} Nonton;

static Nonton *nonton;

static void push_update (void);
static void refresh (void);
static void kancil_check (void);
static WebKitWebView *view_for_ucm (WebKitUserContentManager *ucm);
static gboolean restart_web_process (WebKitWebView *view,
                                     const char    *uri);
static void schedule_save (void);

static void
channel_free (Channel *c)
{
  g_free (c->source);
  g_free (c->id);
  g_free (c->handle);
  g_free (c->title);
  g_free (c->avatar);
  g_free (c);
}

static void
playlist_free (Playlist *p)
{
  g_free (p->id);
  g_free (p->title);
  g_free (p->channel_title);
  g_free (p);
}

static void
video_free (Video *v)
{
  g_free (v->id);
  g_free (v->title);
  g_free (v->channel_id);
  g_free (v->channel_title);
  g_free (v->description);
  g_free (v->thumbnail);
  g_ptr_array_unref (v->sources);
  g_array_unref (v->positions);
  g_free (v);
}

static Video *
video_get_or_create (const char *id)
{
  Video *v = g_hash_table_lookup (nonton->videos, id);

  if (v)
    return v;

  v = g_new0 (Video, 1);
  v->id = g_strdup (id);
  v->views = -1;
  v->sources = g_ptr_array_new_with_free_func (g_free);
  v->positions = g_array_new (FALSE, FALSE, sizeof (int));
  g_hash_table_insert (nonton->videos, v->id, v);
  return v;
}

static void
video_add_source (Video      *v,
                  const char *source,
                  int         position)
{
  for (guint i = 0; i < v->sources->len; i++) {
    if (g_strcmp0 (g_ptr_array_index (v->sources, i), source) == 0) {
      g_array_index (v->positions, int, i) = position;
      return;
    }
  }
  g_ptr_array_add (v->sources, g_strdup (source));
  g_array_append_val (v->positions, position);
}

static void
set_str (char       **field,
         const char  *value)
{
  if (!value || !*value || g_strcmp0 (*field, value) == 0)
    return;
  g_free (*field);
  *field = g_strdup (value);
}

static Channel *
find_channel_by_id (const char *id)
{
  for (guint i = 0; id && i < nonton->channels->len; i++) {
    Channel *c = g_ptr_array_index (nonton->channels, i);
    if (g_strcmp0 (c->id, id) == 0)
      return c;
  }
  return NULL;
}

static Channel *
find_channel_by_handle (const char *handle)
{
  for (guint i = 0; handle && i < nonton->channels->len; i++) {
    Channel *c = g_ptr_array_index (nonton->channels, i);
    if (c->handle && g_utf8_collate (c->handle, handle) == 0)
      return c;
    if (c->handle && g_ascii_strcasecmp (c->handle, handle) == 0)
      return c;
  }
  return NULL;
}

static Playlist *
find_playlist (const char *id)
{
  for (guint i = 0; id && i < nonton->playlists->len; i++) {
    Playlist *p = g_ptr_array_index (nonton->playlists, i);
    if (g_strcmp0 (p->id, id) == 0)
      return p;
  }
  return NULL;
}

static gboolean
source_is_active (const char *source)
{
  if (g_str_has_prefix (source, "video:")) {
    for (guint i = 0; i < nonton->video_items->len; i++) {
      if (g_strcmp0 (g_ptr_array_index (nonton->video_items, i), source + strlen ("video:")) == 0)
        return TRUE;
    }
    return FALSE;
  }
  return find_channel_by_id (source) || find_playlist (source);
}

static gboolean
video_is_active (Video *v)
{
  for (guint i = 0; i < v->sources->len; i++) {
    if (source_is_active (g_ptr_array_index (v->sources, i)))
      return TRUE;
  }
  return FALSE;
}

/* The whitelist may only be used while it comes from a working Kancil (or,
 * in development builds, from a local file). */
static gboolean
whitelist_usable (void)
{
  return nonton && (nonton->whitelist_path || nonton->kancil_state == KANCIL_OK);
}

static gboolean
video_is_allowed (const char *id)
{
  Video *v;

  if (!id || !whitelist_usable ())
    return FALSE;
  v = g_hash_table_lookup (nonton->videos, id);
  return v && video_is_active (v);
}

/* ------------------------------------------------------------------------ */
/* YouTube URL parsing                                                      */
/* ------------------------------------------------------------------------ */

static gboolean
is_valid_id (const char *s,
             gsize       min_len,
             gsize       max_len)
{
  gsize len;

  if (!s)
    return FALSE;
  len = strlen (s);
  if (len < min_len || len > max_len)
    return FALSE;
  for (const char *p = s; *p; p++) {
    if (!g_ascii_isalnum (*p) && *p != '-' && *p != '_')
      return FALSE;
  }
  return TRUE;
}

static gboolean
is_video_id (const char *s)
{
  return is_valid_id (s, 11, 11);
}

static gboolean
is_channel_id (const char *s)
{
  return s && g_str_has_prefix (s, "UC") && is_valid_id (s, 24, 24);
}

static char *
query_param (GUri       *uri,
             const char *name)
{
  const char *query = g_uri_get_query (uri);
  g_autoptr (GHashTable) params = NULL;
  const char *value;

  if (!query)
    return NULL;
  params = g_uri_parse_params (query, -1, "&", G_URI_PARAMS_NONE, NULL);
  if (!params)
    return NULL;
  value = g_hash_table_lookup (params, name);
  return value ? g_strdup (value) : NULL;
}

static gboolean
host_is (const char *host,
         const char *domain)
{
  gsize hl, dl;

  if (!host)
    return FALSE;
  if (g_ascii_strcasecmp (host, domain) == 0)
    return TRUE;
  hl = strlen (host);
  dl = strlen (domain);
  return hl > dl && host[hl - dl - 1] == '.' && g_ascii_strcasecmp (host + hl - dl, domain) == 0;
}

static gboolean
is_youtube_host (const char *host)
{
  return host_is (host, "youtube.com") ||
         host_is (host, "youtu.be") ||
         host_is (host, "youtube-nocookie.com") ||
         host_is (host, "youtubekids.com");
}

EphyNontonYouTubeKind
ephy_nonton_parse_youtube_url (const char  *url,
                               char       **id)
{
  g_autoptr (GUri) uri = NULL;
  g_auto (GStrv) segments = NULL;
  const char *host;
  const char *path;
  const char *first;
  const char *second;
  char *value;

  *id = NULL;
  if (!url)
    return EPHY_NONTON_YT_NONE;

  uri = g_uri_parse (url, G_URI_FLAGS_ENCODED_QUERY, NULL);
  if (!uri)
    return EPHY_NONTON_YT_NONE;

  host = g_uri_get_host (uri);
  if (!is_youtube_host (host))
    return EPHY_NONTON_YT_NONE;

  path = g_uri_get_path (uri);
  if (!path)
    path = "";
  segments = g_strsplit (*path == '/' ? path + 1 : path, "/", -1);
  first = segments[0] ? segments[0] : "";
  second = segments[0] ? segments[1] : NULL;

  if (host_is (host, "youtu.be")) {
    if (is_video_id (first)) {
      *id = g_strdup (first);
      return EPHY_NONTON_YT_VIDEO;
    }
    return EPHY_NONTON_YT_HOME;
  }

  if (g_strcmp0 (first, "watch") == 0) {
    value = query_param (uri, "v");
    if (is_video_id (value)) {
      *id = value;
      return EPHY_NONTON_YT_VIDEO;
    }
    g_free (value);
    return EPHY_NONTON_YT_HOME;
  }

  if (g_strcmp0 (first, "embed") == 0 || g_strcmp0 (first, "v") == 0) {
    if (is_video_id (second)) {
      *id = g_strdup (second);
      return EPHY_NONTON_YT_EMBED;
    }
    return EPHY_NONTON_YT_HOME;
  }

  if (g_strcmp0 (first, "shorts") == 0 || g_strcmp0 (first, "live") == 0) {
    if (is_video_id (second)) {
      *id = g_strdup (second);
      return EPHY_NONTON_YT_VIDEO;
    }
    return EPHY_NONTON_YT_HOME;
  }

  if (g_strcmp0 (first, "channel") == 0 && is_channel_id (second)) {
    *id = g_strdup (second);
    return EPHY_NONTON_YT_CHANNEL;
  }

  if (first[0] == '@' && first[1]) {
    *id = g_uri_unescape_string (first + 1, NULL);
    return *id ? EPHY_NONTON_YT_HANDLE : EPHY_NONTON_YT_HOME;
  }

  if (g_strcmp0 (first, "playlist") == 0) {
    value = query_param (uri, "list");
    if (is_valid_id (value, 2, 64)) {
      *id = value;
      return EPHY_NONTON_YT_PLAYLIST;
    }
    g_free (value);
    return EPHY_NONTON_YT_HOME;
  }

  if (g_strcmp0 (first, "results") == 0) {
    value = query_param (uri, "search_query");
    if (value) {
      g_strdelimit (value, "+", ' ');
      *id = g_uri_unescape_string (value, NULL);
      g_free (value);
      if (*id)
        return EPHY_NONTON_YT_SEARCH;
    }
    return EPHY_NONTON_YT_HOME;
  }

  return EPHY_NONTON_YT_HOME;
}

gboolean
ephy_nonton_is_nonton_uri (const char *uri)
{
  g_autoptr (GUri) guri = NULL;

  if (!uri || !g_str_has_prefix (uri, "https://"))
    return FALSE;
  guri = g_uri_parse (uri, G_URI_FLAGS_NONE, NULL);
  return guri && g_uri_get_host (guri) &&
         g_ascii_strcasecmp (g_uri_get_host (guri), EPHY_NONTON_HOST) == 0 &&
         g_uri_get_port (guri) == -1 && !g_uri_get_userinfo (guri);
}

/* Turns a YouTube URL into the matching path of the local page. */
static char *
nonton_path_for_youtube (EphyNontonYouTubeKind  kind,
                         const char            *id)
{
  g_autofree char *escaped = id ? g_uri_escape_string (id, NULL, FALSE) : NULL;

  switch (kind) {
    case EPHY_NONTON_YT_VIDEO:
    case EPHY_NONTON_YT_EMBED:
      return g_strdup_printf ("/watch?v=%s", escaped);
    case EPHY_NONTON_YT_CHANNEL:
      return g_strdup_printf ("/channel/%s", escaped);
    case EPHY_NONTON_YT_HANDLE:
      return g_strdup_printf ("/@%s", escaped);
    case EPHY_NONTON_YT_PLAYLIST:
      return g_strdup_printf ("/playlist?list=%s", escaped);
    case EPHY_NONTON_YT_SEARCH:
      return g_strdup_printf ("/results?search_query=%s", escaped);
    case EPHY_NONTON_YT_HOME:
    case EPHY_NONTON_YT_NONE:
    default:
      return g_strdup ("/");
  }
}

/* ------------------------------------------------------------------------ */
/* Whitelist file                                                           */
/* ------------------------------------------------------------------------ */

/* A title that is only whitespace (Kancil sends "" for channels a parent
 * added without one) is no title, so the channel's own name fills it in. */
static char *
dup_title (const char *title)
{
  g_autofree char *t = g_strdup (title);

  if (!t || !*g_strstrip (t))
    return NULL;
  return g_steal_pointer (&t);
}

static void
add_channel (GPtrArray  *channels,
             const char *source,
             const char *id,
             const char *handle,
             const char *title)
{
  Channel *c;

  for (guint i = 0; i < channels->len; i++) {
    c = g_ptr_array_index (channels, i);
    if ((id && g_strcmp0 (c->id, id) == 0) ||
        (handle && c->handle && g_ascii_strcasecmp (c->handle, handle) == 0))
      return;
  }

  c = g_new0 (Channel, 1);
  c->source = g_strdup (source);
  c->id = g_strdup (id);
  c->handle = g_strdup (handle);
  c->title = dup_title (title);
  g_ptr_array_add (channels, c);
}

static void
add_playlist (GPtrArray  *playlists,
              const char *id,
              const char *title)
{
  Playlist *p;

  for (guint i = 0; i < playlists->len; i++) {
    if (g_strcmp0 (((Playlist *)g_ptr_array_index (playlists, i))->id, id) == 0)
      return;
  }
  p = g_new0 (Playlist, 1);
  p->id = g_strdup (id);
  p->title = dup_title (title);
  g_ptr_array_add (playlists, p);
}

static void
add_video_item (GPtrArray  *items,
                const char *id)
{
  for (guint i = 0; i < items->len; i++) {
    if (g_strcmp0 (g_ptr_array_index (items, i), id) == 0)
      return;
  }
  g_ptr_array_add (items, g_strdup (id));
}

/* Accepts a URL, "@handle", "UC…" channel id, playlist id or video id.
 * @type_hint is "channel", "playlist", "video" or NULL. */
static gboolean
parse_whitelist_entry (const char *entry,
                       const char *type_hint,
                       const char *title,
                       GPtrArray  *channels,
                       GPtrArray  *playlists,
                       GPtrArray  *video_items)
{
  g_autofree char *id = NULL;
  g_autofree char *stripped = NULL;
  EphyNontonYouTubeKind kind;

  if (!entry)
    return FALSE;
  stripped = g_strstrip (g_strdup (entry));
  if (!*stripped)
    return FALSE;

  kind = ephy_nonton_parse_youtube_url (stripped, &id);
  if (kind == EPHY_NONTON_YT_NONE && strstr (stripped, "youtu") && !strstr (stripped, "://")) {
    g_autofree char *with_scheme = g_strconcat ("https://", stripped, NULL);
    g_clear_pointer (&id, g_free);
    kind = ephy_nonton_parse_youtube_url (with_scheme, &id);
  }

  switch (kind) {
    case EPHY_NONTON_YT_CHANNEL:
      add_channel (channels, stripped, id, NULL, title);
      return TRUE;
    case EPHY_NONTON_YT_HANDLE:
      add_channel (channels, stripped, NULL, id, title);
      return TRUE;
    case EPHY_NONTON_YT_PLAYLIST:
      add_playlist (playlists, id, title);
      return TRUE;
    case EPHY_NONTON_YT_VIDEO:
    case EPHY_NONTON_YT_EMBED:
      add_video_item (video_items, id);
      return TRUE;
    case EPHY_NONTON_YT_HOME:
    case EPHY_NONTON_YT_SEARCH:
      return FALSE;
    case EPHY_NONTON_YT_NONE:
    default:
      break;
  }

  if (stripped[0] == '@' && stripped[1]) {
    add_channel (channels, stripped, NULL, stripped + 1, title);
    return TRUE;
  }
  if (is_channel_id (stripped) && g_strcmp0 (type_hint, "playlist") != 0) {
    add_channel (channels, stripped, stripped, NULL, title);
    return TRUE;
  }
  if (g_strcmp0 (type_hint, "channel") == 0 && is_valid_id (stripped, 1, 100)) {
    add_channel (channels, stripped, NULL, stripped, title);
    return TRUE;
  }
  if (g_strcmp0 (type_hint, "playlist") == 0 && is_valid_id (stripped, 2, 64)) {
    add_playlist (playlists, stripped, title);
    return TRUE;
  }
  if (is_video_id (stripped) && (!type_hint || g_strcmp0 (type_hint, "video") == 0)) {
    add_video_item (video_items, stripped);
    return TRUE;
  }
  if (!type_hint && is_valid_id (stripped, 13, 64) &&
      (g_str_has_prefix (stripped, "PL") || g_str_has_prefix (stripped, "OL") ||
       g_str_has_prefix (stripped, "UU") || g_str_has_prefix (stripped, "FL"))) {
    add_playlist (playlists, stripped, title);
    return TRUE;
  }
  return FALSE;
}

static void
parse_whitelist_array (JsonArray  *array,
                       const char *type_hint,
                       GPtrArray  *channels,
                       GPtrArray  *playlists,
                       GPtrArray  *video_items)
{
  for (guint i = 0; array && i < json_array_get_length (array); i++) {
    JsonNode *node = json_array_get_element (array, i);

    if (JSON_NODE_HOLDS_VALUE (node) && json_node_get_value_type (node) == G_TYPE_STRING) {
      if (!parse_whitelist_entry (json_node_get_string (node), type_hint, NULL, channels, playlists, video_items))
        g_warning ("Nonton: ignoring unrecognised whitelist entry “%s”", json_node_get_string (node));
    } else if (JSON_NODE_HOLDS_OBJECT (node)) {
      JsonObject *obj = json_node_get_object (node);
      const char *type = json_object_get_string_member_with_default (obj, "type", NULL);
      const char *title = json_object_get_string_member_with_default (obj, "title", NULL);
      const char *value = json_object_get_string_member_with_default (obj, "url", NULL);
      const char *handle;

      /* Kancil names the type "kind". */
      if (!type)
        type = json_object_get_string_member_with_default (obj, "kind", type_hint);
      if (!value)
        value = json_object_get_string_member_with_default (obj, "id", NULL);
      if (!value) {
        handle = json_object_get_string_member_with_default (obj, "handle", NULL);
        if (handle) {
          g_autofree char *with_at = handle[0] == '@' ? g_strdup (handle) : g_strconcat ("@", handle, NULL);
          parse_whitelist_entry (with_at, "channel", title, channels, playlists, video_items);
        }
        continue;
      }
      if (!parse_whitelist_entry (value, type, title, channels, playlists, video_items))
        g_warning ("Nonton: ignoring unrecognised whitelist entry “%s”", value);
    }
  }
}

static void
merge_cached_meta (GPtrArray *new_channels,
                   GPtrArray *new_playlists)
{
  /* Keep resolved ids, titles and avatars from the previous whitelist. */
  for (guint i = 0; i < new_channels->len; i++) {
    Channel *c = g_ptr_array_index (new_channels, i);

    for (guint j = 0; j < nonton->channels->len; j++) {
      Channel *old = g_ptr_array_index (nonton->channels, j);

      if (g_strcmp0 (old->source, c->source) == 0 ||
          (c->id && g_strcmp0 (old->id, c->id) == 0) ||
          (c->handle && old->handle && g_ascii_strcasecmp (old->handle, c->handle) == 0)) {
        if (!c->id)
          c->id = g_strdup (old->id);
        if (!c->handle)
          c->handle = g_strdup (old->handle);
        if (!c->title)
          c->title = g_strdup (old->title);
        c->avatar = g_strdup (old->avatar);
        c->meta_fetched = old->meta_fetched;
        break;
      }
    }
  }

  for (guint i = 0; i < new_playlists->len; i++) {
    Playlist *p = g_ptr_array_index (new_playlists, i);
    Playlist *old = find_playlist (p->id);

    if (old) {
      if (!p->title)
        p->title = g_strdup (old->title);
      p->channel_title = g_strdup (old->channel_title);
    }
  }
}

/* Replaces the whitelist with the one in @root (a JSON array, or an object
 * with "items", "channels", "playlists" and "videos" arrays). NULL clears it. */
static void
apply_whitelist (JsonNode *root)
{
  g_autoptr (GPtrArray) channels = g_ptr_array_new_with_free_func ((GDestroyNotify)channel_free);
  g_autoptr (GPtrArray) playlists = g_ptr_array_new_with_free_func ((GDestroyNotify)playlist_free);
  g_autoptr (GPtrArray) video_items = g_ptr_array_new_with_free_func (g_free);

  if (root && JSON_NODE_HOLDS_ARRAY (root)) {
    parse_whitelist_array (json_node_get_array (root), NULL, channels, playlists, video_items);
  } else if (root && JSON_NODE_HOLDS_OBJECT (root)) {
    JsonObject *obj = json_node_get_object (root);
    const char *members[] = { "items", "channels", "playlists", "videos" };
    const char *hints[] = { NULL, "channel", "playlist", "video" };

    for (guint i = 0; i < G_N_ELEMENTS (members); i++) {
      JsonNode *member = json_object_get_member (obj, members[i]);
      if (member && JSON_NODE_HOLDS_ARRAY (member))
        parse_whitelist_array (json_node_get_array (member), hints[i], channels, playlists, video_items);
    }
  } else if (root && !JSON_NODE_HOLDS_NULL (root)) {
    nonton->whitelist_error = g_strdup ("The whitelist must be a JSON object or array.");
  }

  merge_cached_meta (channels, playlists);

  g_clear_pointer (&nonton->channels, g_ptr_array_unref);
  g_clear_pointer (&nonton->playlists, g_ptr_array_unref);
  g_clear_pointer (&nonton->video_items, g_ptr_array_unref);
  nonton->channels = g_steal_pointer (&channels);
  nonton->playlists = g_steal_pointer (&playlists);
  nonton->video_items = g_steal_pointer (&video_items);

  LOG ("Nonton: whitelist has %u channels, %u playlists, %u videos",
       nonton->channels->len, nonton->playlists->len, nonton->video_items->len);
}

/* Development builds only: NONTON_WHITELIST=file replaces Kancil. */
static void
load_whitelist_file (void)
{
  g_autoptr (JsonParser) parser = json_parser_new ();
  g_autoptr (GError) error = NULL;

  g_clear_pointer (&nonton->whitelist_error, g_free);

  if (!g_file_test (nonton->whitelist_path, G_FILE_TEST_EXISTS)) {
    LOG ("Nonton: no whitelist at %s", nonton->whitelist_path);
    apply_whitelist (NULL);
  } else if (!json_parser_load_from_file (parser, nonton->whitelist_path, &error)) {
    g_warning ("Nonton: cannot read %s: %s", nonton->whitelist_path, error->message);
    nonton->whitelist_error = g_strdup (error->message);
    apply_whitelist (NULL);
  } else {
    apply_whitelist (json_parser_get_root (parser));
  }
}

/* ------------------------------------------------------------------------ */
/* Cache                                                                    */
/* ------------------------------------------------------------------------ */

static void
builder_add_string (JsonBuilder *b,
                    const char  *name,
                    const char  *value)
{
  if (!value)
    return;
  json_builder_set_member_name (b, name);
  json_builder_add_string_value (b, value);
}

static void
builder_add_video (JsonBuilder *b,
                   Video       *v)
{
  json_builder_begin_object (b);
  builder_add_string (b, "id", v->id);
  builder_add_string (b, "title", v->title);
  builder_add_string (b, "channelId", v->channel_id);
  builder_add_string (b, "channelTitle", v->channel_title);
  builder_add_string (b, "description", v->description);
  builder_add_string (b, "thumbnail", v->thumbnail);
  json_builder_set_member_name (b, "published");
  json_builder_add_int_value (b, v->published);
  json_builder_set_member_name (b, "views");
  json_builder_add_int_value (b, v->views);
  json_builder_set_member_name (b, "short");
  json_builder_add_boolean_value (b, v->is_short);

  /* Only sources that are still whitelisted. */
  json_builder_set_member_name (b, "sources");
  json_builder_begin_array (b);
  for (guint i = 0; i < v->sources->len; i++) {
    const char *s = g_ptr_array_index (v->sources, i);
    if (source_is_active (s))
      json_builder_add_string_value (b, s);
  }
  json_builder_end_array (b);
  json_builder_set_member_name (b, "positions");
  json_builder_begin_array (b);
  for (guint i = 0; i < v->sources->len; i++) {
    if (source_is_active (g_ptr_array_index (v->sources, i)))
      json_builder_add_int_value (b, g_array_index (v->positions, int, i));
  }
  json_builder_end_array (b);
  json_builder_end_object (b);
}

static char *
builder_to_string (JsonBuilder *b)
{
  g_autoptr (JsonGenerator) gen = json_generator_new ();
  g_autoptr (JsonNode) root = json_builder_get_root (b);

  json_generator_set_root (gen, root);
  return json_generator_to_data (gen, NULL);
}

static gboolean
save_cache_cb (gpointer user_data)
{
  g_autoptr (JsonBuilder) b = json_builder_new ();
  g_autoptr (GError) error = NULL;
  g_autofree char *data = NULL;
  GHashTableIter iter;
  Video *v;

  nonton->save_id = 0;

  json_builder_begin_object (b);
  json_builder_set_member_name (b, "version");
  json_builder_add_int_value (b, CACHE_VERSION);
  json_builder_set_member_name (b, "updated");
  json_builder_add_int_value (b, nonton->updated);

  json_builder_set_member_name (b, "channels");
  json_builder_begin_array (b);
  for (guint i = 0; i < nonton->channels->len; i++) {
    Channel *c = g_ptr_array_index (nonton->channels, i);
    json_builder_begin_object (b);
    builder_add_string (b, "source", c->source);
    builder_add_string (b, "id", c->id);
    builder_add_string (b, "handle", c->handle);
    builder_add_string (b, "title", c->title);
    builder_add_string (b, "avatar", c->avatar);
    json_builder_set_member_name (b, "metaFetched");
    json_builder_add_int_value (b, c->meta_fetched);
    json_builder_end_object (b);
  }
  json_builder_end_array (b);

  json_builder_set_member_name (b, "playlists");
  json_builder_begin_array (b);
  for (guint i = 0; i < nonton->playlists->len; i++) {
    Playlist *p = g_ptr_array_index (nonton->playlists, i);
    json_builder_begin_object (b);
    builder_add_string (b, "id", p->id);
    builder_add_string (b, "title", p->title);
    builder_add_string (b, "channelTitle", p->channel_title);
    json_builder_end_object (b);
  }
  json_builder_end_array (b);

  /* Only keep videos that still belong to the whitelist. */
  json_builder_set_member_name (b, "videos");
  json_builder_begin_array (b);
  g_hash_table_iter_init (&iter, nonton->videos);
  while (g_hash_table_iter_next (&iter, NULL, (gpointer *)&v)) {
    if (video_is_active (v))
      builder_add_video (b, v);
  }
  json_builder_end_array (b);
  json_builder_end_object (b);

  data = builder_to_string (b);
  if (!g_file_set_contents (nonton->cache_path, data, -1, &error))
    g_warning ("Nonton: cannot write cache %s: %s", nonton->cache_path, error->message);

  return G_SOURCE_REMOVE;
}

static void
schedule_save (void)
{
  if (!nonton->save_id)
    nonton->save_id = g_timeout_add_seconds (2, save_cache_cb, NULL);
}

static void
load_cache (void)
{
  g_autoptr (JsonParser) parser = json_parser_new ();
  JsonObject *root;
  JsonArray *array;

  if (!json_parser_load_from_file (parser, nonton->cache_path, NULL))
    return;
  if (!JSON_NODE_HOLDS_OBJECT (json_parser_get_root (parser)))
    return;
  root = json_node_get_object (json_parser_get_root (parser));
  if (json_object_get_int_member_with_default (root, "version", 0) != CACHE_VERSION)
    return;

  nonton->updated = json_object_get_int_member_with_default (root, "updated", 0);

  array = ephy_json_object_get_array (root, "channels");
  for (guint i = 0; array && i < json_array_get_length (array); i++) {
    JsonObject *o = json_array_get_object_element (array, i);
    Channel *c = g_new0 (Channel, 1);
    c->source = g_strdup (json_object_get_string_member_with_default (o, "source", NULL));
    c->id = g_strdup (json_object_get_string_member_with_default (o, "id", NULL));
    c->handle = g_strdup (json_object_get_string_member_with_default (o, "handle", NULL));
    c->title = dup_title (json_object_get_string_member_with_default (o, "title", NULL));
    c->avatar = g_strdup (json_object_get_string_member_with_default (o, "avatar", NULL));
    c->meta_fetched = json_object_get_int_member_with_default (o, "metaFetched", 0);
    g_ptr_array_add (nonton->channels, c);
  }

  array = ephy_json_object_get_array (root, "playlists");
  for (guint i = 0; array && i < json_array_get_length (array); i++) {
    JsonObject *o = json_array_get_object_element (array, i);
    Playlist *p = g_new0 (Playlist, 1);
    p->id = g_strdup (json_object_get_string_member_with_default (o, "id", NULL));
    p->title = dup_title (json_object_get_string_member_with_default (o, "title", NULL));
    p->channel_title = g_strdup (json_object_get_string_member_with_default (o, "channelTitle", NULL));
    g_ptr_array_add (nonton->playlists, p);
  }

  array = ephy_json_object_get_array (root, "videos");
  for (guint i = 0; array && i < json_array_get_length (array); i++) {
    JsonObject *o = json_array_get_object_element (array, i);
    const char *id = json_object_get_string_member_with_default (o, "id", NULL);
    JsonArray *sources = ephy_json_object_get_array (o, "sources");
    JsonArray *positions = ephy_json_object_get_array (o, "positions");
    Video *v;

    if (!is_video_id (id))
      continue;
    v = video_get_or_create (id);
    set_str (&v->title, json_object_get_string_member_with_default (o, "title", NULL));
    set_str (&v->channel_id, json_object_get_string_member_with_default (o, "channelId", NULL));
    set_str (&v->channel_title, json_object_get_string_member_with_default (o, "channelTitle", NULL));
    set_str (&v->description, json_object_get_string_member_with_default (o, "description", NULL));
    set_str (&v->thumbnail, json_object_get_string_member_with_default (o, "thumbnail", NULL));
    v->published = json_object_get_int_member_with_default (o, "published", 0);
    v->views = json_object_get_int_member_with_default (o, "views", -1);
    v->is_short = json_object_get_boolean_member_with_default (o, "short", FALSE);
    for (guint j = 0; sources && j < json_array_get_length (sources); j++) {
      int pos = positions && j < json_array_get_length (positions) ? (int)json_array_get_int_element (positions, j) : -1;
      video_add_source (v, json_array_get_string_element (sources, j), pos);
    }
  }
}

/* ------------------------------------------------------------------------ */
/* Networking                                                               */
/* ------------------------------------------------------------------------ */

typedef void (*FetchCallback) (GBytes  *body,
                               guint    status,
                               gpointer user_data);

typedef struct {
  FetchCallback callback;
  gpointer user_data;
  gboolean counts;   /* part of a refresh */
  SoupMessage *msg;
} FetchData;

static void
refresh_finished (void)
{
  gboolean again = nonton->refresh_again;

  nonton->refreshing = FALSE;
  nonton->refresh_again = FALSE;
  nonton->updated = g_get_real_time () / G_USEC_PER_SEC;
  nonton->refresh_failed = nonton->failures > 0;
  LOG ("Nonton: refresh finished, %u videos known, %d failures",
       g_hash_table_size (nonton->videos), nonton->failures);
  schedule_save ();
  push_update ();

  if (again)
    refresh ();
}

static void
fetch_done_cb (GObject      *source,
               GAsyncResult *result,
               gpointer      user_data)
{
  FetchData *data = user_data;
  g_autoptr (GError) error = NULL;
  g_autoptr (GBytes) body = NULL;
  guint status;
  gboolean ok;

  body = soup_session_send_and_read_finish (SOUP_SESSION (source), result, &error);
  status = error ? 0 : soup_message_get_status (data->msg);
  ok = status >= 200 && status < 300;
  if (error && !g_error_matches (error, G_IO_ERROR, G_IO_ERROR_CANCELLED))
    g_warning ("Nonton: request failed: %s", error->message);

  if (nonton && !g_error_matches (error, G_IO_ERROR, G_IO_ERROR_CANCELLED)) {
    if (data->counts && !ok)
      nonton->failures++;
    data->callback (ok ? body : NULL, status, data->user_data);

    if (data->counts && --nonton->outstanding == 0 && nonton->refreshing)
      refresh_finished ();
  }

  g_object_unref (data->msg);
  g_free (data);
}

static void
fetch (const char    *url,
       gboolean       counts,
       FetchCallback  callback,
       gpointer       user_data)
{
  FetchData *data;
  SoupMessage *msg = soup_message_new (SOUP_METHOD_GET, url);
  SoupMessageHeaders *headers;

  if (!msg) {
    callback (NULL, 0, user_data);
    return;
  }

  /* Skip the EU cookie consent interstitial on youtube.com pages. */
  headers = soup_message_get_request_headers (msg);
  soup_message_headers_replace (headers, "Cookie", "SOCS=CAI; CONSENT=YES+");
  soup_message_headers_replace (headers, "Accept-Language", "en-US,en;q=0.8");

  data = g_new0 (FetchData, 1);
  data->callback = callback;
  data->user_data = user_data;
  data->counts = counts;
  data->msg = msg;
  if (counts)
    nonton->outstanding++;

  soup_session_send_and_read_async (nonton->session, msg, G_PRIORITY_DEFAULT, NULL, fetch_done_cb, data);
}

static char *
decode_html_entities (const char *s)
{
  GString *out = g_string_new (NULL);

  for (const char *p = s; *p; p++) {
    if (*p == '&') {
      if (g_str_has_prefix (p, "&amp;")) {
        g_string_append_c (out, '&'); p += 4; continue;
      } else if (g_str_has_prefix (p, "&quot;")) {
        g_string_append_c (out, '"'); p += 5; continue;
      } else if (g_str_has_prefix (p, "&#39;")) {
        g_string_append_c (out, '\''); p += 4; continue;
      } else if (g_str_has_prefix (p, "&lt;")) {
        g_string_append_c (out, '<'); p += 3; continue;
      } else if (g_str_has_prefix (p, "&gt;")) {
        g_string_append_c (out, '>'); p += 3; continue;
      } else if (p[1] == '#') {
        char *end = NULL;
        gunichar c = p[2] == 'x' ? (gunichar)g_ascii_strtoull (p + 3, &end, 16)
                                 : (gunichar)g_ascii_strtoull (p + 2, &end, 10);
        if (end && *end == ';' && c != 0 && g_unichar_validate (c)) {
          g_string_append_unichar (out, c);
          p = end;
          continue;
        }
      }
    }
    g_string_append_c (out, *p);
  }
  return g_string_free (out, FALSE);
}

static char *
regex_first (const char *pattern,
             const char *subject)
{
  g_autoptr (GRegex) re = g_regex_new (pattern, G_REGEX_OPTIMIZE, 0, NULL);
  g_autoptr (GMatchInfo) info = NULL;

  if (re && g_regex_match (re, subject, 0, &info))
    return g_match_info_fetch (info, 1);
  return NULL;
}

static void fetch_channel_feed (Channel *c);

static void
channel_page_cb (GBytes  *body,
                 guint    status,
                 gpointer user_data)
{
  g_autofree char *source = user_data;   /* survives whitelist reloads */
  Channel *c = NULL;
  g_autofree char *html = NULL;
  g_autofree char *id = NULL;
  g_autofree char *handle = NULL;
  g_autofree char *title = NULL;
  g_autofree char *avatar = NULL;

  for (guint i = 0; i < nonton->channels->len; i++) {
    Channel *candidate = g_ptr_array_index (nonton->channels, i);
    if (g_strcmp0 (candidate->source, source) == 0)
      c = candidate;
  }
  if (!c)
    return;

  if (body) {
    html = g_strndup (g_bytes_get_data (body, NULL), g_bytes_get_size (body));
    id = regex_first ("\"externalId\":\"(UC[0-9A-Za-z_-]{22})\"", html);
    if (!id)
      id = regex_first ("<link rel=\"canonical\" href=\"https://www\\.youtube\\.com/channel/(UC[0-9A-Za-z_-]{22})\"", html);
    handle = regex_first ("\"vanityChannelUrl\":\"https?://www\\.youtube\\.com/@([^\"]+)\"", html);
    if (!handle)
      handle = regex_first ("\"canonicalBaseUrl\":\"/@([^\"]+)\"", html);
    title = regex_first ("<meta property=\"og:title\" content=\"([^\"]*)\"", html);
    avatar = regex_first ("<meta property=\"og:image\" content=\"([^\"]*)\"", html);
  }

  if (id && (!c->id || g_strcmp0 (c->id, id) == 0)) {
    set_str (&c->id, id);
    if (handle) {
      g_autofree char *unescaped = g_uri_unescape_string (handle, NULL);
      set_str (&c->handle, unescaped ? unescaped : handle);
    }
    if (title && *title) {
      g_autofree char *decoded = decode_html_entities (title);
      g_autofree char *clean = dup_title (decoded);
      if (clean)
        set_str (&c->title, clean);
    }
    if (avatar) {
      g_autofree char *decoded = decode_html_entities (avatar);
      set_str (&c->avatar, decoded);
    }
    c->meta_fetched = g_get_real_time () / G_USEC_PER_SEC;
  } else {
    g_warning ("Nonton: could not resolve channel “%s” (HTTP %u)", c->source, status);
  }

  if (c->id)
    fetch_channel_feed (c);
}

static gint64
parse_iso8601 (const char *s)
{
  g_autoptr (GDateTime) dt = s ? g_date_time_new_from_iso8601 (s, NULL) : NULL;
  return dt ? g_date_time_to_unix (dt) : 0;
}

static xmlNode *
child (xmlNode    *node,
       const char *name)
{
  for (xmlNode *n = node ? node->children : NULL; n; n = n->next) {
    if (n->type == XML_ELEMENT_NODE && g_strcmp0 ((const char *)n->name, name) == 0)
      return n;
  }
  return NULL;
}

static char *
child_text (xmlNode    *node,
            const char *name)
{
  xmlNode *n = child (node, name);
  xmlChar *content;
  char *ret;

  if (!n)
    return NULL;
  content = xmlNodeGetContent (n);
  ret = g_strdup ((const char *)content);
  xmlFree (content);
  return ret;
}

static char *
attr (xmlNode    *node,
      const char *name)
{
  xmlChar *value = node ? xmlGetProp (node, (const xmlChar *)name) : NULL;
  char *ret = g_strdup ((const char *)value);

  if (value)
    xmlFree (value);
  return ret;
}

/* Parses a YouTube Atom feed. Returns the number of entries, or -1. */
static int
parse_feed (GBytes     *body,
            const char *source,
            gboolean    is_playlist,
            char      **feed_title,
            char      **feed_author)
{
  g_autoptr (GHashTable) seen = g_hash_table_new (g_str_hash, g_str_equal);
  xmlDoc *doc;
  xmlNode *root;
  int count = 0;
  GHashTableIter iter;
  Video *v;

  doc = xmlReadMemory (g_bytes_get_data (body, NULL), (int)g_bytes_get_size (body), "feed.xml", "UTF-8",
                       XML_PARSE_NONET | XML_PARSE_NOERROR | XML_PARSE_NOWARNING);
  if (!doc)
    return -1;
  root = xmlDocGetRootElement (doc);
  if (!root || g_strcmp0 ((const char *)root->name, "feed") != 0) {
    xmlFreeDoc (doc);
    return -1;
  }

  *feed_title = child_text (root, "title");
  if (feed_author)
    *feed_author = child_text (child (root, "author"), "name");

  for (xmlNode *e = root->children; e; e = e->next) {
    g_autofree char *id = NULL;
    g_autofree char *link = NULL;
    g_autofree char *views = NULL;
    g_autofree char *published = NULL;
    g_autofree char *title = NULL;
    g_autofree char *channel_id = NULL;
    g_autofree char *author = NULL;
    g_autofree char *description = NULL;
    g_autofree char *thumbnail = NULL;
    xmlNode *group;

    if (e->type != XML_ELEMENT_NODE || g_strcmp0 ((const char *)e->name, "entry") != 0)
      continue;
    id = child_text (e, "videoId");
    if (!is_video_id (id))
      continue;

    v = video_get_or_create (id);
    g_hash_table_add (seen, v->id);
    video_add_source (v, source, is_playlist ? count : -1);
    count++;

    title = child_text (e, "title");
    channel_id = child_text (e, "channelId");
    author = child_text (child (e, "author"), "name");
    set_str (&v->title, title);
    if (channel_id && !g_str_has_prefix (channel_id, "UC")) {
      g_autofree char *full = g_strconcat ("UC", channel_id, NULL);
      set_str (&v->channel_id, full);
    } else {
      set_str (&v->channel_id, channel_id);
    }
    set_str (&v->channel_title, author);

    published = child_text (e, "published");
    if (published)
      v->published = parse_iso8601 (published);

    link = attr (child (e, "link"), "href");
    v->is_short = link && strstr (link, "/shorts/");

    group = child (e, "group");
    description = child_text (group, "description");
    thumbnail = attr (child (group, "thumbnail"), "url");
    set_str (&v->description, description);
    set_str (&v->thumbnail, thumbnail);
    views = attr (child (child (group, "community"), "statistics"), "views");
    if (views)
      v->views = g_ascii_strtoll (views, NULL, 10);
  }

  /* A playlist feed is the current list, so drop this source from videos
   * that were removed from the playlist. */
  if (is_playlist && count > 0) {
    g_hash_table_iter_init (&iter, nonton->videos);
    while (g_hash_table_iter_next (&iter, NULL, (gpointer *)&v)) {
      if (g_hash_table_contains (seen, v->id))
        continue;
      for (guint i = 0; i < v->sources->len; i++) {
        if (g_strcmp0 (g_ptr_array_index (v->sources, i), source) == 0) {
          g_ptr_array_remove_index (v->sources, i);
          g_array_remove_index (v->positions, i);
          break;
        }
      }
    }
  }

  xmlFreeDoc (doc);
  return count;
}

static void
channel_feed_cb (GBytes  *body,
                 guint    status,
                 gpointer user_data)
{
  g_autofree char *channel_id = user_data;
  g_autofree char *title = NULL;
  Channel *c = find_channel_by_id (channel_id);

  if (!c)
    return;
  if (!body || parse_feed (body, channel_id, FALSE, &title, NULL) < 0) {
    g_warning ("Nonton: could not load feed of channel %s (HTTP %u)", channel_id, status);
    return;
  }
  if (!c->title)
    set_str (&c->title, title);
  push_update ();
}

static void
fetch_channel_feed (Channel *c)
{
  g_autofree char *url = g_strdup_printf ("https://www.youtube.com/feeds/videos.xml?channel_id=%s", c->id);
  fetch (url, TRUE, channel_feed_cb, g_strdup (c->id));
}

static void
playlist_feed_cb (GBytes  *body,
                  guint    status,
                  gpointer user_data)
{
  g_autofree char *playlist_id = user_data;
  g_autofree char *title = NULL;
  g_autofree char *author = NULL;
  Playlist *p = find_playlist (playlist_id);

  if (!p)
    return;
  if (!body || parse_feed (body, playlist_id, TRUE, &title, &author) < 0) {
    g_warning ("Nonton: could not load playlist %s (HTTP %u)", playlist_id, status);
    p->failed = TRUE;
    return;
  }
  p->failed = FALSE;
  set_str (&p->title, title);
  set_str (&p->channel_title, author);
  push_update ();
}

typedef struct {
  char *video_id;
  gboolean is_item;  /* whitelisted directly, rather than a lookup */
} OEmbedData;

static void
finish_lookup (const char *video_id,
               gboolean    allowed)
{
  GPtrArray *replies;

  if (!allowed)
    g_hash_table_add (nonton->denied, g_strdup (video_id));

  replies = g_hash_table_lookup (nonton->lookups, video_id);
  for (guint i = 0; replies && i < replies->len; i++) {
    WebKitScriptMessageReply *reply = g_ptr_array_index (replies, i);
    g_autoptr (JSCContext) ctx = jsc_context_new ();
    g_autoptr (JSCValue) value = jsc_value_new_boolean (ctx, allowed);
    webkit_script_message_reply_return_value (reply, value);
  }
  g_hash_table_remove (nonton->lookups, video_id);
}

static void
oembed_cb (GBytes  *body,
           guint    status,
           gpointer user_data)
{
  OEmbedData *data = user_data;
  g_autoptr (JsonParser) parser = json_parser_new ();
  g_autofree char *author_id = NULL;
  JsonObject *o = NULL;
  Channel *c = NULL;
  Video *v;

  if (body && json_parser_load_from_data (parser, g_bytes_get_data (body, NULL), g_bytes_get_size (body), NULL) &&
      JSON_NODE_HOLDS_OBJECT (json_parser_get_root (parser)))
    o = json_node_get_object (json_parser_get_root (parser));

  if (o) {
    const char *author_url = json_object_get_string_member_with_default (o, "author_url", NULL);
    switch (ephy_nonton_parse_youtube_url (author_url, &author_id)) {
      case EPHY_NONTON_YT_HANDLE:
        c = find_channel_by_handle (author_id);
        break;
      case EPHY_NONTON_YT_CHANNEL:
        c = find_channel_by_id (author_id);
        break;
      default:
        break;
    }
  }

  if (o && (data->is_item || (c && c->id))) {
    v = video_get_or_create (data->video_id);
    set_str (&v->title, json_object_get_string_member_with_default (o, "title", NULL));
    set_str (&v->channel_title, json_object_get_string_member_with_default (o, "author_name", NULL));
    if (!v->thumbnail) {
      g_autofree char *thumb = g_strdup_printf ("https://i.ytimg.com/vi/%s/hqdefault.jpg", data->video_id);
      set_str (&v->thumbnail, thumb);
    }
    if (c && c->id) {
      set_str (&v->channel_id, c->id);
      video_add_source (v, c->id, -1);
    }
    if (data->is_item) {
      g_autofree char *src = g_strconcat ("video:", data->video_id, NULL);
      video_add_source (v, src, -1);
    }
    schedule_save ();
    push_update ();
  } else if (!o) {
    LOG ("Nonton: oEmbed for %s failed (HTTP %u)", data->video_id, status);
  }

  if (!data->is_item)
    finish_lookup (data->video_id, video_is_allowed (data->video_id));

  g_free (data->video_id);
  g_free (data);
}

static void
fetch_oembed (const char *video_id,
              gboolean    is_item)
{
  g_autofree char *url = g_strdup_printf ("https://www.youtube.com/oembed?format=json&url=https%%3A%%2F%%2Fwww.youtube.com%%2Fwatch%%3Fv%%3D%s", video_id);
  OEmbedData *data = g_new0 (OEmbedData, 1);

  data->video_id = g_strdup (video_id);
  data->is_item = is_item;
  fetch (url, is_item, oembed_cb, data);
}

static void
refresh (void)
{
  gint64 now = g_get_real_time () / G_USEC_PER_SEC;

  if (nonton->refreshing) {
    nonton->refresh_again = TRUE;
    return;
  }

  nonton->refreshing = TRUE;
  nonton->failures = 0;
  nonton->outstanding++;   /* guard, released below */

  for (guint i = 0; i < nonton->channels->len; i++) {
    Channel *c = g_ptr_array_index (nonton->channels, i);

    if (!c->id || !c->avatar || now - c->meta_fetched > CHANNEL_META_MAX_AGE) {
      g_autofree char *url = NULL;
      if (c->id) {
        url = g_strdup_printf ("https://www.youtube.com/channel/%s", c->id);
      } else {
        g_autofree char *escaped = g_uri_escape_string (c->handle, NULL, FALSE);
        url = g_strdup_printf ("https://www.youtube.com/@%s", escaped);
      }
      fetch (url, TRUE, channel_page_cb, g_strdup (c->source));
    } else {
      fetch_channel_feed (c);
    }
  }

  for (guint i = 0; i < nonton->playlists->len; i++) {
    Playlist *p = g_ptr_array_index (nonton->playlists, i);
    g_autofree char *url = g_strdup_printf ("https://www.youtube.com/feeds/videos.xml?playlist_id=%s", p->id);
    fetch (url, TRUE, playlist_feed_cb, g_strdup (p->id));
  }

  for (guint i = 0; i < nonton->video_items->len; i++) {
    const char *id = g_ptr_array_index (nonton->video_items, i);
    Video *v = g_hash_table_lookup (nonton->videos, id);
    g_autofree char *src = g_strconcat ("video:", id, NULL);

    if (v && v->title)
      video_add_source (v, src, -1);
    else
      fetch_oembed (id, TRUE);
  }

  push_update ();

  if (--nonton->outstanding == 0)
    refresh_finished ();
}

static gboolean
refresh_timer_cb (gpointer user_data)
{
  refresh ();
  return G_SOURCE_CONTINUE;
}

/* ------------------------------------------------------------------------ */
/* Page data and serving                                                    */
/* ------------------------------------------------------------------------ */

static const struct {
  const char *key;
  const char *text;
} page_strings[] = {
  { "home", NC_("nonton", "Home") },
  { "search", NC_("nonton", "Search") },
  { "channels", NC_("nonton", "Channels") },
  { "playlists", NC_("nonton", "Playlists") },
  { "playlist", NC_("nonton", "Playlist") },
  { "all", NC_("nonton", "All") },
  { "videos", NC_("nonton", "Videos") },
  { "shorts", NC_("nonton", "Shorts") },
  { "upNext", NC_("nonton", "Up next") },
  { "autoplay", NC_("nonton", "Autoplay") },
  /* Translators: %s is a number of views, like "1.2K". */
  { "views", NC_("nonton", "%s views") },
  /* Translators: %d is a number of videos. */
  { "videoCount", NC_("nonton", "%d videos") },
  { "noVideos", NC_("nonton", "No videos yet") },
  { "emptyTitle", NC_("nonton", "Nothing to watch yet") },
  { "emptyBody", NC_("nonton", "Ask a grown-up to add YouTube channels in the Kancil Control Center.") },
  { "emptyBodyFile", NC_("nonton", "Ask a grown-up to add YouTube channels to the whitelist file:") },
  { "loading", NC_("nonton", "Loading videos…") },
  { "checking", NC_("nonton", "Checking this video…") },
  { "notAllowedTitle", NC_("nonton", "This video isn’t in your list") },
  { "notAllowedBody", NC_("nonton", "Pick something else to watch.") },
  { "unavailable", NC_("nonton", "This video can’t be played here.") },
  { "blockedTitle", NC_("nonton", "This website isn’t available") },
  { "blockedBody", NC_("nonton", "Nonton only shows the videos chosen for you.") },
  { "backHome", NC_("nonton", "Back to Home") },
  /* Translators: %s is the search text. */
  { "resultsFor", NC_("nonton", "Results for “%s”") },
  /* Translators: %s is the search text. */
  { "noResults", NC_("nonton", "No videos match “%s”.") },
  { "showMore", NC_("nonton", "Show more") },
  { "showLess", NC_("nonton", "Show less") },
  { "offline", NC_("nonton", "Can’t refresh videos right now. Showing saved videos.") },
  { "channelNotFound", NC_("nonton", "This channel isn’t in your list") },
  { "playlistNotFound", NC_("nonton", "This playlist isn’t in your list") },
  { "whitelistError", NC_("nonton", "The whitelist file has an error:") },
  { "playAll", NC_("nonton", "Play all") },
  /* Player problems, shown over the video. */
  { "playerApiError", NC_("nonton", "Can’t load the video player. Check the internet connection.") },
  { "playerSlow", NC_("nonton", "This video is taking too long to load. Check the internet connection.") },
  { "playerStalled", NC_("nonton", "This video stopped playing.") },
  { "playerErrorBadLink", NC_("nonton", "This video link doesn’t work.") },
  { "playerErrorCantPlay", NC_("nonton", "This video can’t be played on this computer.") },
  { "playerErrorRemoved", NC_("nonton", "This video was removed or made private.") },
  /* Translators: %s is a YouTube player error number, for grown-ups. */
  { "playerErrorCode", NC_("nonton", "Error %s") },
  /* Kancil parental controls. Nonton can't be used until these are fixed. */
  { "kancilChecking", NC_("nonton", "Checking Kancil…") },
  { "kancilMissingTitle", NC_("nonton", "Kancil isn’t installed") },
  { "kancilMissingBody", NC_("nonton", "Nonton needs Kancil parental controls to know which videos you may watch. Ask a grown-up to install the kancil-service package.") },
  { "kancilDisabledTitle", NC_("nonton", "Kancil is turned off") },
  { "kancilDisabledBody", NC_("nonton", "The Kancil service is disabled, so Nonton can’t know which videos you may watch. Ask a grown-up to turn it on.") },
  { "kancilInactiveTitle", NC_("nonton", "Kancil isn’t running") },
  { "kancilInactiveBody", NC_("nonton", "The Kancil service has stopped, so Nonton can’t know which videos you may watch. Ask a grown-up to start it.") },
  { "kancilOutdatedTitle", NC_("nonton", "Kancil needs an update") },
  { "kancilOutdatedBody", NC_("nonton", "This version of Kancil can’t give Nonton a list of videos. Ask a grown-up to update the kancil-service package.") },
  { "kancilUnmanagedTitle", NC_("nonton", "This account isn’t set up yet") },
  { "kancilUnmanagedBody", NC_("nonton", "Ask a grown-up to set up this account in the Kancil Control Center.") },
  { "kancilErrorTitle", NC_("nonton", "Can’t reach Kancil") },
  { "kancilErrorBody", NC_("nonton", "Nonton couldn’t get your list of videos from Kancil. Ask a grown-up for help.") },
  { "kancilForGrownUps", NC_("nonton", "For grown-ups:") },
  { "kancilRetry", NC_("nonton", "Try Again") },
  { "kancilQuit", NC_("nonton", "Close Nonton") },
};

static const char *
page_language (void)
{
  const char * const *langs = g_get_language_names ();

  for (guint i = 0; langs[i]; i++) {
    if (g_str_has_prefix (langs[i], "id"))
      return "id";
    if (g_str_has_prefix (langs[i], "en"))
      return "en";
  }
  return "en";
}

static char *
build_page_data (void)
{
  g_autoptr (JsonBuilder) b = json_builder_new ();
  GHashTableIter iter;
  const char *denied_id;
  Video *v;

  json_builder_begin_object (b);
  builder_add_string (b, "lang", page_language ());
  builder_add_string (b, "whitelistPath", nonton->whitelist_path);
  builder_add_string (b, "whitelistError", nonton->whitelist_error);

  json_builder_set_member_name (b, "kancil");
  json_builder_begin_object (b);
  builder_add_string (b, "state", nonton->whitelist_path ? "ok" : kancil_state_names[nonton->kancil_state]);
  builder_add_string (b, "detail", nonton->kancil_detail);
  builder_add_string (b, "unit", KANCIL_UNIT);
  json_builder_end_object (b);
  json_builder_set_member_name (b, "refreshing");
  json_builder_add_boolean_value (b, nonton->refreshing);
  json_builder_set_member_name (b, "refreshFailed");
  json_builder_add_boolean_value (b, nonton->refresh_failed);
  json_builder_set_member_name (b, "updated");
  json_builder_add_int_value (b, nonton->updated);

  json_builder_set_member_name (b, "strings");
  json_builder_begin_object (b);
  for (guint i = 0; i < G_N_ELEMENTS (page_strings); i++) {
    json_builder_set_member_name (b, page_strings[i].key);
    json_builder_add_string_value (b, g_dpgettext2 (GETTEXT_PACKAGE, "nonton", page_strings[i].text));
  }
  json_builder_end_object (b);

  json_builder_set_member_name (b, "channels");
  json_builder_begin_array (b);
  for (guint i = 0; whitelist_usable () && i < nonton->channels->len; i++) {
    Channel *c = g_ptr_array_index (nonton->channels, i);
    if (!c->id)
      continue;
    json_builder_begin_object (b);
    builder_add_string (b, "id", c->id);
    builder_add_string (b, "handle", c->handle);
    builder_add_string (b, "title", c->title ? c->title : (c->handle ? c->handle : c->id));
    builder_add_string (b, "avatar", c->avatar);
    json_builder_end_object (b);
  }
  json_builder_end_array (b);

  json_builder_set_member_name (b, "playlists");
  json_builder_begin_array (b);
  for (guint i = 0; whitelist_usable () && i < nonton->playlists->len; i++) {
    Playlist *p = g_ptr_array_index (nonton->playlists, i);
    if (!p->title)
      continue;
    json_builder_begin_object (b);
    builder_add_string (b, "id", p->id);
    builder_add_string (b, "title", p->title);
    builder_add_string (b, "channelTitle", p->channel_title);
    json_builder_end_object (b);
  }
  json_builder_end_array (b);

  json_builder_set_member_name (b, "videos");
  json_builder_begin_array (b);
  g_hash_table_iter_init (&iter, nonton->videos);
  while (whitelist_usable () && g_hash_table_iter_next (&iter, NULL, (gpointer *)&v)) {
    if (v->title && video_is_active (v))
      builder_add_video (b, v);
  }
  json_builder_end_array (b);

  json_builder_set_member_name (b, "denied");
  json_builder_begin_array (b);
  g_hash_table_iter_init (&iter, nonton->denied);
  while (g_hash_table_iter_next (&iter, (gpointer *)&denied_id, NULL))
    json_builder_add_string_value (b, denied_id);
  json_builder_end_array (b);

  json_builder_end_object (b);

  return builder_to_string (b);
}

/* Makes JSON safe to embed in an inline <script> or JS expression. */
static char *
json_for_script (const char *json)
{
  GString *s = g_string_new (NULL);

  for (const char *p = json; *p; p++) {
    if (*p == '<')
      g_string_append (s, "\\u003c");
    else if (*p == '>')
      g_string_append (s, "\\u003e");
    else if (*p == '&')
      g_string_append (s, "\\u0026");
    else if ((guchar)p[0] == 0xe2 && (guchar)p[1] == 0x80 && ((guchar)p[2] == 0xa8 || (guchar)p[2] == 0xa9)) {
      g_string_append (s, (guchar)p[2] == 0xa8 ? "\\u2028" : "\\u2029");
      p += 2;
    } else
      g_string_append_c (s, *p);
  }
  return g_string_free (s, FALSE);
}

static char *
load_page_file (const char *name)
{
  const char *dir = g_getenv ("NONTON_WEB_DIR");
  g_autofree char *resource = NULL;
  g_autoptr (GBytes) bytes = NULL;
  char *contents = NULL;

  /* Development builds only: read the page straight from the source tree.
   * Release builds ignore it, so the page can't be swapped for another. */
  if (dir && *PROFILE) {
    g_autofree char *path = g_build_filename (dir, name, NULL);
    if (g_file_get_contents (path, &contents, NULL, NULL))
      return contents;
  }

  resource = g_strconcat (RESOURCE_PREFIX, name, NULL);
  bytes = g_resources_lookup_data (resource, 0, NULL);
  if (!bytes) {
    g_warning ("Nonton: missing page resource %s", resource);
    return g_strdup ("");
  }
  return g_strndup (g_bytes_get_data (bytes, NULL), g_bytes_get_size (bytes));
}

static char *
replace_once (char       *haystack,
              const char *needle,
              const char *replacement)
{
  g_auto (GStrv) parts = g_strsplit (haystack, needle, 2);
  char *result;

  if (!parts[0] || !parts[1])
    return haystack;
  result = g_strconcat (parts[0], replacement, parts[1], NULL);
  g_free (haystack);
  return result;
}

static void
view_destroyed_cb (gpointer  data,
                   GObject  *view)
{
  if (nonton)
    nonton->views = g_list_remove (nonton->views, view);
}

static void
track_view (WebKitWebView *view)
{
  if (g_list_find (nonton->views, view))
    return;
  nonton->views = g_list_prepend (nonton->views, view);
  g_object_weak_ref (G_OBJECT (view), view_destroyed_cb, NULL);
}

static void
serve_page (WebKitWebView *view,
            const char    *uri)
{
  g_autofree char *data = build_page_data ();
  g_autofree char *script_data = json_for_script (data);
  g_autofree char *css = load_page_file ("nonton.css");
  g_autofree char *js = load_page_file ("nonton.js");
  g_autofree char *style_tag = g_strconcat ("<style>", css, "</style>", NULL);
  g_autofree char *script_tag = g_strconcat ("<script>window.NONTON_DATA = ", script_data, ";</script>\n<script>", js, "</script>", NULL);
  g_autofree char *html = load_page_file ("index.html");

  html = replace_once (html, "{{LANG}}", page_language ());
  html = replace_once (html, "<!--NONTON_STYLE-->", style_tag);
  html = replace_once (html, "<!--NONTON_SCRIPT-->", script_tag);

  /* Development: keep a copy of the assembled page for debugging. */
  if (g_getenv ("NONTON_DUMP_PAGE"))
    g_file_set_contents (g_getenv ("NONTON_DUMP_PAGE"), html, -1, NULL);

  track_view (view);
  LOG ("Nonton: serving %s", uri);
  webkit_web_view_load_alternate_html (view, html, uri, uri);
}

static gboolean
push_update_cb (gpointer user_data)
{
  g_autofree char *data = NULL;
  g_autofree char *safe = NULL;
  g_autofree char *script = NULL;

  nonton->push_id = 0;
  if (!nonton->views)
    return G_SOURCE_REMOVE;

  data = build_page_data ();
  safe = json_for_script (data);
  script = g_strdup_printf ("window.nontonUpdate && window.nontonUpdate(%s);", safe);
  for (GList *l = nonton->views; l; l = l->next) {
    if (ephy_nonton_is_nonton_uri (webkit_web_view_get_uri (l->data)))
      webkit_web_view_evaluate_javascript (l->data, script, -1, NULL, NULL, NULL, NULL, NULL);
  }
  return G_SOURCE_REMOVE;
}

static void
push_update (void)
{
  if (!nonton->push_id)
    nonton->push_id = g_timeout_add (300, push_update_cb, NULL);
}

typedef struct {
  WebKitWebView *view;
  char *uri;
} NavigateData;

static void
navigate_cb (GObject      *source,
             GAsyncResult *result,
             gpointer      user_data)
{
  NavigateData *data = user_data;
  g_autoptr (JSCValue) value = webkit_web_view_evaluate_javascript_finish (WEBKIT_WEB_VIEW (source), result, NULL);

  /* The page could not navigate in place, so load it again. */
  if (nonton && (!value || !jsc_value_to_boolean (value)))
    serve_page (data->view, data->uri);

  g_object_unref (data->view);
  g_free (data->uri);
  g_free (data);
}

/* Shows @path of the local page in @view: in place through pushState when
 * the page is already loaded, so Back/Forward keep working. */
static void
navigate_to (WebKitWebView *view,
             const char    *path,
             gboolean       force_load)
{
  g_autofree char *uri = g_strconcat ("https://" EPHY_NONTON_HOST, path, NULL);
  g_autoptr (JsonNode) node = NULL;
  g_autofree char *quoted = NULL;
  g_autofree char *safe = NULL;
  g_autofree char *script = NULL;
  NavigateData *data;

  if (force_load || !ephy_nonton_is_nonton_uri (webkit_web_view_get_uri (view)) ||
      webkit_web_view_is_loading (view)) {
    serve_page (view, uri);
    return;
  }

  node = json_node_new (JSON_NODE_VALUE);
  json_node_set_string (node, path);
  quoted = json_to_string (node, FALSE);
  safe = json_for_script (quoted);
  script = g_strdup_printf ("!!(window.nontonNavigate && window.nontonNavigate(%s))", safe);

  data = g_new0 (NavigateData, 1);
  data->view = g_object_ref (view);
  data->uri = g_strdup (uri);
  webkit_web_view_evaluate_javascript (view, script, -1, NULL, NULL, NULL, navigate_cb, data);
}

static char *
path_and_query (const char *uri)
{
  g_autoptr (GUri) guri = g_uri_parse (uri, G_URI_FLAGS_ENCODED, NULL);
  const char *path;
  const char *query;

  if (!guri)
    return g_strdup ("/");
  path = g_uri_get_path (guri);
  query = g_uri_get_query (guri);
  return g_strconcat (path && *path ? path : "/", query ? "?" : "", query ? query : "", NULL);
}

/* ------------------------------------------------------------------------ */
/* Messages from the page                                                   */
/* ------------------------------------------------------------------------ */

static gboolean
script_message_cb (WebKitUserContentManager *ucm,
                   JSCValue                 *value,
                   WebKitScriptMessageReply *reply,
                   gpointer                  user_data)
{
  g_autoptr (JSCValue) type_value = NULL;
  g_autoptr (JSCValue) result = NULL;
  g_autofree char *type = NULL;

  if (!nonton || !jsc_value_is_object (value))
    return FALSE;

  type_value = jsc_value_object_get_property (value, "type");
  type = jsc_value_to_string (type_value);

  if (g_strcmp0 (type, "lookup") == 0) {
    /* Is this video from a whitelisted channel, even though it is not in
     * the channel's RSS feed? Answered through oEmbed. */
    g_autoptr (JSCValue) id_value = jsc_value_object_get_property (value, "id");
    g_autofree char *id = jsc_value_to_string (id_value);
    GPtrArray *replies;

    /* Kancil hasn't answered yet: don't know (null), so the page keeps
     * waiting instead of calling the video "not in your list". */
    if (!whitelist_usable () && nonton->kancil_state == KANCIL_CHECKING) {
      result = jsc_value_new_null (jsc_value_get_context (value));
      webkit_script_message_reply_return_value (reply, result);
      return TRUE;
    }

    if (!whitelist_usable () || !is_video_id (id) || video_is_allowed (id) || g_hash_table_contains (nonton->denied, id)) {
      result = jsc_value_new_boolean (jsc_value_get_context (value), video_is_allowed (id));
      webkit_script_message_reply_return_value (reply, result);
      return TRUE;
    }

    replies = g_hash_table_lookup (nonton->lookups, id);
    if (!replies) {
      replies = g_ptr_array_new_with_free_func ((GDestroyNotify)webkit_script_message_reply_unref);
      g_hash_table_insert (nonton->lookups, g_strdup (id), replies);
      fetch_oembed (id, FALSE);
    }
    g_ptr_array_add (replies, webkit_script_message_reply_ref (reply));
    return TRUE;
  }

  if (g_strcmp0 (type, "refresh") == 0) {
    refresh ();
  } else if (g_strcmp0 (type, "restart") == 0) {
    g_autoptr (JSCValue) url_value = jsc_value_object_get_property (value, "url");
    g_autofree char *url = jsc_value_to_string (url_value);

    result = jsc_value_new_boolean (jsc_value_get_context (value),
                                    restart_web_process (view_for_ucm (ucm), url));
    webkit_script_message_reply_return_value (reply, result);
    return TRUE;
  } else if (g_strcmp0 (type, "kancil-retry") == 0) {
    kancil_check ();
  } else if (g_strcmp0 (type, "quit") == 0) {
    /* Only offered while Kancil blocks the page. */
    if (!whitelist_usable ())
      g_application_quit (g_application_get_default ());
  } else if (g_strcmp0 (type, "warn") == 0) {
    g_autoptr (JSCValue) msg = jsc_value_object_get_property (value, "message");
    g_autofree char *text = jsc_value_to_string (msg);
    g_warning ("Nonton page: %s", text);
  } else if (g_strcmp0 (type, "log") == 0) {
    g_autoptr (JSCValue) msg = jsc_value_object_get_property (value, "message");
    g_autofree char *text = jsc_value_to_string (msg);
    LOG ("Nonton page: %s", text);
    if (g_getenv ("NONTON_DEBUG"))
      g_message ("Nonton page: %s", text);
  }

  result = jsc_value_new_null (jsc_value_get_context (value));
  webkit_script_message_reply_return_value (reply, result);
  return TRUE;
}

/* The web process behind a Nonton page can end up unable to load YouTube's
 * player after running for days (seen after 3 days with sleep and network
 * changes), while a new one works at once. The page asks for a new web
 * process when the player still isn't ready after a quiet rebuild. */

static WebKitWebView *
view_for_ucm (WebKitUserContentManager *ucm)
{
  for (GList *l = nonton->views; l; l = l->next) {
    if (webkit_web_view_get_user_content_manager (l->data) == ucm)
      return l->data;
  }
  return NULL;
}

static gboolean
too_soon (GObject    *object,
          const char *key,
          int         min_secs)
{
  gint64 now = g_get_monotonic_time ();
  gint64 *last = g_object_get_data (object, key);

  if (last && now - *last < (gint64)min_secs * G_USEC_PER_SEC)
    return TRUE;
  last = g_new (gint64, 1);
  *last = now;
  g_object_set_data_full (object, key, last, g_free);
  return FALSE;
}

static gboolean
terminate_web_process_cb (gpointer data)
{
  webkit_web_view_terminate_web_process (data);
  return G_SOURCE_REMOVE;
}

static gboolean
restart_web_process (WebKitWebView *view,
                     const char    *uri)
{
  if (!view || !ephy_nonton_is_nonton_uri (uri))
    return FALSE;
  if (too_soon (G_OBJECT (view), "nonton-restarted-at", RESTART_WEB_PROCESS_MIN_SECS))
    return FALSE;

  g_warning ("Nonton: restarting the web process for %s", uri);
  g_object_set_data_full (G_OBJECT (view), "nonton-reload-uri", g_strdup (uri), g_free);
  /* After the reply has reached the page. */
  g_idle_add_full (G_PRIORITY_DEFAULT_IDLE, terminate_web_process_cb,
                   g_object_ref (view), g_object_unref);
  return TRUE;
}

/* The window showing @view was minimized (or hidden by the compositor) or
 * shown again. The page pauses the video, and resumes it if it paused it. */
void
ephy_nonton_set_window_hidden (WebKitWebView *view,
                               gboolean       hidden)
{
  if (!nonton || !ephy_nonton_is_nonton_uri (webkit_web_view_get_uri (view)))
    return;

  LOG ("Nonton: window %s", hidden ? "hidden" : "shown");
  webkit_web_view_evaluate_javascript (view,
                                      hidden ? "window.nontonSetHidden && window.nontonSetHidden(true)"
                                             : "window.nontonSetHidden && window.nontonSetHidden(false)",
                                      -1, NULL, NULL, NULL, NULL, NULL);
}

/* Called when the web process behind @view ended (crash, kill or our own
 * restart). Returns the Nonton address to load instead of the crash page,
 * or NULL. */
char *
ephy_nonton_reload_after_termination (WebKitWebView *view,
                                      const char    *address)
{
  g_autofree char *uri = NULL;

  if (!nonton)
    return NULL;

  uri = g_strdup (g_object_get_data (G_OBJECT (view), "nonton-reload-uri"));
  g_object_set_data (G_OBJECT (view), "nonton-reload-uri", NULL);
  if (!uri && ephy_nonton_is_nonton_uri (address))
    uri = g_strdup (address);
  if (!uri)
    return NULL;

  if (too_soon (G_OBJECT (view), "nonton-reloaded-at", RELOAD_AFTER_TERMINATION_MIN_SECS)) {
    g_warning ("Nonton: web process ended again within %d s, not reloading", RELOAD_AFTER_TERMINATION_MIN_SECS);
    return NULL;
  }
  g_warning ("Nonton: web process of view %p ended, reloading %s", view, uri);
  return g_steal_pointer (&uri);
}

static void
ucm_destroyed_cb (gpointer  data,
                  GObject  *ucm)
{
  if (nonton)
    g_ptr_array_remove (nonton->ucms, ucm);
}

void
ephy_nonton_register_ucm (WebKitUserContentManager *ucm)
{
  if (!nonton)
    return;

  /* Registered in the main world so the page's own script can use it. The
   * handler only answers questions about the whitelist, and every other
   * website is blocked anyway. */
  webkit_user_content_manager_register_script_message_handler_with_reply (ucm, "nonton", NULL);
  g_signal_connect (ucm, "script-message-with-reply-received::nonton", G_CALLBACK (script_message_cb), NULL);
  g_ptr_array_add (nonton->ucms, ucm);
  g_object_weak_ref (G_OBJECT (ucm), ucm_destroyed_cb, NULL);
}

/* ------------------------------------------------------------------------ */
/* Navigation gate                                                          */
/* ------------------------------------------------------------------------ */

gboolean
ephy_nonton_is_active (void)
{
  return nonton != NULL;
}

/* Remembers that the browser itself (address bar, command line, new tab)
 * asked @view to load @uri, so the policy decision for it is known to be a
 * top-level navigation. WebKit does not tell which frame a decision is for. */
void
ephy_nonton_note_browser_load (WebKitWebView *view,
                               const char    *uri)
{
  if (!nonton || !uri)
    return;
  g_object_set_data_full (G_OBJECT (view), "nonton-browser-load", g_strdup (uri), g_free);
}

static char *
uri_key (const char *uri)
{
  g_autoptr (GUri) guri = g_uri_parse (uri, G_URI_FLAGS_ENCODED | G_URI_FLAGS_PARSE_RELAXED, NULL);
  const char *path;
  gsize len;
  char *key;

  if (!guri || !g_uri_get_host (guri))
    return g_strdup (uri);
  path = g_uri_get_path (guri);
  key = g_strconcat (g_uri_get_host (guri), path, g_uri_get_query (guri) ? "?" : "", g_uri_get_query (guri), NULL);
  len = strlen (key);
  if (len && key[len - 1] == '/')
    key[len - 1] = '\0';
  return key;
}

static gboolean
is_browser_load (WebKitWebView *view,
                 const char    *uri)
{
  const char *expected = g_object_get_data (G_OBJECT (view), "nonton-browser-load");
  g_autofree char *a = NULL;
  g_autofree char *b = NULL;

  if (!expected)
    return FALSE;
  a = uri_key (expected);
  b = uri_key (uri);
  if (g_ascii_strcasecmp (a, b) != 0)
    return FALSE;
  g_object_set_data (G_OBJECT (view), "nonton-browser-load", NULL);
  return TRUE;
}

static gboolean
web_policy_is_open (void)
{
  g_autofree char *policy = g_settings_get_string (EPHY_SETTINGS_MAIN, EPHY_PREFS_NONTON_WEB_POLICY);
  return g_strcmp0 (policy, "open") == 0;
}

gboolean
ephy_nonton_decide_policy (WebKitWebView            *view,
                           WebKitPolicyDecision     *decision,
                           WebKitPolicyDecisionType  type)
{
  WebKitNavigationAction *action;
  WebKitNavigationType nav_type;
  const char *uri;
  const char *view_uri;
  gboolean in_nonton;
  gboolean user_action;
  g_autofree char *id = NULL;
  g_autofree char *path = NULL;
  EphyNontonYouTubeKind kind;

  if (!nonton)
    return FALSE;

  action = webkit_navigation_policy_decision_get_navigation_action (WEBKIT_NAVIGATION_POLICY_DECISION (decision));
  nav_type = webkit_navigation_action_get_navigation_type (action);
  uri = webkit_uri_request_get_uri (webkit_navigation_action_get_request (action));
  view_uri = webkit_web_view_get_uri (view);
  in_nonton = ephy_nonton_is_nonton_uri (view_uri);

  /* WebKit also asks about navigations inside iframes, without saying which
   * frame they are for. Navigations started by the user or the browser are
   * treated as top-level; script-driven ones inside our page are frames. */
  user_action = type == WEBKIT_POLICY_DECISION_TYPE_NEW_WINDOW_ACTION ||
                nav_type != WEBKIT_NAVIGATION_TYPE_OTHER ||
                is_browser_load (view, uri) ||
                webkit_navigation_action_is_user_gesture (action) ||
                !in_nonton;

  LOG ("Nonton: decide type=%d nav=%d user=%d view=%s uri=%s", type, nav_type, user_action, view_uri, uri);

  if (!uri)
    return FALSE;

  /* Blank frames (the YouTube iframe API starts with about:blank). Inside
   * our page they are allowed here and now: returning FALSE would let
   * Epiphany queue them until the ad blocker's filters are ready, which
   * can take many seconds (or until a failed download gives up). */
  if (g_str_equal (uri, "about:blank") || g_str_equal (uri, "about:srcdoc")) {
    if (!ephy_nonton_is_nonton_uri (webkit_web_view_get_uri (view)))
      return FALSE;
    webkit_policy_decision_use (decision);
    return TRUE;
  }

  if (ephy_nonton_is_nonton_uri (uri)) {
    path = path_and_query (uri);
    webkit_policy_decision_ignore (decision);
    navigate_to (view, path,
                 type == WEBKIT_POLICY_DECISION_TYPE_NAVIGATION_ACTION &&
                 (nav_type == WEBKIT_NAVIGATION_TYPE_RELOAD || nav_type == WEBKIT_NAVIGATION_TYPE_BACK_FORWARD));
    return TRUE;
  }

  kind = ephy_nonton_parse_youtube_url (uri, &id);

  /* The embedded player inside our page may load whitelisted videos only. */
  if (kind == EPHY_NONTON_YT_EMBED && in_nonton && type == WEBKIT_POLICY_DECISION_TYPE_NAVIGATION_ACTION && !user_action) {
    if (video_is_allowed (id)) {
      /* Allow it here: Epiphany would hold it until the ad blocker's
       * filters are ready (seen: 17 s on a machine whose filter download
       * fails). The filters still apply to the player's own requests. */
      webkit_policy_decision_use (decision);
      return TRUE;
    }
    LOG ("Nonton: blocked embed of %s", id);
    webkit_policy_decision_ignore (decision);
    return TRUE;
  }

  if (!user_action) {
    /* Other script-driven loads in frames of our page. */
    if (web_policy_is_open ())
      return FALSE;
    webkit_policy_decision_ignore (decision);
    return TRUE;
  }

  if (kind != EPHY_NONTON_YT_NONE) {
    path = nonton_path_for_youtube (kind, id);
    webkit_policy_decision_ignore (decision);
    navigate_to (view, path, FALSE);
    return TRUE;
  }

  if (web_policy_is_open () && ephy_embed_utils_address_has_web_scheme (uri))
    return FALSE;

  webkit_policy_decision_ignore (decision);

  /* Epiphany's own start pages lead to Nonton's home page. */
  if (g_str_has_prefix (uri, "ephy-about:") || g_str_has_prefix (uri, "about:")) {
    navigate_to (view, "/", FALSE);
    return TRUE;
  }

  LOG ("Nonton: blocked %s", uri);
  {
    g_autofree char *escaped = g_uri_escape_string (uri, NULL, FALSE);
    path = g_strdup_printf ("/blocked?url=%s", escaped);
  }
  navigate_to (view, path, FALSE);
  return TRUE;
}

/* ------------------------------------------------------------------------ */
/* Setup                                                                    */
/* ------------------------------------------------------------------------ */

static gboolean
whitelist_changed_timeout_cb (gpointer user_data)
{
  nonton->monitor_timeout_id = 0;
  load_whitelist_file ();
  schedule_save ();
  push_update ();
  refresh ();
  return G_SOURCE_REMOVE;
}

static void
whitelist_changed_cb (GFileMonitor      *monitor,
                      GFile             *file,
                      GFile             *other_file,
                      GFileMonitorEvent  event,
                      gpointer           user_data)
{
  if (event != G_FILE_MONITOR_EVENT_CHANGES_DONE_HINT &&
      event != G_FILE_MONITOR_EVENT_CREATED &&
      event != G_FILE_MONITOR_EVENT_DELETED &&
      event != G_FILE_MONITOR_EVENT_RENAMED &&
      event != G_FILE_MONITOR_EVENT_MOVED_IN)
    return;

  g_clear_handle_id (&nonton->monitor_timeout_id, g_source_remove);
  nonton->monitor_timeout_id = g_timeout_add (500, whitelist_changed_timeout_cb, NULL);
}

/* ------------------------------------------------------------------------ */
/* Kancil parental controls                                                 */
/* ------------------------------------------------------------------------ */

/* Nonton is only usable while kancild hands out this user's list. The check
 * runs at startup, whenever kancild appears or goes away, when it says this
 * user's policy changed, and every KANCIL_POLL_SECS (enabling or disabling
 * the unit sends no signal we can rely on). */

static void
kancil_set_state (KancilState  state,
                  const char  *detail)
{
  if (state == nonton->kancil_state && g_strcmp0 (detail, nonton->kancil_detail) == 0)
    return;

  LOG ("Nonton: Kancil is %s%s%s", kancil_state_names[state], detail ? ": " : "", detail ? detail : "");
  nonton->kancil_state = state;
  set_str (&nonton->kancil_detail, detail);
  if (state != KANCIL_OK)
    g_clear_pointer (&nonton->kancil_list, g_free);
  push_update ();
}

static gboolean
is_cancelled (GError *error)
{
  return g_error_matches (error, G_IO_ERROR, G_IO_ERROR_CANCELLED);
}

static void
allow_list_cb (GObject      *source,
               GAsyncResult *result,
               gpointer      user_data)
{
  g_autoptr (GError) error = NULL;
  g_autoptr (GVariant) ret = NULL;
  g_autoptr (JsonParser) parser = NULL;
  const char *json;
  JsonNode *root;

  ret = g_dbus_connection_call_finish (G_DBUS_CONNECTION (source), result, &error);
  if (is_cancelled (error) || !nonton)
    return;

  if (error) {
    if (g_error_matches (error, G_DBUS_ERROR, G_DBUS_ERROR_UNKNOWN_METHOD)) {
      kancil_set_state (KANCIL_OUTDATED, NULL);
    } else if (g_error_matches (error, G_DBUS_ERROR, G_DBUS_ERROR_SERVICE_UNKNOWN) ||
               g_error_matches (error, G_DBUS_ERROR, G_DBUS_ERROR_NAME_HAS_NO_OWNER)) {
      kancil_set_state (KANCIL_INACTIVE, NULL);
    } else {
      g_dbus_error_strip_remote_error (error);
      kancil_set_state (KANCIL_ERROR, error->message);
    }
    return;
  }

  g_variant_get (ret, "(&s)", &json);
  parser = json_parser_new ();
  if (!json_parser_load_from_data (parser, json, -1, &error)) {
    kancil_set_state (KANCIL_ERROR, error->message);
    return;
  }

  root = json_parser_get_root (parser);
  if (!root || JSON_NODE_HOLDS_NULL (root)) {
    kancil_set_state (KANCIL_UNMANAGED, NULL);
    return;
  }
  if (!JSON_NODE_HOLDS_ARRAY (root)) {
    kancil_set_state (KANCIL_ERROR, "GetYoutubeAllowList() did not return a list");
    return;
  }

  if (nonton->kancil_state == KANCIL_OK && g_strcmp0 (json, nonton->kancil_list) == 0)
    return;

  g_clear_pointer (&nonton->whitelist_error, g_free);
  apply_whitelist (root);
  set_str (&nonton->kancil_list, json);
  kancil_set_state (KANCIL_OK, NULL);
  push_update ();
  schedule_save ();
  refresh ();
}

static void
kancil_get_allow_list (void)
{
  if (!nonton->kancil_running) {
    kancil_set_state (KANCIL_INACTIVE, NULL);
    return;
  }

  /* Never auto-start kancild: a disabled service must stay off. */
  g_dbus_connection_call (nonton->kancil_conn,
                          KANCIL_BUS_NAME, KANCIL_OBJECT_PATH, KANCIL_INTERFACE,
                          "GetYoutubeAllowList", NULL, G_VARIANT_TYPE ("(s)"),
                          G_DBUS_CALL_FLAGS_NO_AUTO_START, 10000,
                          nonton->kancil_cancellable, allow_list_cb, NULL);
}

static void
unit_file_state_cb (GObject      *source,
                    GAsyncResult *result,
                    gpointer      user_data)
{
  g_autoptr (GError) error = NULL;
  g_autoptr (GVariant) ret = NULL;
  const char *state;

  ret = g_dbus_connection_call_finish (G_DBUS_CONNECTION (source), result, &error);
  if (is_cancelled (error) || !nonton)
    return;

  if (error) {
    g_autofree char *remote = g_dbus_error_get_remote_error (error);

    if (g_strcmp0 (remote, "org.freedesktop.DBus.Error.FileNotFound") == 0 ||
        g_strcmp0 (remote, "org.freedesktop.systemd1.NoSuchUnit") == 0) {
      kancil_set_state (KANCIL_MISSING, NULL);
      return;
    }
    /* No systemd to ask: rely on kancild itself. */
    LOG ("Nonton: cannot ask systemd about %s: %s", KANCIL_UNIT, error->message);
    kancil_get_allow_list ();
    return;
  }

  g_variant_get (ret, "(&s)", &state);
  if (!g_str_has_prefix (state, "enabled") &&
      g_strcmp0 (state, "static") != 0 &&
      g_strcmp0 (state, "generated") != 0 &&
      g_strcmp0 (state, "alias") != 0 &&
      g_strcmp0 (state, "transient") != 0) {
    kancil_set_state (KANCIL_DISABLED, state);
    return;
  }

  kancil_get_allow_list ();
}

static void
kancil_check (void)
{
  if (!nonton || nonton->whitelist_path)
    return;

  if (!nonton->kancil_conn) {
    kancil_set_state (KANCIL_ERROR, "No D-Bus connection");
    return;
  }

  g_cancellable_cancel (nonton->kancil_cancellable);
  g_clear_object (&nonton->kancil_cancellable);
  nonton->kancil_cancellable = g_cancellable_new ();

  if (nonton->kancil_bus != G_BUS_TYPE_SYSTEM) {
    /* Development daemon on the session bus: there is no unit to check. */
    kancil_get_allow_list ();
    return;
  }

  g_dbus_connection_call (nonton->kancil_conn,
                          "org.freedesktop.systemd1", "/org/freedesktop/systemd1",
                          "org.freedesktop.systemd1.Manager", "GetUnitFileState",
                          g_variant_new ("(s)", KANCIL_UNIT), G_VARIANT_TYPE ("(s)"),
                          G_DBUS_CALL_FLAGS_NONE, 10000,
                          nonton->kancil_cancellable, unit_file_state_cb, NULL);
}

static void
kancil_appeared_cb (GDBusConnection *connection,
                    const char      *name,
                    const char      *owner,
                    gpointer         user_data)
{
  nonton->kancil_running = TRUE;
  kancil_check ();
}

static void
kancil_vanished_cb (GDBusConnection *connection,
                    const char      *name,
                    gpointer         user_data)
{
  nonton->kancil_running = FALSE;
  kancil_check ();
}

static void
kancil_policy_changed_cb (GDBusConnection *connection,
                          const char      *sender,
                          const char      *object_path,
                          const char      *interface,
                          const char      *signal,
                          GVariant        *parameters,
                          gpointer         user_data)
{
  kancil_check ();
}

static gboolean
kancil_poll_cb (gpointer user_data)
{
  kancil_check ();
  return G_SOURCE_CONTINUE;
}

static void
kancil_start (void)
{
  g_autoptr (GError) error = NULL;

  nonton->kancil_bus = G_BUS_TYPE_SYSTEM;
  /* Development builds can talk to `make run-dev` in kancil-service. */
  if (*PROFILE && g_strcmp0 (g_getenv ("KANCIL_BUS"), "session") == 0)
    nonton->kancil_bus = G_BUS_TYPE_SESSION;

  nonton->kancil_conn = g_bus_get_sync (nonton->kancil_bus, NULL, &error);
  if (!nonton->kancil_conn) {
    kancil_set_state (KANCIL_ERROR, error->message);
    return;
  }

  nonton->kancil_signal_id =
    g_dbus_connection_signal_subscribe (nonton->kancil_conn, KANCIL_BUS_NAME,
                                        KANCIL_INTERFACE, "PolicyChanged", KANCIL_OBJECT_PATH,
                                        g_get_user_name (), G_DBUS_SIGNAL_FLAGS_NONE,
                                        kancil_policy_changed_cb, NULL, NULL);
  /* The first callback runs the first check. */
  nonton->kancil_watch_id =
    g_bus_watch_name_on_connection (nonton->kancil_conn, KANCIL_BUS_NAME,
                                    G_BUS_NAME_WATCHER_FLAGS_NONE,
                                    kancil_appeared_cb, kancil_vanished_cb, NULL, NULL);
  nonton->kancil_poll_id = g_timeout_add_seconds (KANCIL_POLL_SECS, kancil_poll_cb, NULL);
}

static void
kancil_stop (void)
{
  g_cancellable_cancel (nonton->kancil_cancellable);
  g_clear_object (&nonton->kancil_cancellable);
  g_clear_handle_id (&nonton->kancil_poll_id, g_source_remove);
  g_clear_handle_id (&nonton->kancil_watch_id, g_bus_unwatch_name);
  if (nonton->kancil_signal_id)
    g_dbus_connection_signal_unsubscribe (nonton->kancil_conn, nonton->kancil_signal_id);
  nonton->kancil_signal_id = 0;
  g_clear_object (&nonton->kancil_conn);
  g_clear_pointer (&nonton->kancil_detail, g_free);
  g_clear_pointer (&nonton->kancil_list, g_free);
}

void
ephy_nonton_init (void)
{
  g_autoptr (GFile) file = NULL;
  g_autofree char *dir = NULL;

  if (nonton)
    return;

  nonton = g_new0 (Nonton, 1);
  nonton->channels = g_ptr_array_new_with_free_func ((GDestroyNotify)channel_free);
  nonton->playlists = g_ptr_array_new_with_free_func ((GDestroyNotify)playlist_free);
  nonton->video_items = g_ptr_array_new_with_free_func (g_free);
  nonton->videos = g_hash_table_new_full (g_str_hash, g_str_equal, NULL, (GDestroyNotify)video_free);
  nonton->denied = g_hash_table_new_full (g_str_hash, g_str_equal, g_free, NULL);
  nonton->lookups = g_hash_table_new_full (g_str_hash, g_str_equal, g_free, (GDestroyNotify)g_ptr_array_unref);
  nonton->ucms = g_ptr_array_new ();

  /* The whitelist comes from Kancil. Development builds may use a local
   * file instead; release builds ignore NONTON_WHITELIST, so a child can't
   * swap in their own list. */
  if (*PROFILE && g_getenv ("NONTON_WHITELIST"))
    nonton->whitelist_path = g_strdup (g_getenv ("NONTON_WHITELIST"));
  nonton->cache_path = g_build_filename (ephy_profile_dir (), "nonton-cache.json", NULL);

  nonton->session = soup_session_new_with_options ("timeout", 30,
                                                   "user-agent", ephy_user_agent_get (),
                                                   "max-conns-per-host", 4,
                                                   NULL);

  load_cache ();

  if (nonton->whitelist_path) {
    load_whitelist_file ();
    dir = g_path_get_dirname (nonton->whitelist_path);
    g_mkdir_with_parents (dir, 0700);
    file = g_file_new_for_path (nonton->whitelist_path);
    nonton->monitor = g_file_monitor_file (file, G_FILE_MONITOR_WATCH_MOVES, NULL, NULL);
    if (nonton->monitor)
      g_signal_connect (nonton->monitor, "changed", G_CALLBACK (whitelist_changed_cb), NULL);
  } else {
    /* Until Kancil answers, the cached channels only provide metadata. */
    nonton->kancil_state = KANCIL_CHECKING;
    kancil_start ();
  }

  refresh ();
  nonton->refresh_timer_id = g_timeout_add_seconds (REFRESH_INTERVAL_SECS, refresh_timer_cb, NULL);
}

void
ephy_nonton_shutdown (void)
{
  if (!nonton)
    return;

  if (nonton->save_id) {
    g_source_remove (nonton->save_id);
    save_cache_cb (NULL);
  }

  g_clear_handle_id (&nonton->refresh_timer_id, g_source_remove);
  g_clear_handle_id (&nonton->monitor_timeout_id, g_source_remove);
  g_clear_handle_id (&nonton->push_id, g_source_remove);
  g_clear_object (&nonton->monitor);
  kancil_stop ();
  soup_session_abort (nonton->session);
  g_clear_object (&nonton->session);

  for (GList *l = nonton->views; l; l = l->next)
    g_object_weak_unref (l->data, view_destroyed_cb, NULL);
  g_list_free (nonton->views);
  for (guint i = 0; i < nonton->ucms->len; i++)
    g_object_weak_unref (g_ptr_array_index (nonton->ucms, i), ucm_destroyed_cb, NULL);
  g_ptr_array_unref (nonton->ucms);

  g_ptr_array_unref (nonton->channels);
  g_ptr_array_unref (nonton->playlists);
  g_ptr_array_unref (nonton->video_items);
  g_hash_table_unref (nonton->videos);
  g_hash_table_unref (nonton->denied);
  g_hash_table_unref (nonton->lookups);
  g_free (nonton->whitelist_path);
  g_free (nonton->cache_path);
  g_free (nonton->whitelist_error);
  g_clear_pointer (&nonton, g_free);
}
