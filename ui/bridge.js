// ZeroIsland WebView2 bridge: replaces Electron preload.js with native C++ messaging.
(function () {
  var wv = window.chrome && window.chrome.webview;
  var seq = 1;
  var pending = {};
  var listeners = {};
  var syncLang = 'ru';

  function emit(ev, data) {
    var arr = listeners[ev];
    if (!arr) return;
    for (var i = 0; i < arr.length; i++) {
      try { arr[i](data); } catch (e) {}
    }
  }

  function on(ev, cb) {
    if (typeof cb !== 'function') return;
    if (!listeners[ev]) listeners[ev] = [];
    listeners[ev].push(cb);
  }

  function send(cmd, args) {
    if (!wv) return;
    try { wv.postMessage({ type: 'send', cmd: cmd, args: args || [] }); } catch (e) {}
  }

  function invoke(cmd, args) {
    return new Promise(function (resolve) {
      if (!wv) { resolve(null); return; }
      var id = seq++;
      pending[id] = resolve;
      try {
        wv.postMessage({ type: 'invoke', id: id, cmd: cmd, args: args || [] });
      } catch (e) {
        delete pending[id];
        resolve(null);
      }
      setTimeout(function () {
        if (pending[id]) { delete pending[id]; resolve(null); }
      }, 15000);
    });
  }

  if (wv) {
    wv.addEventListener('message', function (e) {
      var msg = e && e.data;
      if (!msg || typeof msg !== 'object') return;
      if (msg.type === 'res' && msg.id && pending[msg.id]) {
        var fn = pending[msg.id];
        delete pending[msg.id];
        fn(msg.value);
      } else if (msg.type === 'ev' && msg.name) {
        if (msg.name === 'lang-sync' && msg.data) syncLang = String(msg.data);
        emit(msg.name, msg.data);
      }
    });
  }

  window.api = {
    openUrl: function (u) { send('open-url', [String(u || '')]); },
    dropPaths: function () { return []; },
    hover: function (over) { send('hover', [!!over]); },
    onQuick: function (cb) { on('quick', cb); },
    quickState: function (v) { send('quick-state', [!!v]); },
    quickCopy: function (t) { send('quick-copy', [String(t || '')]); },
    fxRates: function () { return invoke('fx-rates'); },
    translate: function (t, to) { return invoke('translate', [String(t || ''), String(to || '')]); },
    micToggle: function () { send('mic-toggle'); },
    onGameBreak: function (cb) { on('game-break', cb); },
    filePath: function (f) { return (f && f.path) || ''; },
    shelfGet: function () { return invoke('shelf-get'); },
    shelfAdd: function (paths) { return invoke('shelf-add', [paths || []]); },
    shelfRemove: function (p) { return invoke('shelf-remove', [String(p || '')]); },
    shelfClear: function () { return invoke('shelf-clear'); },
    shelfDrag: function (p) { send('shelf-drag', [String(p || '')]); },
    shelfOpen: function (p) { send('shelf-open', [String(p || '')]); },
    shelfShow: function (p) { send('shelf-show', [String(p || '')]); },
    islandRect: function (r) { send('island-rect', [r || {}]); },
    onClip: function (cb) { on('clip', cb); },
    clipList: function () { return invoke('clip-list'); },
    clipUse: function (i) { return invoke('clip-use', [i]); },
    clipClear: function () { return invoke('clip-clear'); },
    onHoverPt: function (cb) { on('hover-pt', cb); },
    screenshot: function () { send('screenshot'); },
    focus: function (v) { return invoke('focus', [!!v]); },
    sysStats: function () { return invoke('sys-stats'); },
    weather: function () { return invoke('weather'); },
    onFocusLive: function (cb) { on('focus-live', cb); },
    onApp: function (cb) { on('app-live', cb); },
    appsLoad: function () { return invoke('apps-load'); },
    appsSave: function (d) { return invoke('apps-save', [d]); },
    appsPick: function () { return invoke('apps-pick'); },
    appIcon: function (p) { return invoke('app-icon', [String(p || '')]); },
    appLaunch: function (p) { return invoke('app-launch', [String(p || '')]); },
    notesLoad: function () { return invoke('notes-load'); },
    notesSave: function (d) { return invoke('notes-save', [d]); },
    favsLoad: function () { return invoke('favs-load'); },
    favsSave: function (d) { return invoke('favs-save', [d]); },
    soundLoad: function () { return invoke('sound-load'); },
    soundPick: function () { return invoke('sound-pick'); },
    soundClear: function () { return invoke('sound-clear'); },
    mediaOpenTrack: function (t) { return invoke('media-open-track', [t]); },
    vol: function (mode, level) { return invoke('vol', [String(mode || 'get'), level]); },
    statAdd: function (n) { send('stat-add', [String(n || '')]); },
    // All features are free & unlocked in ZeroIsland
    licStatus: function () { return Promise.resolve({ pro: true, plan: 'life', name: 'ZeroIsland', daysLeft: 0 }); },
    licMachine: function () { return Promise.resolve(''); },
    licActivate: function () { return Promise.resolve({ ok: true, pro: true, plan: 'life', name: 'ZeroIsland', daysLeft: 0 }); },
    onLicRevoked: function () {},
    notifAct: function (act, app) { return invoke('notif-act', [String(act || ''), String(app || '')]); },
    onCall: function (cb) { on('callstate', cb); },
    notifGet: function () { return invoke('notif-get'); },
    notifSet: function (v) { return invoke('notif-set', [!!v]); },
    onNotif: function (cb) { on('notif', cb); },
    openBuy: function () {},
    openReview: function () {},
    openTg: function () { send('open-url', ['https://github.com/danta0057-dot/ZeroIsland']); },
    daySummary: function () { return invoke('day-summary'); },
    mediaFocus: function (id, title) { return invoke('media-focus', [String(id || ''), String(title || '')]); },
    bindsGet: function () { return invoke('binds-get'); },
    bindsSet: function (b) { return invoke('binds-set', [b]); },
    bindsPause: function (v) { send('binds-pause', [!!v]); },
    onHotkey: function (cb) { on('hotkey', cb); },
    focusWin: function () { send('focus-window'); },
    designLoad: function () { return invoke('design-load'); },
    designSave: function (d) { return invoke('design-save', [d]); },
    designImage: function () { return invoke('design-image'); },
    designImageClear: function () { return invoke('design-image-clear'); },
    customLoad: function () { return invoke('custom-load'); },
    customSave: function (d) { return invoke('custom-save', [d]); },
    displaysList: function () { return invoke('displays-list'); },
    volMaster: function () { return invoke('vol-master'); },
    devBatt: function () { return invoke('dev-batt'); },
    cursorInWin: function () { return invoke('cursor-in-win'); },
    loreGet: function () { return Promise.resolve([]); },
    loreOpen: function () {},
    ecoGet: function () { return invoke('eco-get'); },
    ecoSet: function (v) { return invoke('eco-set', [!!v]); },
    mixSet: function (id, v) { send('mix-set', [id, v]); },
    mixMute: function (id, m) { send('mix-mute', [id, !!m]); },
    displaySet: function (id) { return invoke('display-set', [id]); },
    customDragStart: function (sx, sy) { send('custom-drag-start', [sx, sy]); },
    customDragMove: function (dx, dy) { return invoke('custom-drag-move', [dx, dy]); },
    customDragEnd: function () { return invoke('custom-drag-end'); },
    customReset: function () { return invoke('custom-reset'); },
    blurActive: function (v) { send('blur-active', [!!v]); },
    onBlurBg: function (cb) { on('blur-bg', cb); },
    onGreet: function (cb) { on('greet', cb); },
    autohideGet: function () { return invoke('autohide-get'); },
    autohideSet: function (v) { return invoke('autohide-set', [!!v]); },
    gameGet: function () { return invoke('game-get'); },
    fxGet: function () { return invoke('fx-get'); },
    lyricsGet: function (q) { return invoke('lyrics-get', [q || {}]); },
    onDl: function (cb) { on('dl', cb); },
    onDlDone: function (cb) { on('dl-done', cb); },
    dlOpen: function (p) { send('dl-open', [String(p || '')]); },
    fxSet: function (d) { return invoke('fx-set', [d || {}]); },
    gameSet: function (patch) { return invoke('game-set', [patch || {}]); },
    onGame: function (cb) { on('game', cb); },
    onKeys: function (cb) { on('keys', cb); },
    onEv: function (cb) { on('ev', cb); },
    autostartGet: function () { return invoke('autostart-get'); },
    autostartSet: function (v) { return invoke('autostart-set', [!!v]); },
    hide: function () { send('hide'); },
    quit: function () { send('quit'); },
    mediaCmd: function (cmd) { send('media-cmd', [String(cmd || '')]); },
    langGet: function () { return syncLang; },
    langSet: function (l) { syncLang = String(l || 'ru'); return invoke('lang-set', [syncLang]); },
    onVis: function (cb) { on('vis', cb); },
    onPeekCharge: function (cb) { on('peek-charge', cb); },
    onMedia: function (cb) { on('media', cb); },
    on: function (ch, cb) {
      if (ch === 'toggle' || ch === 'timer' || ch === 'focus') on(ch, cb);
    }
  };
})();
