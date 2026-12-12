#!/usr/bin/env python3
"""Turn the simulator's shots and flow.jsonl into one clickable HTML page.

Usage: make_flow.py <shots dir> <out.html>

flow.jsonl lists every tap, key, shot and jump of the scripted walk in order. Between two shots,
the actions taken are the link from the first shot to the second: the first action is where the
user taps (a box on the picture) or which key they press (a button under it). A jump means the
script changed state directly, so the next shot has no link from the one before.
"""
import base64
import json
import pathlib
import sys

W, H = 684, 1216
PAD = 4


def step_text(a):
    if a["t"] == "tap":
        label = a.get("label") or ""
        return f"Chạm “{label}”" if label else f"Chạm ({a['x']}, {a['y']})"
    kind = {"long": " (giữ lâu)", "hold": " (giữ)"}.get(a["type"], "")
    return f"Phím {a['key']}{kind}"


def hotspot(a):
    """Box on the picture, in percent, for a tap."""
    if "box" in a:
        x1, y1, x2, y2 = a["box"]
        x1, y1, x2, y2 = x1 - PAD, y1 - PAD, x2 + PAD, y2 + PAD
    else:
        x1, y1, x2, y2 = a["x"] - 45, a["y"] - 45, a["x"] + 45, a["y"] + 45
    x1, y1 = max(0, x1), max(0, y1)
    x2, y2 = min(W, x2), min(H, y2)
    return [round(100 * x1 / W, 2), round(100 * y1 / H, 2),
            round(100 * (x2 - x1) / W, 2), round(100 * (y2 - y1) / H, 2)]


def group_of(name):
    if name.startswith("vi_g_"):
        return "Tiếng Việt: hệ thống và ứng dụng"
    if name.startswith("vi_"):
        return "Tiếng Việt: các màn hình chính"
    return "Lượt đầu (đổi sang tiếng Anh giữa chừng)"


def build(shots_dir: pathlib.Path):
    events = [json.loads(l) for l in (shots_dir / "flow.jsonl").read_text().splitlines() if l.strip()]
    order, edges, variants = [], {}, []
    prev, actions = None, []
    for e in events:
        if e["t"] == "variant":
            variants.append(e)
        elif e["t"] == "link" and "key" in e:
            edges.setdefault((e["from"], e["to"]), [{"t": "key", "key": e["key"], "type": e["type"]}])
        elif e["t"] == "link":
            edges.setdefault((e["from"], e["to"]), [{"t": "tap", **{k: e[k] for k in ("x", "y", "box", "label")}}])
        elif e["t"] == "jump":
            prev, actions = None, []
        elif e["t"] in ("tap", "key"):
            actions.append(e)
        elif e["t"] == "shot":
            name = e["name"]
            if name not in order:
                order.append(name)
            if prev is not None and prev != name and actions:
                key = (prev, name)
                if key not in edges:
                    edges[key] = actions
            prev, actions = name, []
    # Pictures the walk saved but never logged (none expected) still get listed.
    for png in sorted(shots_dir.glob("*.png")):
        if png.stem not in order:
            order.append(png.stem)
    screens = {}
    for name in order:
        png = shots_dir / f"{name}.png"
        if not png.exists():
            continue
        screens[name] = {"img": base64.b64encode(png.read_bytes()).decode(), "out": [], "in": [], "alt": [],
                         "group": group_of(name)}
    for (src, dst), acts in edges.items():
        if src not in screens or dst not in screens:
            continue
        first = acts[0]
        link = {"to": dst, "steps": [step_text(a) for a in acts]}
        if first["t"] == "tap":
            link["box"] = hotspot(first)
        else:
            link["key"] = first["key"] + {"long": " giữ lâu", "hold": " giữ"}.get(first["type"], "")
        screens[src]["out"].append(link)
        screens[dst]["in"].append({"from": src, "steps": link["steps"]})
    # Other states of the same screen, both ways.
    for v in variants:
        a, b = v["from"], v["to"]
        if a in screens and b in screens:
            screens[a]["alt"].append({"to": b, "label": v["label"]})
            screens[b]["alt"].append({"to": a, "label": "Trạng thái thường"})
    names = [n for n in order if n in screens]
    return names, screens, len(edges)


