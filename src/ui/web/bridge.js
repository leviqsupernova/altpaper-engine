"use strict";
// The page: draws the approved layout from what the client (altpaper-ui) says,
// over WebChannel.  Titles, tags, labels and errors come from the daemon or from
// Steam: they only ever go in through textContent.

(function () {
  const L = window.Logic;
  const $ = (s) => document.querySelector(s);
  const $$ = (s) => [...document.querySelectorAll(s)];
  const el = (tag, cls, text) => {
    const e = document.createElement(tag);
    if (cls) e.className = cls;
    if (text != null) e.textContent = text;
    return e;
  };
  const icon = (id) => document.getElementById(id).content.cloneNode(true);
  const calm = matchMedia("(prefers-reduced-motion:reduce)");
  const replay = (e, cls) => { e.classList.remove(cls); void e.offsetWidth; e.classList.add(cls); };
  // In-page dropdown: QtWebEngine shows a <select> list as a native popup that ignores the page's styles.
  function dropdown(label, names, index, pick, cls = "dd") {
    const b = el("button", cls);
    b.type = "button";
    b.setAttribute("aria-label", label);
    b.setAttribute("aria-haspopup", "listbox");
    b.setAttribute("aria-expanded", "false");
    const text = el("span", null, names[index] ?? names[0] ?? "");
    b.append(text, icon("icoDown"));
    b.disabled = !names.length;
    let menu = null;
    const outside = (e) => { if (!menu.contains(e.target) && !b.contains(e.target)) close(false); };
    const scrolled = (e) => { if (!menu.contains(e.target)) close(false); };
    const resized = () => close(false);
    function close(refocus = true) {
      if (!menu) return;
      document.removeEventListener("pointerdown", outside, true);
      removeEventListener("scroll", scrolled, true);
      removeEventListener("resize", resized);
      if (refocus) b.focus(); // before remove(): focus lost with the list is not given back
      menu.remove();
      menu = null;
      b.setAttribute("aria-expanded", "false");
    }
    function choose(i) {
      close();
      if (i === index) return;
      index = i;
      text.textContent = names[i];
      pick(i);
    }
    function show() {
      menu = el("div", "ddmenu");
      menu.setAttribute("role", "listbox");
      menu.setAttribute("aria-label", label);
      names.forEach((name, i) => {
        const o = el("div", "ddopt", name);
        o.setAttribute("role", "option");
        o.setAttribute("aria-selected", String(i === index));
        o.tabIndex = -1;
        o.onclick = () => choose(i);
        menu.append(o);
      });
      menu.onkeydown = (e) => {
        const opts = [...menu.children];
        const at = opts.indexOf(document.activeElement);
        const go = { ArrowDown: at + 1, ArrowUp: at - 1, Home: 0, End: opts.length - 1 }[e.key];
        if (go != null) opts[Math.max(0, Math.min(opts.length - 1, go))].focus();
        else if (e.key === "Enter" || e.key === " ") choose(Math.max(0, at));
        else if (e.key === "Escape" || e.key === "Tab") close();
        else return;
        e.preventDefault();
        e.stopPropagation();
      };
      $(".app").append(menu); // under the veil, login, toasts and the offline screen
      // Open below the button, or above it when there is more room there.
      const r = b.getBoundingClientRect();
      const below = innerHeight - r.bottom - 12, above = r.top - 12;
      const up = menu.offsetHeight > below && above > below;
      Object.assign(menu.style, {
        minWidth: r.width + "px",
        maxHeight: (up ? above : below) + "px",
        left: Math.max(8, Math.min(r.left, innerWidth - menu.offsetWidth - 8)) + "px",
        [up ? "bottom" : "top"]: (up ? innerHeight - r.top + 4 : r.bottom + 4) + "px",
      });
      document.addEventListener("pointerdown", outside, true);
      addEventListener("scroll", scrolled, true);
      addEventListener("resize", resized);
      b.setAttribute("aria-expanded", "true");
      // A redraw removes the button, a closed sheet hides it: take the list away too.
      const shown = () => b.isConnected && b.checkVisibility({ visibilityProperty: true });
      const watch = () => { if (menu) shown() ? requestAnimationFrame(watch) : close(false); };
      requestAnimationFrame(watch);
      const cur = menu.children[index] || menu.children[0];
      cur?.focus();
      cur?.scrollIntoView({ block: "nearest" });
    }
    b.onclick = () => (menu ? close() : show());
    b.onkeydown = (e) => {
      if (e.key !== "ArrowDown" && e.key !== "ArrowUp") return;
      e.preventDefault();
      if (!menu) show();
    };
    return b;
  }
  // Steam's resolution tags, in the mockup's shorter words.
  const res = (r) => r.replace(/ x /, " × ").replace("Standard Definition", "SD")
    .replace("Dynamic resolution", "Any size").replace("Other resolution", "Other size");
  // An older daemon calls presets "unknown".  One that resolves them names each
  // preset's parent, and then "unknown" is something else.
  const typeName = (t) => (!t || t === "unknown"
    ? (S.items.some((i) => i.dependency) ? "Other" : "Preset") : L.capital(String(t)));
  const DEFAULT_PLACE = { fit: "fill", ox: 0, oy: 0, zoom: 1, flip: false, brightness: 0, contrast: 0, saturation: 0 };
  const TONES = ["brightness", "contrast", "saturation"];

  let client = null;
  const S = {
    items: [], byId: new Map(), shown: [], sel: "", picked: false,
    lib: { q: "", type: "", res: "", tags: new Set(), sort: "recent" },
    ws: { q: "", type: "", res: "", tags: new Set(), sort: "", period: 7,
          rating: new Set(["Everyone", "Questionable"]), asked: false },
    groups: [], sortOptions: [],
    monitors: [], renderers: [], target: "",
    settings: {}, layout: null,
    applying: false, failed: new Map(), dl: null, pending: null, got: new Set(),
    page: "home",
  };

  /* ---------- client calls ---------- */
  let token = 1;
  const waiting = new Map();
  const call = (method, params) => new Promise((resolve) => {
    waiting.set(token, resolve);
    client.daemonCall(token++, method, params || {});
  });
  const picking = new Map();
  const choose = (directory) => new Promise((resolve) => {
    picking.set(token, resolve);
    client.choosePath(token++, directory);
  });

  function toast(title, text) {
    const t = $("#toast");
    t.children[0].textContent = title;
    t.children[1].textContent = text || "";
    t.classList.add("on");
    clearTimeout(toast.timer);
    toast.timer = setTimeout(() => t.classList.remove("on"), 2600);
  }

  // The daemon's and the client's own messages, in the page's words.
  function explain(error) {
    const known = [
      [/^renderer unavailable: static/, "Still images are catalog previews, not live wallpapers."],
      [/^renderer unavailable/, "That wallpaper has no usable renderer: damaged project or unsupported type."],
      [/^safe mode active/, "Safe mode is on. Stop the wallpaper and apply it again."],
      [/venció/, "The Steam sign-in timed out."],
      [/^Steam no bajó/, "Steam did not download it. Keep the Steam client open with the account that owns Wallpaper Engine."],
      [/^No se pudo preparar/, "The download folder could not be created."],
      [/^No se pudo descargar/, "The wallpaper could not be downloaded."],
      [/^altpaperd no está/, "The Altpaper Engine service is not connected."],
    ];
    const text = Logic.message(error);
    const hit = known.find(([pattern]) => pattern.test(text));
    return hit ? hit[1] : text;
  }

  function downloadStatus(label) {
    const known = [[/QR/, "Waiting for your phone"], [/^Preparando/, "Preparing"], [/^Conectando/, "Connecting to Steam"],
      [/^Abrí/, "Open the Steam app"], [/^Iniciá/, "Sign in to the Steam client"],
      [/Manage Downloads/, "Queued in Steam, see Manage Downloads"], [/^Listo/, "Done"]];
    return (known.find(([pattern]) => pattern.test(label)) || [0, "Downloading"])[1];
  }

  /* ---------- screens and what is on them ---------- */
  // x, y and size in screen pixels.
  function outputs() {
    if (S.layout) {
      return S.layout.outputs.map((o) => ({ name: o.name, x: o.x, y: o.y, w: o.width, h: o.height }));
    }
    return L.apart(S.monitors.map((m) => {
      const g = m.geometry || {};
      // shortcut: monitor.list mixes logical positions with physical sizes, so
      // scaled setups are approximate until layout.get replaces this.
      const k = m.bufferScale || 1;
      return { name: m.name, x: (g.x || 0) * k, y: (g.y || 0) * k, w: g.width || 1920, h: g.height || 1080,
               current: m.currentWallpaperId || "" };
    }));
  }
  const mode = () => (S.layout && outputs().length > 1 ? S.layout.mode : "separate");
  // Clone and span have one renderer, "*", for every screen.
  const rowOf = (name) => S.renderers.find((r) => r.output === name || r.output === "*");
  const wallpaperOf = (name) =>
    rowOf(name)?.wallpaperId || S.monitors.find((m) => m.name === name)?.currentWallpaperId || "";
  const shownOn = (id) => outputs().filter((o) => wallpaperOf(o.name) === id).map((o) => o.name);
  // A wallpaper that did not start: its renderer gave up (safe mode), or the
  // daemon refused the last Apply.
  const crashedOn = (id) => outputs().map((o) => o.name)
    .filter((n) => rowOf(n)?.safeMode && wallpaperOf(n) === id);
  const failureOf = (id) => {
    const [name] = crashedOn(id);
    if (!name) return explain(S.failed.get(id) || "");
    return explain(rowOf(name).error || "The renderer stopped after repeated crashes.");
  };
  const isPaused = (row) => !!(row && (row.paused || row.gamingPaused));
  const PAUSE_WHY = { user: "you paused it", fullscreen: "a window is fullscreen",
                      maximized: "a window is maximised", game: "a game is running",
                      "screen-off": "the screen is off", locked: "the screen is locked" };
  // "Always pause" is reported as "game" with no game running.
  const pauseWhy = (row) => (row?.pauseReason === "game" && client.gamingMode === "on"
    ? "set to always pause" : PAUSE_WHY[row?.pauseReason] || "");
  const fpsText = (row) => (!row ? "off" : !isPaused(row) ? Math.round(row.fps || 0) + " fps"
    : pauseWhy(row) ? "paused: " + pauseWhy(row) : "paused");
  const chosenOutput = () => {
    const names = outputs().map((o) => o.name);
    return names.includes(S.target) ? S.target : names[0] || "";
  };
  const every = () => (outputs().length === 2 ? "both screens" : "all screens");
  const targetText = () => {
    if (mode() === "separate") return chosenOutput();
    return mode() === "span" ? every() + ", spanned" : every();
  };

  async function refreshStatus() {
    const { result, error } = await call("status.get");
    if (error) return;
    S.renderers = result.renderers || [];
    paintPlayback();
  }

  async function apply() {
    const item = S.byId.get(S.sel);
    const output = mode() === "separate" ? chosenOutput() : "*";
    if (!item || item.missingDependency || S.applying) return;
    if (!output) { toast("No screen found", "The service reports no connected screen."); return; }
    const where = targetText();
    S.applying = true;
    renderDetail();
    const { error, code } = await call("wallpaper.apply", { id: item.id, output });
    S.applying = false;
    // Only the daemon's refusals describe the wallpaper: a lost or silent
    // service has no code, and -32002 repeats the safe mode on the status row.
    if (!error) S.failed.delete(item.id);
    else if (code && code !== -32002) S.failed.set(item.id, String(error));
    if (error) {
      renderDetail();
      toast("Could not apply", explain(error));
      return;
    }
    toast("Applied to " + where, item.title);
    await refreshStatus();
    replay($("#dState"), "pop");
    const badge = $$("#libGrid .badge").find((b) => b.parentNode.dataset.id === item.id);
    if (badge) replay(badge, "pop");
  }

  // The only thing that stops a wallpaper: a Stop button.
  async function stopOutput(name) {
    const { error } = await call("wallpaper.stop", { output: name });
    if (error) { toast("Could not stop", explain(error)); return; }
    toast("Stopped", name + " shows its last frame");
    await refreshStatus();
  }

  /* ---------- navigation ---------- */
  const FULL = ["workshop", "screens"], SIDE = ["options", "settings"];
  function moveInk() {
    const on = $("#nav button.on"), ink = $("#ink");
    if (on) { ink.style.left = on.offsetLeft + "px"; ink.style.width = on.offsetWidth + "px"; }
  }
  let sheetOpener = null;  // focus goes back to it when the sheets close
  function open(name) {
    name = name || "home";
    if (S.page === "options" && name !== "options") flushOptions();
    if (S.page === "home" && name !== "home") sheetOpener = document.activeElement;
    S.page = name;
    [...FULL, ...SIDE].forEach((n) => $("#" + n).classList.toggle("open", n === name));
    $("#home").inert = FULL.includes(name);
    const navName = name === "options" ? "home" : name;
    $$("#nav button").forEach((b) => b.classList.toggle("on", b.dataset.open === navName));
    moveInk();
    if (name === "home" && sheetOpener) {
      if (sheetOpener.isConnected && sheetOpener !== document.body) sheetOpener.focus();
      sheetOpener = null;
    }
    if (!client) return;
    if (name === "workshop" && !S.ws.asked) search(1);
    if (name === "screens") { loadScreens(); requestAnimationFrame(() => drawScreens()); }
    if (name === "options") loadOptions();
    if (name === "settings") loadSettings();
  }

  /* ---------- cards, filters ---------- */
  const sized = (url, w) =>
    url && url.startsWith("altpaper:") ? url + (url.includes("?") ? "&" : "?") + "w=" + w : url || "";
  function picture(cls, url, w) {
    const img = el("img", cls);
    img.alt = "";
    if (url) img.src = sized(url, w);
    return img;
  }
  function cardBody(card, preview, title, line) {
    const img = picture("", preview, 320);
    img.loading = "lazy";
    const info = el("span", "info");
    info.append(el("span", "ttl", title), el("span", "typ num", line));
    card.append(img, el("span", "scrim"), info);
  }

  function libraryCard(item) {
    const c = el("button", "card" + (item.id === S.sel ? " on" : ""));
    c.type = "button";
    c.dataset.id = item.id;
    const missing = !!item.missingDependency;
    c.classList.toggle("missing", missing);
    cardBody(c, item.preview, item.title || item.id, typeLine(item));
    paintBadge(c);
    c.onclick = () => select(item.id);
    c.ondblclick = () => { select(item.id); apply(); };
    return c;
  }
  const typeLine = (item) => (item.missingDependency
    ? "Needs Workshop item " + item.dependency
    : typeName(item.type) + (item.resolution ? " · " + res(item.resolution) : ""));
  function paintBadge(card) {
    const id = card.dataset.id, on = shownOn(id), item = S.byId.get(id), why = failureOf(id);
    if (item) {
      card.querySelector(".typ").textContent = why || typeLine(item);
      card.title = why;
    }
    const text = why ? "Failed" : on.length === 0 ? "" : on.length > 1 ? "On all screens" : "On " + on[0];
    let badge = card.querySelector(".badge");
    if (!text) { badge?.remove(); return; }
    if (!badge) { badge = el("span", "badge"); card.append(badge); }
    badge.textContent = text;
    badge.classList.toggle("bad", !!why);
  }

  // Rebuilds a rail without losing the scroll position or the focused filter.
  function rail(host, build) {
    const top = host.scrollTop;
    const focused = host.contains(document.activeElement) ? document.activeElement.dataset.k : null;
    host.textContent = "";
    const group = (title) => host.append(el("h3", null, title));
    const row = (key, on, label, count, click) => {
      const b = el("button", "fbtn" + (on ? " on" : ""), label);
      if (count != null) b.append(el("i", "num", String(count)));
      b.dataset.k = key;
      b.setAttribute("aria-pressed", on);
      b.onclick = click;
      host.append(b);
    };
    const chips = (key, values, isOn, click, cls) => {
      const box = el("div", "tags");
      values.forEach((v) => {
        const b = el("button", "tag" + (cls || "") + (isOn(v) ? " on" : ""), key === "res" ? res(v) : v);
        b.dataset.k = key + v;
        b.setAttribute("aria-pressed", isOn(v));
        b.onclick = () => click(v);
        box.append(b);
      });
      host.append(box);
    };
    build({ group, row, chips });
    host.scrollTop = top;
    if (focused) [...host.querySelectorAll("[data-k]")].find((e) => e.dataset.k === focused)?.focus();
  }

  const toggle = (set, value) => (set.has(value) ? set.delete(value) : set.add(value));

  function libraryRail() {
    const f = S.lib, facets = L.facets(S.items, S.groups);
    rail($("#homeRail"), ({ group, row, chips }) => {
      group("Type");
      row("type", !f.type, "All", S.items.length, () => filterLibrary(() => { f.type = ""; }));
      facets.types.forEach(([type, n]) =>
        row("type" + type, f.type === type, typeName(type), n, () => filterLibrary(() => { f.type = type; })));
      if (facets.resolutions.length) {
        group("Resolution");
        chips("res", facets.resolutions, (r) => f.res === r,
              (r) => filterLibrary(() => { f.res = f.res === r ? "" : r; }), " num");
      }
      if (facets.tags.length) {
        group("Tags");
        chips("tag", facets.tags, (t) => f.tags.has(t), (t) => filterLibrary(() => toggle(f.tags, t)));
      }
      group("Sort by");
      [["recent", "Recently added"], ["name", "Name"], ["type", "Type"]].forEach(([value, label]) =>
        row("sort" + value, f.sort === value, label, null, () => filterLibrary(() => { f.sort = value; })));
    });
  }

  function activeBar(host, f, change) {
    host.textContent = "";
    const add = (label, clear) => {
      const p = el("button", "pill", label);
      p.append(icon("icoX"));
      p.setAttribute("aria-label", "Remove filter " + label);
      p.onclick = () => change(clear);
      host.append(p);
    };
    if (f.type) add(typeName(f.type), () => { f.type = ""; });
    if (f.res) add(res(f.res), () => { f.res = ""; });
    f.tags.forEach((t) => add(t, () => f.tags.delete(t)));
    if (host.children.length > 1) {
      const c = el("button", "linkbtn", "Clear all");
      c.onclick = () => change(() => clearFacets(f));
      host.append(c);
    }
  }
  const clearFacets = (f) => { f.type = ""; f.res = ""; f.tags.clear(); };

  // The client does the filtering and sorting; the answer comes with catalogChanged.
  let glideNext = false;
  function filterLibrary(change, animate = true) {
    change();
    glideNext = animate;
    pushFilters();
    libraryRail();
    activeBar($("#libActive"), S.lib, filterLibrary);
  }
  function pushFilters() {
    const f = S.lib;
    client.filter = f.q;
    client.typeFilter = f.type;
    client.resolutionFilter = f.res;
    client.tagFilter = [...f.tags];
    client.sortMode = f.sort;
  }

  const empty = (title, text, actions) => {
    const e = el("div", "empty");
    e.append(el("b", null, title), el("p", null, text));
    const row = el("div", "acts");
    (actions || []).forEach(([label, click, cls]) => {
      const b = el("button", "btn" + (cls || ""), label);
      b.onclick = click;
      row.append(b);
    });
    e.append(row);
    return e;
  };

  function searchWorkshopLikeLibrary() {
    const f = S.lib, ws = S.ws;
    Object.assign(ws, { q: f.q, type: f.type === "preset" ? "" : f.type && typeName(f.type), res: f.res,
                        tags: new Set(f.tags) });
    $("#wsQ").value = f.q;
    ws.asked = true;  // the search below, not open()'s first one
    open("workshop");
    search(1);
  }

  function renderGrid() {
    const g = $("#libGrid");
    const f = S.lib;
    const filtered = f.q || f.type || f.res || f.tags.size;
    $("#libCount").textContent = filtered ? S.shown.length + " of " + S.items.length
                                          : S.items.length + " wallpapers";
    g.textContent = "";
    if (S.shown.length) S.shown.forEach((item) => g.append(libraryCard(item)));
    else if (filtered)
      g.append(empty("Nothing in your library matches",
        "Loosen a filter, or look in the Workshop with the same search and filters.",
        [["Clear filters", () => { f.q = ""; $("#libQ").value = ""; filterLibrary(() => clearFacets(f)); }],
         ["Search the Workshop", searchWorkshopLikeLibrary, " gold"]]));
    else
      g.append(empty("Your library is empty",
        "Get a wallpaper from the Workshop, or add a folder of your own in Settings.",
        [["Add folder", addFolder], ["Open the Workshop", () => open("workshop"), " gold"]]));
  }

  // Cards glide to their new place; an instant change where the API is missing.
  // Only cards wholly inside the grid take part: a gliding card is drawn above
  // the page, unclipped, so a half-hidden one would cover the dock and the bars.
  const glideNames = new Map();
  function nameCards() {
    const view = $("#libGrid").getBoundingClientRect();
    $$("#libGrid .card").forEach((c) => {
      const box = c.getBoundingClientRect();
      const id = c.dataset.id;
      if (!glideNames.has(id)) glideNames.set(id, "c" + glideNames.size);
      c.style.viewTransitionName = box.top >= view.top - 1 && box.bottom <= view.bottom + 1 ? glideNames.get(id) : "";
    });
  }
  function glide(change) {
    if (!document.startViewTransition || calm.matches) { change(); return; }
    nameCards();
    const transition = document.startViewTransition(() => { change(); nameCards(); });
    transition.finished.finally(() => $$("#libGrid .card").forEach((c) => { c.style.viewTransitionName = ""; }));
  }

  function pickSelection() {
    if (S.picked && S.byId.has(S.sel)) return;
    const live = outputs().map((o) => wallpaperOf(o.name)).find((id) => S.byId.has(id));
    S.sel = live || S.shown[0]?.id || S.items[0]?.id || "";
  }

  let pullQueued = false;
  function pull() {
    if (pullQueued) return;
    pullQueued = true;
    setTimeout(() => {
      pullQueued = false;  // a change from here on needs its own pull
      client.catalogItems((items) => client.visibleCatalogItems((shown) => {
        S.items = items;
        S.byId = new Map(items.map((item) => [item.id, item]));
        S.shown = shown;
        pickSelection();
        const render = () => { renderGrid(); renderDetail(); };
        libraryRail();
        activeBar($("#libActive"), S.lib, filterLibrary);
        if (glideNext) glide(render);
        else render();
        glideNext = false;
        paintAvatar();
      }));
    }, 0);
  }

  /* ---------- detail panel ---------- */
  function select(id) {
    S.picked = true;
    if (S.sel === id) return;
    S.sel = id;
    $$("#libGrid .card").forEach((c) => c.classList.toggle("on", c.dataset.id === id));
    renderDetail(true);
    if (S.page === "options") { flushOptions(); loadOptions(); }
  }

  function renderDetail(swap) {
    const item = S.byId.get(S.sel);
    $(".detail").hidden = !item;
    if (!item) return;
    const img = $("#dShot");
    if (img.dataset.id !== item.id) {
      if (item.preview) img.src = sized(item.preview, 640);
      else img.removeAttribute("src");
      img.dataset.id = item.id;
      if (swap) replay(img, "swap");
    }
    $("#dTitle").textContent = item.title || item.id;
    $("#dMeta").textContent = [typeName(item.type), item.resolution && res(item.resolution),
      item.id.startsWith("steam:") && "Workshop " + item.id.slice(6)].filter(Boolean).join(" · ");
    const tags = $("#dTags");
    tags.textContent = "";
    L.facets([item], S.groups).tags.forEach((t) => {
      const b = el("button", "tag" + (S.lib.tags.has(t) ? " on" : ""), t);
      b.title = "Show only " + t;
      b.onclick = () => { filterLibrary(() => toggle(S.lib.tags, t)); renderDetail(); };
      tags.append(b);
    });
    paintPlayback();
  }

  // Everything that follows the once-a-second status poll.
  let screenRows = "";
  function paintPlayback() {
    const item = S.byId.get(S.sel);
    const outs = outputs();
    if (item) {
      const on = shownOn(item.id);
      const st = $("#dState");
      const paused = on.length > 0 && on.every((n) => isPaused(rowOf(n)));
      const crashed = crashedOn(item.id), failure = failureOf(item.id);
      // One reason for all screens is said once; different ones per screen are on the screen rows.
      const reasons = paused ? [...new Set(on.map((n) => pauseWhy(rowOf(n))))] : [];
      const text = crashed.length ? "Did not start on " + crashed.join(" and ")
        : on.length ? (paused ? "Paused on " : "Playing on ") + on.join(" and ")
          + (reasons.length === 1 && reasons[0] ? ": " + reasons[0] : "") : "Not on a screen";
      if (st.textContent !== text) {
        st.textContent = "";
        st.className = "state" + (crashed.length ? " bad" : on.length ? "" : " idle");
        if (on.length && !crashed.length) st.append(el("span", "dot"));
        st.append(el("span", null, text));
      }
      const targets = mode() === "separate" ? [chosenOutput()] : outs.map((o) => o.name);
      const done = outs.length > 0 && targets.every((n) => on.includes(n));
      const missing = !!item.missingDependency;
      const why = $("#dWhy");
      why.textContent = missing
        ? "This preset needs Workshop item " + item.dependency + ", which is not installed." : failure;
      why.hidden = !why.textContent;
      $(".acts [data-open=options]").disabled = missing;
      const button = $("#applyBtn");
      // Applying again is refused until the screen row below is stopped.
      const stuck = targets.some((n) => crashed.includes(n));
      button.textContent = stuck ? "Did not start" : missing ? "Unavailable"
        : done ? "Applied" : outs.length ? "Apply to " + targetText() : "Apply";
      button.disabled = stuck || missing || done || S.applying || !outs.length;
      button.className = "btn big" + (stuck || done || missing ? "" : " gold");
    }

    const key = JSON.stringify([[...S.failed], outs.map((o) => [o.name, wallpaperOf(o.name), !!rowOf(o.name),
      !!rowOf(o.name)?.safeMode, S.byId.get(wallpaperOf(o.name))?.title])]);
    const box = $("#dScreens");
    if (key !== screenRows) {
      screenRows = key;
      box.textContent = "";
      outs.forEach((o) => {
        const id = wallpaperOf(o.name), there = S.byId.get(id);
        const row = el("div", "orow");
        row.dataset.out = o.name;
        const mid = el("div");
        mid.style.minWidth = 0;
        mid.append(el("b"), el("span", null, there ? there.title : id || "Nothing playing"));
        const stop = el("button", "btn", "Stop");
        stop.disabled = !id;
        stop.onclick = () => stopOutput(o.name);
        row.append(picture("thumb", there?.preview, 160), mid, stop);
        box.append(row);
      });
      if (!outs.length) box.append(el("p", "ds", "No screen is connected."));
      $$("#libGrid .card").forEach(paintBadge);
      paintAvatar();
    }
    box.querySelectorAll(".orow").forEach((row) => {
      row.querySelector("b").textContent = row.dataset.out + " · " + fpsText(rowOf(row.dataset.out));
    });
    if (S.page === "screens") drawScreens();
    if (S.page === "settings") paintFrames();
  }

  function paintAvatar() {
    const first = outputs()[0];
    const url = first && S.byId.get(wallpaperOf(first.name))?.preview;
    const src = url ? sized(url, 160) : "qrc:/altpaper.png";
    const avatar = $("#avatar");
    if (avatar.getAttribute("src") !== src) avatar.src = src;
    avatar.classList.toggle("mark", !url);
  }

  /* ---------- Workshop ---------- */
  const SORT_NAMES = { trend: "Trending", mostrecent: "Most recent", totaluniquesubscribers: "Most subscribed",
                       toprated: "Top rated", textsearch: "Best match" };
  const PERIOD_NAMES = { 1: "Today", 7: "This week", 30: "This month", 90: "Three months", 180: "Six months",
                         365: "This year" };
  const groupTags = (category) => S.groups.find((g) => g.category === category)?.tags || [];

  function search(page) {
    const f = S.ws;
    f.asked = true;
    client.searchWorkshop(f.q, page, [...f.rating].join(",").toLowerCase(),
                          [f.type, f.res, ...f.tags].filter(Boolean), f.sort, f.period);
    renderWorkshopFilters();
  }
  const changeSearch = (change) => { change(); search(1); };

  function renderWorkshopFilters() {
    const f = S.ws;
    rail($("#wsRail"), ({ group, row, chips }) => {
      group("Sort by");
      const sort = f.sort || (f.q ? "textsearch" : "trend");
      S.sortOptions.filter((o) => o.id !== "textsearch" || f.q).forEach((o) => {
        row("sort" + o.id, sort === o.id, SORT_NAMES[o.id] || o.label, null,
            () => changeSearch(() => { f.sort = o.id === "textsearch" ? "" : o.id; }));
      });
      const periods = S.sortOptions.find((o) => o.id === sort)?.periods;
      if (periods) {
        const select = dropdown("Trending period",
                                periods.map((days) => PERIOD_NAMES[days] || days + " days"),
                                periods.indexOf(f.period),
                                (i) => changeSearch(() => { f.period = periods[i]; }), "dd sel");
        select.dataset.k = "period";
        $("#wsRail").append(select);
      }
      group("Type");
      row("type", !f.type, "All", null, () => changeSearch(() => { f.type = ""; }));
      groupTags("Type").filter((t) => t !== "Application").forEach((t) =>
        row("type" + t, f.type === t, t, null, () => changeSearch(() => { f.type = t; })));
      group("Resolution");
      chips("res", groupTags("Resolution"), (r) => f.res === r,
            (r) => changeSearch(() => { f.res = f.res === r ? "" : r; }), " num");
      group("Tags");
      chips("tag", [...groupTags("Genre"), ...groupTags("Miscellaneous")], (t) => f.tags.has(t),
            (t) => changeSearch(() => toggle(f.tags, t)));
      group("Age rating");
      ["Everyone", "Questionable", "Mature"].forEach((r) =>
        row("rating" + r, f.rating.has(r), r, null, () => changeSearch(() => toggle(f.rating, r))));
    });
    activeBar($("#wsActive"), f, changeSearch);
  }

  const inLibrary = (item) => item.installed || S.got.has(item.id) || S.byId.has("steam:" + item.id);

  function workshopCard(item) {
    const c = el("div", "card");
    c.dataset.id = item.id;
    const resolution = (item.tags || []).find((t) => groupTags("Resolution").includes(t));
    cardBody(c, item.preview, item.title,
             (item.type === "static" ? "Image" : typeName(item.type)) + (resolution ? " · " + res(resolution) : ""));
    const get = el("button", "get");
    get.type = "button";
    get.onclick = () => startGet(item);
    const bar = el("span", "cardbar");
    bar.append(el("i"));
    c.append(get, bar);
    paintGet(c, item);
    return c;
  }
  function paintGet(card, item) {
    const busy = S.dl?.id === item.id;
    const have = !busy && inLibrary(item);
    const get = card.querySelector(".get");
    get.textContent = busy ? "Getting" : have ? "In library" : "Get";
    get.disabled = busy || have;
    card.classList.toggle("loading", busy);
  }

  // Steam serves 30 items a page and no more: the cards are sized so that one
  // page fills the sheet, instead of leaving half of it empty on a large screen.
  const WS_PAGE = 30, CARD_MIN = 164, GAP = 10;
  function fitWorkshop() {
    const grid = $("#wsGrid"), w = grid.clientWidth - 32, h = grid.clientHeight - 36;
    if (w <= 0 || h <= 0) return;
    const most = Math.max(1, Math.floor((w + GAP) / (CARD_MIN + GAP)));
    let cols = 1;
    while (cols < most && Math.ceil(WS_PAGE / cols) * ((w + GAP) / cols) - GAP > h) cols++;
    grid.style.setProperty("--cols", cols);
  }

  let wsQueued = false, wsItems = [];
  function renderWorkshop() {
    if (wsQueued) return;
    wsQueued = true;
    setTimeout(() => {
      wsQueued = false;
      const f = S.ws;
      wsItems = client.workshopItems || [];
      const busy = client.workshopBusy, error = client.workshopError;
      const page = client.workshopPage, pages = client.workshopPageCount;
      $("#wsPage").textContent = "Page " + page + " of " + pages;
      $("#wsPrev").disabled = busy || page <= 1;
      $("#wsNext").disabled = busy || page >= pages;
      const grid = $("#wsGrid");
      fitWorkshop();
      grid.textContent = "";
      if (busy) grid.append(empty("Searching the Workshop", "Asking Steam for page " + page + "."));
      else if (/^Sin resultados/.test(error))
        grid.append(empty("The Workshop has nothing for this search",
          "Fewer tags or another resolution usually helps. Mature items stay hidden until you turn that rating on.",
          [["Clear filters", () => { f.q = ""; $("#wsQ").value = ""; changeSearch(() => clearFacets(f)); }]]));
      else if (/^Activá/.test(error))
        grid.append(empty("No age rating is on", "Turn on Everyone, Questionable or Mature."));
      else if (error)
        grid.append(empty("Steam did not answer", error, [["Try again", () => search(page)]]));
      else wsItems.forEach((item) => grid.append(workshopCard(item)));
      grid.scrollTop = 0;
      syncDownload();
    }, 0);
  }

  /* ---------- download ---------- */
  function paintCards() {
    $$("#wsGrid .card").forEach((c) => {
      const item = wsItems.find((i) => i.id === c.dataset.id);
      if (item) paintGet(c, item);
    });
  }

  function startGet(item) {
    S.dl = S.pending = item;
    client.subscribeWorkshop(item.id);
    paintCards();
    syncDownload();
  }

  function syncDownload() {
    const on = !!S.dl && client.downloadActive;
    $("#dlbar").classList.toggle("on", on);
    if (!on) return;
    const percent = client.downloadPercent;
    $("#dlName").textContent = S.dl.title;
    $("#dlFill").style.width = Math.max(0, percent) + "%";
    $("#dlPct").textContent = percent < 0 ? downloadStatus(client.downloadLabel)
      : percent + "%" + (S.dl.fileSize ? " of " + Math.max(1, Math.round(S.dl.fileSize / 1048576)) + " MB" : "");
    $$("#wsGrid .card.loading .cardbar i").forEach((i) => { i.style.width = Math.max(0, percent) + "%"; });
  }

  function finishDownload(id) {
    if (S.dl?.id === id) S.dl = null;
    paintCards();
    syncDownload();
  }

  /* ---------- Steam login ---------- */
  const loginOpen = () => $("#login").classList.contains("open");
  let countdown, loginOpener = null;

  function drawQr(rows) {
    const svg = $("#qrSvg");
    svg.textContent = "";
    if (!rows || !rows.length) return;
    let d = "";
    rows.forEach((row, y) => {
      for (let x = 0; x < row.length; x++) if (row[x] === "1") d += "M" + x + " " + y + "h1v1h-1z";
    });
    svg.setAttribute("viewBox", "0 0 " + rows.length + " " + rows.length);
    const path = document.createElementNS("http://www.w3.org/2000/svg", "path");
    path.setAttribute("fill", "#0c1418");
    path.setAttribute("d", d);
    svg.append(path);
  }

  const LOGIN = {
    waiting: [null, null],
    approved: ["Signed in. Your download starts now.", null],
    expired: ["This code was not scanned in time.", "Show a new code"],
    notowned: ["This Steam account does not own Wallpaper Engine, so Steam refuses the download. Sign in with the account that bought it.", "Use another account"],
    offline: ["Steam did not answer. Check the internet connection, then try again.", "Try again"],
  };

  function setLogin(state) {
    const [text, retry] = LOGIN[state];
    $("#login").dataset.state = state;
    const status = $("#loginStatus");
    status.textContent = "";
    status.classList.toggle("err", state === "notowned" || state === "offline");
    clearInterval(countdown);
    if (state !== "waiting") status.append(el("span", null, text));
    else if (client.steamLoginUrl) {
      // Steam rotates the code about every 30 seconds.
      let left = 30;
      const clock = el("b", "num", "0:30");
      const line = el("span", null, "Waiting for your phone. A new code appears in ");
      line.append(clock, ".");
      status.append(el("span", "dot"), line);
      countdown = setInterval(() => {
        left = Math.max(0, left - 1);
        clock.textContent = "0:" + String(left).padStart(2, "0");
      }, 1000);
    } else status.append(el("span", "dot"), el("span", null, "Getting a code from Steam."));
    const alt = $("#loginAlt");
    alt.hidden = !retry;
    alt.textContent = retry || "";
    $("#loginCancel").textContent = state === "approved" ? "Done" : "Cancel";
  }

  function openLogin(state) {
    const was = loginOpen();
    $("#veil").classList.add("on");
    $("#login").classList.add("open");
    setLogin(state);
    if (!was) { loginOpener = document.activeElement; $("#loginCancel").focus(); }
  }

  function closeLogin() {
    if (!loginOpen()) return;
    const waitingForPhone = $("#login").dataset.state === "waiting";
    $("#veil").classList.remove("on");
    $("#login").classList.remove("open");
    clearInterval(countdown);
    if (waitingForPhone) client.cancelDownload();
    // Back to what opened it.  Get disables itself, so focus may already be lost:
    // then the Workshop search.
    const opener = loginOpener;
    const back = opener?.isConnected && !opener.disabled && opener !== document.body ? opener : $("#wsQ");
    loginOpener = null;
    back.focus();
  }

  function retryLogin() {
    if (!S.pending) return;
    drawQr(null);
    openLogin("waiting");
    // The client may still be waiting on the Steam app for this id and would
    // ignore the request; cancel first, so a new code is asked for.
    const item = S.pending;
    client.cancelDownload(() => startGet(item));
  }

  /* ---------- Screens ---------- */
  const nodes = new Map();
  const placeKey = () => (mode() === "separate" ? chosenOutput() : mode());
  const placeOf = (key) => ({ ...DEFAULT_PLACE, ...(S.layout?.placement?.[key] || {}) });

  let layoutTimer, layoutPatch = {}, layoutBusy = false;
  function setPlacement(change, ease) {
    const key = placeKey();
    if (!S.layout || !key) return;
    const next = { ...placeOf(key), ...change };
    (S.layout.placement ||= {})[key] = next;
    layoutPatch[key] = next;
    layoutBusy = true;
    clearTimeout(layoutTimer);
    layoutTimer = setTimeout(async () => {
      const placement = layoutPatch;
      layoutPatch = {};
      const { result, error } = await call("layout.set", { placement });
      layoutBusy = Object.keys(layoutPatch).length > 0;
      if (error) toast("Could not change placement", explain(error));
      else if (!layoutBusy) S.layout = result;
    }, 150);
    drawScreens(ease);
  }

  async function loadScreens() {
    const monitors = await call("monitor.list");
    if (!monitors.error) S.monitors = monitors.result || [];
    const layout = await call("layout.get");
    // Only "method not found" means no placement; a passing error keeps the last layout.
    if (!layoutBusy && (!layout.error || layout.code === -32601)) S.layout = layout.error ? null : layout.result;
    renderDetail();
    drawScreens();
  }

  function drawScreens(ease) {
    const canvas = $("#canvas"), W = canvas.clientWidth, H = canvas.clientHeight;
    if (!W || !H) return;
    const outs = outputs(), m = mode(), can = !!S.layout, chosen = chosenOutput();
    canvas.classList.toggle("ease", !!ease && !calm.matches);
    const minX = Math.min(...outs.map((o) => o.x)), minY = Math.min(...outs.map((o) => o.y));
    const bx = Math.max(...outs.map((o) => o.x + o.w)) - minX, by = Math.max(...outs.map((o) => o.y + o.h)) - minY;
    const k = Math.min((W - 72) / bx, (H - 56) / by), offx = (W - bx * k) / 2, offy = (H - by * k) / 2;
    const rect = (o) => ({ x: offx + (o.x - minX) * k, y: offy + (o.y - minY) * k, w: o.w * k, h: o.h * k });
    const union = { x: offx, y: offy, w: bx * k, h: by * k };
    // The daemon says when the page now playing has a size of its own.
    const pageOf = (o) => {
      const row = rowOf(o.name);
      return row?.wallpaperId === wallpaperOf(o.name) ? row?.pageSize : undefined;
    };
    const webOf = (o) => L.webPicture(m === "span" ? [[bx, by]]
      : (m === "clone" ? outs : [o]).map((s) => [s.w, s.h]), pageOf(o));
    let slack = { sx: false, sy: false };
    for (const [name, node] of nodes) if (!outs.some((o) => o.name === name)) { node.remove(); nodes.delete(name); }
    outs.forEach((o) => {
      let d = nodes.get(o.name);
      if (!d) {
        d = el("div", "mon");
        const tag = el("span", "tagname", o.name);
        tag.append(el("small", "num"));
        const im = el("img");
        im.alt = "";
        im.draggable = false;
        d.append(im, tag);
        canvas.append(d);
        nodes.set(o.name, d);
      }
      d.querySelector("small").textContent = o.w + " × " + o.h;
      const id = wallpaperOf(o.name), item = S.byId.get(id);
      const p = placeOf(m === "separate" ? o.name : m), frame = m === "span" ? union : rect(o);
      const web = item?.type === "web" ? webOf(o) : null;
      const r = rect(o), g = L.place(frame, web?.size || L.size(item?.resolution) || [o.w, o.h], p, k);
      const sel = m !== "separate" || o.name === chosen;
      d.classList.toggle("sel", sel);
      Object.assign(d.style, { left: r.x + "px", top: r.y + "px", width: r.w + "px", height: r.h + "px" });
      const im = d.querySelector("img");
      const src = item?.preview ? sized(item.preview, 640) : "";
      if (im.dataset.src !== src) { if (src) im.src = src; else im.removeAttribute("src"); im.dataset.src = src; }
      Object.assign(im.style, { left: g.x - r.x + "px", top: g.y - r.y + "px", width: g.w + "px",
                                height: g.h + "px", objectFit: (!web || pageOf(o)) && p.fit === "stretch" ? "fill" : "cover" });
      if (sel && item) slack = g;
      d.classList.toggle("fixed", !can);
      im.style.transform = p.flip ? "scaleX(-1)" : "";
      // Close to what the desktop's MultiEffect does with the same values.
      im.style.filter = `brightness(${1 + (+p.brightness || 0)}) contrast(${1 + (+p.contrast || 0)}) saturate(${1 + (+p.saturation || 0)})`;
      d.onpointerdown = (e) => {
        if (m === "separate" && chosen !== o.name) {
          S.target = o.name;
          drawScreens();
          renderDetail();
          return;
        }
        if (!can || !item) return;
        const sx = e.clientX, sy = e.clientY, from = { x: p.ox, y: p.oy };
        const clamp = (v) => Math.max(-1, Math.min(1, v));
        d.setPointerCapture(e.pointerId);
        d.classList.add("dragging");
        d.onpointermove = (ev) => {
          const rx = frame.w - g.w, ry = frame.h - g.h, change = {};
          if (Math.abs(rx) > 1) change.ox = clamp(from.x + ((ev.clientX - sx) / rx) * 2);
          if (Math.abs(ry) > 1) change.oy = clamp(from.y + ((ev.clientY - sy) / ry) * 2);
          setPlacement(change);
        };
        d.onpointerup = d.onpointercancel = () => { d.onpointermove = null; d.classList.remove("dragging"); };
      };
    });

    const key = m === "separate" ? chosen : m, p = placeOf(key);
    const id = wallpaperOf(chosen), item = S.byId.get(id);
    $("#plTitle").textContent = item ? item.title : id || "Nothing playing";
    const native = L.size(item?.resolution);
    const where = m === "separate" ? "shown on " + chosen
      : m === "span" ? "spread over " + every() + " (" + bx + " × " + by + ")" : "shown on each screen";
    $("#plNative").textContent = !chosen ? "" : native
      ? "Made for " + native[0] + " × " + native[1] + ", " + where : L.capital(where);
    const target = outs.find((o) => o.name === chosen);
    const fixed = item?.type === "web" && !!target && webOf(target).fixed;
    // placement belongs to the screen, playing or not; a page drawn at the
    // screen's size has no fit of its own, but zoom, position and mirror apply.
    const usable = can && !!chosen, fits = usable && !fixed;
    $$("#fitSeg button").forEach((b) => { b.setAttribute("aria-pressed", b.dataset.fit === (fixed ? "fill" : p.fit)); b.disabled = !fits; });
    const zoom = Math.max(1, Math.min(4, +p.zoom || 1));
    $("#zoom").value = Math.round(zoom * 100);
    $("#zoom").disabled = !usable;
    $("#zoomVal").textContent = Math.round(zoom * 100) + "%";
    $("#flip").setAttribute("aria-checked", !!p.flip);
    $("#flip").disabled = !usable;
    for (const tone of TONES) {
      const value = Math.round((+p[tone] || 0) * 100);
      $("#" + tone).value = value;
      $("#" + tone).disabled = !usable;
      $("#" + tone + "Val").textContent = (value > 0 ? "+" : "") + value;
    }
    $("#fitHelp").textContent = fixed
      ? "This web wallpaper draws at the screen's size. Zoom in to move it." : {
      fill: "Covers the whole area. Edges that do not fit are cut off.",
      fit: "Shows the whole picture. Empty space stays black.",
      stretch: "Covers the whole area by distorting the picture.",
      centre: "Original size, one picture pixel per screen pixel.",
    }[p.fit] || "";
    [["#ox", slack.sx, p.ox], ["#oy", slack.sy, p.oy]].forEach(([s, free, v]) => {
      const range = $(s);
      range.value = Math.round(v * 100);
      range.disabled = !usable || !free;
    });
    const word = (v, a, b) => (v === 0 ? "centred" : Math.abs(v) + "% " + (v < 0 ? a : b));
    $("#oxVal").textContent = word(Math.round(p.ox * 100), "left", "right");
    $("#oyVal").textContent = word(Math.round(p.oy * 100), "up", "down");
    $("#posHelp").textContent = !can ? "Placement needs a newer version of the daemon."
      : slack.sx || slack.sy ? "Or drag the picture inside the screen on the left."
      : "The picture fits this area exactly. Zoom in to move it.";
    $$("#anchor button").forEach((b) => {
      b.setAttribute("aria-pressed", +b.dataset.x === p.ox && +b.dataset.y === p.oy);
      b.disabled = !usable;
    });
    $("#plReset").disabled = !usable;

    $("#scrSub").textContent = outs.length === 1 ? "1 screen connected" : outs.length + " screens connected";
    $$("#modeSeg button").forEach((b) => {
      b.setAttribute("aria-pressed", b.dataset.mode === m);
      b.disabled = b.dataset.mode !== "separate" && (!can || outs.length < 2);
    });
    $("#modeNote").textContent = !can ? "Same on all and Span across need a newer version of the daemon."
      : outs.length < 2 ? "Same on all and Span across need a second screen. Connect one and it shows up here."
      : { separate: "Click a screen to choose which one you are setting up.",
          clone: "Every screen shows the same wallpaper, each framed on its own.",
          span: "One picture stretches over all screens, like one big screen." }[m];
    drawScreenRows(outs);
  }

  let scrKey = "";
  function drawScreenRows(outs) {
    const rows = $("#scrRows");
    const data = outs.map((o) => {
      const row = rowOf(o.name), id = wallpaperOf(o.name);
      const path = { dmabuf: "GPU direct", shm: "CPU copy" }[row?.framePath] || "—";
      return [o.name, S.byId.get(id)?.title || id || "Nothing playing", fpsText(row), path, !!id];
    });
    const key = JSON.stringify(data);
    if (key === scrKey) return;
    scrKey = key;
    rows.textContent = "";
    data.forEach(([name, title, fps, path, playing]) => {
      const r = el("div", "scr-row");
      const stop = el("button", "btn", "Stop");
      stop.disabled = !playing;
      stop.onclick = () => stopOutput(name);
      r.append(el("b", null, name), el("span", "ell", title), el("span", "soft num", fps), el("span", "soft", path), stop);
      rows.append(r);
    });
  }

  /* ---------- Options ---------- */
  // Writes are held until the user pauses: each one restarts the renderer.
  const written = {};  // id -> values sent this session; the catalog lags behind them
  let unsent = {}, optionTimer;
  const O = { id: "", rows: [], values: {} };

  function flushOptions() {
    clearTimeout(optionTimer);
    const batches = unsent;
    unsent = {};
    Object.entries(batches).forEach(async ([id, values]) => {
      const { error } = await call("wallpaper.setProperties", { id, values });
      if (!error) return;
      Object.keys(values).forEach((key) => delete written[id]?.[key]);
      toast("Could not save the option", explain(error));
      if (O.id === id) loadOptions();
    });
  }

  function writeOption(row, value, send = value) {
    const id = O.id;
    row.value = value;
    row.changed = !L.same(value, row.default ?? "");
    O.values[row.key] = value;
    (written[id] ||= {})[row.key] = value;
    (unsent[id] ||= {})[row.key] = send;
    clearTimeout(optionTimer);
    optionTimer = setTimeout(flushOptions, 300);
  }

  function loadOptions() {
    const id = S.sel;
    if (!id) return;
    client.itemProperties(id, (properties) => client.authorDefaults(id, (defaults) => {
      if (id !== S.sel) return;
      const merged = {};
      Object.entries(properties || {}).forEach(([key, p]) => {
        merged[key] = written[id] && key in written[id] ? { ...p, value: written[id][key] } : p;
      });
      // Speed has its own row under Playback, whoever declared it.
      const speed = merged.speed;
      O.speed = null;
      if (String(speed?.type).toLowerCase() === "slider") {
        delete merged.speed;
        O.speed = { key: "speed", value: Number(speed.value) || 1 };
      }
      O.id = id;
      O.values = Object.fromEntries(Object.entries(merged).map(([key, p]) => [key, p?.value]));
      O.sections = L.sections(merged, defaults);
      buildOptions();
    }));
  }

  const truthy = (v) => v === true || v === 1 || v === "1" || v === "true";

  function control(row, box, changed) {
    const set = (value) => { writeOption(row, value); changed(); };
    const lb = el(row.type === "bool" ? "div" : "span", "lb", row.name);
    lb.dataset.name = row.name;
    const note = row.note ? el("div", "ds", "Author's note: " + row.note) : "";
    if (row.type === "bool") {
      box.classList.add("line");
      const left = el("div");
      left.append(lb, note);
      const knob = el("button", "knob");
      knob.setAttribute("role", "switch");
      knob.setAttribute("aria-label", row.name);
      knob.setAttribute("aria-checked", truthy(row.value));
      knob.append(el("i"));
      knob.onclick = () => {
        const on = knob.getAttribute("aria-checked") !== "true";
        knob.setAttribute("aria-checked", on);
        set(on);
      };
      box.append(left, knob);
    } else if (row.type === "slider") {
      const top = el("div", "rowtop");
      const format = (v) => Number(v || 0).toFixed(row.decimals);
      const val = el("span", "val", format(row.value));
      top.append(lb, val);
      const range = el("input");
      range.type = "range";
      Object.assign(range, { min: row.min, max: row.max, step: row.step });
      range.value = Number(row.value) || 0;
      range.setAttribute("aria-label", row.name);
      range.oninput = () => { val.textContent = format(range.value); };
      range.onchange = () => set(Number(range.value));
      box.append(top, range, note);
    } else if (row.type === "color") {
      const wrap = el("div", "color");
      const input = el("input");
      input.type = "color";
      input.value = L.toHex(row.value);
      input.setAttribute("aria-label", row.name);
      const code = el("code", null, input.value);
      input.oninput = () => { code.textContent = input.value; };
      input.onchange = () => set(L.fromHex(input.value));
      wrap.append(input, code);
      box.append(lb, wrap, note);
    } else if (row.type === "combo") {
      const select = dropdown(row.name, row.options.map((o) => o.label),
                              row.options.findIndex((o) => L.same(o.value ?? "", row.value ?? "")),
                              (i) => set(row.options[i].value));
      box.append(lb, select, note);
    } else if (row.type === "textinput") {
      const input = el("input", "txt");
      input.type = "text";
      input.value = row.value ?? "";
      input.maxLength = 4096;
      input.setAttribute("aria-label", row.name);
      input.oninput = () => set(input.value);
      box.append(lb, input, note);
    } else {
      const folder = row.type === "directory";
      const wrap = el("div", "file");
      const button = el("button", "btn", folder ? "Choose folder" : "Choose file");
      const path = el("span", "path", String(row.value || "") || (folder ? "No folder chosen" : "No file chosen"));
      button.onclick = async () => {
        const id = O.id, chosen = await choose(folder);
        if (id !== O.id) return;
        path.textContent = chosen;
        set(chosen);
      };
      wrap.append(button, path);
      box.append(lb, wrap, note);
    }
  }

  const SPEED_HELP = { video: "The video and its sound play faster or slower.",
                       scene: "How fast the scene moves. Its sound keeps its own pace.",
                       web: "Videos and CSS animations in the page. Pages animated by script keep their own pace." };
  function paintSpeed() {
    $("#speedRow").hidden = !O.speed;
    if (!O.speed) return;
    $("#speedR").value = Math.round(O.speed.value * 10);
    $("#speedVal").textContent = Number(O.speed.value).toFixed(1) + "×";
    $("#speedDs").textContent = SPEED_HELP[S.byId.get(O.id)?.type] || "";
  }

  function paintOptions(first) {
    const q = $("#optQ").value.trim().toLowerCase();
    let total = 0, changed = 0, any = false;
    paintSpeed();
    O.rows.forEach(({ row, box }) => {
      if (row.type === "note") return;
      total++;
      if (row.changed) changed++;
      const dot = box.querySelector(".chg");
      if (row.changed && !dot) {
        const mark = el("span", "chg");
        mark.title = "Changed from the author's default";
        box.querySelector(".lb").prepend(mark);
      } else if (!row.changed) dot?.remove();
    });
    O.rows.forEach(({ row, box, section }) => {
      const hit = !q || row.name.toLowerCase().includes(q);
      const show = hit && L.visible(row.condition, O.values) && L.visible(section.condition, O.values);
      if (show && box.hidden && !first) replay(box, "reveal");
      box.hidden = !show;
      any ||= show;
    });
    $$("#optRows .grp").forEach((g) => { g.hidden = !g.querySelector(".row:not([hidden])"); });
    $("#optPlayback").hidden = !!q && !["volume", "speed"].some((w) => w.includes(q));
    const none = $("#optNone");
    none.hidden = O.rows.length > 0 && (any || !q);
    none.textContent = !O.rows.length ? "This wallpaper has no options of its own."
      : "No option matches. Clear the search to see all " + total + ".";
    $("#optCount").textContent = total + (total === 1 ? " option, " : " options, ") + changed + " changed";
    $("#optReset").disabled = !changed;
  }

  function buildOptions() {
    $("#optSub").textContent = S.byId.get(O.id)?.title || O.id;
    const host = $("#optRows");
    host.textContent = "";
    O.rows = [];
    O.sections.forEach((section) => {
      const group = el("div", "grp");
      group.append(el("h3", null, section.title));
      section.rows.forEach((row) => {
        const box = el("div", "row");
        if (row.type === "note") box.append(el("p", "note", row.name));
        else control(row, box, () => paintOptions());
        group.append(box);
        O.rows.push({ row, box, section });
      });
      host.append(group);
    });
    paintOptions(true);
  }

  function resetOptions() {
    O.rows.filter(({ row }) => row.changed)
      .forEach(({ row }) => writeOption(row, row.default ?? "", null));
    flushOptions();
    buildOptions();
  }

  /* ---------- Settings, volume, pause ---------- */
  const has = (key) => Object.prototype.hasOwnProperty.call(S.settings, key);
  const why = (button, reason) => {
    button.disabled = !!reason;
    if (reason) { button.dataset.why = reason; button.title = reason; }
    else { delete button.dataset.why; button.removeAttribute("title"); }
  };

  async function loadSettings() {
    const { result, error } = await call("settings.get");
    if (!error) S.settings = result || {};
    paintSettings();
  }
  async function patch(key, value) {
    const { result, error } = await call("settings.set", { [key]: value });
    if (error) toast("Could not save the setting", explain(error));
    else S.settings = result || {};
    paintSettings();
  }

  function paintVolume() {
    const volume = client ? client.volumePercent : 0, muted = !!S.settings.muted;
    $("#volR").value = volume;
    $("#dockVolR").value = volume;
    $("#volVal").textContent = muted ? "Muted" : volume + "%";
    $("#dockVol").textContent = muted ? "off" : volume;
    [$("#muteB"), $("#dockMute")].forEach((b) => {
      b.textContent = "";
      b.append(icon(muted ? "icoSpkX" : "icoSpk"));
      b.classList.toggle("muted", muted);
      b.setAttribute("aria-pressed", muted);
      b.setAttribute("aria-label", muted ? "Unmute" : "Mute");
      why(b, has("muted") ? "" : "Mute needs a newer version of the daemon.");
    });
  }

  function paintFrames() {
    const paths = S.renderers.map((r) => r.framePath).filter(Boolean);
    const copied = paths.includes("shm");
    $("#frameDs").textContent = !paths.length
      ? (S.renderers.length ? "This version of the daemon does not report it." : "No wallpaper is playing.")
      : copied ? "Frames are copied through the processor." : "Frames go from the graphics card straight to the desktop.";
    $("#frameVal").textContent = !paths.length ? "Unknown" : copied ? "CPU copy" : "GPU direct";
    $("#frameVal").className = "val" + (paths.length && !copied ? " ok" : "");
  }

  function paintSettings() {
    const paused = !!S.settings.paused;
    const all = $("#pauseAll");
    all.textContent = paused ? "Resume all" : "Pause all";
    all.setAttribute("aria-pressed", paused);
    why(all, has("paused") ? "" : "Pause all needs a newer version of the daemon.");
    paintVolume();
    const missing = !has("pauseOnFullscreen") || !has("pauseOnMaximized");
    $("#pauseWhy").hidden = !missing;
    $("#pauseWhy").textContent = missing ? "Pausing for windows needs a newer version of the daemon." : "";
    [["#setFull", "pauseOnFullscreen"], ["#setMax", "pauseOnMaximized"]].forEach(([s, key]) => {
      $(s).setAttribute("aria-checked", !!S.settings[key]);
      why($(s), has(key) ? "" : "Needs a newer version of the daemon.");
    });
    if (!client) return;
    $$("#gameSeg button").forEach((b) => b.setAttribute("aria-pressed", b.dataset.gaming === client.gamingMode));
    const list = $("#gamingBlacklist");
    if (document.activeElement !== list) list.value = (client.gamingBlacklist || []).join(", ");
    $("#fpsR").value = client.fpsCap;
    $("#fpsVal").textContent = client.fpsCap + " fps";
    paintFrames();
    const signedIn = client.signedIn;
    $("#setSteamLb").textContent = signedIn ? "Signed in" : "Not signed in";
    $("#setSteamDs").textContent = signedIn ? "The sign-in is saved on this computer. Your password is not."
                                            : "Needed only to download from the Workshop.";
    const steam = $("#setSteamBtn");
    steam.textContent = signedIn ? "Sign out" : "Sign in";
    steam.className = "btn" + (signedIn ? " danger" : "");
    $("#wsSub").textContent = signedIn ? "Signed in to Steam" : "Browse freely. Sign in once to download";
    const folders = $("#folderList");
    folders.textContent = "";
    (S.settings.customFolders || []).forEach((path) => {
      const row = el("div", "row");
      row.append(el("div", "path", path));
      folders.append(row);
    });
  }

  async function addFolder() {
    const path = await choose(true);
    const { error } = await call("catalog.addFolder", { path });
    if (error) { toast("Could not add the folder", explain(error)); return; }
    toast("Folder added", path);
    loadSettings();
  }

  /* ---------- wiring ---------- */
  document.addEventListener("click", (e) => {
    const target = e.target.closest("[data-open]");
    if (target) { open(target.dataset.open); return; }
    if (e.target.closest("[data-close]")) open("home");
  });
  document.addEventListener("keydown", (e) => {
    if (e.key !== "Escape") return;
    if (loginOpen()) closeLogin();
    else open("home");
  });
  addEventListener("resize", () => { moveInk(); if (S.page === "screens") drawScreens(); fitWorkshop(); });

  const offline = $("#offline");
  let offlineTimer;
  function notRunning() {
    $("#offTitle").textContent = "Altpaper Engine is not running";
    $("#offText").textContent = "Start the Altpaper Engine service (altpaper.service), then retry.";
    $("#offRetry").hidden = false;
  }
  function connecting() {
    $("#offTitle").textContent = "Connecting";
    $("#offText").textContent = "Looking for the Altpaper Engine service.";
    $("#offRetry").hidden = true;
    clearTimeout(offlineTimer);
    offlineTimer = setTimeout(notRunning, 2500);
  }

  async function connected() {
    clearTimeout(offlineTimer);
    offline.hidden = true;
    pushFilters();
    pull();
    // Feature detection: what the daemon does not answer stays disabled.
    await loadSettings();
    await loadScreens();
    await refreshStatus();
    pickSelection();
    renderDetail();
  }

  function onlineChanged() {
    if (client.online) { connected(); return; }
    // Their replies will never come; answer them so nothing stays busy.
    waiting.forEach((done) => done({ error: "altpaperd no está conectado" }));
    waiting.clear();
    S.layout = null;
    S.renderers = [];
    if (offline.hidden) { offline.hidden = false; connecting(); }
  }

  function wire() {
    S.groups = client.workshopTagGroups || [];
    S.sortOptions = client.workshopSortOptions || [];
    S.target = client.selectedOutput || "";
    S.monitors = client.monitors || [];

    client.daemonReply.connect((id, result, code, error) => {
      const done = waiting.get(id);
      waiting.delete(id);
      done?.({ result, code, error });
    });
    client.pathChosen.connect((id, path) => {
      picking.get(id)?.(path);
      picking.delete(id);
    });
    client.onlineChanged.connect(onlineChanged);
    client.catalogChanged.connect(pull);
    client.monitorsChanged.connect(() => {
      S.monitors = client.monitors || [];
      // The layout names the screens too: ask again, or it keeps the old ones.
      if (S.layout) loadScreens();
      else renderDetail();
    });
    client.liveRenderersChanged.connect(() => {
      S.renderers = client.liveRenderers || [];
      const before = S.sel;
      pickSelection();
      if (S.sel !== before) renderDetail();
      else paintPlayback();
    });
    client.volumePercentChanged.connect(paintVolume);
    client.settingsRejected.connect((error) => toast("Could not save the setting", explain(error)));
    [client.fpsCapChanged, client.gamingModeChanged, client.gamingBlacklistChanged, client.signedInChanged]
      .forEach((signal) => signal.connect(paintSettings));

    [client.workshopItemsChanged, client.workshopBusyChanged, client.workshopErrorChanged, client.workshopPageChanged]
      .forEach((signal) => signal.connect(renderWorkshop));
    client.downloadChanged.connect(syncDownload);
    client.downloadSucceeded.connect((id) => {
      S.got.add(id);
      if (S.pending?.id === id) {
        toast("Added to your library", S.pending.title);
        S.pending = null;
      }
      finishDownload(id);
    });
    client.downloadFailed.connect((id, error) => {
      // A cancel was the user's own doing; the login dialog explains sign-in
      // failures, but not one that comes after it said "Signed in".
      if (loginOpen() && $("#login").dataset.state === "approved") closeLogin();
      if (!/cancelada/.test(error) && !loginOpen()) toast("Download failed", explain(error));
      finishDownload(id);
    });
    client.steamLoginUrlChanged.connect(() => {
      if (!client.steamLoginUrl) return;
      drawQr(client.steamLoginQr);
      if (loginOpen()) setLogin("waiting");
    });
    client.steamLoginRequired.connect(() => openLogin("waiting"));
    client.steamLoginApproved.connect(() => { if (loginOpen()) setLogin("approved"); });
    client.steamLoginFailed.connect((kind) => {
      drawQr(null);
      if (loginOpen() || kind === "notowned" || !client.signedIn) openLogin(kind);
    });

    $("#libQ").oninput = (e) => filterLibrary(() => { S.lib.q = e.target.value; }, false);
    $("#rescan").onclick = async () => {
      const { error } = await call("catalog.refresh");
      toast(error ? "Could not rescan" : "Rescanning your library",
            error ? explain(error) : S.items.length + " wallpapers so far");
    };
    $("#applyBtn").onclick = apply;

    let typing;
    const ask = () => { clearTimeout(typing); if (S.ws.q !== $("#wsQ").value) changeSearch(() => { S.ws.q = $("#wsQ").value; }); };
    $("#wsQ").oninput = () => { clearTimeout(typing); typing = setTimeout(ask, 500); };
    $("#wsQ").onkeydown = (e) => { if (e.key === "Enter") ask(); };
    $("#wsPrev").onclick = () => search(client.workshopPage - 1);
    $("#wsNext").onclick = () => search(client.workshopPage + 1);
    $("#dlCancel").onclick = () => client.cancelDownload();

    $("#loginCancel").onclick = closeLogin;
    $("#veil").onclick = closeLogin;
    $("#loginAlt").onclick = retryLogin;

    $$("#modeSeg button").forEach((b) => {
      b.onclick = async () => {
        const { result, error } = await call("layout.set", { mode: b.dataset.mode });
        if (error) { toast("Could not change screens", explain(error)); return; }
        S.layout = result;
        renderDetail();
        drawScreens(true);
      };
    });
    $$("#fitSeg button").forEach((b) => { b.onclick = () => setPlacement({ fit: b.dataset.fit }, true); });
    $("#zoom").oninput = (e) => setPlacement({ zoom: e.target.value / 100 });
    for (const tone of TONES) $("#" + tone).oninput = (e) => setPlacement({ [tone]: e.target.value / 100 });
    $("#flip").onclick = (e) => setPlacement({ flip: e.currentTarget.getAttribute("aria-checked") !== "true" }, true);
    $("#ox").oninput = (e) => setPlacement({ ox: e.target.value / 100 });
    $("#oy").oninput = (e) => setPlacement({ oy: e.target.value / 100 });
    $("#plReset").onclick = () => setPlacement(DEFAULT_PLACE, true);

    $("#optQ").oninput = () => paintOptions();
    $("#optReset").onclick = resetOptions;

    const volume = (e) => {
      client.volumePercent = Number(e.target.value);
      if (S.settings.muted) patch("muted", false);
      paintVolume();
    };
    $("#volR").oninput = volume;
    $("#speedR").oninput = (e) => { $("#speedVal").textContent = (e.target.value / 10).toFixed(1) + "×"; };
    $("#speedR").onchange = (e) => { if (O.speed) { writeOption(O.speed, e.target.value / 10); paintOptions(); } };
    $("#dockVolR").oninput = volume;
    $("#muteB").onclick = () => patch("muted", !S.settings.muted);
    $("#dockMute").onclick = () => patch("muted", !S.settings.muted);
    $("#pauseAll").onclick = () => patch("paused", !S.settings.paused);
    $("#setFull").onclick = () => patch("pauseOnFullscreen", !S.settings.pauseOnFullscreen);
    $("#setMax").onclick = () => patch("pauseOnMaximized", !S.settings.pauseOnMaximized);
    $$("#gameSeg button").forEach((b) => {
      b.onclick = () => { client.setGamingMode(b.dataset.gaming); paintSettings(); };
    });
    $("#gamingBlacklist").onchange = (e) => client.setGamingBlacklist(e.target.value.split(","));
    $("#fpsR").oninput = (e) => {
      client.fpsCap = Number(e.target.value);
      $("#fpsVal").textContent = e.target.value + " fps";
    };
    $("#setSteamBtn").onclick = () => {
      if (client.signedIn) {
        client.signOut();
        toast("Signed out of Steam", "The saved sign-in was deleted");
      } else {
        open("workshop");
        toast("Sign in with your first download", "Press Get on any wallpaper to see the QR code.");
      }
    };
    $("#addFolder").onclick = addFolder;
    $("#offRetry").onclick = () => { connecting(); client.reconnect(); };

    if (client.online) connected();
    else connecting();
    renderWorkshopFilters();
  }

  for (let y = -1; y <= 1; y++)
    for (let x = -1; x <= 1; x++) {
      const b = el("button");
      b.dataset.x = x;
      b.dataset.y = y;
      b.setAttribute("aria-label", ["top", "middle", "bottom"][y + 1] + " " + ["left", "centre", "right"][x + 1]);
      b.onclick = () => setPlacement({ ox: x, oy: y }, true);
      $("#anchor").append(b);
    }
  paintSettings();
  open("home");
  document.fonts.ready.then(moveInk);

  if (typeof qt === "undefined" || !qt.webChannelTransport) { notRunning(); return; }
  new QWebChannel(qt.webChannelTransport, (channel) => {
    client = channel.objects.client;
    wire();
  });
})();
