#!/bin/sh
# Glance installer: run on your own computer (macOS or Linux), not on the Pi.
#
#   curl -fsSL https://raw.githubusercontent.com/hleinone/glance/main/install.sh | sh
#
# Installs the server on a Raspberry Pi over ssh, then flashes the reTerminal
# E1001 over USB with the prebuilt firmware and your Wi-Fi settings. It needs
# only sh, curl, ssh and tar here; nothing is installed on this computer
# (esptool, which writes the firmware, is downloaded into a temporary folder).
# Your answers are kept in ~/.config/glance/, so running it again updates
# both to the latest release and asks only what it doesn't know.
#
# Options (after `sh -s --` when piped):
#   --server-only      only install or update the server
#   --device-only      only flash the device
#   --reconfigure      ask everything again (the server's widgets too)
#   --config FILE      put this config.local.toml on the Pi instead of asking
#                      for the widgets (one you already have, say)
#   --version vX.Y.Z   a given release instead of the latest
#   --port PATH        the device's serial port, if it isn't found
#
# For a developer: GLANCE_RELEASE_DIR=<folder> takes the release's files
# from that folder instead of downloading them, and GLANCE_ESPTOOL=<path>
# uses that esptool.
#
# Everything is inside main(), called on the last line, so a download cut
# short runs nothing.

main() {
  set -eu
  REPO=hleinone/glance
  ESPTOOL_VERSION=v5.7.0
  CONF_DIR=${XDG_CONFIG_HOME:-$HOME/.config}/glance
  CONF=$CONF_DIR/install.conf
  PASSWORD_FILE=$CONF_DIR/wifi-password

  do_server=1 do_device=1 reconfigure="" config_file="" version=${GLANCE_VERSION:-} serial_port=""
  while [ $# -gt 0 ]; do
    case $1 in
      --server-only) do_device="" ;;
      --device-only) do_server="" ;;
      --reconfigure) reconfigure=1 ;;
      --config) [ $# -ge 2 ] || die "--config needs a file, e.g. ~/glance/glance-server/config.local.toml"; config_file=$2; shift ;;
      --version) [ $# -ge 2 ] || die "--version needs a release, e.g. v1.0.0"; version=$2; shift ;;
      --port) [ $# -ge 2 ] || die "--port needs a path, e.g. /dev/ttyUSB0"; serial_port=$2; shift ;;
      -h|--help) usage; return 0 ;;
      *) die "unknown option $1 (see --help)" ;;
    esac
    shift
  done
  [ -n "$do_server$do_device" ] || die "--server-only and --device-only together leave nothing to do"
  if [ -n "$config_file" ]; then
    [ -n "$do_server" ] || die "--config is for the server, and --device-only leaves it out"
    { [ -f "$config_file" ] && [ -r "$config_file" ]; } || die "can't read the config $config_file"
    [ -s "$config_file" ] || die "the config $config_file is empty"
  fi
  [ -r /dev/tty ] || die "needs a terminal to ask its questions"
  for tool in curl tar; do need "$tool"; done
  [ -z "$do_server" ] || need ssh

  PI="" SERVER_URL="" WIFI_SSID=""
  load_conf
  TMP=$(mktemp -d /tmp/glance.XXXXXX)  # short: ssh's control socket goes here
  trap cleanup EXIT
  trap 'exit 130' INT TERM

  if [ -n "${GLANCE_RELEASE_DIR:-}" ]; then
    say "Using the release files in $GLANCE_RELEASE_DIR."
    version=local
  else
    [ -n "$version" ] || version=$(latest_version)
    [ -n "$version" ] || die "couldn't find the latest release of $REPO on GitHub; try again, or give --version"
    say "Glance $version"
  fi

  if [ -n "$do_server" ]; then
    get glance-server.tar.gz
    install_server
  fi
  if [ -n "$do_device" ]; then
    get glance-firmware.bin
    get partitions.csv
    flash_device
  fi
  say ""
  say "Done. Run this again to update to the next release; your answers are in $CONF_DIR."
}

