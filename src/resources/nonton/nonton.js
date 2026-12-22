/* Nonton: a YouTube-like page that only shows whitelisted videos.
 *
 * The browser injects the data as window.NONTON_DATA, pushes updates through
 * window.nontonUpdate(data), and asks for in-place navigation through
 * window.nontonNavigate(path). Navigation inside the page uses pushState so
 * Back/Forward never leave the document.
 */
'use strict';

(function () {
  let DATA = window.NONTON_DATA || {};
  let S = DATA.strings || {};
  let index = {};

  const main = document.getElementById('main');
  const sidebar = document.getElementById('sidebar');
  const searchForm = document.getElementById('search-form');
  const searchInput = document.getElementById('search-input');
  const spinner = document.getElementById('refresh-spinner');

  /* ------------------------------------------------------------------ */
  /* Helpers                                                            */
  /* ------------------------------------------------------------------ */

  function bridge(message) {
    try {
      return window.webkit.messageHandlers.nonton.postMessage(message);
    } catch (e) {
      return Promise.resolve(null);
    }
  }

  function log(message) {
    bridge({ type: 'log', message: String(message) });
  }

  /* Problems a grown-up may need to report: always printed by the browser,
   * even without NONTON_DEBUG. */
  function warn(message) {
    bridge({ type: 'warn', message: String(message) });
  }

  window.addEventListener('error', (e) => log('error: ' + e.message + ' at ' + e.lineno));

  /* Builds DOM nodes without innerHTML, so titles can never inject markup. */
  function h(tag, attrs, ...children) {
    const node = document.createElementNS(tag === 'svg' || tag === 'path' ? 'http://www.w3.org/2000/svg' : 'http://www.w3.org/1999/xhtml', tag);
    for (const [key, value] of Object.entries(attrs || {})) {
      if (value === null || value === undefined || value === false)
        continue;
      if (key.startsWith('on'))
        node.addEventListener(key.slice(2), value);
      else if (key === 'class')
        node.setAttribute('class', value);
      else if (key in node && tag !== 'svg' && tag !== 'path')
        node[key] = value;
      else
        node.setAttribute(key, value === true ? '' : value);
    }
    for (const c of children.flat(Infinity)) {
      if (c === null || c === undefined || c === false)
        continue;
      node.append(c instanceof Node ? c : document.createTextNode(String(c)));
    }
    return node;
  }

  function icon(d) {
    return h('svg', { viewBox: '0 0 24 24', 'aria-hidden': 'true' }, h('path', { d }));
  }

  const ICONS = {
    home: 'M4 21V10.08l8-6.96 8 6.96V21h-6v-6h-4v6H4z',
    playlist: 'M3 5h12v2H3zm0 4h12v2H3zm0 4h8v2H3zm13 0v6l5-3z',
    play: 'M8 5v14l11-7z',
    blocked: 'M12 2a10 10 0 1 0 0 20 10 10 0 0 0 0-20zm0 2a8 8 0 0 1 6.32 12.9L7.1 5.68A7.96 7.96 0 0 1 12 4zM4 12c0-1.85.63-3.55 1.68-4.9L16.9 18.32A8 8 0 0 1 4 12z',
    tv: 'M21 3H3a2 2 0 0 0-2 2v12a2 2 0 0 0 2 2h5v2h8v-2h5a2 2 0 0 0 2-2V5a2 2 0 0 0-2-2zm0 14H3V5h18v12zM10 8v6l5-3z',
    warning: 'M1 21h22L12 2 1 21zm12-3h-2v-2h2v2zm0-4h-2v-4h2v4z',
    lock: 'M12 1a5 5 0 0 0-5 5v3H6a2 2 0 0 0-2 2v10a2 2 0 0 0 2 2h12a2 2 0 0 0 2-2V11a2 2 0 0 0-2-2h-1V6a5 5 0 0 0-5-5zm-3 5a3 3 0 0 1 6 0v3H9V6zm3 8a2 2 0 0 1 1 3.73V20h-2v-2.27A2 2 0 0 1 12 14z',
    search: 'M20.87 20.17l-5.59-5.59A6.96 6.96 0 0 0 17 10a7 7 0 1 0-7 7c1.75 0 3.35-.65 4.58-1.71l5.59 5.59.7-.71zM10 16a6 6 0 1 1 0-12 6 6 0 0 1 0 12z',
  };

  function fmt(template, value) {
    return (template || '%s').replace(/%[sd]/, value);
  }

  const lang = DATA.lang || 'en';
  const compact = new Intl.NumberFormat(lang, { notation: 'compact', maximumFractionDigits: 1 });
  const relative = new Intl.RelativeTimeFormat(lang, { numeric: 'auto' });
  const fullDate = new Intl.DateTimeFormat(lang, { dateStyle: 'medium' });

  function timeAgo(seconds) {
    if (!seconds)
      return '';
    const diff = seconds - Date.now() / 1000;
    const units = [['year', 31536000], ['month', 2592000], ['week', 604800], ['day', 86400], ['hour', 3600], ['minute', 60]];
    for (const [unit, size] of units) {
      if (Math.abs(diff) >= size)
        return relative.format(Math.round(diff / size), unit);
    }
    return relative.format(0, 'minute');
  }

  function viewsText(views) {
    return views >= 0 ? fmt(S.views, compact.format(views)) : '';
  }

  function metaLine(video) {
    return [viewsText(video.views), timeAgo(video.published)].filter(Boolean).join(' • ');
  }

  function normalize(text) {
    return (text || '').normalize('NFD').replace(/[̀-ͯ]/g, '').toLowerCase();
  }

  const AVATAR_COLORS = ['#e53935', '#8e24aa', '#3949ab', '#039be5', '#00897b', '#7cb342', '#fb8c00', '#6d4c41'];

  function avatar(channel, fallbackTitle) {
    const title = (channel && channel.title) || fallbackTitle || '?';
    if (channel && channel.avatar)
      return h('img', { class: 'avatar', src: channel.avatar, alt: '', loading: 'lazy', referrerPolicy: 'no-referrer' });
    let hash = 0;
    for (const ch of title)
      hash = (hash * 31 + ch.codePointAt(0)) >>> 0;
    return h('div', { class: 'avatar', style: 'background:' + AVATAR_COLORS[hash % AVATAR_COLORS.length] }, Array.from(title)[0].toUpperCase());
  }

  function thumbUrl(video, small) {
    return 'https://i.ytimg.com/vi/' + encodeURIComponent(video.id) + (small ? '/mqdefault.jpg' : '/hqdefault.jpg');
  }

  function channelPath(channel) {
    return '/channel/' + encodeURIComponent(channel.id);
  }

  function watchPath(video, playlistId) {
    return '/watch?v=' + encodeURIComponent(video.id) + (playlistId ? '&list=' + encodeURIComponent(playlistId) : '');
  }

  /* ------------------------------------------------------------------ */
  /* Data                                                               */
  /* ------------------------------------------------------------------ */

  function buildIndex() {
    S = DATA.strings || S;
    const videos = (DATA.videos || []).slice().sort((a, b) => (b.published || 0) - (a.published || 0));
    const byId = new Map(videos.map((v) => [v.id, v]));
    const channels = new Map((DATA.channels || []).map((c) => [c.id, c]));
    const playlists = new Map((DATA.playlists || []).map((p) => [p.id, p]));
    index = { videos, byId, channels, playlists, denied: new Set(DATA.denied || []) };
  }

  function channelOf(video) {
    return video && video.channelId ? index.channels.get(video.channelId) : null;
  }

  function videosOfChannel(channelId) {
    return index.videos.filter((v) => v.channelId === channelId);
  }

  function videosOfPlaylist(playlistId) {
    const list = [];
    for (const v of index.videos) {
      const i = (v.sources || []).indexOf(playlistId);
      if (i >= 0)
        list.push([v.positions ? v.positions[i] : 0, v]);
    }
    return list.sort((a, b) => a[0] - b[0]).map((x) => x[1]);
  }

  function findChannel(key) {
    if (index.channels.has(key))
      return index.channels.get(key);
    const lower = key.toLowerCase();
    for (const c of index.channels.values()) {
      if (c.handle && c.handle.toLowerCase() === lower)
        return c;
    }
    return null;
  }

  /* ------------------------------------------------------------------ */
  /* Router                                                             */
  /* ------------------------------------------------------------------ */

  function parseRoute() {
    const params = new URLSearchParams(location.search);
    const path = decodeURIComponent(location.pathname);
    if (path === '/watch' && params.get('v'))
      return { name: 'watch', id: params.get('v'), list: params.get('list') };
    if (path.startsWith('/channel/'))
      return { name: 'channel', key: path.slice('/channel/'.length).split('/')[0] };
    if (path.startsWith('/@'))
      return { name: 'channel', key: path.slice(2).split('/')[0] };
    if (path === '/playlist' && params.get('list'))
      return { name: 'playlist', id: params.get('list') };
    if (path === '/results')
      return { name: 'search', query: params.get('search_query') || '' };
    if (path === '/blocked')
      return { name: 'blocked', url: params.get('url') || '' };
    if (path.startsWith('/shorts/'))
      return { name: 'watch', id: path.split('/')[2] };
    return { name: 'home', chip: params.get('c') };
  }

  function navigate(path, replace) {
    const current = location.pathname + location.search;
    if (path !== current) {
      if (replace)
        history.replaceState(null, '', path);
      else
        history.pushState(null, '', path);
    }
    window.scrollTo(0, 0);
    render();
  }

  window.nontonNavigate = function (path) {
    if (typeof path !== 'string' || !path.startsWith('/'))
      return false;
    navigate(path, false);
    return true;
  };

  window.nontonUpdate = function (data) {
    DATA = data;
    buildIndex();
    render({ update: true });
    warmUpPlayer();
  };

  window.addEventListener('popstate', () => render());

  document.addEventListener('click', (event) => {
    if (event.defaultPrevented || event.button !== 0 || event.ctrlKey || event.metaKey || event.shiftKey || event.altKey)
      return;
    const a = event.target.closest('a[href]');
    if (!a)
      return;
    const url = new URL(a.href, location.href);
    if (url.origin !== location.origin)
      return;
    event.preventDefault();
    document.body.classList.remove('sidebar-open');
    navigate(url.pathname + url.search);
  });

  searchForm.addEventListener('submit', (event) => {
    event.preventDefault();
    const q = searchInput.value.trim();
    if (q)
      navigate('/results?search_query=' + encodeURIComponent(q));
    else
      navigate('/');
  });

  /* The sidebar is docked on wide windows (the button hides or shows it)
   * and floats over the page on narrow windows and the watch page (the
   * button opens or closes it). */
  const narrowQuery = window.matchMedia('(max-width: 1000px)');
  function sidebarFloats() {
    return narrowQuery.matches || document.body.classList.contains('watching');
  }
  document.getElementById('menu-button').addEventListener('click', () => {
    if (sidebarFloats())
      document.body.classList.toggle('sidebar-open');
    else
      document.body.classList.toggle('no-sidebar');
  });
  narrowQuery.addEventListener('change', () => document.body.classList.remove('sidebar-open'));
  document.getElementById('scrim').addEventListener('click', () => document.body.classList.remove('sidebar-open'));

  /* ------------------------------------------------------------------ */
  /* Rendering                                                          */
  /* ------------------------------------------------------------------ */

  let currentView = null;   /* { key, update(route) } for views that keep state */

  /* Kancil (the parental controls service) decides what may be watched.
   * While it can't be asked, nothing else on the page is usable. */
  const KANCIL = {
    missing: { title: 'kancilMissingTitle', body: 'kancilMissingBody', fix: 'sudo apt install kancil-service' },
    disabled: { title: 'kancilDisabledTitle', body: 'kancilDisabledBody', fix: (k) => 'sudo systemctl enable --now ' + k.unit },
    inactive: { title: 'kancilInactiveTitle', body: 'kancilInactiveBody', fix: (k) => 'sudo systemctl start ' + k.unit },
    outdated: { title: 'kancilOutdatedTitle', body: 'kancilOutdatedBody', fix: 'sudo apt install --only-upgrade kancil-service' },
    unmanaged: { title: 'kancilUnmanagedTitle', body: 'kancilUnmanagedBody' },
    error: { title: 'kancilErrorTitle', body: 'kancilErrorBody', fix: (k) => k.detail },
  };

  function renderKancil(kancil) {
    if (kancil.state === 'checking') {
      main.append(h('div', { class: 'message' }, h('div', { class: 'spinner' }), h('p', {}, S.kancilChecking)));
      return;
    }
    const info = KANCIL[kancil.state] || KANCIL.error;
    const fix = typeof info.fix === 'function' ? info.fix(kancil) : info.fix;
    main.append(h('div', { class: 'message kancil' },
      h('svg', { class: 'illustration', viewBox: '0 0 24 24', 'aria-hidden': 'true' }, h('path', { d: ICONS.lock })),
      h('h1', {}, S[info.title]),
      h('p', {}, S[info.body]),
      fix ? h('div', { class: 'grown-ups' }, h('p', { class: 'meta' }, S.kancilForGrownUps), h('code', {}, fix)) : null,
      h('div', { class: 'actions' },
        h('button', { class: 'pill-button', type: 'button', onclick: () => bridge({ type: 'kancil-retry' }) }, S.kancilRetry),
        h('button', { class: 'pill-button dark', type: 'button', onclick: () => bridge({ type: 'quit' }) }, S.kancilQuit))));
  }

  function render(options) {
    const route = parseRoute();
    log('render ' + route.name + ' ' + location.pathname + location.search);

    const kancil = DATA.kancil || { state: 'ok' };
    document.body.classList.toggle('locked', kancil.state !== 'ok');
    if (kancil.state !== 'ok') {
      log('kancil ' + kancil.state + (kancil.detail ? ': ' + kancil.detail : ''));
      if (currentView && currentView.destroy)
        currentView.destroy();
      currentView = null;
      document.body.classList.remove('watching', 'sidebar-open');
      spinner.hidden = true;
      main.replaceChildren();
      renderKancil(kancil);
      return;
    }
    const key = route.name === 'watch' ? 'watch' : null;
    /* Like YouTube, the watch page has no docked sidebar: the menu button
     * opens it over the page instead. */
    document.body.classList.toggle('watching', route.name === 'watch');

    spinner.hidden = !DATA.refreshing;
    searchInput.placeholder = S.search || 'Search';
    searchInput.setAttribute('aria-label', S.search || 'Search');
    if (route.name !== 'search' && !(options && options.update))
      searchInput.value = '';
    renderSidebar(route);

    if (currentView && currentView.key === key && key) {
      currentView.update(route, options);
      return;
    }
    if (currentView && currentView.destroy)
      currentView.destroy();
    currentView = null;

    /* Keep the scroll position when only the data changed. */
    const scroll = options && options.update ? window.scrollY : 0;
    main.replaceChildren();

    switch (route.name) {
      case 'watch':
        currentView = watchView(route);
        break;
      case 'channel':
        renderChannel(route);
        break;
      case 'playlist':
        renderPlaylist(route);
        break;
      case 'search':
        searchInput.value = route.query;
        renderSearch(route);
        break;
      case 'blocked':
        renderMessage(ICONS.blocked, S.blockedTitle, S.blockedBody, route.url);
        break;
      default:
        /* A new random order each time Beranda is opened, but not when
         * only the data changed, so the grid doesn't jump around. */
        if (!(options && options.update))
          homeSeed = (Math.random() * 0xffffffff) >>> 0;
        renderHome(route);
    }
    if (scroll)
      window.scrollTo(0, scroll);
  }

  function renderSidebar(route) {
    const items = [];
    items.push(h('a', { class: 'side-item' + (route.name === 'home' ? ' active' : ''), href: '/' }, icon(ICONS.home), h('span', {}, S.home)));

    if (index.channels.size) {
      items.push(h('hr'), h('h3', {}, S.channels));
      for (const c of index.channels.values()) {
        const active = route.name === 'channel' && findChannel(route.key) === c;
        items.push(h('a', { class: 'side-item' + (active ? ' active' : ''), href: channelPath(c), title: c.title }, avatar(c), h('span', {}, c.title)));
      }
    }
    if (index.playlists.size) {
      items.push(h('hr'), h('h3', {}, S.playlists));
      for (const p of index.playlists.values()) {
        const active = route.name === 'playlist' && route.id === p.id;
        items.push(h('a', { class: 'side-item' + (active ? ' active' : ''), href: '/playlist?list=' + encodeURIComponent(p.id), title: p.title }, icon(ICONS.playlist), h('span', {}, p.title)));
      }
    }
    sidebar.replaceChildren(...items);
  }

  function videoCard(video, playlistId) {
    const channel = channelOf(video);
    const channelTitle = (channel && channel.title) || video.channelTitle || '';
    return h('div', { class: 'card' },
      h('a', { class: 'thumb', href: watchPath(video, playlistId) },
        h('img', { src: thumbUrl(video), alt: '', loading: 'lazy', referrerPolicy: 'no-referrer' }),
        video.short ? h('span', { class: 'badge' }, S.shorts) : null),
      h('div', { class: 'card-body' },
        channel ? h('a', { href: channelPath(channel) }, avatar(channel)) : avatar(null, channelTitle),
        h('div', { class: 'card-text' },
          h('a', { class: 'title', href: watchPath(video, playlistId), title: video.title }, video.title),
          h('div', { class: 'meta' }, channel ? h('a', { href: channelPath(channel) }, channelTitle) : channelTitle),
          h('div', { class: 'meta' }, metaLine(video)))));
  }

  function listItem(video, options) {
    const opts = options || {};
    const channel = channelOf(video);
    return h('a', { class: 'list-item' + (opts.current ? ' current' : ''), href: watchPath(video, opts.playlistId) },
      opts.index !== undefined ? h('div', { class: 'index' }, opts.current ? '▶' : String(opts.index + 1)) : null,
      h('div', { class: 'thumb' },
        h('img', { src: thumbUrl(video, true), alt: '', loading: 'lazy', referrerPolicy: 'no-referrer' }),
        video.short ? h('span', { class: 'badge' }, S.shorts) : null),
      h('div', { class: 'card-text' },
        h('div', { class: 'title', title: video.title }, video.title),
        h('div', { class: 'meta' }, (channel && channel.title) || video.channelTitle || ''),
        h('div', { class: 'meta' }, metaLine(video))));
  }

  function statusBanner() {
    if (DATA.whitelistError)
      return h('div', { class: 'banner' }, S.whitelistError + ' ' + DATA.whitelistError);
    if (DATA.refreshFailed && !DATA.refreshing && index.videos.length)
      return h('div', { class: 'banner' }, S.offline);
    return null;
  }

  let homeSeed = (Math.random() * 0xffffffff) >>> 0;

  /* The videos in a random order that only depends on the seed, so videos
   * that arrive later slot in without reshuffling the rest. */
  function shuffled(videos, seed) {
    const key = (id) => {
      let x = seed ^ 0x811c9dc5;
      for (let i = 0; i < id.length; i++)
        x = Math.imul(x ^ id.charCodeAt(i), 16777619);
      x ^= x >>> 15;
      x = Math.imul(x, 0x2c1b3c6d);
      return (x ^ (x >>> 12)) >>> 0;
    };
    return videos.map((v) => [key(v.id), v]).sort((a, b) => a[0] - b[0]).map((x) => x[1]);
  }

  function renderHome(route) {
    const banner = statusBanner();
    if (!index.videos.length) {
      if (DATA.refreshing && (index.channels.size || index.playlists.size || DATA.whitelistPath)) {
        main.append(h('div', { class: 'message' }, h('div', { class: 'spinner' }), h('p', {}, S.loading)));
        return;
      }
      if (banner)
        main.append(banner);
      if (DATA.whitelistPath)
        renderMessage(ICONS.tv, S.emptyTitle, S.emptyBodyFile, DATA.whitelistPath, true);
      else
        renderMessage(ICONS.tv, S.emptyTitle, S.emptyBody);
      return;
    }

    const chip = route.chip || 'all';
    const chips = [h('button', { class: 'chip' + (chip === 'all' ? ' active' : ''), onclick: () => navigate('/', true) }, S.all)];
    for (const c of index.channels.values()) {
      if (videosOfChannel(c.id).length)
        chips.push(h('button', { class: 'chip' + (chip === c.id ? ' active' : ''), onclick: () => navigate('/?c=' + encodeURIComponent(c.id), true) }, c.title));
    }
    for (const p of index.playlists.values())
      chips.push(h('button', { class: 'chip' + (chip === p.id ? ' active' : ''), onclick: () => navigate('/?c=' + encodeURIComponent(p.id), true) }, p.title));

    /* "All" mixes every channel in a random order; a channel or playlist
     * chip keeps its own order (newest first, or the playlist's). */
    let videos = shuffled(index.videos, homeSeed);
    if (chip !== 'all') {
      videos = index.playlists.has(chip) ? videosOfPlaylist(chip) : videosOfChannel(chip);
    }

    if (banner)
      main.append(banner);
    main.append(h('div', { class: 'chips' }, chips));
    main.append(h('div', { class: 'grid' }, videos.map((v) => videoCard(v))));
  }

  function renderMessage(iconPath, title, body, detail, detailIsCode) {
    main.append(h('div', { class: 'message' },
      h('svg', { class: 'illustration', viewBox: '0 0 24 24', 'aria-hidden': 'true' }, h('path', { d: iconPath })),
      h('h1', {}, title),
      h('p', {}, body),
      detail ? (detailIsCode ? h('code', {}, detail) : h('p', { class: 'meta' }, detail)) : null,
      h('a', { class: 'pill-button dark', href: '/' }, icon(ICONS.home), S.backHome)));
  }

  function renderChannel(route) {
    const channel = findChannel(route.key);
    if (!channel) {
      if (DATA.refreshing)
        main.append(h('div', { class: 'message' }, h('div', { class: 'spinner' }), h('p', {}, S.loading)));
      else
        renderMessage(ICONS.blocked, S.channelNotFound, S.notAllowedBody);
      return;
    }
    const videos = videosOfChannel(channel.id);
    main.append(
      h('div', { class: 'channel-header' },
        avatar(channel),
        h('div', {},
          h('h1', {}, channel.title),
          h('div', { class: 'meta' }, [channel.handle ? '@' + channel.handle : null, fmt(S.videoCount, videos.length)].filter(Boolean).join(' • ')))),
      h('div', { class: 'tabs' }, h('div', { class: 'tab' }, S.videos)),
      h('div', { class: 'page-narrow' },
        videos.length ? h('div', { class: 'grid' }, videos.map((v) => videoCard(v)))
                      : h('p', { class: 'meta' }, DATA.refreshing ? S.loading : S.noVideos)));
  }

  function renderPlaylist(route) {
    const playlist = index.playlists.get(route.id);
    if (!playlist) {
      if (DATA.refreshing)
        main.append(h('div', { class: 'message' }, h('div', { class: 'spinner' }), h('p', {}, S.loading)));
      else
        renderMessage(ICONS.blocked, S.playlistNotFound, S.notAllowedBody);
      return;
    }
    const videos = videosOfPlaylist(playlist.id);
    main.append(h('div', { class: 'playlist-page' },
      h('div', { class: 'playlist-hero' },
        videos.length ? h('a', { class: 'thumb', href: watchPath(videos[0], playlist.id) }, h('img', { src: thumbUrl(videos[0]), alt: '', referrerPolicy: 'no-referrer' })) : null,
        h('h1', {}, playlist.title),
        h('div', { class: 'meta' }, playlist.channelTitle || ''),
        h('div', { class: 'meta' }, S.playlist + ' • ' + fmt(S.videoCount, videos.length)),
        videos.length ? h('a', { class: 'pill-button', href: watchPath(videos[0], playlist.id) }, icon(ICONS.play), S.playAll) : null),
      h('div', { class: 'playlist-list' },
        videos.map((v, i) => listItem(v, { index: i, playlistId: playlist.id })))));
  }

  function renderSearch(route) {
    const terms = normalize(route.query).split(/\s+/).filter(Boolean);
    const results = index.videos.filter((v) => {
      const channel = channelOf(v);
      const text = normalize([v.title, v.channelTitle, channel && channel.title, v.description].join(' '));
      return terms.every((t) => text.includes(t));
    });

    const box = h('div', { class: 'results' }, h('h1', {}, fmt(S.resultsFor, route.query)));
    if (!results.length)
      box.append(h('p', { class: 'meta' }, fmt(S.noResults, route.query)));
    for (const v of results) {
      const channel = channelOf(v);
      const channelTitle = (channel && channel.title) || v.channelTitle || '';
      box.append(h('div', { class: 'result' },
        h('a', { class: 'thumb', href: watchPath(v) },
          h('img', { src: thumbUrl(v), alt: '', loading: 'lazy', referrerPolicy: 'no-referrer' }),
          v.short ? h('span', { class: 'badge' }, S.shorts) : null),
        h('div', { class: 'card-text' },
          h('a', { class: 'title', href: watchPath(v) }, v.title),
          h('div', { class: 'meta' }, metaLine(v)),
          h('div', { class: 'owner' }, avatar(channel, channelTitle), channel ? h('a', { class: 'meta', href: channelPath(channel) }, channelTitle) : h('span', { class: 'meta' }, channelTitle)),
          h('div', { class: 'snippet' }, (v.description || '').split('\n')[0]))));
    }
    main.append(box);
  }

  /* ------------------------------------------------------------------ */
  /* Watch page and player                                              */
  /* ------------------------------------------------------------------ */

  let ytApi = null;

  /* Loads YouTube's player API once. Fails when the script can't be loaded
   * or doesn't start in time, so the next try loads it again. */
  function loadYouTubeApi() {
    if (window.YT && window.YT.Player)
      return Promise.resolve(window.YT);
    if (!ytApi) {
      ytApi = new Promise((resolve, reject) => {
        const script = document.createElement('script');
        const fail = (why) => {
          warn('could not load the YouTube player API (' + script.src + '): ' + why);
          clearTimeout(timer);
          script.remove();
          ytApi = null;
          reject(new Error(why));
        };
        const started = Date.now();
        const timer = setTimeout(() => fail('timeout after ' + PLAYER_API_MS / 1000 + ' s'), PLAYER_API_MS);
        window.onYouTubeIframeAPIReady = () => {
          clearTimeout(timer);
          log('player API loaded in ' + (Date.now() - started) + ' ms');
          resolve(window.YT);
        };
        script.src = 'https://www.youtube.com/iframe_api';
        script.onerror = () => fail('network');
        document.head.append(script);
      });
    }
    return ytApi;
  }

  /* How long YouTube's small player API script may take to load. */
  const PLAYER_API_MS = 30000;
  /* How long the embedded player (about 1 MB of script plus the video page)
   * may take to become ready. Slow connections need a while. */
  const PLAYER_READY_MS = 45000;
  /* How long starting or buffering a video may take before we call it stuck. */
  const PLAYER_STUCK_MS = 20000;
  /* How long a "playing" video may show no progress before we call it stuck. */
  const PLAYER_STALL_MS = 15000;
  /* Videos always autoplay. When a loaded video hasn't started after this
   * long, ask again, and then try muted (browsers always allow muted
   * autoplay; the player shows its own unmute button). */
  const PLAYER_KICK_MS = 3000;

  /* YouTube player error codes (onError). */
  const PLAYER_ERRORS = {
    2: 'playerErrorBadLink',
    5: 'playerErrorCantPlay',
    100: 'playerErrorRemoved',
    101: 'unavailable',
    150: 'unavailable',
    153: 'unavailable',
  };

  function autoplayEnabled() {
    return localStorage.getItem('nonton-autoplay') !== 'off';
  }

  /* ---- One YouTube player for the whole session ----
   * Building YouTube's player takes seconds (more on slow machines), so
   * there is only one: it is warmed up soon after startup and reused for
   * every video. Its iframe must never move in the document (that would
   * reload it), so it lives in a dock that is laid over the watch page's
   * player slot, and parked out of sight on other pages. */

  const dockBox = h('div', { class: 'player-box' }, h('div', { id: 'player' }));
  const playerOverlay = h('div', { class: 'player-overlay' });
  const playerLoading = h('div', { class: 'player-loading', hidden: true }, h('div', { class: 'spinner' }));
  dockBox.append(playerLoading);
  const dock = h('div', { class: 'player-dock parked' }, dockBox);
  document.body.append(dock);

  /* handlers: the watch view that currently owns the player, or null.
   * hidden: the window is minimized, so nothing may play. */
  const shared = { player: null, ready: false, creating: false, handlers: null, mutedByUs: false, hidden: false };

  /* Called by the browser when the window is minimized or shown again, and
   * on the page's own visibility changes. */
  window.nontonSetHidden = function (hidden) {
    hidden = !!hidden;
    if (hidden === shared.hidden)
      return;
    shared.hidden = hidden;
    log('window ' + (hidden ? 'hidden' : 'shown'));
    if (shared.handlers)
      shared.handlers.onHidden(hidden);
  };
  document.addEventListener('visibilitychange', () => window.nontonSetHidden(document.hidden));

  function createPlayer(videoId, autoplay) {
    if (shared.player || shared.creating)
      return;
    shared.creating = true;
    loadYouTubeApi().then((YT) => {
      shared.creating = false;
      if (shared.player)
        return;
      if (!document.getElementById('player'))
        dockBox.prepend(h('div', { id: 'player' }));
      const created = Date.now();
      shared.ready = false;
      shared.mutedByUs = false;
      if (shared.handlers)
        shared.handlers.onCreate();
      shared.player = new YT.Player('player', {
        host: 'https://www.youtube-nocookie.com',
        videoId,
        playerVars: {
          autoplay: autoplay ? 1 : 0, rel: 0, playsinline: 1, iv_load_policy: 3, modestbranding: 1,
          hl: lang, origin: location.origin,
        },
        events: {
          onReady: (e) => {
            log('player ready in ' + (Date.now() - created) + ' ms' + (shared.handlers ? '' : ' (warm-up)'));
            shared.ready = true;
            if (shared.handlers)
              shared.handlers.onReady(e);
          },
          onStateChange: (e) => {
            if (shared.handlers)
              shared.handlers.onStateChange(e);
          },
          onError: (e) => {
            if (shared.handlers)
              shared.handlers.onError(e);
            else
              log('player error ' + e.data + ' while parked');
          },
        },
      });
    }, () => {
      shared.creating = false;
      if (shared.handlers)
        shared.handlers.onApiError();
    });
  }

  function destroyPlayer() {
    if (shared.player && shared.player.destroy) {
      try { shared.player.destroy(); } catch (e) { /* ignore */ }
    }
    shared.player = null;
    shared.ready = false;
  }

  /* Builds the player in the background, with an allowed video cued (not
   * playing), so the first video the child opens starts quickly. */
  function warmUpPlayer() {
    if (shared.player || shared.creating || !index.videos.length)
      return;
    if ((DATA.kancil || { state: 'ok' }).state !== 'ok')
      return;
    log('warming up the player');
    createPlayer(index.videos[0].id, false);
  }

  function parkDock() {
    dock.classList.add('parked');
    dock.removeAttribute('style');
  }

  function placeDock(slot) {
    const r = slot.getBoundingClientRect();
    dock.classList.remove('parked');
    dock.style.left = (r.left + window.scrollX) + 'px';
    dock.style.top = (r.top + window.scrollY) + 'px';
    dock.style.width = r.width + 'px';
    dock.style.height = r.height + 'px';
  }

  function watchView(initialRoute) {
    const slot = h('div', { class: 'player-box player-slot' });
    const info = h('div', {});
    const secondary = h('div', { class: 'watch-secondary' });
    main.append(h('div', { class: 'watch' }, h('div', { class: 'watch-primary' }, slot, info), secondary));

    let destroyed = false;
    let currentId = null;
    let route = initialRoute;
    let checking = null;
    let descriptionExpanded = false;

    /* Keep the dock over the slot. */
    const place = () => {
      if (!destroyed)
        placeDock(slot);
    };
    const resizeObserver = new ResizeObserver(place);
    resizeObserver.observe(slot);
    window.addEventListener('resize', place);
    const placeTimer = setInterval(place, 500);   /* shifts the observer can't see */
    place();

    function showOverlay(children) {
      setLoading(false);
      disarm();
      stopKick();
      stopProgress();
      playerOverlay.replaceChildren(...children);
      if (!playerOverlay.isConnected)
        dockBox.append(playerOverlay);
    }

    function hideOverlay() {
      playerOverlay.remove();
    }

    /* ---- Player status: spinner while loading, message when stuck ---- */

    let watchdog = 0;
    let kickTimer = 0;
    let kicks = 0;
    let failed = false;   /* an error is shown: ignore the player until Try Again */
    let pausedByHide = false;   /* we paused it for a minimized window */
    let autoRetried = false;   /* one silent retry per video before an error */
    let progressTimer = 0;
    let lastTime = -1;
    let lastProgress = 0;

    function setLoading(on) {
      playerLoading.hidden = !on;
    }

    /* Starts a loaded video that is just sitting there. */
    function scheduleKick() {
      clearTimeout(kickTimer);
      kickTimer = setTimeout(() => {
        if (!shared.player || !shared.ready || shared.player.getPlayerState() === 1)
          return;
        if (shared.hidden) {
          pausedByHide = true;   /* start it when the window comes back */
          return;
        }
        kicks++;
        if (kicks === 1) {
          log('player kick: play for ' + currentId);
        } else {
          log('player kick: play muted for ' + currentId);
          shared.player.mute();
          shared.mutedByUs = true;
        }
        shared.player.playVideo();
        if (kicks < 2)
          scheduleKick();
      }, PLAYER_KICK_MS);
    }

    function stopKick() {
      clearTimeout(kickTimer);
      kickTimer = 0;
    }

    /* Calls the video stuck unless something resets the watchdog first. */
    function armWatchdog(what, ms) {
      clearTimeout(watchdog);
      watchdog = setTimeout(() => {
        watchdog = 0;
        warn('player stuck (' + what + ', ' + (ms || PLAYER_STUCK_MS) / 1000 + ' s) for ' + currentId +
             (autoRetried ? '' : '; retrying'));
        failOrRetry(S.playerSlow);
      }, ms || PLAYER_STUCK_MS);
    }

    /* Recovery for a player that won't load or play: first rebuild it
     * quietly; then ask the browser for a fresh web process, which reloads
     * this page (one left running for days can stop loading YouTube's
     * player). Only if that was done recently does the child see the
     * message. */
    function failOrRetry(message, code) {
      if (code !== undefined) {
        showPlayerError(message, code);
        return;
      }
      if (!autoRetried) {
        autoRetried = true;
        retryPlayer();
        return;
      }
      warn('asking for a new web process for ' + currentId);
      setLoading(true);
      bridge({ type: 'restart', url: location.href }).then((ok) => {
        if (!ok && !destroyed)
          showPlayerError(message);
      });
    }

    function disarm() {
      clearTimeout(watchdog);
      watchdog = 0;
    }

    /* While "playing", the time must move. A frozen or black video that
     * never advances is reported instead of left on screen. */
    function startProgress() {
      stopProgress();
      lastTime = -1;
      lastProgress = Date.now();
      progressTimer = setInterval(() => {
        const t = shared.player && shared.player.getCurrentTime ? shared.player.getCurrentTime() : -1;
        if (t !== lastTime) {
          if (Math.floor(t / 5) !== Math.floor(lastTime / 5))
            log('player at ' + Math.round(t) + 's for ' + currentId);
          lastTime = t;
          lastProgress = Date.now();
        } else if (Date.now() - lastProgress > PLAYER_STALL_MS) {
          warn('player stalled at ' + t + ' s for ' + currentId);
          stopProgress();
          failOrRetry(S.playerStalled);
        }
      }, 1000);
    }

    function stopProgress() {
      clearInterval(progressTimer);
      progressTimer = 0;
    }

    function showPlayerError(message, code) {
      failed = true;
      if (shared.player && shared.ready) {
        try { shared.player.stopVideo(); } catch (e) { /* the player may be gone */ }
      }
      showOverlay([
        h('svg', { class: 'illustration', viewBox: '0 0 24 24', width: 56, height: 56, 'aria-hidden': 'true' }, h('path', { d: ICONS.warning, fill: '#fff' })),
        h('div', { class: 'player-error-title' }, message || S.unavailable),
        code !== undefined ? h('div', { class: 'player-error-code' }, fmt(S.playerErrorCode, code)) : null,
        h('button', { class: 'pill-button', type: 'button', onclick: retryPlayer }, S.kancilRetry),
      ].filter(Boolean));
    }

    /* Starts over with a new player, and loads the API again if needed. */
    function retryPlayer() {
      log('player retry for ' + currentId);
      destroyPlayer();
      if (currentId)
        startPlayer(currentId);
    }

    function onPlayerState(state) {
      log('player state ' + state + ' for ' + currentId);
      if (failed)
        return;
      switch (state) {
        case -1:   /* unstarted: keep the watchdog running, and start it */
        case 5:    /* cued */
          setLoading(true);
          stopProgress();
          if (!watchdog)
            armWatchdog('start');
          scheduleKick();
          break;
        case 3:    /* buffering */
          setLoading(true);
          armWatchdog('buffering');
          stopProgress();
          break;
        case 1:    /* playing */
          setLoading(false);
          disarm();
          stopKick();
          kicks = 0;
          autoRetried = false;
          if (shared.hidden) {
            /* Started while minimized (still loading, or the next video). */
            pausedByHide = true;
            shared.player.pauseVideo();
            break;
          }
          startProgress();
          break;
        default:   /* paused or ended: the child's choice */
          setLoading(false);
          disarm();
          stopKick();
          stopProgress();
          break;
      }
    }

    function upNextList() {
      const video = index.byId.get(route.id);
      if (route.list && index.playlists.has(route.list)) {
        const list = videosOfPlaylist(route.list);
        const i = list.findIndex((v) => v.id === route.id);
        return { list, next: i >= 0 && i + 1 < list.length ? list[i + 1] : null, playlist: index.playlists.get(route.list) };
      }
      const sameChannel = video ? videosOfChannel(video.channelId).filter((v) => v.id !== route.id) : [];
      const others = index.videos.filter((v) => v.id !== route.id && (!video || v.channelId !== video.channelId));
      /* Next is the next older video of the same channel, like an episode list. */
      let next = null;
      if (video && video.published) {
        const older = sameChannel.filter((v) => v.published && v.published < video.published);
        next = older.length ? older[0] : null;
      }
      const list = sameChannel.concat(others).slice(0, 40);
      return { list, next: next || list[0] || null, playlist: null };
    }

    function goNext() {
      const { next, playlist } = upNextList();
      if (next)
        navigate(watchPath(next, playlist ? playlist.id : null));
    }

    function renderInfo() {
      const video = index.byId.get(route.id);
      if (!video) {
        info.replaceChildren();
        return;
      }
      const channel = channelOf(video);
      const channelTitle = (channel && channel.title) || video.channelTitle || '';
      const description = h('div', { class: 'description' + (descriptionExpanded ? '' : ' collapsed') },
        h('div', { class: 'desc-meta' }, [viewsText(video.views), video.published ? fullDate.format(new Date(video.published * 1000)) : ''].filter(Boolean).join('  ')),
        h('div', { class: 'desc-text' }, video.description || ''));
      if ((video.description || '').length > 200 || (video.description || '').split('\n').length > 3) {
        description.append(h('button', {
          class: 'link-button',
          onclick: () => { descriptionExpanded = !descriptionExpanded; renderInfo(); },
        }, descriptionExpanded ? S.showLess : S.showMore));
      }
      /* replaceChildren() would print a null child as the text "null". */
      info.replaceChildren(...[
        h('h1', { class: 'watch-title' }, video.title),
        h('div', { class: 'owner' },
          channel ? h('a', { href: channelPath(channel) }, avatar(channel)) : avatar(null, channelTitle),
          channel ? h('a', { class: 'owner-name', href: channelPath(channel) }, channelTitle) : h('span', { class: 'owner-name' }, channelTitle)),
        video.description || video.views >= 0 || video.published ? description : null,
      ].filter(Boolean));
      document.title = video.title + ' - Nonton';
    }

    function renderSecondary() {
      const { list, playlist } = upNextList();
      const children = [];
      if (playlist) {
        children.push(h('div', { class: 'playlist-panel' },
          h('header', {}, h('h2', {}, playlist.title), h('div', { class: 'meta' }, (playlist.channelTitle || '') + ' • ' + fmt(S.videoCount, list.length))),
          h('div', { class: 'items' }, list.map((v, i) => listItem(v, { index: i, playlistId: playlist.id, current: v.id === route.id })))));
      }
      const toggle = h('input', { type: 'checkbox', checked: autoplayEnabled(), onchange: (e) => localStorage.setItem('nonton-autoplay', e.target.checked ? 'on' : 'off') });
      children.push(h('div', { class: 'up-next-head' }, h('h2', {}, S.upNext), h('label', { class: 'toggle' }, S.autoplay, toggle)));
      const others = playlist ? upNextListWithoutPlaylist() : list;
      children.push(...others.map((v) => listItem(v)));
      secondary.replaceChildren(...children);
    }

    function upNextListWithoutPlaylist() {
      return index.videos.filter((v) => v.id !== route.id && !(v.sources || []).includes(route.list)).slice(0, 20);
    }

    function startPlayer(id) {
      failed = false;
      hideOverlay();
      setLoading(true);
      kicks = 0;
      if (shared.player && shared.ready) {
        /* A muted start (blocked autoplay) shouldn't stay muted for good. */
        if (shared.mutedByUs) {
          shared.player.unMute();
          shared.mutedByUs = false;
        }
        armWatchdog('load');
        shared.player.loadVideoById(id);
        scheduleKick();
        return;
      }
      if (shared.player || shared.creating) {
        /* Still warming up: onReady loads currentId. */
        armWatchdog('ready', PLAYER_READY_MS);
        return;
      }
      /* loadYouTubeApi() has its own time limit. */
      disarm();
      createPlayer(id, true);
    }

    const handlers = {
      onCreate() {
        armWatchdog('ready', PLAYER_READY_MS);
      },
      onReady(e) {
        if (failed)
          return;   /* a message is shown: wait for Try Again */
        armWatchdog('load');
        const loaded = e.target.getVideoData && e.target.getVideoData().video_id;
        if (currentId && loaded !== currentId)
          e.target.loadVideoById(currentId);
        e.target.playVideo();
        scheduleKick();
      },
      onStateChange(e) {
        onPlayerState(e.data);
        /* Videos played from inside the player (end screens) must be
         * whitelisted too. */
        const data = e.target.getVideoData ? e.target.getVideoData() : null;
        if (currentId && data && data.video_id && data.video_id !== currentId) {
          if (index.byId.has(data.video_id)) {
            currentId = data.video_id;
            history.replaceState(null, '', watchPath({ id: data.video_id }, route.list));
            route = parseRoute();
            renderInfo();
            renderSecondary();
          } else {
            e.target.stopVideo();
            showOverlay([h('div', {}, S.notAllowedTitle)]);
          }
        }
        if (e.data === 0 && autoplayEnabled())   /* ended */
          goNext();
      },
      onError(e) {
        warn('player error ' + e.data + ' for ' + currentId);
        showPlayerError(S[PLAYER_ERRORS[e.data]], e.data);
      },
      onApiError() {
        failOrRetry(S.playerApiError);
      },
      /* Pause while the window is minimized; resume only what we paused. */
      onHidden(hidden) {
        if (!shared.player || !shared.ready || failed)
          return;
        const state = shared.player.getPlayerState();
        if (hidden) {
          if (state === 1 || state === 3) {
            pausedByHide = true;
            log('window hidden: pausing ' + currentId);
            shared.player.pauseVideo();
          }
        } else if (pausedByHide) {
          pausedByHide = false;
          log('window shown: resuming ' + currentId);
          shared.player.playVideo();
        }
      },
    };
    shared.handlers = handlers;

    function show(newRoute) {
      route = newRoute;
      const id = route.id;
      const allowed = index.byId.has(id);
      renderSecondary();

      if (allowed) {
        renderInfo();
        if (id !== currentId) {
          currentId = id;
          autoRetried = false;
          pausedByHide = false;
          descriptionExpanded = false;
          startPlayer(id);
        }
        return;
      }

      /* Not in the cached list: maybe an older video of a whitelisted
       * channel. Ask the browser, which checks with YouTube. */
      if (shared.player && shared.ready)
        shared.player.stopVideo();
      currentId = null;
      info.replaceChildren();
      if (!/^[A-Za-z0-9_-]{11}$/.test(id) || index.denied.has(id)) {
        showNotAllowed();
        return;
      }
      showOverlay([h('div', { class: 'spinner' }), h('div', {}, S.checking)]);
      if (checking === id)
        return;
      checking = id;
      bridge({ type: 'lookup', id }).then((ok) => {
        log('lookup ' + id + ' -> ' + ok);
        if (checking !== id)
          return;
        checking = null;
        /* The list isn't known yet (Kancil is still being asked): keep
         * the spinner; the update that brings the list checks again. */
        if (ok === null)
          return;
        if (destroyed || parseRoute().id !== id)
          return;
        if (ok) {
          if (!index.byId.has(id)) {
            index.byId.set(id, { id, title: '', sources: [] });
          }
          show(parseRoute());
        } else {
          showNotAllowed();
        }
      });
    }

    function showNotAllowed() {
      document.title = 'Nonton';
      showOverlay([
        h('svg', { class: 'illustration', viewBox: '0 0 24 24', width: 64, height: 64, 'aria-hidden': 'true' }, h('path', { d: ICONS.blocked, fill: '#fff' })),
        h('div', { style: 'font-size:22px;font-weight:600' }, S.notAllowedTitle),
        h('div', { style: 'opacity:.8' }, S.notAllowedBody),
        h('a', { class: 'pill-button', href: '/' }, icon(ICONS.home), S.backHome),
      ]);
    }

    show(initialRoute);

    return {
      key: 'watch',
      update(newRoute, options) {
        if (options && options.update && newRoute.id === currentId) {
          route = newRoute;
          renderInfo();
          renderSecondary();
          return;
        }
        window.scrollTo(0, 0);
        show(newRoute);
      },
      destroy() {
        destroyed = true;
        disarm();
        stopKick();
        stopProgress();
        hideOverlay();
        setLoading(false);
        resizeObserver.disconnect();
        window.removeEventListener('resize', place);
        clearInterval(placeTimer);
        if (shared.handlers === handlers)
          shared.handlers = null;
        /* Keep the player for the next video; just stop this one. */
        if (shared.player && shared.ready) {
          try { shared.player.stopVideo(); } catch (e) { /* ignore */ }
        }
        parkDock();
        document.title = 'Nonton';
      },
    };
  }
  /* ------------------------------------------------------------------ */

  buildIndex();
  if (window.matchMedia('(max-width: 1000px)').matches)
    document.body.classList.remove('sidebar-open');
  render();
  /* After the first page is up, so it doesn't slow that down. */
  setTimeout(warmUpPlayer, 1000);
})();
