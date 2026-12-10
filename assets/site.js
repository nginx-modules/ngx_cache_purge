/* ngx_cache_purge project site. No dependencies, no build step.
 *
 * The demo is a simulation of behavior documented in docs/HTTP_RESPONSES.md and
 * docs/EXAMPLES.md. It does not talk to a server. Colors repeat the tokens in site.css. */
(function () {
  'use strict';

  var doc = document;
  function $(sel, root) { return (root || doc).querySelector(sel); }
  function $$(sel, root) { return Array.prototype.slice.call((root || doc).querySelectorAll(sel)); }
  function clamp(x, a, b) { return Math.max(a, Math.min(b, x)); }
  function easeOut(p) { return 1 - Math.pow(1 - p, 3); }

  var mqReduce = window.matchMedia ? window.matchMedia('(prefers-reduced-motion: reduce)') : null;
  var reduce = !!(mqReduce && mqReduce.matches);

  /* =============================================================== demo */
  var COLS = 6, ROWS = 4, N = COLS * ROWS;
  var LABELS = ['/img/', '/css/', '/js/', '/api/'];
  var HOST = 'http://127.0.0.1:8080';
  var EXACT = 1; /* row 0, column 1: /img/hero.jpg */

  var MODES = {
    exact: {
      needs: 'proxy_cache_purge PURGE from 127.0.0.1;',
      cmd: 'curl -i -X PURGE ' + HOST + '/img/hero.jpg'
    },
    prefix: {
      needs: 'proxy_cache_purge PURGE from 127.0.0.1; cache_purge_background_queue on;',
      cmd: "curl -i -X PURGE '" + HOST + "/img/*'"
    },
    all: {
      needs: 'proxy_cache_purge PURGE purge_all from 127.0.0.1; cache_purge_background_queue on;',
      cmd: 'curl -i -X PURGE ' + HOST + '/content/anything'
    },
    generation: {
      needs: 'cache_purge_namespace + cache_purge_key; proxy_cache_key $cache_purge_key;',
      cmd: "curl -i -X PURGE '" + HOST + "/img/*'"
    },
    namespace: {
      needs: 'cache_purge_namespace + cache_purge_key; proxy_cache_purge PURGE purge_all from 127.0.0.1;',
      cmd: 'curl -i -X PURGE ' + HOST + '/content/anything'
    }
  };

  /* The demo canvas is the only scene. The hero is a picture. `ctx` and `G` always refer to the scene being laid out or drawn right now. */
  var scenes = [];
  var ctx = null;
  var elGo = $('#go'), elReset = $('#reset');
  var elServed = $('#g-served'), elDisk = $('#g-disk');
  var elTerm = $('#term'), elNeeds = $('#needs'), elOut = $('#outcome');
  var radios = $$('input[name="mode"]');
  var haveDemo = !!(elGo && elReset && elTerm && elNeeds && elOut && radios.length);

  var G = { W: 1, H: 1, dpr: 1, tw: 1, ch: 1, ox: 0, oy: 0 };
  var cubes = [];
  var laser = { on: false, kind: 'cubes', idxs: [], sweep: { a: 0, b: 0, t: 0 }, len: 1 };
  var tweens = [], parts = [];
  var raf = 0, last = 0, epoch = 0, running = false, refilling = false;
  var CANCELLED = { cancelled: true };
  var playAnyway = false;

  function makeCubes() {
    cubes = [];
    for (var i = 0; i < N; i++) cubes.push({ st: 'live', a: 1, lift: 0, hot: 0 });
  }

  function cubePos(i) {
    var r = Math.floor(i / COLS), c = i % COLS;
    return { x: G.ox + (c - r) * G.tw / 2, y: G.oy + (c + r) * G.tw / 4 };
  }
  function idx(r, c) { return r * COLS + c; }
  function rowIdxs(r) { var o = []; for (var c = 0; c < COLS; c++) o.push(idx(r, c)); return o; }
  function allIdxs() { var o = []; for (var i = 0; i < N; i++) o.push(i); return o; }
  function count(list, test) { var n = 0; list.forEach(function (i) { if (test(cubes[i])) n++; }); return n; }

  /* ---------------------------------------------------------- layout */
  function layoutScene(s) {
    var r = s.canvas.getBoundingClientRect();
    var dpr = Math.min(window.devicePixelRatio || 1, 2);
    var W = Math.max(1, Math.round(r.width)), H = Math.max(1, Math.round(r.height));
    var g = s.G;
    s.canvas.width = Math.round(W * dpr);
    s.canvas.height = Math.round(H * dpr);
    g.W = W; g.H = H; g.dpr = dpr;
    g.tw = Math.min(W * 0.17, H * 0.25);
    g.ch = g.tw * 0.36;
    g.ox = W / 2 - g.tw * 0.5 - W * 0.03; /* leave room on the right for the row labels */
    g.oy = H * 0.56 - g.tw + g.ch / 2;
  }

  function layout() {
    scenes.forEach(layoutScene);
    kick();
  }

  /* ------------------------------------------------------------ draw */
  function poly(pts, fill, stroke) {
    ctx.beginPath();
    ctx.moveTo(pts[0][0], pts[0][1]);
    for (var k = 1; k < pts.length; k++) ctx.lineTo(pts[k][0], pts[k][1]);
    ctx.closePath();
    if (fill) { ctx.fillStyle = fill; ctx.fill(); }
    if (stroke) { ctx.strokeStyle = stroke; ctx.stroke(); }
  }

  var PALETTE = {
    live: { top: '#25a63f', left: '#0c3f19', right: '#126324', edge: 'rgba(120,255,140,.55)' },
    pending: { top: '#25a63f', left: '#0c3f19', right: '#126324', edge: 'rgba(230,172,60,1)' },
    stale: { top: '#2a362d', left: '#171f19', right: '#1d2820', edge: 'rgba(128,147,134,.6)' }
  };

  function drawCube(i, now) {
    var c = cubes[i];
    if (c.a < 0.01) return;
    var p = cubePos(i), tw = G.tw, hw = tw / 2 * 0.78, hh = tw / 4 * 0.78;
    var h = G.ch, cy = p.y - c.lift * h * 1.2, cx = p.x;
    var pal = PALETTE[c.st === 'gone' ? 'live' : c.st];
    /* Cubes waiting to be deleted blink, each on its own phase. Reduced motion gets the lit state, steady. */
    var queued = c.st === 'pending' || c.st === 'stale';
    var on = queued && (reduce || Math.sin(now / 95 + i * 1.7) > 0);

    ctx.save();
    ctx.globalAlpha = clamp(c.a, 0, 1);
    ctx.lineWidth = 1;
    ctx.lineJoin = 'round';
    ctx.setLineDash(c.st === 'stale' ? [3, 3] : []);
    /* pending: still served, so amber. stale: already unreachable, so it stays grey and only its outline blinks. */
    var edge = on ? (c.st === 'pending' ? 'rgba(255,196,70,1)' : 'rgba(205,220,210,.95)') : (c.st === 'pending' ? 'rgba(230,172,60,.45)' : pal.edge);

    poly([[cx - hw, cy - h], [cx, cy - h + hh], [cx, cy + hh], [cx - hw, cy]], pal.left, edge);
    poly([[cx + hw, cy - h], [cx, cy - h + hh], [cx, cy + hh], [cx + hw, cy]], pal.right, edge);
    var top = [[cx, cy - h - hh], [cx + hw, cy - h], [cx, cy - h + hh], [cx - hw, cy - h]];
    poly(top, pal.top, edge);

    if (c.st === 'live' && !reduce) {
      var r = Math.floor(i / COLS), col = i % COLS;
      var sh = Math.pow(0.5 + 0.5 * Math.sin((col + r) * 0.7 - now / 700), 6);
      if (sh > 0.02) poly(top, 'rgba(201,255,209,' + (sh * 0.22) + ')');
    }
    if (on) poly(top, c.st === 'pending' ? 'rgba(255,190,60,.5)' : 'rgba(205,220,210,.16)');
    if (c.hot > 0.01) poly(top, 'rgba(201,255,209,' + clamp(c.hot, 0, 1) * 0.85 + ')');
    ctx.restore();
  }

  function laserPoints() {
    var out = [];
    if (laser.kind === 'sweep') {
      var a = cubePos(laser.sweep.a), b = cubePos(laser.sweep.b), t = laser.sweep.t;
      out.push({ x: a.x + (b.x - a.x) * t, y: a.y + (b.y - a.y) * t - G.ch });
    } else {
      laser.idxs.forEach(function (i) {
        var p = cubePos(i);
        out.push({ x: p.x, y: p.y - G.ch });
      });
    }
    return out;
  }

  function drawLaser() {
    var sx = G.W * 0.05, sy = G.H * 0.06;
    var len = laser.kind === 'sweep' ? 1 : laser.len;
    ctx.save();
    ctx.globalCompositeOperation = 'lighter';
    ctx.lineCap = 'round';
    laserPoints().forEach(function (t) {
      var ex = sx + (t.x - sx) * len, ey = sy + (t.y - sy) * len;
      var passes = [[10, 'rgba(77,255,99,.10)'], [4, 'rgba(77,255,99,.32)'], [1.4, 'rgba(201,255,209,.95)']];
      passes.forEach(function (ps) {
        ctx.lineWidth = ps[0]; ctx.strokeStyle = ps[1];
        ctx.beginPath(); ctx.moveTo(sx, sy); ctx.lineTo(ex, ey); ctx.stroke();
      });
      if (len > 0.98) {
        var g = ctx.createRadialGradient(ex, ey, 0, ex, ey, G.tw * 0.28);
        g.addColorStop(0, 'rgba(201,255,209,.85)');
        g.addColorStop(1, 'rgba(77,255,99,0)');
        ctx.fillStyle = g;
        ctx.fillRect(ex - G.tw * 0.3, ey - G.tw * 0.3, G.tw * 0.6, G.tw * 0.6);
      }
    });
    ctx.fillStyle = 'rgba(77,255,99,.9)';
    ctx.beginPath(); ctx.arc(sx, sy, 3, 0, 6.2832); ctx.fill();
    ctx.restore();
  }

  function draw(s, now) {
    ctx = s.ctx;
    G = s.G;
    var W = G.W, H = G.H;
    ctx.setTransform(G.dpr, 0, 0, G.dpr, 0, 0);
    ctx.clearRect(0, 0, W, H);

    var bg = ctx.createRadialGradient(W * 0.5, H * 0.56, 0, W * 0.5, H * 0.56, W * 0.55);
    bg.addColorStop(0, 'rgba(31,168,58,.16)');
    bg.addColorStop(1, 'rgba(5,8,6,0)');
    ctx.fillStyle = bg;
    ctx.fillRect(0, 0, W, H);

    var tw = G.tw, hw = tw / 2 * 0.78, hh = tw / 4 * 0.78, i, p;
    ctx.lineWidth = 1;
    ctx.setLineDash([]);
    for (i = 0; i < N; i++) {
      p = cubePos(i);
      poly([[p.x, p.y - hh], [p.x + hw, p.y], [p.x, p.y + hh], [p.x - hw, p.y]], null, 'rgba(43,65,50,.9)');
    }

    ctx.font = '400 ' + Math.max(10, Math.round(tw * 0.085)) + 'px "DejaVu Sans Mono", ui-monospace, Menlo, Consolas, monospace';
    ctx.fillStyle = '#8c9f92';
    ctx.textAlign = 'left';
    ctx.textBaseline = 'middle';
    for (var r = 0; r < ROWS; r++) {
      /* at the open end of each row, where no other row's cubes can cover the text */
      var lx = G.ox + (COLS + 0.1 - r) * tw / 2, ly = G.oy + (COLS + 0.1 + r) * tw / 4;
      ctx.fillText(LABELS[r], lx, ly);
    }

    for (var d = 0; d <= ROWS + COLS - 2; d++) {
      for (var rr = 0; rr < ROWS; rr++) {
        var cc = d - rr;
        if (cc >= 0 && cc < COLS) drawCube(idx(rr, cc), now);
      }
    }

    if (laser.on) drawLaser();

    ctx.save();
    ctx.globalCompositeOperation = 'lighter';
    parts.forEach(function (q) {
      ctx.globalAlpha = clamp(1 - q.life / q.max, 0, 1);
      ctx.fillStyle = '#4dff63';
      ctx.fillRect(G.ox + q.x * G.tw, G.oy + q.y * G.tw, q.s, q.s);
    });
    ctx.restore();
  }

  /* ------------------------------------------------- frame and tweens */
  function runTweens(now) {
    var list = tweens.slice();
    list.forEach(function (t) {
      if (t.my !== epoch) { tweens.splice(tweens.indexOf(t), 1); t.done(); return; }
      if (t.t0 < 0) t.t0 = now;
      var p = clamp((now - t.t0) / t.ms, 0, 1);
      t.fn(p);
      if (p >= 1) { tweens.splice(tweens.indexOf(t), 1); t.done(); }
    });
  }

  function update(dt) {
    cubes.forEach(function (c) { if (c.hot > 0) c.hot = Math.max(0, c.hot - dt * 2.6); });
    parts = parts.filter(function (q) {
      q.life += dt;
      q.vy += 2.2 * dt; /* particles live in tile-width units, so every canvas draws them alike */
      q.x += q.vx * dt;
      q.y += q.vy * dt;
      return q.life < q.max;
    });
  }

  /* The scenario in go() waits on tweens, and the controls sit below the canvas, so state
   * must keep advancing while the canvas is scrolled out of view. Only drawing is skipped. */
  function anyVisible() { return scenes.some(function (s) { return s.visible; }); }

  function needsLoop() {
    if (doc.hidden) return false; /* rAF is paused anyway; time-based tweens catch up on return */
    if (tweens.length || parts.length) return true;
    if (!anyVisible()) return false;
    if (laser.on || !reduce) return true; /* idle shimmer and pulsing queue markers */
    return cubes.some(function (c) { return c.hot > 0; });
  }

  function frame(now) {
    raf = 0;
    var dt = last ? Math.min(0.05, (now - last) / 1000) : 0.016;
    last = now;
    runTweens(now);
    update(dt);
    scenes.forEach(function (s) { if (s.visible) draw(s, now); });
    if (needsLoop()) raf = requestAnimationFrame(frame); else last = 0;
  }

  function kick() {
    if (!raf) raf = requestAnimationFrame(frame);
  }

  function tween(ms, fn, my) {
    return new Promise(function (resolve) {
      if (reduce || ms <= 0) { fn(1); kick(); resolve(); return; }
      tweens.push({ ms: ms, fn: fn, t0: -1, my: my, done: resolve });
      kick();
    });
  }

  function wait(ms, my) {
    return new Promise(function (resolve) { setTimeout(resolve, ms); }).then(function () {
      if (my !== epoch) throw CANCELLED;
    });
  }
  function alive(my) { if (my !== epoch) throw CANCELLED; }

  /* ------------------------------------------------------- terminal */
  function tClear() { elTerm.textContent = ''; }
  function tLine(text, cls) {
    var s = doc.createElement('span');
    if (cls) s.className = cls;
    s.textContent = text + '\n';
    elTerm.appendChild(s);
    elTerm.scrollTop = elTerm.scrollHeight;
  }
  function tType(text, my) {
    var s = doc.createElement('span');
    elTerm.appendChild(s);
    return new Promise(function (resolve) {
      if (reduce) { s.textContent = text + '\n'; resolve(); return; }
      var i = 0, step = Math.max(1, Math.ceil(text.length / 24));
      (function next() {
        if (my !== epoch) { resolve(); return; }
        i = Math.min(text.length, i + step);
        s.textContent = text.slice(0, i) + (i === text.length ? '\n' : '');
        elTerm.scrollTop = elTerm.scrollHeight;
        if (i < text.length) setTimeout(next, 16); else resolve();
      })();
    }).then(function () { alive(my); });
  }

  function respond(status, reason, code, cls, bodyLines) {
    tLine('');
    tLine('HTTP/1.1 ' + status + ' ' + reason, cls);
    tLine('Cache-Purge-Code: ' + code);
    tLine('Cache-Control: no-store');
    tLine('Content-Type: application/json');
    tLine('');
    bodyLines.forEach(function (b) { tLine(b[0], b[1]); });
  }

  function jsonBody(code, deleted) {
    return [
      ['{"key":"/img/hero.jpg","key_encoding":"utf-8",'],
      [' "code":"' + code + '","complete":true,"cleanup_pending":false,'],
      [' "deleted":' + deleted + ',"delete_errors":0,"scan_errors":0}']
    ];
  }

  function setGauges() {
    elServed.textContent = String(count(allIdxs(), function (c) { return c.st === 'live' || c.st === 'pending'; }));
    elDisk.textContent = String(count(allIdxs(), function (c) { return c.st !== 'gone'; }));
  }

  function say(msg) { elOut.textContent = msg; }

  /* ------------------------------------------------------ cube ops */
  function spawn(i) {
    if (reduce) return;
    var row = Math.floor(i / COLS), col = i % COLS;
    for (var k = 0; k < 12; k++) {
      parts.push({
        x: (col - row) / 2 + (Math.random() - 0.5) * 0.3, y: (col + row) / 4 - 0.36 * 0.9,
        vx: (Math.random() - 0.5) * 1.2, vy: -(0.3 + Math.random() * 0.9),
        life: 0, max: 0.45 + Math.random() * 0.4, s: 1.5 + Math.random() * 2.2
      });
    }
  }

  function removeCube(i, my) {
    var c = cubes[i];
    if (c.st === 'gone') return;
    c.st = 'gone';
    c.hot = 1;
    spawn(i);
    setGauges();
    var a0 = c.a, l0 = c.lift;
    tween(300, function (p) { c.a = a0 * (1 - p); c.lift = l0 + 0.9 * easeOut(p); }, my);
  }

  function refill(animate) {
    var my = epoch;
    cubes.forEach(function (c) { c.st = 'live'; c.hot = 0; });
    parts = [];
    laser.on = false;
    setGauges();
    if (!animate || reduce) {
      cubes.forEach(function (c) { c.a = 1; c.lift = 0; });
      kick();
      return;
    }
    cubes.forEach(function (c) { c.a = 0; c.lift = 1.4; });
    var total = 420 + (ROWS + COLS) * 40;
    refilling = true;
    tween(total, function (p) {
      var t = p * total;
      cubes.forEach(function (c, i) {
        var delay = (Math.floor(i / COLS) + (i % COLS)) * 40;
        var q = easeOut(clamp((t - delay) / 420, 0, 1));
        c.a = q; c.lift = 1.4 * (1 - q);
      });
    }, my).then(function () { if (my === epoch) refilling = false; });
  }

  /* ------------------------------------------------------- sequences */
  /* The beam always ends on the top face of the cube at rest. It must not follow the cube when
   * removal lifts it, or the end of the beam drifts into empty space above the slot. */
  function aim(idxs) { laser.kind = 'cubes'; laser.idxs = idxs; laser.len = 0; laser.on = true; }

  function sweep(rows, msPerRow, onHit, my) {
    var chain = Promise.resolve();
    rows.forEach(function (r) {
      chain = chain.then(function () {
        alive(my);
        laser.kind = 'sweep'; laser.on = true; laser.len = 1;
        laser.sweep = { a: idx(r, 0), b: idx(r, COLS - 1), t: 0 };
        var seen = {};
        return tween(msPerRow, function (p) {
          laser.sweep.t = p;
          var upto = Math.min(COLS - 1, Math.floor(p * COLS * 0.9999));
          if (p >= 1) upto = COLS - 1;
          for (var k = 0; k <= upto; k++) {
            if (!seen[k]) { seen[k] = 1; onHit(idx(r, k)); }
          }
        }, my);
      });
    });
    return chain.then(function () { alive(my); laser.on = false; kick(); });
  }

  function walk(idxs, gap, my) {
    var chain = Promise.resolve();
    idxs.forEach(function (i) {
      chain = chain.then(function () {
        alive(my);
        var st = cubes[i].st;
        if (st === 'pending' || st === 'stale') {
          removeCube(i, my);
          return wait(gap, my);
        }
      });
    });
    return chain;
  }

  function runExact(my) {
    var i = EXACT;
    return tType('$ ' + MODES.exact.cmd, my).then(function () {
      aim([i]);
      return tween(150, function (p) { laser.len = easeOut(p); }, my);
    }).then(function () {
      alive(my);
      var had = cubes[i].st !== 'gone';
      if (had) removeCube(i, my);
      return wait(170, my).then(function () {
        alive(my);
        laser.on = false;
        if (had) {
          respond(200, 'OK', 'purged', 't-ok', jsonBody('purged', 1));
          say('200 purged. The file was deleted before this response was sent.');
        } else {
          respond(200, 'OK', 'no_match', 't-ok', jsonBody('no_match', 0));
          say('200 no_match. The entry was already gone, so nothing was deleted. A missing entry is a success, not an error.');
        }
      });
    });
  }

  function runQueued(rows, label, my) {
    var targets = [];
    rows.forEach(function (r) { targets = targets.concat(rowIdxs(r)); });
    return tType('$ ' + MODES[rows.length === 1 ? 'prefix' : 'all'].cmd, my).then(function () {
      return sweep(rows, rows.length === 1 ? 360 : 160, function (i) {
        if (cubes[i].st === 'live') { cubes[i].st = 'pending'; cubes[i].hot = 1; }
      }, my);
    }).then(function () {
      alive(my);
      var n = count(targets, function (c) { return c.st === 'pending'; });
      respond(202, 'Accepted', 'accepted', 't-warn', [['# body: code "accepted", complete false, cleanup_pending true', 't-dim']]);
      say(n
        ? '202 accepted. ' + n + ' files are still on disk and still served. The queue has only admitted the task.'
        : '202 accepted. Nothing matched ' + label + ', but the module only admitted a task. It does not know that yet.');
      setGauges();
      return wait(900, my).then(function () {
        return walk(targets, rows.length === 1 ? 90 : 40, my);
      }).then(function () {
        return wait(150, my);
      }).then(function () {
        alive(my);
        tLine('');
        tLine('# later: the background walk has finished', 't-dim');
        say(n
          ? 'The queue removed ' + n + ' files. The 202 only said the work was admitted; it did not promise this.'
          : 'The walk finished and found nothing to remove.');
      });
    });
  }

  function runGeneration(my) {
    var targets = rowIdxs(0);
    return tType('$ ' + MODES.generation.cmd, my).then(function () {
      aim(targets);
      return tween(150, function (p) { laser.len = easeOut(p); }, my);
    }).then(function () {
      alive(my);
      targets.forEach(function (i) {
        if (cubes[i].st === 'live' || cubes[i].st === 'pending') { cubes[i].st = 'stale'; cubes[i].hot = 1; }
      });
      setGauges();
      return wait(120, my);
    }).then(function () {
      alive(my);
      laser.on = false;
      var n = count(targets, function (c) { return c.st === 'stale'; });
      respond(200, 'OK', 'invalidated', 't-ok', [['# body: code "invalidated", complete true, cleanup_pending true', 't-dim']]);
      say('200 invalidated. New requests for /img/* miss at once, although ' + n + ' files are still on disk. Their cleanup is deferred.');
      return wait(900, my).then(function () {
        return walk(targets, 90, my);
      }).then(function () {
        return wait(150, my);
      }).then(function () {
        alive(my);
        tLine('');
        tLine('# later: deferred cleanup has finished', 't-dim');
        say('Deferred cleanup removed ' + n + ' files. The invalidation was already effective before it ran.');
      });
    });
  }

  /* Namespace-wide invalidation (purge_all on a location bound to a namespace): the baseline moves
   * and every key without its own rule is unreachable at once. Only the cleanup, which covers the
   * cache path of this location, comes later. The blast is therefore two separate events. */
  function runNamespace(my) {
    var all = [];
    for (var i = 0; i < N; i++) all.push(i);
    return tType('$ ' + MODES.namespace.cmd, my).then(function () {
      aim(all);
      return tween(150, function (p) { laser.len = easeOut(p); }, my);
    }).then(function () {
      alive(my);
      all.forEach(function (i) {
        if (cubes[i].st === 'live' || cubes[i].st === 'pending') { cubes[i].st = 'stale'; cubes[i].hot = 1; }
      });
      setGauges();
      return wait(140, my);
    }).then(function () {
      alive(my);
      laser.on = false;
      var n = count(all, function (c) { return c.st === 'stale'; });
      respond(200, 'OK', 'invalidated', 't-ok', [['# body: code "invalidated", complete true, cleanup_pending true', 't-dim']]);
      say('200 invalidated. Every key in the namespace misses at once, although ' + n + ' files are still on disk. Cleanup is deferred and only covers this location\'s cache path.');
      return wait(900, my).then(function () {
        /* Cleanup collapses the stack one diagonal at a time. */
        var d = 0, steps = ROWS + COLS - 1;
        function next() {
          if (d >= steps) return Promise.resolve();
          var cur = d++;
          all.forEach(function (i) {
            if (Math.floor(i / COLS) + (i % COLS) === cur && cubes[i].st === 'stale') removeCube(i, my);
          });
          return wait(75, my).then(next);
        }
        return next();
      }).then(function () {
        return wait(150, my);
      }).then(function () {
        alive(my);
        tLine('');
        tLine('# later: deferred cleanup has finished', 't-dim');
        say('Deferred cleanup removed ' + n + ' files. The invalidation was already effective before it ran.');
      });
    });
  }

  function currentMode() {
    var m = 'exact';
    radios.forEach(function (r) { if (r.checked) m = r.value; });
    return m;
  }

  function setBusy(b) {
    running = b;
    elGo.setAttribute('aria-disabled', b ? 'true' : 'false');
  }

  function go() {
    if (running) return;
    /* Starting a run cancels the tweens of the current epoch. If the cubes were still dropping in,
     * they would stay invisible, so land them first. */
    if (refilling) {
      cubes.forEach(function (c) { c.a = 1; c.lift = 0; });
      refilling = false;
    }
    var my = ++epoch;
    var mode = currentMode();
    setBusy(true);
    tClear();
    say('');
    var p = mode === 'exact' ? runExact(my)
      : mode === 'prefix' ? runQueued([0], '/img/*', my)
      : mode === 'all' ? runQueued([0, 1, 2, 3], 'the zone', my)
      : mode === 'namespace' ? runNamespace(my)
      : runGeneration(my);
    p.then(function () { if (my === epoch) setBusy(false); }, function (e) {
      if (e !== CANCELLED) { if (window.console) console.error(e); if (my === epoch) setBusy(false); }
    });
  }

  function idle() {
    var m = currentMode();
    var md = $('#mode-desc'), cur = $('input[name="mode"]:checked');
    if (md && cur) { var d = cur.parentNode.querySelector('.m-desc'); md.innerHTML = d ? d.innerHTML : ''; }
    tClear();
    tLine('$ ' + MODES[m].cmd);
    tLine('');
    tLine('# Press "Send PURGE" to send this request.', 't-dim');
    elNeeds.textContent = MODES[m].needs;
    say('');
  }

  function setMode(m, scroll) {
    radios.forEach(function (r) { r.checked = r.value === m; });
    epoch++;
    setBusy(false);
    laser.on = false;
    idle();
    refill(true);
    if (scroll) {
      var box = $('.demo-box');
      if (box) box.scrollIntoView({ block: 'center' });
      elGo.focus({ preventScroll: true });
    }
  }

  function initDemo() {
    ['scene-demo'].forEach(function (id) {
      var c = doc.getElementById(id), x = c && c.getContext ? c.getContext('2d') : null;
      if (x) scenes.push({ canvas: c, ctx: x, G: { W: 1, H: 1, dpr: 1, tw: 1, ch: 1, ox: 0, oy: 0 }, visible: true });
    });
    makeCubes();
    layout();
    setGauges();
    idle();
    refill(true);

    elGo.addEventListener('click', go);
    elReset.addEventListener('click', function () { setMode(currentMode(), false); });
    radios.forEach(function (r) {
      r.addEventListener('change', function () { if (r.checked) setMode(r.value, false); });
    });
    $$('[data-demo]').forEach(function (b) {
      b.addEventListener('click', function () { setMode(b.getAttribute('data-demo'), true); });
    });

    if (scenes.length) {
      if (window.ResizeObserver) {
        var ro = new ResizeObserver(layout);
        scenes.forEach(function (s) { ro.observe(s.canvas); });
      } else window.addEventListener('resize', layout);
      if (window.IntersectionObserver) {
        var io = new IntersectionObserver(function (es) {
          es.forEach(function (e) {
            scenes.forEach(function (s) { if (s.canvas === e.target) s.visible = e.isIntersecting; });
          });
          kick();
        });
        scenes.forEach(function (s) { io.observe(s.canvas); });
      }
      doc.addEventListener('visibilitychange', function () { if (!doc.hidden) kick(); });
      if (doc.fonts && doc.fonts.ready) doc.fonts.ready.then(kick);
    }
    /* A system that asks for reduced motion (some remote desktops and power-saving modes do, without
     * the person knowing) would otherwise get a demo with no visible animation and no hint why. */
    var mnote = $('#motion-note'), mbtn = $('#motion-toggle');
    function syncMotion() {
      var sys = !!(mqReduce && mqReduce.matches);
      reduce = sys && !playAnyway;
      if (mnote) mnote.hidden = !sys;
      if (mbtn) {
        mbtn.setAttribute('aria-pressed', playAnyway ? 'true' : 'false');
        mbtn.textContent = playAnyway ? 'Respect my system setting' : 'Play the animation anyway';
      }
      kick();
    }
    try { playAnyway = window.localStorage.getItem('ngx-play-anyway') === '1'; } catch (e) { /* storage can be blocked */ }
    if (mbtn) mbtn.addEventListener('click', function () {
      playAnyway = !playAnyway;
      try { window.localStorage.setItem('ngx-play-anyway', playAnyway ? '1' : '0'); } catch (e) { /* ignore */ }
      syncMotion();
      if (playAnyway) setMode(currentMode(), false);   /* show the fly-in right away */
    });
    syncMotion();
    if (mqReduce) {
      var onMq = function () { syncMotion(); };
      if (mqReduce.addEventListener) mqReduce.addEventListener('change', onMq);
      else if (mqReduce.addListener) mqReduce.addListener(onMq);
    }
  }

  /* ================================================== copy buttons */
  var status = doc.createElement('span');
  status.className = 'sr-only';
  status.setAttribute('role', 'status');
  doc.body.appendChild(status);

  function copyText(text) {
    if (navigator.clipboard && navigator.clipboard.writeText) return navigator.clipboard.writeText(text);
    return new Promise(function (resolve, reject) {
      var ta = doc.createElement('textarea');
      ta.value = text; ta.setAttribute('readonly', '');
      ta.style.cssText = 'position:fixed;top:0;left:-9999px';
      doc.body.appendChild(ta);
      ta.select();
      var ok = false;
      try { ok = doc.execCommand('copy'); } catch (e) { ok = false; }
      doc.body.removeChild(ta);
      ok ? resolve() : reject(new Error('copy failed'));
    });
  }

  function initCopy() {
    $$('.code .copy').forEach(function (btn) {
      var code = $('code', btn.parentNode);
      var label = btn.textContent;
      btn.addEventListener('click', function () {
        copyText(code.textContent).then(function () {
          btn.textContent = 'Copied';
          status.textContent = 'Copied to clipboard';
        }, function () {
          btn.textContent = 'Press Ctrl+C';
          var sel = window.getSelection(), rg = doc.createRange();
          rg.selectNodeContents(code); sel.removeAllRanges(); sel.addRange(rg);
          status.textContent = 'Copy failed. The code is selected.';
        });
        setTimeout(function () { btn.textContent = label; status.textContent = ''; }, 1800);
      });
    });
  }

  /* ============================================ syntax highlighting */
  var TOKEN = /(#.*$)|("(?:[^"\\]|\\.)*")|('[^']*')|(\$\{?[A-Za-z_][A-Za-z0-9_]*\}?)/g;

  function highlight(codeEl) {
    var lang = codeEl.getAttribute('data-lang');
    var lines = codeEl.textContent.split('\n');
    var frag = doc.createDocumentFragment();
    lines.forEach(function (line, n) {
      var pos = 0, m, start = 0;
      function plain(s) { if (s) frag.appendChild(doc.createTextNode(s)); }
      function span(cls, s) { var e = doc.createElement('span'); e.className = cls; e.textContent = s; frag.appendChild(e); }
      if (lang === 'nginx') {
        var d = /^(\s*)([a-z_][a-z0-9_]*)(?=[\s;{]|$)/.exec(line);
        if (d) { plain(d[1]); span('c-dir', d[2]); start = d[0].length; }
      }
      TOKEN.lastIndex = start;
      pos = start;
      while ((m = TOKEN.exec(line))) {
        plain(line.slice(pos, m.index));
        span(m[1] ? 'c-com' : m[4] ? 'c-var' : 'c-str', m[0]);
        pos = m.index + m[0].length;
      }
      plain(line.slice(pos));
      if (n < lines.length - 1) frag.appendChild(doc.createTextNode('\n'));
    });
    codeEl.textContent = '';
    codeEl.appendChild(frag);
  }

  function initHighlight() { $$('pre code[data-lang]').forEach(highlight); }

  /* ============================================================ tabs */
  function initTabs() {
    $$('[data-tabs]').forEach(function (root) {
      var tabs = $$('[role="tab"]', root);
      function show(tab, focus) {
        tabs.forEach(function (t) {
          var on = t === tab;
          t.setAttribute('aria-selected', on ? 'true' : 'false');
          t.tabIndex = on ? 0 : -1;
          var panel = doc.getElementById(t.getAttribute('aria-controls'));
          if (panel) panel.hidden = !on;
        });
        if (focus) tab.focus();
      }
      var current = tabs.filter(function (t) { return t.getAttribute('aria-selected') === 'true'; })[0] || tabs[0];
      show(current, false); /* the markup shows every panel, so readers without script lose nothing */
      tabs.forEach(function (t, i) {
        t.addEventListener('click', function () { show(t, false); });
        t.addEventListener('keydown', function (e) {
          var j = -1;
          if (e.key === 'ArrowRight') j = (i + 1) % tabs.length;
          else if (e.key === 'ArrowLeft') j = (i + tabs.length - 1) % tabs.length;
          else if (e.key === 'Home') j = 0;
          else if (e.key === 'End') j = tabs.length - 1;
          if (j >= 0) { e.preventDefault(); show(tabs[j], true); }
        });
      });
    });
  }

  /* ======================================================== scrollspy */
  function initSpy() {
    var links = $$('.nav a[href^="#"]');
    var map = {};
    links.forEach(function (a) { map[a.getAttribute('href').slice(1)] = a; });
    var nav = $('.nav');
    function mark(id) {
      links.forEach(function (a) {
        if (a === map[id]) {
          a.setAttribute('aria-current', 'true');
          if (nav && nav.scrollWidth > nav.clientWidth) {
            nav.scrollLeft = a.offsetLeft - (nav.clientWidth - a.offsetWidth) / 2;
          }
        } else a.removeAttribute('aria-current');
      });
    }
    if (!window.IntersectionObserver) return;
    var io = new IntersectionObserver(function (es) {
      es.forEach(function (e) { if (e.isIntersecting) mark(e.target.id); });
    }, { rootMargin: '-25% 0px -65% 0px' });
    Object.keys(map).forEach(function (id) { var s = doc.getElementById(id); if (s) io.observe(s); });
  }

  /* ================================================= latest release */
  /* The page is built with the newest tag in the checkout. When a visitor's browser
   * can reach the GitHub API, show the newest stable tag it reports instead. A
   * failure leaves the built value in place. */
  function initLatest() {
    var els = $$('[data-latest]');
    if (!els.length || !window.fetch) return;
    var ctl = window.AbortController ? new AbortController() : null;
    var timer = ctl ? setTimeout(function () { ctl.abort(); }, 4000) : 0;
    fetch('https://api.github.com/repos/nginx-modules/ngx_cache_purge/releases?per_page=30', {
      headers: { Accept: 'application/vnd.github+json' }, signal: ctl ? ctl.signal : undefined
    }).then(function (r) { if (!r.ok) throw new Error(String(r.status)); return r.json(); }).then(function (list) {
      var best = null;
      list.forEach(function (rel) {
        var m = /^v?(\d+)\.(\d+)\.(\d+)$/.exec(rel.tag_name || '');
        if (!m || rel.prerelease || rel.draft) return;
        var v = [+m[1], +m[2], +m[3]];
        if (!best || v[0] > best.v[0] || (v[0] === best.v[0] && (v[1] > best.v[1] || (v[1] === best.v[1] && v[2] > best.v[2])))) best = { v: v, tag: rel.tag_name };
      });
      if (!best) return;
      els.forEach(function (a) {
        a.textContent = best.tag;
        a.href = 'https://github.com/nginx-modules/ngx_cache_purge/releases/tag/' + best.tag;
      });
    }).catch(function () { /* keep the built value */ }).then(function () { if (timer) clearTimeout(timer); });
  }

  /* ============================================================ start */
  initHighlight();
  initCopy();
  initTabs();
  initSpy();
  if (haveDemo) initDemo();
  initLatest();
})();
