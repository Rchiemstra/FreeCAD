#!/bin/sh
# Shared apt-get update for the CI images.
#
# archive.ubuntu.com and security.ubuntu.com accept a TCP connection from the
# CI agent and then send no bytes. Pipeline 1293 sat in apt-get update for the
# whole Helgrind step with empty package lists. nl.archive.ubuntu.com serves
# noble and noble-security. The read timeout makes a dead mirror fail instead
# of holding the only agent.
apt_update() {
  if [ "$(id -u)" != 0 ]; then
    echo "FATAL: apt-get update needs root" >&2
    return 1
  fi
  cat > /etc/apt/apt.conf.d/99-freecad-ci-timeout << 'EOF'
Acquire::http::Timeout "20";
Acquire::https::Timeout "20";
Acquire::Retries "1";
EOF
  if ! timeout 12 python3 -c '
import socket
s = socket.create_connection(("archive.ubuntu.com", 80), 8)
try:
    s.settimeout(8)
    s.sendall(b"GET /ubuntu/dists/noble/InRelease HTTP/1.0\r\nHost: archive.ubuntu.com\r\nConnection: close\r\n\r\n")
    data = s.recv(80)
finally:
    s.close()
raise SystemExit(0 if data.startswith(b"HTTP/1.") and b" 200 " in data else 1)
'; then
    echo "apt-update: archive.ubuntu.com sent no package index; using nl.archive.ubuntu.com" >&2
    for sources in /etc/apt/sources.list.d/ubuntu.sources /etc/apt/sources.list; do
      if [ -f "$sources" ]; then
        sed -i \
          -e 's#http://archive.ubuntu.com/ubuntu/#http://nl.archive.ubuntu.com/ubuntu/#g' \
          -e 's#http://security.ubuntu.com/ubuntu/#http://nl.archive.ubuntu.com/ubuntu/#g' \
          "$sources"
      fi
    done
    rm -f /var/lib/apt/lists/partial/*
  fi
  # One failing list, such as the KDE neon source in the CI image, makes
  # apt-get update exit non-zero although the other lists were refreshed. Go on
  # to the install: it still fails when a package that the step needs is missing.
  apt-get update -qq ||
    echo "apt-update: apt-get update reported errors; trying the install anyway" >&2
}