usage() {
  cat <<'USAGE'
Glance installer: installs the server on a Raspberry Pi over ssh and flashes
the reTerminal E1001 over USB.

  curl -fsSL https://raw.githubusercontent.com/hleinone/glance/main/install.sh | sh -s -- [options]

  --server-only      only install or update the server
  --device-only      only flash the device
  --reconfigure      ask everything again (the server's widgets too)
  --config FILE      put this config.local.toml on the Pi instead of asking
                     for the widgets (one you already have, say)
  --version vX.Y.Z   a given release instead of the latest
  --port PATH        the device's serial port, if it isn't found
USAGE
}

say() { printf '%s\n' "$*"; }
die() { printf 'install.sh: %s\n' "$*" >&2; exit 1; }
need() { command -v "$1" >/dev/null 2>&1 || die "needs $1, which isn't installed here"; }

cleanup() {
  [ -n "${tty_state:-}" ] && stty "$tty_state" </dev/tty 2>/dev/null
  if [ -n "${PI:-}" ] && [ -S "$TMP/ssh" ]; then ssh -o ControlPath="$TMP/ssh" -O exit "$PI" 2>/dev/null || true; fi
  rm -rf "$TMP"
}

# ask VAR "question" [default]: the answer, or the default for an empty one.
ask() {
  if [ -n "${3:-}" ]; then printf '%s [%s]: ' "$2" "$3" >/dev/tty; else printf '%s: ' "$2" >/dev/tty; fi
  IFS= read -r answer </dev/tty || die "stopped"
  [ -n "$answer" ] || answer=${3:-}
  eval "$1=\$answer"
}

# ask_secret VAR "question": not shown as it is typed.
ask_secret() {
  printf '%s: ' "$2" >/dev/tty
  tty_state=$(stty -g </dev/tty)
  stty -echo </dev/tty
  IFS= read -r answer </dev/tty || answer=""
  stty "$tty_state" </dev/tty
  tty_state=""
  printf '\n' >/dev/tty
  eval "$1=\$answer"
}

# --- remembered answers ------------------------------------------------------------

load_conf() {
  [ -f "$CONF" ] || return 0
  while IFS= read -r line; do
    case $line in
      pi=*) PI=${line#pi=} ;;
      server_url=*) SERVER_URL=${line#server_url=} ;;
      wifi_ssid=*) WIFI_SSID=${line#wifi_ssid=} ;;
    esac
  done <"$CONF"
}

save_conf() {
  mkdir -p "$CONF_DIR"
  (umask 077 && printf 'pi=%s\nserver_url=%s\nwifi_ssid=%s\n' "$PI" "$SERVER_URL" "$WIFI_SSID" >"$CONF")
}

# --- the release -----------------------------------------------------------------

latest_version() {
  curl -fsSL "https://api.github.com/repos/$REPO/releases/latest" |
    sed -n 's/^ *"tag_name": *"\([^"]*\)".*/\1/p' | head -n 1
}

sha256() {
  if command -v sha256sum >/dev/null 2>&1; then sha256sum "$1"; else shasum -a 256 "$1"; fi | cut -d ' ' -f 1
}

# get FILE: the release's FILE into $TMP, checked against its SHA256SUMS.
get() {
  if [ -n "${GLANCE_RELEASE_DIR:-}" ]; then
    cp "$GLANCE_RELEASE_DIR/$1" "$TMP/$1" || die "no $1 in $GLANCE_RELEASE_DIR"
    return 0
  fi
  base=https://github.com/$REPO/releases/download/$version
  if [ ! -f "$TMP/SHA256SUMS" ]; then
    curl -fsSL --retry 3 -o "$TMP/SHA256SUMS" "$base/SHA256SUMS" || die "couldn't download the release $version (does it exist?)"
  fi
  curl -fL --retry 3 --progress-bar -o "$TMP/$1" "$base/$1" || die "couldn't download $1 of $version"
  want=$(awk -v f="$1" '$2 == f || $2 == "*" f { print $1 }' "$TMP/SHA256SUMS")
  [ -n "$want" ] || die "$1 isn't in the release's SHA256SUMS"
  [ "$(sha256 "$TMP/$1")" = "$want" ] || die "$1 doesn't match its checksum: the download is damaged; try again"
}

# --- the server -----------------------------------------------------------------

# pi_ssh [ssh options] COMMAND: one connection for the whole install, so a
# password is asked once.
pi_ssh() {
  ssh -o ControlMaster=auto -o ControlPath="$TMP/ssh" -o ControlPersist=300 "$@"
}

install_server() {
  say ""
  say "== The server (on the Raspberry Pi) =="
  if [ -z "$PI" ] || [ -n "$reconfigure" ]; then
    say "The Pi needs Raspberry Pi OS (or Debian) with ssh on, and this computer able to log in to it."
    ask PI "Its ssh address, user@host" "${PI:-pi@raspberrypi.local}"
  fi
  say "Connecting to $PI..."
  pi_ssh "$PI" true </dev/tty || die "couldn't log in to $PI with ssh. Check the address and that ssh is on, then try: ssh $PI"

  say "Copying the server..."
  pi_ssh "$PI" 'rm -rf glance-server.new && mkdir glance-server.new && tar -xzf - -C glance-server.new' \
    <"$TMP/glance-server.tar.gz" || die "couldn't copy the server to the Pi"

  if ! missing=$(pi_ssh "$PI" 'bash glance-server.new/deploy/install-on-pi.sh check'); then
    say "One-time setup on the Pi, with sudo (it may ask the Pi user's password):"
    say "$missing" | sed 's/^/  /'
    # shellcheck disable=SC2016  # $USER is the Pi's
    pi_ssh -t "$PI" 'sudo apt-get update -qq && sudo apt-get install -y python3-pil python3-venv && sudo loginctl enable-linger "$USER"' \
      </dev/tty || die "the one-time setup on the Pi failed (see above)"
  fi

  say "Preparing (a minute or two on a Pi 1)..."
  pi_ssh "$PI" 'bash glance-server.new/deploy/install-on-pi.sh prepare' || die "preparing the server failed (see above)"

  if [ -n "$config_file" ]; then
    # In the new copy, where `prepare` has put the running one's: this
    # replaces it, and `activate` tries it before anything running changes.
    say "Using your config $config_file..."
    pi_ssh "$PI" 'umask 077 && cat >glance-server.new/config.local.toml' <"$config_file" ||
      die "couldn't copy $config_file to the Pi"
  else
    setup_args=""
    [ -z "$reconfigure" ] || setup_args=" --reconfigure"
    pi_ssh -t "$PI" "cd glance-server.new && .venv/bin/python -m glance setup$setup_args" </dev/tty ||
      die "the server's setup stopped; nothing was changed on the Pi"
  fi

  say "Starting it (the running server, if any, is kept if the new one fails)..."
  pi_ssh "$PI" 'bash glance-server.new/deploy/install-on-pi.sh activate' ||
    die "the new server didn't start (see above)"

  server_port=$(pi_ssh "$PI" 'cd glance-server && .venv/bin/python -c "from glance.config import load; print(load().port)"') ||
    server_port=8080
  host=$(ssh -G "$PI" 2>/dev/null | awk '$1 == "hostname" { print $2; exit }')
  [ -n "$host" ] || host=${PI#*@}
  case $host in
    *.*|*:*) ;;               # a .local or other full name, or an address
    *) host=$host.local ;;    # the device needs the .local name of a bare one
  esac
  default_url=http://$host:$server_port/glance.g2
  if [ -z "$SERVER_URL" ] || [ -n "$reconfigure" ]; then SERVER_URL=$default_url; fi
  save_conf

  say "Checking it answers at ${SERVER_URL%.g2}.png..."
  if code=$(curl -sS -m 20 -o /dev/null -w '%{http_code}' "${SERVER_URL%.g2}.png") && [ "$code" = 200 ]; then
    say "The server is up: open http://$host:$server_port/ in a browser for its preview."
  else
    say "Couldn't reach it from here (${code:-no answer}). The service is running on the Pi; if this"
    say "computer can't find ${host}, the device may not either. Its log: ssh $PI journalctl --user-unit glance -e"
  fi
}

