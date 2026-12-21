# RGDS Hatena Server (Proxmox / Docker / LXC)

Self-hosted Flipnote sharing backend for **RGDS Flipnote** (`v1.2.0+`).

- Stores validated `.flp` files on disk (`data/flp/`) + SQLite metadata (`data/hatena.db`)
- Built-in **Web Gallery** (`http://<server>:8088/`) with live HTML5 Canvas playback of `.flp` animations
- Built-in **Admin Moderation Panel** (`http://<server>:8088/admin`) protected by `ADMIN_KEY`
- Strict binary `FLPN` header/RLE validation (`max 256 KB`), upload rate limiting (`12/hour`), and Hatena stars (`up to 10 ★ per user per Flipnote`)

---

## Option 1: Docker Compose (Recommended on Proxmox VM / Docker LXC)

```bash
cd server
ADMIN_KEY="my-secret-key" docker compose up -d --build
```

Open `http://<SERVER_IP>:8088/` in your browser to see the live Web Gallery, or `/admin` for moderation.

## Option 2: Bare Debian/Ubuntu Proxmox LXC (No Docker)

Create a tiny Debian 12 LXC in Proxmox (`1 vCPU`, `256 MB RAM`, `4 GB disk`), copy this `server/` directory into it, and run:

```bash
chmod +x install-proxmox-lxc.sh
./install-proxmox-lxc.sh
```

The script installs a Python venv, starts `rgds-hatena.service` via `systemd`, and prints your generated `ADMIN_KEY`.

## Exposing Publicly (Optional — Cloudflare Tunnel)

To share with RG DS Plus users outside your LAN without opening router ports:
1. Run `cloudflared` in the same LXC/Compose stack pointing your domain (e.g. `https://hatena.example.com`) to `http://127.0.0.1:8088`.
2. On the RG DS Plus, open **RGDS Flipnote → Online → Setup** (or edit `/data/store/apps/rgds-flipnote/hatena.conf`) and set `server=https://hatena.example.com`.
