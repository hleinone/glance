#!/usr/bin/env bash
# Runs on the Raspberry Pi: turns a new copy of the code in ~/glance-server.new
# into the running service, or leaves the running one as it was. Both ways of
# installing use it: deploy/deploy.sh (mise run deploy) and ../install.sh.
#
#   bash ~/glance-server.new/deploy/install-on-pi.sh check     the one-time setup done?
#   bash ~/glance-server.new/deploy/install-on-pi.sh prepare   venv, config, compiled modules
#   bash ~/glance-server.new/deploy/install-on-pi.sh activate  try it, switch, restart, verify
#
# The service always runs from ~/glance-server. `activate` first draws an
# image with the new code and config; only if that works does it stop the
# service, move ~/glance-server aside to ~/glance-server.prev (its cache/
# moves into the new copy) and the new copy into its place, and start the
# service. If the service doesn't stay up, the previous copy goes back and
# is started again (the failed one is kept in ~/glance-server.failed). So a
# failed install leaves the last good version running.
#
# Needs, once, with sudo (install.sh does it; `check` says what's missing):
#   sudo apt install python3-pil python3-venv && sudo loginctl enable-linger $USER
set -euo pipefail

live=$HOME/glance-server
new=$HOME/glance-server.new
prev=$HOME/glance-server.prev
failed=$HOME/glance-server.failed

check() {
  local missing=0
  if ! python3 -c "import PIL, venv, ensurepip" 2>/dev/null; then
    echo "missing: python3-pil python3-venv"
    missing=1
  fi
  if [ "$(loginctl show-user "${USER:-$(id -un)}" -p Linger --value 2>/dev/null)" != yes ]; then
    echo "missing: linger"
    missing=1
  fi
  return $missing
}

prepare() {
  cd "$new"
  if ! python3 -c "import PIL, venv, ensurepip" 2>/dev/null; then
    echo "One-time setup needed on the Pi:  sudo apt install python3-pil python3-venv" >&2
    exit 1
  fi
  # The settings and the key stay from the running copy, unless the new one
  # brought its own (deploy.sh copies the developer's).
  if [ ! -f config.local.toml ] && [ -f "$live/config.local.toml" ]; then
    cp -p "$live/config.local.toml" config.local.toml
  fi
  # The venv only points at Debian's Python and Pillow: reuse the running
  # copy's rather than make one (slow on a Pi 1). A venv is complete once it
  # has pip; a half-made one is made again. Through `python -m pip`, never
  # .venv/bin/pip, whose first line names the running copy's venv.
  if [ ! -x .venv/bin/pip ] && [ -x "$live/.venv/bin/pip" ]; then
    cp -a "$live/.venv" .venv
  fi
  [ -x .venv/bin/pip ] || { rm -rf .venv; python3 -m venv --system-site-packages .venv; }
  .venv/bin/python -m pip install --quiet --disable-pip-version-check -r requirements.txt
  # The service's sandbox makes this folder read-only to it, so it can't save
  # compiled modules itself and would compile them at every start.
  .venv/bin/python -m compileall -q glance
}

service_ok() {
  # Give it time to fall over (a bad config.local.toml, say) before calling it
  # good. "start-pre" is the wait for network time, which can take longer.
  sleep "${GLANCE_SETTLE_SECONDS:-12}"
  systemctl --user --no-pager --lines=5 status glance || true
  local state restarts
  state=$(systemctl --user show glance -p SubState --value)
  restarts=$(systemctl --user show glance -p NRestarts --value)
  if { [ "$state" != running ] && [ "$state" != start-pre ]; } || [ "$restarts" != 0 ]; then
    echo "The service did not stay up (state: $state, restarts: $restarts)." >&2
    return 1
  fi
}

install_unit() {
  mkdir -p ~/.config/systemd/user
  sed "s|@DIR@|$live|g" "$live/deploy/glance.service" > ~/.config/systemd/user/glance.service
  systemctl --user daemon-reload
  systemctl --user enable --quiet glance
}

# Move $1's cache/ into $2 (the service's data: weather, stop codes, the
# battery log). A cache elsewhere ([cache] dir) isn't touched.
move_cache() {
  if [ -d "$1/cache" ]; then
    rm -rf "$2/cache"
    mv "$1/cache" "$2/cache"
  fi
  mkdir -p "$2/cache"  # the service's sandbox binds it writable, so it must exist
}

activate() {
  cd "$new"
  mkdir -p cache
  # Before stopping the running service: can the new code load this config
  # and draw an image with it? (No network, nothing written but its own
  # empty cache/.) If not, stop here: nothing running has changed.
  if ! .venv/bin/python -m glance render --offline -o /dev/null; then
    echo "The new code or config.local.toml does not work (see above); nothing was changed on the Pi." >&2
    exit 1
  fi
  rm -rf "$new/cache"

  systemctl --user stop glance 2>/dev/null || true
  rm -rf "$prev"
  if [ -d "$live" ]; then
    move_cache "$live" "$new"
    mv "$live" "$prev"
  else
    mkdir -p "$new/cache"
  fi
  mv "$new" "$live"
  install_unit
  systemctl --user restart glance
  if [ "$(loginctl show-user "${USER:-$(id -un)}" -p Linger --value)" != yes ]; then
    echo "Note: linger is off, so the service won't start at boot until you log in." >&2
    echo "      Fix once with:  sudo loginctl enable-linger $USER" >&2
  fi
  if service_ok; then
    return 0
  fi
  journalctl --user-unit glance --no-pager -n 20 >&2 || true
  systemctl --user stop glance || true
  if [ ! -d "$prev" ]; then
    echo "There is no earlier version to go back to: the service was stopped." >&2
    exit 1
  fi
  echo "Going back to the previous version; this one is kept in $failed." >&2
  rm -rf "$failed"
  move_cache "$live" "$prev"
  mv "$live" "$failed"
  mv "$prev" "$live"
  install_unit
  systemctl --user restart glance
  if service_ok; then
    echo "The previous version is running again." >&2
  else
    echo "The previous version did not stay up either. Its log:  journalctl --user-unit glance -e" >&2
  fi
  exit 1
}

case ${1:-} in
  check) check ;;
  prepare) prepare ;;
  activate) activate ;;
  *) echo "usage: $0 check|prepare|activate" >&2; exit 2 ;;
esac