# --- the device ---------------------------------------------------------------------

fetch_esptool() {
  if [ -n "${GLANCE_ESPTOOL:-}" ]; then ESPTOOL=$GLANCE_ESPTOOL; return 0; fi
  case $(uname -s) in
    Darwin) os=macos ;;
    Linux) os=linux ;;
    *) die "flashing works from macOS or Linux" ;;
  esac
  case $(uname -m) in
    x86_64|amd64) arch='amd64|x86_64|x64' ;;
    arm64|aarch64) arch='arm64|aarch64' ;;
    armv7l|armv6l) arch='armv7|arm32|armhf' ;;
    *) arch=none ;;
  esac
  say "Downloading esptool $ESPTOOL_VERSION..."
  urls=$(curl -fsSL "https://api.github.com/repos/espressif/esptool/releases/tags/$ESPTOOL_VERSION" |
    sed -n 's/.*"browser_download_url": *"\([^"]*\)".*/\1/p') || urls=""
  url=$(printf '%s\n' "$urls" | grep -i "$os" | grep -Ei "$arch" | head -n 1) || url=""
  if [ -z "$url" ] && [ $os = macos ]; then  # a universal build
    url=$(printf '%s\n' "$urls" | grep -i "$os" | grep -Eiv 'arm|aarch|amd64|x86' | head -n 1) || url=""
  fi
  mkdir -p "$TMP/esptool"
  if [ -n "$url" ] && curl -fsSL --retry 3 -o "$TMP/esptool/download" "$url"; then
    case $url in
      *.zip) (cd "$TMP/esptool" && unzip -q download) ;;
      *) tar -xzf "$TMP/esptool/download" -C "$TMP/esptool" ;;
    esac
    ESPTOOL=$(find "$TMP/esptool" -type f -name esptool | head -n 1)
    if [ -n "$ESPTOOL" ]; then chmod +x "$ESPTOOL"; return 0; fi
  fi
  # No build for this machine: esptool from PyPI, in a venv of its own.
  command -v python3 >/dev/null 2>&1 || die "no esptool build for this machine, and no python3 to install one with"
  say "No esptool build for this machine; installing it with Python..."
  # shellcheck disable=SC2015  # either failing is the same failure
  python3 -m venv "$TMP/venv" && "$TMP/venv/bin/python" -m pip install -q "esptool==${ESPTOOL_VERSION#v}" ||
    die "couldn't install esptool"
  ESPTOOL=$TMP/venv/bin/esptool
}

