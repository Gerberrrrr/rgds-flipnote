#!/usr/bin/env python3
"""
RGDS Hatena Server — lightweight Flipnote sharing server for Anbernic RG DS Plus (BananaOS).
Stores .flp animations on disk + metadata in SQLite. Includes Web Gallery (live HTML5 Canvas
.flp player) and Admin moderation panel (/admin).
"""
import os
import re
import sqlite3
import struct
import time
from collections import defaultdict, deque
from pathlib import Path
from typing import Optional

from fastapi import FastAPI, Header, HTTPException, Query, Request, Response
from fastapi.responses import FileResponse, HTMLResponse, PlainTextResponse

DATA_DIR = Path(os.environ.get("HATENA_DATA_DIR", "./data")).resolve()
FLP_DIR = DATA_DIR / "flp"
DB_PATH = DATA_DIR / "hatena.db"
ADMIN_KEY = os.environ.get("ADMIN_KEY", "changeme-admin-key")
MAX_FLP_BYTES = int(os.environ.get("MAX_FLP_BYTES", str(256 * 1024)))
MAX_UPLOADS_PER_HOUR = int(os.environ.get("MAX_UPLOADS_PER_HOUR", "12"))
MAX_STARS_PER_USER = int(os.environ.get("MAX_STARS_PER_USER", "10"))
FPS_TABLE = [1, 2, 4, 6, 8, 12, 15]

DATA_DIR.mkdir(parents=True, exist_ok=True)
FLP_DIR.mkdir(parents=True, exist_ok=True)

app = FastAPI(title="RGDS Hatena", version="1.0.0")
upload_rate_log: dict[str, deque] = defaultdict(deque)


def get_db() -> sqlite3.Connection:
    conn = sqlite3.connect(DB_PATH, timeout=10)
    conn.row_factory = sqlite3.Row
    return conn


def init_db() -> None:
    with get_db() as conn:
        conn.executescript(
            """
            CREATE TABLE IF NOT EXISTS posts (
                id INTEGER PRIMARY KEY AUTOINCREMENT,
                title TEXT NOT NULL,
                author TEXT NOT NULL,
                device_id TEXT NOT NULL,
                frames INTEGER NOT NULL,
                fps INTEGER NOT NULL,
                paper_dark INTEGER NOT NULL,
                mode_anim INTEGER NOT NULL,
                size_bytes INTEGER NOT NULL,
                stars INTEGER NOT NULL DEFAULT 0,
                reports INTEGER NOT NULL DEFAULT 0,
                hidden INTEGER NOT NULL DEFAULT 0,
                created_ts INTEGER NOT NULL
            );
            CREATE TABLE IF NOT EXISTS user_stars (
                post_id INTEGER NOT NULL,
                device_id TEXT NOT NULL,
                count INTEGER NOT NULL DEFAULT 0,
                PRIMARY KEY (post_id, device_id)
            );
            CREATE TABLE IF NOT EXISTS user_reports (
                post_id INTEGER NOT NULL,
                device_id TEXT NOT NULL,
                PRIMARY KEY (post_id, device_id)
            );
            CREATE INDEX IF NOT EXISTS idx_posts_created ON posts(hidden, created_ts DESC);
            CREATE INDEX IF NOT EXISTS idx_posts_stars ON posts(hidden, stars DESC, created_ts DESC);
            CREATE INDEX IF NOT EXISTS idx_posts_device ON posts(device_id, created_ts DESC);
            """
        )


init_db()


def sanitize_text(s: str, max_len: int, fallback: str) -> str:
    s = re.sub(r"[\t\r\n\x00-\x1f]+", " ", (s or "")).strip()
    if len(s) > max_len:
        s = s[:max_len].strip()
    return s if s else fallback


def sanitize_device_id(s: str) -> str:
    cleaned = re.sub(r"[^a-zA-Z0-9_-]", "", (s or "").strip())[:48]
    return cleaned if len(cleaned) >= 4 else "anonymous"


