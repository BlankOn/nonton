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
 */

#pragma once

#include <webkit/webkit.h>

G_BEGIN_DECLS

#define EPHY_NONTON_HOST     "nonton.blankon.id"
#define EPHY_NONTON_HOME_URL "https://" EPHY_NONTON_HOST "/"

typedef enum {
  EPHY_NONTON_YT_NONE = 0,   /* not a YouTube URL */
  EPHY_NONTON_YT_HOME,       /* some other YouTube page */
  EPHY_NONTON_YT_VIDEO,      /* id = video id */
  EPHY_NONTON_YT_EMBED,      /* id = video id, loaded through /embed/ */
  EPHY_NONTON_YT_CHANNEL,    /* id = UC… channel id */
  EPHY_NONTON_YT_HANDLE,     /* id = handle without the leading @ */
  EPHY_NONTON_YT_PLAYLIST,   /* id = playlist id */
  EPHY_NONTON_YT_SEARCH,     /* id = search query */
} EphyNontonYouTubeKind;

EphyNontonYouTubeKind ephy_nonton_parse_youtube_url (const char  *url,
                                                     char       **id);

gboolean ephy_nonton_is_nonton_uri          (const char *uri);
gboolean ephy_nonton_is_active              (void);
void     ephy_nonton_note_browser_load      (WebKitWebView *view,
                                             const char    *uri);

void     ephy_nonton_init                   (void);
void     ephy_nonton_shutdown               (void);
void     ephy_nonton_register_ucm           (WebKitUserContentManager *ucm);

gboolean ephy_nonton_decide_policy          (WebKitWebView            *view,
                                             WebKitPolicyDecision     *decision,
                                             WebKitPolicyDecisionType  type);

char    *ephy_nonton_reload_after_termination (WebKitWebView *view,
                                               const char    *address);

void     ephy_nonton_set_window_hidden      (WebKitWebView *view,
                                             gboolean       hidden);

G_END_DECLS