find_port() {
  [ -z "$serial_port" ] || return 0
  while :; do
    ports=""
    for p in /dev/cu.usbserial-* /dev/cu.wchusbserial* /dev/ttyUSB* /dev/ttyACM*; do
      [ -e "$p" ] && ports="$ports $p"
    done
    # shellcheck disable=SC2086  # split on purpose; device paths have no spaces
    set -- $ports
    if [ $# -eq 1 ]; then serial_port=$1; return 0; fi
    if [ $# -gt 1 ]; then
      say "Serial ports:"
      i=0
      for p in "$@"; do i=$((i + 1)); say "  $i. $p"; done
      ask n "Which one is the reTerminal?" 1
      case $n in *[!0-9]*|"") continue ;; esac
      if [ "$n" -ge 1 ] && [ "$n" -le $# ]; then eval "serial_port=\${$n}"; return 0; fi
      continue
    fi
    ask enter "Connect the reTerminal to this computer with a USB-C data cable, then press Enter" ""
  done
}

flash_device() {
  say ""
  say "== The device (reTerminal E1001, over USB) =="
  if [ -z "$SERVER_URL" ]; then
    ask SERVER_URL "The server's image address" "http://raspberrypi.local:8080/glance.g2"
  fi
  case $SERVER_URL in
    http://*/*) ;;
    *) die "the server's address must be like http://raspberrypi.local:8080/glance.g2, not $SERVER_URL" ;;
  esac

  password=""
  if [ -z "$WIFI_SSID" ] || [ -n "$reconfigure" ] || [ ! -f "$PASSWORD_FILE" ]; then
    while :; do
      ask WIFI_SSID "Wi-Fi network for the device (2.4 GHz)" "$WIFI_SSID"
      n=$(printf '%s' "$WIFI_SSID" | wc -c)
      [ "$n" -ge 1 ] && [ "$n" -le 32 ] && break
      say "  A network name is 1 to 32 bytes long."
    done
    while :; do
      ask_secret password "Its password (empty for an open network)"
      n=$(printf '%s' "$password" | wc -c)
      { [ "$n" -eq 0 ] || { [ "$n" -ge 8 ] && [ "$n" -le 63 ]; }; } && break
      say "  A Wi-Fi password is 8 to 63 characters long."
    done
  else
    password=$(cat "$PASSWORD_FILE")
    say "Using the saved Wi-Fi settings for $WIFI_SSID (--reconfigure to change them)."
  fi

  fetch_esptool
  find_port
  if [ ! -w "$serial_port" ] && [ "$(uname -s)" = Linux ]; then
    die "no permission to use $serial_port: run  sudo usermod -aG dialout \$USER , log out and in, and run this again"
  fi

  offset=$(awk -F, '$1 ~ /^glance *$/ { gsub(/[ \t]/, "", $4); print $4 }' "$TMP/partitions.csv")
  [ -n "$offset" ] || die "the release's partitions.csv has no glance partition"
  # The settings the firmware reads at every wake (load_settings() in
  # glance-device/src/main.cpp), ending in a NUL byte.
  (umask 077 && printf 'glance-settings 1\nssid=%s\npassword=%s\nurl=%s\nend\n' \
    "$WIFI_SSID" "$password" "$SERVER_URL" >"$TMP/settings.bin" && printf '\000' >>"$TMP/settings.bin")

  say "Flashing $serial_port (about a minute; the screen stays as it is until the first update)..."
  "$ESPTOOL" --chip esp32s3 --port "$serial_port" --baud 460800 write-flash \
    0x0 "$TMP/glance-firmware.bin" "$offset" "$TMP/settings.bin" ||
    die "flashing failed (see above). Check the cable (some carry only power) and try again"

  mkdir -p "$CONF_DIR"
  (umask 077 && printf '%s' "$password" >"$PASSWORD_FILE")
  save_conf
  say "The device restarts now and shows the screen within a minute."
}

main "$@"
