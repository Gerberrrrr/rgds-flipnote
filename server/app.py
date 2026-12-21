#!/usr/bin/env python3
"""
RGDS Hatena Server — lightweight Flipnote sharing server for Anbernic RG DS Plus (BananaOS).
Stores .flp animations on disk + metadata in SQLite. Includes a Flipnote Hatena–styled Web Gallery
(live HTML5 Canvas .flp player, theatre modal, browser PNG export) and Admin panel (/admin).
"""
import os
import re
import sqlite3
import struct
import time
from collections import defaultdict, deque
from pathlib import Path

from fastapi import FastAPI, Header, HTTPException, Query, Request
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

app = FastAPI(title="RGDS Hatena", version="1.2.1")
upload_rate_log: dict[str, deque] = defaultdict(deque)


def get_client_ip(request: Request) -> str:
    """Respect Cloudflare Tunnel / reverse-proxy real client IP headers."""
    if not request:
        return "unknown"
    cf_ip = request.headers.get("cf-connecting-ip", "").strip()
    if cf_ip:
        return cf_ip
    xff = request.headers.get("x-forwarded-for", "").strip()
    if xff:
        return xff.split(",")[0].strip()
    return request.client.host if request.client else "unknown"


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
    client_ip = get_client_ip(request)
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
def star_post(post_id: int, request: Request, x_device_id: str = Header(default="")):
    dev = sanitize_device_id(x_device_id)
    if dev == "anonymous":
        dev = "web_" + re.sub(r"[^a-zA-Z0-9]", "_", get_client_ip(request))[:32]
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
<title>RGDS Flipnote Hatena</title>
<style>
  :root {
    --orange: #ff6b00;
    --orange-dark: #d95500;
    --paper: #f7f5ee;
    --desk: #efeadd;
    --ink: #1e1b18;
    --muted: #6c655a;
    --gold: #ffb800;
    --red: #e8242c;
    --blue: #1e57f0;
  }
  * { box-sizing: border-box; }
  body {
    margin: 0;
    font-family: "Trebuchet MS", "Segoe UI", system-ui, sans-serif;
    color: var(--ink);
    background-color: var(--desk);
    background-image: radial-gradient(#d4ccb8 1.4px, transparent 1.4px);
    background-size: 16px 16px;
  }
  header {
    background: var(--orange);
    border-bottom: 4px solid var(--ink);
    box-shadow: 0 4px 0 rgba(30,27,24,0.16);
    position: sticky;
    top: 0;
    z-index: 20;
  }
  .spiral-top {
    height: 10px;
    background-image: repeating-linear-gradient(90deg, transparent 0 12px, #fffdf7 12px 20px, transparent 20px 32px);
    border-bottom: 2px solid var(--orange-dark);
    opacity: 0.9;
  }
  .hdr-inner {
    max-width: 1180px;
    margin: 0 auto;
    padding: 10px 16px 12px;
    display: flex;
    flex-wrap: wrap;
    align-items: center;
    justify-content: space-between;
    gap: 12px;
  }
  .brand {
    display: flex;
    align-items: center;
    gap: 10px;
    color: #fff;
    text-shadow: 2px 2px 0 var(--ink);
  }
  .brand h1 { margin: 0; font-size: 22px; letter-spacing: 0.3px; }
  .badge {
    background: #fffdf7;
    color: var(--orange);
    text-shadow: none;
    font-size: 11px;
    font-weight: 800;
    padding: 3px 9px;
    border-radius: 999px;
    border: 2px solid var(--ink);
  }
  .controls {
    display: flex;
    flex-wrap: wrap;
    align-items: center;
    gap: 8px;
  }
  .search {
    background: #fffdf7;
    border: 2px solid var(--ink);
    border-radius: 10px;
    padding: 7px 11px;
    font-size: 14px;
    color: var(--ink);
    min-width: 180px;
    box-shadow: inset 0 2px 0 rgba(0,0,0,0.08);
  }
  .btn {
    background: #fffdf7;
    color: var(--ink);
    border: 2px solid var(--ink);
    border-radius: 10px;
    padding: 7px 14px;
    font-size: 14px;
    font-weight: 800;
    cursor: pointer;
    box-shadow: 0 3px 0 var(--ink);
    transition: transform 0.06s, box-shadow 0.06s;
    text-decoration: none;
    display: inline-flex;
    align-items: center;
    justify-content: center;
    gap: 5px;
  }
  .btn:active { transform: translateY(2px); box-shadow: 0 1px 0 var(--ink); }
  .btn.active { background: #ffe35c; color: var(--ink); }
  .btn.orange { background: var(--orange); color: #fff; }
  .btn.star { background: #fff4c2; color: #8c5200; }
  .btn.star.pop { transform: scale(1.08); background: #ffd84d; }
  .btn.blue { background: #e6efff; color: #123fa8; }

  .subbar {
    max-width: 1180px;
    margin: 14px auto 0;
    padding: 0 16px;
    display: flex;
    justify-content: space-between;
    align-items: center;
    color: var(--muted);
    font-size: 13px;
    font-weight: 700;
  }
  main {
    max-width: 1180px;
    margin: 12px auto 48px;
    padding: 0 16px;
    display: grid;
    grid-template-columns: repeat(auto-fill, minmax(272px, 1fr));
    gap: 20px;
  }
  .card {
    background: #fffdf7;
    border: 3px solid var(--ink);
    border-radius: 14px;
    box-shadow: 4px 5px 0 rgba(30,27,24,0.18);
    overflow: hidden;
    display: flex;
    flex-direction: column;
  }
  .card-rings {
    height: 14px;
    background: #fff4df;
    border-bottom: 2px solid var(--ink);
    background-image: radial-gradient(circle at 12px 7px, var(--ink) 3.5px, transparent 4px);
    background-size: 24px 14px;
  }
  .stage {
    position: relative;
    cursor: pointer;
    border-bottom: 2px solid var(--ink);
    background: var(--paper);
  }
  .stage canvas {
    width: 100%;
    aspect-ratio: 4/3;
    image-rendering: pixelated;
    display: block;
  }
  .fps-tag {
    position: absolute;
    right: 8px;
    bottom: 8px;
    background: rgba(30,27,24,0.85);
    color: #fff;
    font-size: 11px;
    font-weight: 800;
    padding: 2px 7px;
    border-radius: 6px;
  }
  .meta { padding: 11px 12px 12px; display: flex; flex-direction: column; gap: 6px; }
  .title { font-weight: 900; font-size: 16px; white-space: nowrap; overflow: hidden; text-overflow: ellipsis; }
  .author { font-size: 13px; color: var(--muted); display: flex; justify-content: space-between; font-weight: 700; }
  .actions { display: flex; gap: 8px; margin-top: 6px; }
  .actions .star { flex: 1; }
  .empty {
    grid-column: 1 / -1;
    background: #fffdf7;
    border: 3px dashed #b9b09a;
    border-radius: 16px;
    text-align: center;
    color: var(--muted);
    padding: 54px 16px;
    font-size: 16px;
    font-weight: 700;
  }

  /* DSi Flipnote Theatre Lightbox Modal */
  .modal-bg {
    position: fixed;
    inset: 0;
    background: rgba(24,20,16,0.72);
    display: none;
    align-items: center;
    justify-content: center;
    padding: 16px;
    z-index: 50;
  }
  .modal-bg.open { display: flex; }
  .modal {
    background: #fffdf7;
    border: 4px solid var(--ink);
    border-radius: 18px;
    box-shadow: 8px 8px 0 var(--ink);
    max-width: 580px;
    width: 100%;
    overflow: hidden;
  }
  .modal-hdr {
    background: var(--orange);
    color: #fff;
    padding: 10px 14px;
    border-bottom: 3px solid var(--ink);
    display: flex;
    justify-content: space-between;
    align-items: center;
    gap: 10px;
  }
  .modal-hdr h2 { margin: 0; font-size: 18px; text-shadow: 1.5px 1.5px 0 var(--ink); }
  .modal-body { padding: 14px; display: flex; flex-direction: column; gap: 12px; }
  #mCanvas {
    width: 100%;
    aspect-ratio: 4/3;
    image-rendering: pixelated;
    border: 3px solid var(--ink);
    border-radius: 8px;
    background: var(--paper);
  }
  .modal-bar { display: flex; flex-wrap: wrap; align-items: center; justify-content: space-between; gap: 8px; }
  .frame-readout { font-weight: 900; font-size: 14px; color: var(--muted); }
</style>
</head>
<body>
<header>
  <div class="spiral-top"></div>
  <div class="hdr-inner">
    <div class="brand">
      <svg width="34" height="34" viewBox="0 0 34 34" aria-hidden="true">
        <circle cx="17" cy="17" r="15" fill="#fafafa" stroke="#1e1b18" stroke-width="3"/>
        <path d="M2.5 17 A14.5 14.5 0 0 1 31.5 17 Z" fill="#e8242c"/>
        <circle cx="17" cy="17" r="15" fill="none" stroke="#1e1b18" stroke-width="3"/>
        <rect x="9" y="9" width="6" height="6" rx="2" fill="#fff" stroke="#1e1b18" stroke-width="2"/>
        <rect x="19" y="9" width="6" height="6" rx="2" fill="#fff" stroke="#1e1b18" stroke-width="2"/>
      </svg>
      <h1>RGDS Flipnote Hatena</h1>
      <span class="badge">DSI STUDIO</span>
    </div>
    <div class="controls">
      <input id="searchBox" class="search" type="search" placeholder="Filter title or author..." oninput="renderFiltered()">
      <button id="btnNew" class="btn active" onclick="loadSort('new')">Newest</button>
      <button id="btnTop" class="btn" onclick="loadSort('top')">★ Top Stars</button>
      <a class="btn" href="/admin">Admin</a>
    </div>
  </div>
</header>

<div class="subbar">
  <span id="countInfo">Loading memo pad...</span>
  <span>Click any Flipnote for Theatre View &amp; PNG download</span>
</div>

<main id="grid"><div class="empty">Loading Flipnotes...</div></main>

<div id="modalBg" class="modal-bg" onclick="if(event.target===this) closeModal()">
  <div class="modal">
    <div class="modal-hdr">
      <h2 id="mTitle">Flipnote</h2>
      <button class="btn" onclick="closeModal()">✕ Close</button>
    </div>
    <div class="modal-body">
      <canvas id="mCanvas"></canvas>
      <div class="modal-bar">
        <div style="display:flex;gap:6px;align-items:center;">
          <button id="mPlayBtn" class="btn orange" onclick="toggleModalPlay()">⏸ Pause</button>
          <button class="btn" onclick="stepModal(-1)">◀</button>
          <button class="btn" onclick="stepModal(1)">▶</button>
          <span id="mFrameTxt" class="frame-readout">1 / 1</span>
        </div>
        <div style="display:flex;gap:6px;">
          <button id="mStarBtn" class="btn star" onclick="starModal()">★ 0</button>
          <button class="btn blue" onclick="downloadModalPng()">PNG</button>
          <a id="mFlpLink" class="btn" href="#">.flp</a>
        </div>
      </div>
      <div id="mAuthor" class="author"></div>
    </div>
  </div>
</div>

<script>
const PAL_LIGHT = [[247,245,238],[22,22,28],[232,36,44],[30,87,240],[24,168,73]];
const PAL_DARK  = [[22,22,28],[247,245,238],[255,61,69],[66,123,255],[46,212,104]];
const FPS_TBL   = [1,2,4,6,8,12,15];
let cardTimers = [];
let allPosts = [];
const flpCache = new Map();

// Theatre modal state
let modalPost = null, modalFlp = null, modalImgs = [], modalFrame = 0, modalPlaying = true, modalTimer = null;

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

function buildImageDatas(ctx, flp) {
  const pal = flp.paperDark ? PAL_DARK : PAL_LIGHT;
  return flp.frames.map(fr => {
    const img = ctx.createImageData(flp.w, flp.h);
    const d = img.data;
    for (let i = 0; i < fr.length; i++) {
      const c = pal[fr[i]] || pal[0];
      const o = i * 4;
      d[o] = c[0]; d[o+1] = c[1]; d[o+2] = c[2]; d[o+3] = 255;
    }
    return img;
  });
}

function playOnCanvas(canvas, flp) {
  canvas.width = flp.w; canvas.height = flp.h;
  const ctx = canvas.getContext('2d');
  const imgs = buildImageDatas(ctx, flp);
  let idx = 0;
  ctx.putImageData(imgs[0], 0, 0);
  if (imgs.length > 1) {
    const id = setInterval(() => {
      idx = (idx + 1) % imgs.length;
      ctx.putImageData(imgs[idx], 0, 0);
    }, Math.max(50, Math.round(1000 / flp.fps)));
    cardTimers.push(id);
  }
}

async function fetchFlp(id) {
  if (flpCache.has(id)) return flpCache.get(id);
  const buf = await (await fetch('/api/posts/' + id + '/file')).arrayBuffer();
  const parsed = parseFlp(buf);
  flpCache.set(id, parsed);
  return parsed;
}

async function giveStar(post, btn) {
  const res = await fetch('/api/posts/' + post.id + '/star', { method: 'POST' });
  const txt = (await res.text()).trim().split('\\t');
  if (txt.length >= 2) {
    post.stars = parseInt(txt[1], 10) || post.stars;
    btn.textContent = '★ ' + post.stars;
    btn.classList.add('pop');
    setTimeout(() => btn.classList.remove('pop'), 180);
  }
}

async function openModal(post) {
  modalPost = post;
  modalFlp = await fetchFlp(post.id);
  const cv = document.getElementById('mCanvas');
  cv.width = modalFlp.w; cv.height = modalFlp.h;
  modalImgs = buildImageDatas(cv.getContext('2d'), modalFlp);
  modalFrame = 0;
  modalPlaying = modalImgs.length > 1;
  document.getElementById('mTitle').textContent = post.title;
  document.getElementById('mAuthor').textContent = 'by ' + post.author + '  •  ' + modalFlp.frames.length + ' frames @ ' + modalFlp.fps + ' FPS';
  document.getElementById('mStarBtn').textContent = '★ ' + post.stars;
  document.getElementById('mFlpLink').href = '/api/posts/' + post.id + '/file';
  drawModalFrame();
  restartModalTimer();
  document.getElementById('modalBg').classList.add('open');
}

function drawModalFrame() {
  if (!modalImgs.length) return;
  const cv = document.getElementById('mCanvas');
  cv.getContext('2d').putImageData(modalImgs[modalFrame], 0, 0);
  document.getElementById('mFrameTxt').textContent = (modalFrame + 1) + ' / ' + modalImgs.length;
  document.getElementById('mPlayBtn').textContent = modalPlaying ? '⏸ Pause' : '▶ Play';
}

function restartModalTimer() {
  if (modalTimer) { clearInterval(modalTimer); modalTimer = null; }
  if (modalPlaying && modalImgs.length > 1) {
    modalTimer = setInterval(() => {
      modalFrame = (modalFrame + 1) % modalImgs.length;
      drawModalFrame();
    }, Math.max(50, Math.round(1000 / modalFlp.fps)));
  }
}

function toggleModalPlay() {
  if (modalImgs.length <= 1) return;
  modalPlaying = !modalPlaying;
  drawModalFrame();
  restartModalTimer();
}

function stepModal(delta) {
  if (!modalImgs.length) return;
  modalPlaying = false;
  restartModalTimer();
  modalFrame = (modalFrame + delta + modalImgs.length) % modalImgs.length;
  drawModalFrame();
}

async function starModal() {
  if (!modalPost) return;
  await giveStar(modalPost, document.getElementById('mStarBtn'));
  renderFiltered();
}

function downloadModalPng() {
  if (!modalFlp || !modalImgs.length) return;
  const c2 = document.createElement('canvas');
  c2.width = modalFlp.w * 2; c2.height = modalFlp.h * 2;
  const ctx2 = c2.getContext('2d');
  ctx2.imageSmoothingEnabled = false;
  ctx2.drawImage(document.getElementById('mCanvas'), 0, 0, c2.width, c2.height);
  const a = document.createElement('a');
  a.download = 'hatena_' + modalPost.id + '_f' + (modalFrame + 1) + '.png';
  a.href = c2.toDataURL('image/png');
  a.click();
}

function closeModal() {
  if (modalTimer) { clearInterval(modalTimer); modalTimer = null; }
  document.getElementById('modalBg').classList.remove('open');
}

function renderFiltered() {
  cardTimers.forEach(clearInterval); cardTimers = [];
  const q = (document.getElementById('searchBox').value || '').trim().toLowerCase();
  const list = q ? allPosts.filter(p => p.title.toLowerCase().includes(q) || p.author.toLowerCase().includes(q)) : allPosts;
  document.getElementById('countInfo').textContent = list.length + (list.length === 1 ? ' Flipnote' : ' Flipnotes') + ' on board';
  const grid = document.getElementById('grid');
  if (!list.length) {
    grid.innerHTML = '<div class="empty">No Flipnotes yet! On your RG DS Plus open <b>RGDS Flipnote → Online → + Upload</b>.</div>';
    return;
  }
  grid.innerHTML = '';
  for (const p of list) {
    const card = document.createElement('div'); card.className = 'card';
    const rings = document.createElement('div'); rings.className = 'card-rings';
    const stage = document.createElement('div'); stage.className = 'stage';
    const cv = document.createElement('canvas');
    const tag = document.createElement('span'); tag.className = 'fps-tag';
    tag.textContent = p.frames > 1 ? (p.frames + 'f · ' + p.fps + 'fps') : 'PAINT';
    stage.append(cv, tag);
    stage.onclick = () => openModal(p);

    const meta = document.createElement('div'); meta.className = 'meta';
    const t = document.createElement('div'); t.className = 'title'; t.textContent = p.title;
    const auth = document.createElement('div'); auth.className = 'author';
    auth.innerHTML = '<span>✎ ' + p.author.replace(/</g,'&lt;') + '</span><span>#' + p.id + '</span>';
    const acts = document.createElement('div'); acts.className = 'actions';
    const sb = document.createElement('button'); sb.className = 'btn star'; sb.textContent = '★ ' + p.stars;
    sb.onclick = () => giveStar(p, sb);
    const dl = document.createElement('a'); dl.className = 'btn blue'; dl.href = '/api/posts/' + p.id + '/file'; dl.textContent = '.flp';
    acts.append(sb, dl);
    meta.append(t, auth, acts);
    card.append(rings, stage, meta);
    grid.appendChild(card);
    fetchFlp(p.id).then(flp => playOnCanvas(cv, flp));
  }
}

async function loadSort(sort) {
  document.getElementById('btnNew').classList.toggle('active', sort === 'new');
  document.getElementById('btnTop').classList.toggle('active', sort === 'top');
  document.getElementById('grid').innerHTML = '<div class="empty">Loading Flipnotes...</div>';
  allPosts = await (await fetch('/api/posts?sort=' + sort + '&limit=60')).json();
  renderFiltered();
}
loadSort('new');
</script>
</body>
</html>"""

ADMIN_HTML = """<!DOCTYPE html>
<html lang="en">
<head>
<meta charset="utf-8"><meta name="viewport" content="width=device-width,initial-scale=1">
<title>RGDS Flipnote Hatena — Admin</title>
<style>
  body { font-family: "Trebuchet MS", system-ui, sans-serif; background:#efeadd; color:#1e1b18; margin:0; }
  header { background:#ff6b00; color:#fff; padding:14px 20px; border-bottom:4px solid #1e1b18; display:flex; justify-content:space-between; align-items:center; }
  .wrap { max-width:960px; margin:20px auto; padding:0 16px; }
  input, button, a { padding:8px 12px; border-radius:8px; border:2px solid #1e1b18; background:#fffdf7; color:#1e1b18; font-weight:700; text-decoration:none; }
  button.del { background:#e8242c; color:#fff; cursor:pointer; }
  table { width:100%; border-collapse:collapse; margin-top:16px; background:#fffdf7; border:3px solid #1e1b18; }
  th, td { border-bottom:2px solid #e0d9c8; padding:9px; text-align:left; font-size:14px; }
  th { background:#fff0d4; }
</style>
</head>
<body>
<header><h2 style="margin:0;text-shadow:2px 2px 0 #1e1b18;">RGDS Flipnote Hatena — Moderation</h2><a href="/">← Back to Gallery</a></header>
<div class="wrap">
  <input id="key" type="password" placeholder="ADMIN_KEY">
  <button onclick="loadAdmin()">Load Posts</button>
  <div id="out"></div>
</div>
<script>
async function loadAdmin() {
  const k = document.getElementById('key').value;
  const r = await fetch('/api/admin/posts', { headers: { 'X-Admin-Key': k }});
  if (!r.ok) { document.getElementById('out').innerHTML = '<p style="color:#c00;font-weight:700;">Invalid admin key</p>'; return; }
  const rows = await r.json();
  let html = '<table><tr><th>ID</th><th>Title</th><th>Author</th><th>Frames</th><th>Stars</th><th>Reports</th><th>Action</th></tr>';
  for (const p of rows) {
    html += `<tr><td>${p.id}</td><td>${p.title.replace(/</g,'&lt;')}</td><td>${p.author.replace(/</g,'&lt;')}</td>` +
      `<td>${p.frames}f</td><td>★ ${p.stars}</td><td style="color:${p.reports>0?'#c00':'#666'}">${p.reports}</td>` +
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