def validate_flp(blob: bytes) -> tuple[int, int, int, int]:
    """Validate RGDS Flipnote binary (.flp) header and RLE frame stream."""
    if len(blob) < 18 or len(blob) > MAX_FLP_BYTES:
        raise HTTPException(status_code=400, detail="Invalid file size")
    if blob[:4] != b"FLPN":
        raise HTTPException(status_code=400, detail="Not a valid FLPN Flipnote file")
    version, paper_dark, fps_idx, mode_anim = struct.unpack("<BBBB", blob[4:8])
    frame_count, width, height = struct.unpack("<HHH", blob[8:14])
    if version != 1 or width != 256 or height != 192:
        raise HTTPException(status_code=400, detail="Unsupported FLPN header/dimensions")
    if frame_count < 1 or frame_count > 99:
        raise HTTPException(status_code=400, detail="Invalid frame count")
    if fps_idx >= len(FPS_TABLE):
        fps_idx = 4

    pos = 14
    expected_pixels = width * height
    for _ in range(frame_count):
        if pos + 4 > len(blob):
            raise HTTPException(status_code=400, detail="Truncated frame header")
        (rle_len,) = struct.unpack("<I", blob[pos : pos + 4])
        pos += 4
        if rle_len == 0 or (rle_len & 1) != 0 or pos + rle_len > len(blob):
            raise HTTPException(status_code=400, detail="Corrupted frame RLE")
        # Quick pixel count check
        total_px = 0
        for i in range(pos, pos + rle_len, 2):
            total_px += blob[i]
            if blob[i + 1] > 4:
                raise HTTPException(status_code=400, detail="Invalid palette index")
        if total_px != expected_pixels:
            raise HTTPException(status_code=400, detail="Frame pixel count mismatch")
        pos += rle_len

    return frame_count, FPS_TABLE[fps_idx], 1 if paper_dark else 0, 1 if mode_anim else 0


def check_rate_limit(key: str) -> None:
    now = time.time()
    q = upload_rate_log[key]
    while q and (now - q[0]) > 3600:
        q.popleft()
    if len(q) >= MAX_UPLOADS_PER_HOUR:
        raise HTTPException(status_code=429, detail="Rate limit exceeded, try again later")
    q.append(now)


@app.get("/api/health", response_class=PlainTextResponse)
def health():
    return "ok\n"


@app.get("/api/posts")
def list_posts_json(
    sort: str = Query("new", pattern="^(new|top|mine)$"),
    device: str = Query(""),
    limit: int = Query(40, ge=1, le=100),
):
    dev = sanitize_device_id(device) if device else ""
    with get_db() as conn:
        if sort == "mine" and dev:
            rows = conn.execute(
                "SELECT * FROM posts WHERE hidden=0 AND device_id=? ORDER BY created_ts DESC LIMIT ?",
                (dev, limit),
            ).fetchall()
        elif sort == "top":
            rows = conn.execute(
                "SELECT * FROM posts WHERE hidden=0 ORDER BY stars DESC, created_ts DESC LIMIT ?",
                (limit,),
            ).fetchall()
        else:
            rows = conn.execute(
                "SELECT * FROM posts WHERE hidden=0 ORDER BY created_ts DESC LIMIT ?",
                (limit,),
            ).fetchall()
    return [
        {
            "id": r["id"],
            "title": r["title"],
            "author": r["author"],
            "frames": r["frames"],
            "fps": r["fps"],
            "paper_dark": bool(r["paper_dark"]),
            "mode_anim": bool(r["mode_anim"]),
            "stars": r["stars"],
            "created_ts": r["created_ts"],
            "is_mine": (bool(dev) and r["device_id"] == dev),
        }
        for r in rows
    ]