PAGE = r"""<!doctype html>
<html lang="vi">
<head>
<meta charset="utf-8">
<meta name="viewport" content="width=device-width, initial-scale=1">
<title>esp_reader prototype</title>
<style>
:root { --bg:#f4f4f2; --panel:#ffffff; --ink:#1a1a1a; --muted:#6b6b6b; --line:#d6d6d2; --accent:#1f5fd1; --hot:rgba(31,95,209,.18); }
@media (prefers-color-scheme: dark) { :root:not([data-theme="light"]) { --bg:#161616; --panel:#202020; --ink:#ececec; --muted:#9a9a9a; --line:#3a3a3a; --accent:#7aa7ff; --hot:rgba(122,167,255,.25); } }
:root[data-theme="dark"] { --bg:#161616; --panel:#202020; --ink:#ececec; --muted:#9a9a9a; --line:#3a3a3a; --accent:#7aa7ff; --hot:rgba(122,167,255,.25); }
* { box-sizing:border-box; }
body { margin:0; background:var(--bg); color:var(--ink); font:15px/1.45 system-ui, sans-serif; }
header { position:sticky; top:0; z-index:5; display:flex; gap:8px; align-items:center; padding:10px 16px; background:var(--panel); border-bottom:1px solid var(--line); }
header h1 { font-size:16px; margin:0; flex:1; min-width:0; overflow:hidden; text-overflow:ellipsis; white-space:nowrap; }
button { font:inherit; color:var(--ink); background:var(--panel); border:1px solid var(--line); border-radius:8px; padding:6px 12px; cursor:pointer; }
button:hover { border-color:var(--accent); }
button:disabled { opacity:.4; cursor:default; }
main { display:flex; gap:24px; padding:16px; max-width:1200px; margin:0 auto; align-items:flex-start; }
#list { width:260px; flex:none; max-height:calc(100vh - 90px); overflow:auto; position:sticky; top:70px; }
#list h2 { font-size:12px; text-transform:uppercase; letter-spacing:.04em; color:var(--muted); margin:14px 0 4px; }
#list a { display:block; padding:3px 8px; border-radius:6px; color:var(--ink); text-decoration:none; font-size:13px; }
#list a.on { background:var(--accent); color:var(--panel); }
#list a .n { color:var(--muted); font-size:11px; }
#list a.on .n { color:inherit; }
#view { flex:1; min-width:0; display:flex; gap:24px; flex-wrap:wrap; }
#frame { position:relative; width:min(100%, 380px, calc((100vh - 110px) * 684 / 1216)); aspect-ratio:684/1216; border:10px solid #2a2a2a; border-radius:18px; background:#fff; flex:none; }
#frame img { width:100%; height:100%; display:block; image-rendering:auto; }
.hs { position:absolute; border-radius:6px; cursor:pointer; border:2px solid transparent; }
.show .hs, .flash .hs { border-color:var(--accent); background:var(--hot); }
.hs .badge { position:absolute; right:-6px; top:-8px; font-size:10px; background:var(--accent); color:var(--panel); border-radius:8px; padding:0 4px; display:none; }
.show .hs .badge, .flash .hs .badge { display:block; }
#info { flex:1; min-width:240px; }
#info h3 { font-size:13px; color:var(--muted); margin:16px 0 6px; font-weight:600; }
#keys { display:flex; flex-wrap:wrap; gap:6px; }
.link { display:block; padding:6px 10px; border:1px solid var(--line); border-radius:8px; margin-bottom:6px; color:var(--ink); text-decoration:none; background:var(--panel); }
.link:hover { border-color:var(--accent); }
.link b { font-weight:600; }
.link small { display:block; color:var(--muted); }
.empty { color:var(--muted); font-size:13px; }
label.tog { display:flex; gap:6px; align-items:center; font-size:13px; color:var(--muted); }
@media (max-width: 760px) {
  main { padding:12px 16px; display:block; }
  #list { display:none; position:static; width:auto; max-height:none; }
  body.menu #list { display:block; }
  body.menu #view { display:none; }
  #frame { margin:0 auto; width:min(100%, calc((100vh - 120px) * 684 / 1216)); }
  #info { margin-top:12px; }
}
@media (min-width: 761px) { #menu { display:none; } }
</style>
</head>
<body>
<header>
  <button id="back" title="Quay lại">←</button>
  <h1 id="title"></h1>
  <label class="tog"><input type="checkbox" id="showhs"> Hiện chỗ bấm</label>
  <button id="menu">Danh sách</button>
</header>
<main>
  <nav id="list"></nav>
  <section id="view">
    <div id="frame"><img id="img" alt=""></div>
    <div id="info">
      <div class="empty">Chạm vào ảnh để đi tiếp. Chạm chỗ trống sẽ chớp các chỗ bấm được.</div>
      <h3>Phím</h3><div id="keys"></div>
      <h3>Đi tới</h3><div id="out"></div>
      <h3>Đến từ</h3><div id="in"></div>
      <h3>Trạng thái khác của màn này</h3><div id="alt"></div>
    </div>
  </section>
</main>
<script>
const NAMES = __NAMES__;
const S = __SCREENS__;
const esc = s => s.replace(/[&<>"]/g, c => ({'&':'&amp;','<':'&lt;','>':'&gt;','"':'&quot;'}[c]));
const pretty = n => n.replace(/_/g, ' ');
const list = document.getElementById('list');
let group = null;
NAMES.forEach((n, i) => {
  if (S[n].group !== group) { group = S[n].group; list.insertAdjacentHTML('beforeend', `<h2>${esc(group)}</h2>`); }
  list.insertAdjacentHTML('beforeend', `<a href="#${n}" data-n="${n}"><span class="n">${i + 1}.</span> ${esc(pretty(n))}</a>`);
});
const frame = document.getElementById('frame');
function render() {
  let n = decodeURIComponent(location.hash.slice(1));
  if (!S[n]) n = NAMES[0];
  const s = S[n];
  document.body.classList.remove('menu');
  document.getElementById('title').textContent = `${NAMES.indexOf(n) + 1}/${NAMES.length} · ${pretty(n)}`;
  document.getElementById('img').src = 'data:image/png;base64,' + s.img;
  frame.querySelectorAll('.hs').forEach(e => e.remove());
  s.out.filter(l => l.box).forEach(l => {
    const a = document.createElement('a');
    a.className = 'hs'; a.href = '#' + l.to; a.title = l.steps.join(' → ') + ' → ' + pretty(l.to);
    const [x, y, w, h] = l.box;
    Object.assign(a.style, {left: x + '%', top: y + '%', width: w + '%', height: h + '%'});
    if (l.steps.length > 1) a.innerHTML = `<span class="badge">+${l.steps.length - 1}</span>`;
    frame.appendChild(a);
  });
  // The "<" in a page header goes back, like on the device.
  const back = document.createElement('a');
  back.className = 'hs'; back.href = '#'; back.title = 'Quay lại';
  Object.assign(back.style, {left: '0%', top: '3.5%', width: '14%', height: '5%'});
  back.onclick = e => { e.preventDefault(); history.back(); };
  if (!/home/.test(n) && !s.out.some(l => l.box && l.box[0] < 14 && l.box[1] < 8.5 && l.box[1] + l.box[3] > 3.5)) frame.appendChild(back);
  const keys = s.out.filter(l => l.key);
  // HOME always leads to the Home screen of the same tour.
  const home = n.startsWith('vi_') ? 'vi_g_home' : 'home_border';
  if (S[home] && n !== home && !keys.some(l => l.key === 'HOME')) keys.push({key: 'HOME', to: home, steps: ['Phím HOME']});
  document.getElementById('keys').innerHTML = keys.length ? keys.map(l =>
    `<button data-to="${l.to}" title="${esc(l.steps.join(' → '))}">${esc(l.key)} → ${esc(pretty(l.to))}</button>`).join('')
    : '<span class="empty">Không có</span>';
  const row = (to, steps) => `<a class="link" href="#${to}"><b>${esc(pretty(to))}</b><small>${esc(steps.join(' → '))}</small></a>`;
  document.getElementById('out').innerHTML = s.out.length ? s.out.map(l => row(l.to, l.steps)).join('') : '<span class="empty">Không có</span>';
  document.getElementById('in').innerHTML = s.in.length ? s.in.map(l => row(l.from, l.steps)).join('') : '<span class="empty">Không có</span>';
  document.getElementById('alt').innerHTML = s.alt.length ? s.alt.map(l => row(l.to, [l.label])).join('') : '<span class="empty">Không có</span>';
  list.querySelectorAll('a').forEach(a => a.classList.toggle('on', a.dataset.n === n));
  const on = list.querySelector('a.on');
  if (on && innerWidth > 760) on.scrollIntoView({block: 'nearest'});
  document.getElementById('back').disabled = history.length < 2;
}
document.getElementById('keys').addEventListener('click', e => { const b = e.target.closest('button'); if (b) location.hash = b.dataset.to; });
document.getElementById('img').addEventListener('click', () => { frame.classList.add('flash'); setTimeout(() => frame.classList.remove('flash'), 600); });
document.getElementById('back').onclick = () => history.back();
document.getElementById('menu').onclick = () => document.body.classList.toggle('menu');
const tog = document.getElementById('showhs');
try { tog.checked = localStorage.getItem('showhs') === '1'; } catch (e) {}
const applyTog = () => { frame.classList.toggle('show', tog.checked); try { localStorage.setItem('showhs', tog.checked ? '1' : '0'); } catch (e) {} };
tog.onchange = applyTog; applyTog();
addEventListener('keydown', e => {
  const i = NAMES.indexOf(decodeURIComponent(location.hash.slice(1)));
  if (e.key === 'ArrowRight' || e.key === 'ArrowDown') location.hash = NAMES[Math.min(NAMES.length - 1, Math.max(0, i) + 1)];
  if (e.key === 'ArrowLeft' || e.key === 'ArrowUp') location.hash = NAMES[Math.max(0, i - 1)];
});
addEventListener('hashchange', render);
render();
</script>
</body>
</html>
"""


def main():
    if len(sys.argv) != 3:
        sys.exit(__doc__)
    names, screens, links = build(pathlib.Path(sys.argv[1]))
    page = PAGE.replace("__NAMES__", json.dumps(names)).replace("__SCREENS__", json.dumps(screens, ensure_ascii=False))
    pathlib.Path(sys.argv[2]).write_text(page, encoding="utf-8")
    print(f"prototype: {len(names)} screens, {links} links -> {sys.argv[2]}")


if __name__ == "__main__":
    main()
