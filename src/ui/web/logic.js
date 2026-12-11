"use strict";
// Page logic with no DOM and no client, so tests/ui_logic_test.js can run it.

(function (root) {
  const ENTITIES = { amp: "&", lt: "<", gt: ">", quot: '"', apos: "'", nbsp: " " };

  // Author labels carry HTML.  Only their text is ever shown.
  function plain(text) {
    return String(text ?? "")
      .replace(/<br\s*\/?>/gi, " ")
      .replace(/<\/?[A-Za-z!](?:"[^"]*"|'[^']*'|[^<>"'])*>?/g, "")
      .replace(/&(#x[0-9a-f]+|#\d+|[a-z]+);/gi, (whole, name) => {
        if (name[0] !== "#") return ENTITIES[name.toLowerCase()] ?? whole;
        const code = name[1] === "x" || name[1] === "X" ? parseInt(name.slice(2), 16) : Number(name.slice(1));
        return code <= 0x10ffff ? String.fromCodePoint(code) : whole;
      })
      .replace(/\s+/g, " ")
      .trim();
  }

  // Without the service's error code, e.g. "INVALID_WALLPAPER: ".
  const message = (error) => String(error).replace(/^[A-Z]+(?:_[A-Z0-9]+)+:\s*/, "");

  const capital = (word) => word.charAt(0).toUpperCase() + word.slice(1);

  // "Amount <font color=…>recommended 0.5" is a name and the author's note.
  function label(text) {
    const raw = String(text ?? "");
    if (/^ui_/.test(raw))
      return { name: capital(raw.replace(/^ui_(browse_properties_)?/, "").replace(/_/g, " ")), note: "" };
    const at = raw.search(/<font/i);
    if (at > 0) {
      const name = plain(raw.slice(0, at)).replace(/[\s/:|–-]+$/, "");
      const note = plain(raw.slice(at));
      if (name && note) return { name, note };
    }
    return { name: plain(raw), note: "" };
  }

  const TOKEN = /\s*(===|!==|==|!=|>=|<=|&&|\|\||[!<>()]|-?\d+(?:\.\d+)?|"[^"]*"|'[^']*'|[\p{L}_$][\p{L}\p{N}_$]*(?:\.[\p{L}_$][\p{L}\p{N}_$]*)*)/uy;

  const numeric = (v) => v !== "" && v !== null && !Number.isNaN(Number(v));
  function compare(a, op, b) {
    const [x, y] = numeric(a) && numeric(b) ? [Number(a), Number(b)] : [String(a), String(b)];
    switch (op) {
      case "==": case "===": return x === y;
      case "!=": case "!==": return x !== y;
      case ">=": return x >= y;
      case "<=": return x <= y;
      case ">": return x > y;
      default: return x < y;
    }
  }

  // Throws on anything outside: name[.value], literals, ! && || comparisons ().
  function evaluate(source, values) {
    const tokens = [];
    TOKEN.lastIndex = 0;
    const text = source.trim();
    while (TOKEN.lastIndex < text.length) {
      const match = TOKEN.exec(text);
      if (!match) throw new Error("unexpected character");
      tokens.push(match[1]);
    }
    let at = 0;
    const take = (token) => tokens[at] === token && ++at > 0;
    function operand() {
      const token = tokens[at++];
      if (token === "(") {
        const value = or();
        if (!take(")")) throw new Error("missing )");
        return value;
      }
      if (token === undefined) throw new Error("incomplete");
      if (/^-?\d/.test(token)) return Number(token);
      if (token[0] === '"' || token[0] === "'") return token.slice(1, -1);
      if (token === "true" || token === "false") return token === "true";
      const [name, member, extra] = token.split(".");
      if (extra !== undefined || (member !== undefined && member !== "value") || !Object.hasOwn(values, name))
        throw new Error("unknown name");
      return values[name];
    }
    // "!" binds tighter than a comparison: !a.value == 1 is (!a.value) == 1.
    const unary = () => (take("!") ? !unary() : operand());
    function comparison() {
      const left = unary();
      const op = tokens[at];
      if (!["==", "===", "!=", "!==", ">=", "<=", ">", "<"].includes(op)) return left;
      at++;
      return compare(left, op, unary());
    }
    function and() {
      let value = comparison();
      while (take("&&")) { const right = comparison(); value = !!value && !!right; }
      return value;
    }
    function or() {
      let value = and();
      while (take("||")) { const right = and(); value = !!value || !!right; }
      return value;
    }
    const result = or();
    if (at !== tokens.length) throw new Error("trailing input");
    return !!result;
  }

  // A row is hidden only when its condition parses and is false.
  function visible(condition, values) {
    if (typeof condition !== "string" || !condition.trim() || condition.length > 2000) return true;
    try {
      return evaluate(condition, values);
    } catch (e) {
      return true;
    }
  }

  function same(a, b) {
    const parts = (v) => String(v).trim().split(/\s+/);
    const x = parts(a), y = parts(b);
    return x.length === y.length && x.every((v, i) =>
      numeric(v) && numeric(y[i]) ? Math.abs(Number(v) - Number(y[i])) < 1e-6 : v === y[i]);
  }

  const CONTROLS = ["bool", "slider", "color", "combo", "textinput", "file", "directory", "scenetexture"];

  // Catalog properties as headed sections of rows, in the author's order.
  function sections(properties, defaults) {
    const sorted = Object.entries(properties || {})
      .filter(([, p]) => p && typeof p === "object" && p.hidden !== true)
      .sort(([ka, a], [kb, b]) =>
        (a.order ?? 0) - (b.order ?? 0) || (a.index ?? 0) - (b.index ?? 0) || (ka < kb ? -1 : 1));
    const out = [{ title: "From the author", rows: [] }];
    for (const [key, p] of sorted) {
      const type = String(p.type ?? "").toLowerCase();
      if (type === "group") {
        out.push({ title: (/^ui_/.test(p.text) ? label(p.text).name : plain(p.text)) || "More", condition: p.condition, rows: [] });
        continue;
      }
      const isNote = type === "" || type === "text";
      if (!isNote && !CONTROLS.includes(type)) continue;
      const { name, note } = isNote ? { name: plain(p.text), note: "" } : label(p.text ?? key);
      if (isNote && !name) continue;
      const original = Object.hasOwn(defaults || {}, key) ? defaults[key] : p.value;
      const step = Number(p.step) > 0 ? Number(p.step) : (p.fraction ? 0.01 : 1);
      out[out.length - 1].rows.push({
        key, type: isNote ? "note" : type, name: name || key, note,
        condition: p.condition, value: p.value, default: original,
        changed: !isNote && !same(p.value ?? "", original ?? ""),
        min: Number(p.min ?? 0), max: Number(p.max ?? 100), step,
        decimals: Math.min(4, (String(step).split(".")[1] || "").length),
        options: (Array.isArray(p.options) ? p.options : []).map((o) =>
          o && typeof o === "object"
            ? { label: plain(o.label ?? o.text ?? o.value), value: o.value }
            : { label: plain(o), value: o }),
      });
    }
    return out.filter((s) => s.rows.length);
  }

  // Wallpaper Engine colours are "r g b" with components in 0..1.
  function toHex(value) {
    const parts = String(value ?? "").trim().split(/\s+/).map(Number);
    if (parts.length < 3 || parts.slice(0, 3).some((v) => !Number.isFinite(v))) return "#000000";
    return "#" + parts.slice(0, 3)
      .map((v) => Math.round(Math.max(0, Math.min(1, v)) * 255).toString(16).padStart(2, "0")).join("");
  }
  function fromHex(hex) {
    return [1, 3, 5].map((i) => +(parseInt(hex.slice(i, i + 2), 16) / 255).toFixed(6)).join(" ");
  }

  // "Ultrawide 3440 x 1440" -> [3440, 1440]
  // Pushes screens right until none covers another.
  function apart(screens) {
    const placed = [];
    [...screens].sort((a, b) => a.x - b.x).forEach((s) => {
      let hit;
      while ((hit = placed.find((p) => s.x < p.x + p.w && p.x < s.x + s.w && s.y < p.y + p.h && p.y < s.y + s.h)))
        s.x = hit.x + hit.w;
      placed.push(s);
    });
    return screens;
  }

  function size(resolution) {
    const match = /(\d+) x (\d+)\s*$/.exec(resolution || "");
    return match && +match[1] > 0 && +match[2] > 0 ? [Number(match[1]), Number(match[2])] : null;
  }

  // A web page that follows the window is drawn at the size of the frame it
  // feeds, shrunk into 3840x2160; one of a fixed size (`page`, reported by the
  // daemon) is a picture of that size.  Where the picture equals every frame,
  // fit and position cannot change anything.
  function webPicture(frames, page) {
    const [w, h] = frames.reduce((a, b) => (b[0] * b[1] > a[0] * a[1] ? b : a));
    const k = Math.min(1, 3840 / w, 2160 / h);
    const picture = page || [Math.round(w * k), Math.round(h * k)];
    return { size: picture, fixed: frames.every((f) => f[0] === picture[0] && f[1] === picture[1]) };
  }

  // The picture's rectangle on a screen (`frame`), as the daemon places it.
  // `k` is canvas pixels per screen pixel; sx/sy say which way there is slack.
  function place(frame, [iw, ih], p, k) {
    const offset = (v) => (Number.isFinite(+v) ? Math.max(-1, Math.min(1, +v)) : 0);
    let w, h;
    if (p.fit === "stretch") { w = frame.w; h = frame.h; }
    else if (p.fit === "centre") { w = iw * k; h = ih * k; }
    else {
      const scale = (p.fit === "fit" ? Math.min : Math.max)(frame.w / iw, frame.h / ih);
      w = iw * scale; h = ih * scale;
    }
    const zoom = Number.isFinite(+p.zoom) ? Math.max(1, Math.min(4, +p.zoom)) : 1;
    w *= zoom; h *= zoom;
    return {
      w, h,
      x: frame.x + (frame.w - w) * (0.5 + offset(p.ox) / 2),
      y: frame.y + (frame.h - h) * (0.5 + offset(p.oy) / 2),
      sx: Math.abs(frame.w - w) > 1, sy: Math.abs(frame.h - h) > 1,
    };
  }

  // What the library rail offers: types with counts, then the resolution and
  // genre-like tags that some wallpaper actually has: resolutions with the
  // largest groups first (Steam's order on a tie), tags in Steam's order.
  const TYPE_ORDER = ["scene", "video", "web", "preset"];
  function facets(items, groups) {
    const counts = new Map();
    const tags = new Map();  // lower case -> as first written
    const resolutions = new Map();
    for (const item of items) {
      counts.set(item.type, (counts.get(item.type) || 0) + 1);
      if (item.resolution) resolutions.set(item.resolution, (resolutions.get(item.resolution) || 0) + 1);
      for (const tag of item.tags || []) if (!tags.has(tag.toLowerCase())) tags.set(tag.toLowerCase(), tag);
    }
    const lower = (category) => (groups.find((g) => g.category === category)?.tags || []).map((t) => t.toLowerCase());
    const skip = new Set([...lower("Type"), ...lower("Resolution"), ...lower("Category"),
                          "everyone", "questionable", "mature", "adult"]);
    const known = (groups || []).flatMap((g) => g.tags).map((t) => t.toLowerCase());
    const rank = (list, value) => { const i = list.indexOf(value); return i < 0 ? list.length : i; };
    return {
      types: [...counts].sort((a, b) => rank(TYPE_ORDER, a[0]) - rank(TYPE_ORDER, b[0])),
      resolutions: (groups.find((g) => g.category === "Resolution")?.tags || [...resolutions.keys()])
        .filter((r) => resolutions.has(r))
        .sort((a, b) => resolutions.get(b) - resolutions.get(a)),
      tags: [...tags.keys()].filter((t) => !skip.has(t))
        .sort((a, b) => rank(known, a) - rank(known, b) || a.localeCompare(b))
        .map((t) => tags.get(t)),
    };
  }

  const api = { plain, message, label, visible, same, sections, toHex, fromHex, size, apart, place, webPicture, capital, facets };
  if (typeof module === "object" && module.exports) module.exports = api;
  else root.Logic = api;
})(this);