@app.get("/api/posts.tsv", response_class=PlainTextResponse)
def list_posts_tsv(
    sort: str = Query("new", pattern="^(new|top|mine)$"),
    device: str = Query(""),
    limit: int = Query(40, ge=1, le=100),
):
    items = list_posts_json(sort=sort, device=device, limit=limit)
    lines = []
    for it in items:
        lines.append(
            f"{it['id']}\t{it['title']}\t{it['author']}\t{it['frames']}\t{it['fps']}\t"
            f"{1 if it['paper_dark'] else 0}\t{it['stars']}\t{it['created_ts']}\t{1 if it['is_mine'] else 0}"
        )
    return "\n".join(lines) + ("\n" if lines else "")


@app.get("/api/posts/{post_id}/file")
def download_post_file(post_id: int):
    flp_path = FLP_DIR / f"{post_id}.flp"
    if not flp_path.is_file():
        raise HTTPException(status_code=404, detail="Flipnote not found")
    return FileResponse(flp_path, media_type="application/octet-stream", filename=f"hatena_{post_id}.flp")


@app.post("/api/posts", response_class=PlainTextResponse)
async def upload_post(
    request: Request,
    x_device_id: str = Header(default=""),
    x_author: str = Header(default="Anon"),
    x_title: str = Header(default="Untitled"),
):
    dev = sanitize_device_id(x_device_id)
    author = sanitize_text(x_author, 20, "Anon")
    title = sanitize_text(x_title, 32, "Untitled")
    client_ip = request.client.host if request.client else "unknown"
    check_rate_limit(f"ip:{client_ip}")
    check_rate_limit(f"dev:{dev}")

    blob = await request.body()
    frames, fps, paper_dark, mode_anim = validate_flp(blob)
    now_ts = int(time.time())

    with get_db() as conn:
        cur = conn.execute(
            """
            INSERT INTO posts (title, author, device_id, frames, fps, paper_dark, mode_anim, size_bytes, created_ts)
            VALUES (?, ?, ?, ?, ?, ?, ?, ?, ?)
            """,
            (title, author, dev, frames, fps, paper_dark, mode_anim, len(blob), now_ts),
        )
        post_id = cur.lastrowid
        conn.commit()

    tmp_path = FLP_DIR / f"{post_id}.flp.tmp"
    final_path = FLP_DIR / f"{post_id}.flp"
    tmp_path.write_bytes(blob)
    tmp_path.rename(final_path)
    return f"OK\t{post_id}\n"


@app.post("/api/posts/{post_id}/star", response_class=PlainTextResponse)
def star_post(post_id: int, x_device_id: str = Header(default=""), request: Request = None):
    dev = sanitize_device_id(x_device_id)
    if dev == "anonymous" and request and request.client:
        dev = "web_" + re.sub(r"[^a-zA-Z0-9]", "_", request.client.host)[:24]
    with get_db() as conn:
        row = conn.execute("SELECT stars FROM posts WHERE id=? AND hidden=0", (post_id,)).fetchone()
        if not row:
            raise HTTPException(status_code=404, detail="Post not found")
        u = conn.execute(
            "SELECT count FROM user_stars WHERE post_id=? AND device_id=?", (post_id, dev)
        ).fetchone()
        cur_cnt = u["count"] if u else 0
        if cur_cnt >= MAX_STARS_PER_USER:
            return f"LIMIT\t{row['stars']}\n"
        conn.execute(
            """
            INSERT INTO user_stars (post_id, device_id, count) VALUES (?, ?, 1)
            ON CONFLICT(post_id, device_id) DO UPDATE SET count = count + 1
            """,
            (post_id, dev),
        )
        conn.execute("UPDATE posts SET stars = stars + 1 WHERE id=?", (post_id,))
        conn.commit()
        new_stars = conn.execute("SELECT stars FROM posts WHERE id=?", (post_id,)).fetchone()["stars"]
    return f"OK\t{new_stars}\n"


