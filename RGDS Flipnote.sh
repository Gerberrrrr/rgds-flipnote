#!/bin/sh
export XDG_CACHE_HOME=/tmp
APP_DIR="/data/store/apps/rgds-flipnote"
BIN="/tmp/rgds-flipnote-bin"

cp -f "$APP_DIR/rgds-flipnote" "$BIN.new" && chmod +x "$BIN.new" && mv -f "$BIN.new" "$BIN"
cd "$APP_DIR" || exit 1
exec "$BIN" > /tmp/rgds-flipnote.log 2>&1
