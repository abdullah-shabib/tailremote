#!/bin/bash
# TailRemote for Intel Macs (unofficial fork build) - one-step installer.
#
#   curl -fsSL https://raw.githubusercontent.com/abdullah-shabib/tailremote/kde-support/install-mac-intel.sh | bash
#
# Downloads the latest Intel build from this fork's GitHub releases, checks its
# SHA-256, installs TailRemote.app, adds the `tailremote` command and opens the
# app. Re-run it any time to update. Apple Silicon Macs should use the official
# build from https://tailremote.com instead.
set -euo pipefail

REPO="${TAILREMOTE_REPO:-abdullah-shabib/tailremote}"
TAG="${TAILREMOTE_TAG:-macos-intel-latest}"
ASSET="TailRemote-macos-x86_64.zip"
BASE_URL="https://github.com/${REPO}/releases/download/${TAG}"

bold=$'\e[1m'; green=$'\e[32m'; yellow=$'\e[33m'; red=$'\e[31m'; reset=$'\e[0m'
step() { printf '\n%s==> %s%s\n' "$bold$green" "$*" "$reset"; }
warn() { printf '%s!!  %s%s\n' "$yellow" "$*" "$reset"; }
die()  { printf '%sxx  %s%s\n' "$red" "$*" "$reset" >&2; exit 1; }
have_tty() { { : </dev/tty; } 2>/dev/null; }
ask_yes() {
    local reply
    have_tty || return 1
    read -r -p "$1 [Y/n] " reply </dev/tty || return 1
    [[ -z "$reply" || "$reply" =~ ^[Yy] ]]
}

# --- Preflight ---------------------------------------------------------------
[[ "$(uname -s)" == Darwin ]] || die "This installer is for macOS. On Linux with KDE use install-kde.sh."
[[ $EUID -ne 0 ]] || die "Run this as your normal user, not with sudo."
if [[ "$(sysctl -n hw.optional.arm64 2>/dev/null || echo 0)" == 1 ]]; then
    die "This Mac has Apple Silicon. Install the official TailRemote from https://tailremote.com instead."
fi
os_major=$(sw_vers -productVersion | cut -d. -f1)
(( os_major >= 13 )) || die "TailRemote needs macOS 13 Ventura or newer (this Mac has $(sw_vers -productVersion))."

# --- Download ----------------------------------------------------------------
tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT

step "Downloading TailRemote for Intel Macs"
curl -fL --progress-bar -o "$tmp/$ASSET" "$BASE_URL/$ASSET" ||
    die "Download failed from $BASE_URL/$ASSET"
curl -fsSL -o "$tmp/$ASSET.sha256" "$BASE_URL/$ASSET.sha256" ||
    die "Could not download the checksum file."
expected=$(awk '{print $1}' "$tmp/$ASSET.sha256")
actual=$(shasum -a 256 "$tmp/$ASSET" | awk '{print $1}')
[[ -n "$expected" && "$expected" == "$actual" ]] ||
    die "Checksum mismatch (expected $expected, got $actual). Not installing."
echo "Checksum OK ($actual)"

ditto -x -k "$tmp/$ASSET" "$tmp/unpacked"
new_app="$tmp/unpacked/TailRemote.app"
[[ -d "$new_app" ]] || die "The download doesn't contain TailRemote.app."
archs=$(lipo -archs "$new_app/Contents/MacOS/TailRemote" 2>/dev/null || true)
[[ "$archs" == *x86_64* ]] || die "The download isn't an Intel build."

# --- Install -----------------------------------------------------------------
if [[ -w /Applications ]]; then app_dir=/Applications; else app_dir="$HOME/Applications"; fi
app="$app_dir/TailRemote.app"

step "Installing to $app"
if pgrep -xq TailRemote; then
    osascript -e 'quit app "TailRemote"' >/dev/null 2>&1 || true
    for _ in $(seq 1 20); do pgrep -xq TailRemote || break; sleep 0.5; done
    pkill -x TailRemote 2>/dev/null || true
fi
mkdir -p "$app_dir"
rm -rf "$app"
ditto "$new_app" "$app"
# The build is ad-hoc signed rather than notarized by Apple, so clear the
# download quarantine flag that would make Gatekeeper refuse to open it.
xattr -dr com.apple.quarantine "$app" 2>/dev/null || true
codesign --verify --deep --strict "$app" || die "The installed app failed its signature check."

cli_target="$app/Contents/MacOS/TailRemote"
if [[ -d /usr/local/bin && -w /usr/local/bin ]]; then
    cli_link=/usr/local/bin/tailremote
else
    mkdir -p "$HOME/.local/bin"
    cli_link="$HOME/.local/bin/tailremote"
fi
ln -sf "$cli_target" "$cli_link"
echo "Command-line tool: $cli_link"
[[ ":$PATH:" == *":$(dirname "$cli_link"):"* ]] ||
    warn "$(dirname "$cli_link") isn't on your PATH; add it to use the 'tailremote' command."

# --- Tailscale ---------------------------------------------------------------
step "Checking Tailscale"
if [[ -d /Applications/Tailscale.app ]] || command -v tailscale >/dev/null 2>&1; then
    echo "Tailscale is installed. Make sure it's running and signed in (menu bar icon)."
elif command -v brew >/dev/null 2>&1 && ask_yes "Tailscale isn't installed. Install it with Homebrew now?"; then
    brew install --cask tailscale
    open -a Tailscale || true
    echo "Sign in from the Tailscale menu bar icon."
else
    warn "Tailscale isn't installed. Get it from https://tailscale.com/download/mac and sign in."
fi

# --- Launch ------------------------------------------------------------------
step "Opening TailRemote"
open "$app"
cat <<EOF

${bold}Next steps in the TailRemote window:${reset}
  1. Click Grant for Screen Recording and Accessibility when it asks.
  2. Scan the QR code from your phone or another device on the same Tailscale account.

Health check:  tailremote status
Update later by running this installer again.

${yellow}After an update, macOS may keep showing the permissions as on while they no
longer work. If the screen is black or clicks don't register, remove TailRemote
under System Settings > Privacy & Security > Screen Recording and Accessibility,
then grant it again.${reset}
EOF