@app.post("/api/posts/{post_id}/report", response_class=PlainTextResponse)
def report_post(post_id: int, x_device_id: str = Header(default="")):
    dev = sanitize_device_id(x_device_id)
    with get_db() as conn:
        row = conn.execute("SELECT id FROM posts WHERE id=? AND hidden=0", (post_id,)).fetchone()
        if not row:
            raise HTTPException(status_code=404, detail="Post not found")
        cur = conn.execute(
            "INSERT OR IGNORE INTO user_reports (post_id, device_id) VALUES (?, ?)", (post_id, dev)
        )
        if cur.rowcount > 0:
            conn.execute("UPDATE posts SET reports = reports + 1 WHERE id=?", (post_id,))
        conn.commit()
    return "OK\n"


@app.delete("/api/posts/{post_id}", response_class=PlainTextResponse)
def delete_post(
    post_id: int,
    x_device_id: str = Header(default=""),
    x_admin_key: str = Header(default=""),
):
    dev = sanitize_device_id(x_device_id)
    is_admin = bool(ADMIN_KEY) and (x_admin_key == ADMIN_KEY)
    with get_db() as conn:
        row = conn.execute("SELECT device_id FROM posts WHERE id=?", (post_id,)).fetchone()
        if not row:
            raise HTTPException(status_code=404, detail="Post not found")
        if not is_admin and row["device_id"] != dev:
            raise HTTPException(status_code=403, detail="Not authorized to delete this Flipnote")
        conn.execute("DELETE FROM posts WHERE id=?", (post_id,))
        conn.execute("DELETE FROM user_stars WHERE post_id=?", (post_id,))
        conn.execute("DELETE FROM user_reports WHERE post_id=?", (post_id,))
        conn.commit()
    flp_path = FLP_DIR / f"{post_id}.flp"
    if flp_path.exists():
        flp_path.unlink()
    return "OK\n"


@app.get("/api/admin/posts")
def admin_list_posts(x_admin_key: str = Header(default="")):
    if not ADMIN_KEY or x_admin_key != ADMIN_KEY:
        raise HTTPException(status_code=403, detail="Invalid admin key")
    with get_db() as conn:
        rows = conn.execute(
            "SELECT * FROM posts ORDER BY reports DESC, created_ts DESC LIMIT 200"
        ).fetchall()
    return [dict(r) for r in rows]


