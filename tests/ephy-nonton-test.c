/* -*- Mode: C; tab-width: 2; indent-tabs-mode: nil; c-basic-offset: 2 -*- */
/*
 *  Tests for Nonton's YouTube URL parsing, which decides what the kids'
 *  browser rewrites, allows and blocks.
 *
 *  This program is free software: you can redistribute it and/or modify
 *  it under the terms of the GNU General Public License as published by
 *  the Free Software Foundation, either version 3 of the License, or
 *  (at your option) any later version.
 */

#include "config.h"
#include "ephy-nonton.h"

#include <glib.h>

static void
test_parse_youtube_url (void)
{
  static const struct {
    const char *url;
    EphyNontonYouTubeKind kind;
    const char *id;
  } cases[] = {
    { "https://www.youtube.com/watch?v=dQw4w9WgXcQ", EPHY_NONTON_YT_VIDEO, "dQw4w9WgXcQ" },
    { "https://www.youtube.com/watch?feature=share&v=dQw4w9WgXcQ&t=42", EPHY_NONTON_YT_VIDEO, "dQw4w9WgXcQ" },
    { "https://m.youtube.com/watch?v=dQw4w9WgXcQ&list=PL123", EPHY_NONTON_YT_VIDEO, "dQw4w9WgXcQ" },
    { "https://music.youtube.com/watch?v=dQw4w9WgXcQ", EPHY_NONTON_YT_VIDEO, "dQw4w9WgXcQ" },
    { "https://youtu.be/dQw4w9WgXcQ?si=abc", EPHY_NONTON_YT_VIDEO, "dQw4w9WgXcQ" },
    { "https://www.youtube.com/shorts/dQw4w9WgXcQ", EPHY_NONTON_YT_VIDEO, "dQw4w9WgXcQ" },
    { "https://www.youtube.com/live/dQw4w9WgXcQ", EPHY_NONTON_YT_VIDEO, "dQw4w9WgXcQ" },
    { "https://www.youtube.com/embed/dQw4w9WgXcQ?rel=0", EPHY_NONTON_YT_EMBED, "dQw4w9WgXcQ" },
    { "https://www.youtube-nocookie.com/embed/dQw4w9WgXcQ", EPHY_NONTON_YT_EMBED, "dQw4w9WgXcQ" },
    { "https://www.youtube.com/channel/UCSMOQeBJ2RAnuFungnQOxLg", EPHY_NONTON_YT_CHANNEL, "UCSMOQeBJ2RAnuFungnQOxLg" },
    { "https://www.youtube.com/channel/UCSMOQeBJ2RAnuFungnQOxLg/videos", EPHY_NONTON_YT_CHANNEL, "UCSMOQeBJ2RAnuFungnQOxLg" },
    { "https://www.youtube.com/@SesameStreet", EPHY_NONTON_YT_HANDLE, "SesameStreet" },
    { "https://m.youtube.com/@SesameStreet/videos", EPHY_NONTON_YT_HANDLE, "SesameStreet" },
    { "https://www.youtube.com/playlist?list=PLa1F2ddGya_-UvuAqHAksYnB0qL9yWDO6", EPHY_NONTON_YT_PLAYLIST, "PLa1F2ddGya_-UvuAqHAksYnB0qL9yWDO6" },
    { "https://www.youtube.com/results?search_query=elmo+song", EPHY_NONTON_YT_SEARCH, "elmo song" },
    { "https://www.youtube.com/", EPHY_NONTON_YT_HOME, NULL },
    { "https://www.youtube.com/feed/trending", EPHY_NONTON_YT_HOME, NULL },
    { "https://www.youtube.com/watch?v=short", EPHY_NONTON_YT_HOME, NULL },
    { "https://www.youtube.com/watch?v=dQw4w9WgXcQ%22", EPHY_NONTON_YT_HOME, NULL },
    { "https://www.youtube.com/channel/notachannel", EPHY_NONTON_YT_HOME, NULL },
    { "https://www.youtubekids.com/watch?v=dQw4w9WgXcQ", EPHY_NONTON_YT_VIDEO, "dQw4w9WgXcQ" },
    { "https://youtube.com.evil.example/watch?v=dQw4w9WgXcQ", EPHY_NONTON_YT_NONE, NULL },
    { "https://notyoutube.com/watch?v=dQw4w9WgXcQ", EPHY_NONTON_YT_NONE, NULL },
    { "https://example.com/", EPHY_NONTON_YT_NONE, NULL },
    { "not a url", EPHY_NONTON_YT_NONE, NULL },
  };

  for (guint i = 0; i < G_N_ELEMENTS (cases); i++) {
    g_autofree char *id = NULL;
    EphyNontonYouTubeKind kind = ephy_nonton_parse_youtube_url (cases[i].url, &id);

    g_test_message ("%s", cases[i].url);
    g_assert_cmpint (kind, ==, cases[i].kind);
    g_assert_cmpstr (id, ==, cases[i].id);
  }
}

static void
test_is_nonton_uri (void)
{
  g_assert_true (ephy_nonton_is_nonton_uri ("https://nonton.blankon.id/"));
  g_assert_true (ephy_nonton_is_nonton_uri ("https://nonton.blankon.id/watch?v=dQw4w9WgXcQ"));
  g_assert_true (ephy_nonton_is_nonton_uri ("https://NONTON.blankon.id/@x"));
  g_assert_false (ephy_nonton_is_nonton_uri ("http://nonton.blankon.id/"));
  g_assert_false (ephy_nonton_is_nonton_uri ("https://nonton.blankon.id:8443/"));
  g_assert_false (ephy_nonton_is_nonton_uri ("https://nonton.blankon.id.evil.example/"));
  g_assert_false (ephy_nonton_is_nonton_uri ("https://user@nonton.blankon.id/"));
  g_assert_false (ephy_nonton_is_nonton_uri ("https://blankon.id/"));
  g_assert_false (ephy_nonton_is_nonton_uri (NULL));
}

int
main (int   argc,
      char *argv[])
{
  g_test_init (&argc, &argv, NULL);

  g_test_add_func ("/embed/nonton/parse_youtube_url", test_parse_youtube_url);
  g_test_add_func ("/embed/nonton/is_nonton_uri", test_is_nonton_uri);

  return g_test_run ();
}
