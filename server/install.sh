#!/usr/bin/env bash
# Installs the UC2 Native lobby server as a systemd service on a Linux server.
#
#   sudo ./install.sh                 install (or update) and start, port 39200
#   sudo ./install.sh --port 40000    use another port
#   sudo ./install.sh --motd "Hi!"    message shown to players when they connect
#   sudo ./install.sh --no-firewall   do not touch ufw / firewalld
#   sudo ./install.sh --uninstall     stop and remove it
#
# It needs Python 3.10+ and systemd. The service runs as an unprivileged,
# sandboxed dynamic user and keeps no data on disk.
set -euo pipefail

PORT=39200
MOTD="Welcome to a UC2 Native server."
FIREWALL=1
UNINSTALL=0
PREFIX=/opt/uc2-lobby
UNIT=/etc/systemd/system/uc2-lobby.service

while [[ $# -gt 0 ]]; do
  case "$1" in
    --port) PORT="$2"; shift 2 ;;
    --motd) MOTD="$2"; shift 2 ;;
    --no-firewall) FIREWALL=0; shift ;;
    --uninstall) UNINSTALL=1; shift ;;
    -h|--help) sed -n '2,12p' "$0"; exit 0 ;;
    *) echo "unknown option: $1 (see --help)" >&2; exit 2 ;;
  esac
done

if [[ $EUID -ne 0 ]]; then
  echo "error: run this as root (sudo $0 $*)" >&2
  exit 1
fi
if ! [[ "$PORT" =~ ^[0-9]+$ ]] || (( PORT < 1 || PORT > 65535 )); then
  echo "error: --port must be 1-65535" >&2
  exit 2
fi

open_firewall() {  # $1 = allow|deny
  [[ $FIREWALL -eq 1 ]] || return 0
  if command -v ufw >/dev/null && ufw status 2>/dev/null | grep -q "Status: active"; then
    if [[ $1 == allow ]]; then ufw allow "$PORT/tcp" >/dev/null; ufw allow "$PORT/udp" >/dev/null
    else ufw delete allow "$PORT/tcp" >/dev/null 2>&1 || true; ufw delete allow "$PORT/udp" >/dev/null 2>&1 || true; fi
    echo "ufw: $1 $PORT/tcp and $PORT/udp"
  elif command -v firewall-cmd >/dev/null && firewall-cmd --state >/dev/null 2>&1; then
    local verb=--add-port; [[ $1 == deny ]] && verb=--remove-port
    firewall-cmd --permanent "$verb=$PORT/tcp" >/dev/null && firewall-cmd --permanent "$verb=$PORT/udp" >/dev/null
    firewall-cmd --reload >/dev/null
    echo "firewalld: $1 $PORT/tcp and $PORT/udp"
  fi
}

if [[ $UNINSTALL -eq 1 ]]; then
  if [[ -f $UNIT ]]; then
    PORT="$(sed -n 's/^Environment=UC2_LOBBY_PORT=//p' "$UNIT")"
    systemctl disable --now uc2-lobby.service || true
    rm -f "$UNIT"
    systemctl daemon-reload
    [[ -n "$PORT" ]] && open_firewall deny
  fi
  rm -rf "$PREFIX"
  echo "UC2 lobby server removed."
  exit 0
fi

command -v systemctl >/dev/null || { echo "error: systemd is required" >&2; exit 1; }
PY="$(command -v python3 || true)"
[[ -n "$PY" ]] || { echo "error: python3 is not installed" >&2; exit 1; }
"$PY" -c 'import sys; sys.exit(0 if sys.version_info >= (3, 10) else 1)' \
  || { echo "error: Python 3.10 or newer is required ($("$PY" --version))" >&2; exit 1; }

here="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
install -d -m 0755 "$PREFIX"
install -m 0644 "$here/uc2_lobby_server.py" "$PREFIX/uc2_lobby_server.py"

# systemd quoting for the MOTD: escape backslashes, double quotes and %.
motd_q="$(printf '%s' "$MOTD" | sed -e 's/\\/\\\\/g' -e 's/"/\\"/g' -e 's/%/%%/g')"
cat >"$UNIT" <<EOF
[Unit]
Description=UC2 Native lobby and relay server
After=network-online.target
Wants=network-online.target

[Service]
Environment=UC2_LOBBY_PORT=$PORT
Environment="UC2_LOBBY_MOTD=$motd_q"
ExecStart=$PY $PREFIX/uc2_lobby_server.py
Restart=on-failure
RestartSec=3

# Sandbox: no root, no writable files, no new privileges.
DynamicUser=yes
NoNewPrivileges=yes
ProtectSystem=strict
ProtectHome=yes
PrivateTmp=yes
PrivateDevices=yes
ProtectKernelTunables=yes
ProtectKernelModules=yes
ProtectControlGroups=yes
RestrictAddressFamilies=AF_INET AF_INET6 AF_UNIX
RestrictNamespaces=yes
LockPersonality=yes
MemoryDenyWriteExecute=yes
SystemCallArchitectures=native
CapabilityBoundingSet=
LimitNOFILE=4096

[Install]
WantedBy=multi-user.target
EOF

systemctl daemon-reload
systemctl enable uc2-lobby.service >/dev/null
systemctl restart uc2-lobby.service
open_firewall allow

sleep 1
if systemctl is-active --quiet uc2-lobby.service; then
  echo
  echo "UC2 lobby server is running on port $PORT (TCP and UDP)."
  ip="$(hostname -I 2>/dev/null | awk '{print $1}')"
  echo "Players enter this in the launcher's Online tab:  ${ip:-<your server address>}:$PORT"
  echo "If the server is behind a router, forward port $PORT TCP and UDP to it."
  echo "Logs:  journalctl -u uc2-lobby -f"
else
  echo "error: the service did not start; see: journalctl -u uc2-lobby -n 50" >&2
  exit 1
fi