WEB_GALLERY_HTML = """<!DOCTYPE html>
<html lang="en">
<head>
<meta charset="utf-8">
<meta name="viewport" content="width=device-width,initial-scale=1">
<title>RGDS Hatena — Flipnote Gallery</title>
<style>
  body { margin:0; font-family: system-ui, -apple-system, sans-serif; background:#1a1820; color:#f2f2f7; }
  header { background:#272431; border-bottom:3px solid #f26a21; padding:14px 20px; display:flex; flex-wrap:wrap; align-items:center; justify-content:space-between; gap:12px; }
  h1 { margin:0; font-size:20px; display:flex; align-items:center; gap:10px; }
  .pill { background:#f26a21; color:#fff; font-size:12px; padding:3px 8px; border-radius:999px; }
  .tabs { display:flex; gap:8px; }
  button { background:#353344; color:#f2f2f7; border:1px solid #56526b; border-radius:8px; padding:8px 14px; cursor:pointer; font-weight:600; }
  button.active { background:#f26a21; border-color:#ffb07c; color:#fff; }
  button:hover { filter:brightness(1.12); }
  main { max-width:1180px; margin:20px auto; padding:0 16px 40px; display:grid; grid-template-columns:repeat(auto-fill, minmax(280px, 1fr)); gap:18px; }
  .card { background:#262430; border:1px solid #3f3c50; border-radius:12px; overflow:hidden; display:flex; flex-direction:column; }
  canvas { width:100%; aspect-ratio:4/3; image-rendering:pixelated; display:block; background:#f7f5ee; border-bottom:2px solid #f26a21; }
  .meta { padding:12px; display:flex; flex-direction:column; gap:6px; }
  .title { font-weight:700; font-size:15px; white-space:nowrap; overflow:hidden; text-overflow:ellipsis; }
  .sub { color:#aaa7bd; font-size:13px; display:flex; justify-content:space-between; }
  .actions { display:flex; gap:8px; margin-top:6px; }
  .star-btn { background:#3d321c; border-color:#f5b950; color:#ffd479; flex:1; }
  .dl-btn { text-decoration:none; background:#2c364c; border:1px solid #556a92; color:#cfe0ff; padding:7px 12px; border-radius:8px; font-size:13px; font-weight:600; }
  .empty { grid-column:1/-1; text-align:center; color:#9d99b2; padding:60px 10px; font-size:16px; }
</style>
</head>
<body>
<header>
  <h1>RGDS Hatena <span class="pill">Flipnote Gallery</span></h1>
  <div class="tabs">
    <button id="btnNew" class="active" onclick="loadSort('new')">Newest</button>
    <button id="btnTop" onclick="loadSort('top')">Top ★</button>
  </div>
</header>
<main id="grid"><div class="empty">Loading Flipnotes...</div></main>
<script>
const PAL_LIGHT = [[247,245,238],[22,22,28],[232,36,44],[30,87,240],[24,168,73]];
const PAL_DARK  = [[22,22,28],[247,245,238],[255,61,69],[66,123,255],[46,212,104]];
const FPS_TBL   = [1,2,4,6,8,12,15];
let timers = [];

function parseFlp(buf) {
  const v = new DataView(buf);
  const bytes = new Uint8Array(buf);
  const paperDark = bytes[5] !== 0;
  const fps = FPS_TBL[bytes[6]] || 8;
  const n = v.getUint16(8, true);
  const w = v.getUint16(10, true), h = v.getUint16(12, true);
  let pos = 14;
  const frames = [];
  for (let f = 0; f < n; f++) {
    const len = v.getUint32(pos, true); pos += 4;
    const fr = new Uint8Array(w * h);
    let p = 0;
    for (let i = 0; i < len && p < w * h; i += 2) {
      const cnt = bytes[pos + i], val = bytes[pos + i + 1];
      fr.fill(val, p, Math.min(w * h, p + cnt));
      p += cnt;
    }
    pos += len;
    frames.push(fr);
  }
  return { w, h, fps, paperDark, frames };
}

function playOnCanvas(canvas, flp) {
  canvas.width = flp.w; canvas.height = flp.h;
  const ctx = canvas.getContext('2d');
  const pal = flp.paperDark ? PAL_DARK : PAL_LIGHT;
  const imgs = flp.frames.map(fr => {
    const img = ctx.createImageData(flp.w, flp.h);
    const d = img.data;
    for (let i = 0; i < fr.length; i++) {
      const c = pal[fr[i]] || pal[0];
      const o = i * 4;
      d[o] = c[0]; d[o+1] = c[1]; d[o+2] = c[2]; d[o+3] = 255;
    }
    return img;
  });
  let idx = 0;
  ctx.putImageData(imgs[0], 0, 0);
  if (imgs.length > 1) {
    const id = setInterval(() => {
      idx = (idx + 1) % imgs.length;
      ctx.putImageData(imgs[idx], 0, 0);
    }, Math.max(50, Math.round(1000 / flp.fps)));
    timers.push(id);
  }
}

async function giveStar(id, btn) {
  const res = await fetch('/api/posts/' + id + '/star', { method: 'POST' });
  const txt = (await res.text()).trim().split('\\t');
  if (txt.length >= 2) btn.textContent = '★ ' + txt[1];
}

async function loadSort(sort) {
  timers.forEach(clearInterval); timers = [];
  document.getElementById('btnNew').classList.toggle('active', sort === 'new');
  document.getElementById('btnTop').classList.toggle('active', sort === 'top');
  const grid = document.getElementById('grid');
  grid.innerHTML = '<div class="empty">Loading...</div>';
  const posts = await (await fetch('/api/posts?sort=' + sort + '&limit=60')).json();
  if (!posts.length) {
    grid.innerHTML = '<div class="empty">No Flipnotes uploaded yet! Open RGDS Flipnote -> Online -> Upload.</div>';
    return;
  }
  grid.innerHTML = '';
  for (const p of posts) {
    const card = document.createElement('div'); card.className = 'card';
    const cv = document.createElement('canvas'); card.appendChild(cv);
    const meta = document.createElement('div'); meta.className = 'meta';
    const t = document.createElement('div'); t.className = 'title'; t.textContent = p.title;
    const sub = document.createElement('div'); sub.className = 'sub';
    sub.innerHTML = '<span>by ' + p.author.replace(/</g,'&lt;') + '</span><span>' + p.frames + 'f @ ' + p.fps + 'fps</span>';
    const acts = document.createElement('div'); acts.className = 'actions';
    const sb = document.createElement('button'); sb.className = 'star-btn'; sb.textContent = '★ ' + p.stars;
    sb.onclick = () => giveStar(p.id, sb);
    const dl = document.createElement('a'); dl.className = 'dl-btn'; dl.href = '/api/posts/' + p.id + '/file'; dl.textContent = '.flp';
    acts.append(sb, dl);
    meta.append(t, sub, acts);
    card.appendChild(meta);
    grid.appendChild(card);
    fetch('/api/posts/' + p.id + '/file').then(r => r.arrayBuffer()).then(b => playOnCanvas(cv, parseFlp(b)));
  }
}
loadSort('new');
</script>
</body>
</html>"""

