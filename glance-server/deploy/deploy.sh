#!/usr/bin/env bash
# Deploy glance-server to the Raspberry Pi and (re)start it: the developer's
# way, from a clone (normally via `mise run deploy`, which runs the tests
# first). ../install.sh is the way without a clone.
#
#   deploy/deploy.sh pi@raspberrypi.local
#
# Copies the code (not .venv or cache), plus config.local.toml with the
# Digitransit key, into ~/glance-server.new on the Pi; then
# deploy/install-on-pi.sh there makes it the running service, or leaves the
# running one as it was if the new one doesn't work. No sudo needed, after
# this one-time setup on the Pi:
#
#   sudo apt install python3-pil python3-venv rsync && sudo loginctl enable-linger $USER
#
# Extra ssh options can be passed in GLANCE_SSH.
set -euo pipefail

target=${1:?usage: deploy/deploy.sh user@host}
ssh_cmd="ssh -4 ${GLANCE_SSH:-}"
cd "$(dirname "$0")/.."

$ssh_cmd "$target" 'rm -rf glance-server.new'
rsync -az --delete -e "$ssh_cmd" \
  --exclude .venv --exclude cache --exclude __pycache__ \
  --exclude /glance.png --exclude config.local.toml --exclude mise.local.toml \
  ./ "$target:glance-server.new/"
if [ -f config.local.toml ]; then
  # Holds the key: readable by the owner only. (macOS's rsync has no --chmod.)
  $ssh_cmd "$target" 'umask 077 && cat > glance-server.new/config.local.toml && chmod 600 glance-server.new/config.local.toml' < config.local.toml
fi
$ssh_cmd "$target" 'bash glance-server.new/deploy/install-on-pi.sh prepare && bash glance-server.new/deploy/install-on-pi.sh activate'
