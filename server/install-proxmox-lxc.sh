#!/usr/bin/env bash
# Native Debian/Ubuntu Proxmox LXC installer for RGDS Hatena (systemd, no Docker required)
set -euo pipefail

APP_DIR="/opt/rgds-hatena"
DATA_DIR="/var/lib/rgds-hatena"
PORT="${PORT:-8088}"
ADMIN_KEY="${ADMIN_KEY:-$(openssl rand -hex 16)}"

apt-get update -y
apt-get install -y python3 python3-venv python3-pip

mkdir -p "$APP_DIR" "$DATA_DIR"
cp "$(dirname "$0")/app.py" "$APP_DIR/app.py"
cp "$(dirname "$0")/requirements.txt" "$APP_DIR/requirements.txt"

python3 -m venv "$APP_DIR/venv"
"$APP_DIR/venv/bin/pip" install --no-cache-dir -r "$APP_DIR/requirements.txt"

cat > /etc/systemd/system/rgds-hatena.service <<EOF
[Unit]
Description=RGDS Hatena Flipnote Sharing Server
After=network.target

[Service]
Type=simple
WorkingDirectory=$APP_DIR
Environment=HATENA_DATA_DIR=$DATA_DIR
Environment=ADMIN_KEY=$ADMIN_KEY
ExecStart=$APP_DIR/venv/bin/uvicorn app:app --host 0.0.0.0 --port $PORT
Restart=always
RestartSec=3

[Install]
WantedBy=multi-user.target
EOF

systemctl daemon-reload
systemctl enable --now rgds-hatena

echo "=================================================="
echo "RGDS Hatena running on http://$(hostname -I | awk '{print $1}'):$PORT"
echo "Web Gallery : http://$(hostname -I | awk '{print $1}'):$PORT/"
echo "Admin Panel : http://$(hostname -I | awk '{print $1}'):$PORT/admin"
echo "ADMIN_KEY   : $ADMIN_KEY"
echo "=================================================="