ADMIN_HTML = """<!DOCTYPE html>
<html lang="en">
<head>
<meta charset="utf-8"><meta name="viewport" content="width=device-width,initial-scale=1">
<title>RGDS Hatena Admin</title>
<style>
  body { font-family: system-ui, sans-serif; background:#181620; color:#eee; margin:20px; }
  input, button { padding:8px 12px; border-radius:6px; border:1px solid #555; background:#2b2838; color:#fff; }
  button.del { background:#a8242c; border-color:#ff6068; cursor:pointer; }
  table { width:100%; border-collapse:collapse; margin-top:16px; }
  th, td { border-bottom:1px solid #333; padding:8px; text-align:left; font-size:14px; }
</style>
</head>
<body>
<h2>RGDS Hatena — Moderation Panel</h2>
<input id="key" type="password" placeholder="ADMIN_KEY">
<button onclick="loadAdmin()">Load Posts</button>
<div id="out"></div>
<script>
async function loadAdmin() {
  const k = document.getElementById('key').value;
  const r = await fetch('/api/admin/posts', { headers: { 'X-Admin-Key': k }});
  if (!r.ok) { document.getElementById('out').innerHTML = '<p style="color:#f66">Invalid admin key</p>'; return; }
  const rows = await r.json();
  let html = '<table><tr><th>ID</th><th>Title</th><th>Author</th><th>Frames</th><th>Stars</th><th>Reports</th><th>Action</th></tr>';
  for (const p of rows) {
    html += `<tr><td>${p.id}</td><td>${p.title.replace(/</g,'&lt;')}</td><td>${p.author.replace(/</g,'&lt;')}</td>` +
      `<td>${p.frames}f</td><td>★ ${p.stars}</td><td style="color:${p.reports>0?'#f66':'#aaa'}">${p.reports}</td>` +
      `<td><button class="del" onclick="delPost(${p.id})">Delete</button></td></tr>`;
  }
  html += '</table>';
  document.getElementById('out').innerHTML = html;
}
async function delPost(id) {
  const k = document.getElementById('key').value;
  await fetch('/api/posts/' + id, { method: 'DELETE', headers: { 'X-Admin-Key': k }});
  loadAdmin();
}
</script>
</body>
</html>"""


@app.get("/", response_class=HTMLResponse)
def web_gallery():
    return WEB_GALLERY_HTML


@app.get("/admin", response_class=HTMLResponse)
def web_admin():
    return ADMIN_HTML
