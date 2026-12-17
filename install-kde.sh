#!/usr/bin/env bash
# TailRemote (KDE fork) one-step installer for Arch-based distros
# (CachyOS, EndeavourOS, Arch, ...) running KDE Plasma on Wayland.
#
#   curl -fsSL https://raw.githubusercontent.com/abdullah-shabib/tailremote/kde-support/install-kde.sh | bash
#
# Re-run it any time to update. It builds the package from source with makepkg,
# installs it with pacman, sets up Tailscale, asks KDE for screen-sharing
# permission once, and starts TailRemote at every login.
set -euo pipefail

REPO_URL="${TAILREMOTE_REPO:-https://github.com/abdullah-shabib/tailremote.git}"
BRANCH="${TAILREMOTE_BRANCH:-kde-support}"
SRC_DIR="${TAILREMOTE_SRC:-${XDG_CACHE_HOME:-$HOME/.cache}/tailremote-kde/src}"

bold=$'\e[1m'; green=$'\e[32m'; yellow=$'\e[33m'; red=$'\e[31m'; reset=$'\e[0m'
step() { printf '\n%s==> %s%s\n' "$bold$green" "$*" "$reset"; }
warn() { printf '%s!!  %s%s\n' "$yellow" "$*" "$reset"; }
die()  { printf '%sxx  %s%s\n' "$red" "$*" "$reset" >&2; exit 1; }

# Ask a yes/no question on the terminal even when this script is piped from curl.
have_tty() { { : </dev/tty; } 2>/dev/null; }

ask_yes() {
    local reply
    have_tty || return 0
    read -r -p "$1 [Y/n] " reply </dev/tty || return 0
    [[ -z "$reply" || "$reply" =~ ^[Yy] ]]
}

# --- Preflight ---------------------------------------------------------------
[[ $EUID -ne 0 ]] || die "Run this as your normal user, not root (it uses sudo when needed)."
command -v pacman >/dev/null || die "This installer needs an Arch-based distro (pacman not found)."
[[ "$(uname -m)" == x86_64 || "$(uname -m)" == aarch64 ]] || die "Unsupported CPU architecture: $(uname -m)"
[[ "${XDG_SESSION_TYPE:-}" == wayland ]] ||
    warn "You don't seem to be in a Wayland session (XDG_SESSION_TYPE=${XDG_SESSION_TYPE:-unset}). TailRemote needs Wayland."
[[ "${XDG_CURRENT_DESKTOP:-}" == *KDE* ]] ||
    warn "This build targets KDE Plasma (XDG_CURRENT_DESKTOP=${XDG_CURRENT_DESKTOP:-unset}); other desktops may not work."

step "Asking for your password once (for pacman and Tailscale)"
sudo -v

# --- Dependencies ------------------------------------------------------------
step "Installing build tools and runtime dependencies"
deps=(git base-devel cmake ninja pkgconf wayland-protocols python nodejs
      wayland libpipewire systemd-libs curl openssl wl-clipboard
      pipewire xdg-desktop-portal xdg-desktop-portal-kde tailscale)
if ! sudo pacman -S --needed --noconfirm "${deps[@]}"; then
    die "pacman could not install the dependencies. Update your system with 'sudo pacman -Syu' and run this again."
fi

# --- Source ------------------------------------------------------------------
step "Fetching TailRemote ($BRANCH) into $SRC_DIR"
if [[ -d "$SRC_DIR/.git" ]]; then
    git -C "$SRC_DIR" fetch --depth 1 origin "$BRANCH"
    git -C "$SRC_DIR" reset --hard FETCH_HEAD
    git -C "$SRC_DIR" clean -fdx -q
else
    mkdir -p "$(dirname "$SRC_DIR")"
    git clone --depth 1 --branch "$BRANCH" "$REPO_URL" "$SRC_DIR"
fi

# --- Build + install ---------------------------------------------------------
first_install=1
pacman -Q tailremote >/dev/null 2>&1 && first_install=0

step "Building and installing the package (this takes a minute or two)"
(
    cd "$SRC_DIR/linux/packaging/arch"
    makepkg --syncdeps --install --force --cleanbuild --noconfirm
)

# --- Tailscale ---------------------------------------------------------------
step "Setting up Tailscale"
sudo systemctl enable --now tailscaled.service
# Wait for the daemon to answer, then log in if this machine isn't on a tailnet yet.
for _ in $(seq 1 20); do tailscale status --json >/dev/null 2>&1 && break; sleep 0.5; done
# (Captured into a variable first: 'cmd | grep -q' can fail under pipefail.)
ts_json=$(tailscale status --json 2>/dev/null || true)
if [[ "$ts_json" != *'"BackendState": "Running"'* ]]; then
    echo "Log in to Tailscale: open the link below in a browser and sign in."
    sudo tailscale up
fi
# Lets TailRemote publish its HTTPS address on your tailnet without sudo.
sudo tailscale set --operator="$USER"

# TailRemote's address is https://<this-pc>.<tailnet>.ts.net:7443, which only
# works once the tailnet has HTTPS certificates turned on (off on some accounts).
has_https() {
    tailscale status --json 2>/dev/null |
        python3 -c 'import json,sys; sys.exit(0 if json.load(sys.stdin).get("CertDomains") else 1)' 2>/dev/null
}
if has_https; then
    echo "Tailscale HTTPS is on."
else
    warn "HTTPS is turned off for your Tailscale network, and TailRemote's address needs it."
    echo "  1. Open https://login.tailscale.com/admin/dns in a browser."
    echo "  2. Make sure MagicDNS is enabled, then click 'Enable HTTPS' under HTTPS Certificates."
    if have_tty; then
        while ! has_https; do
            read -r -p "Press Enter once it's on (or type 'skip' to do it later): " reply </dev/tty || break
            [[ "$reply" == skip ]] && break
            # The change reaches this PC within a few seconds.
            for _ in $(seq 1 20); do has_https && break; sleep 0.5; done
            has_https || warn "Tailscale doesn't report HTTPS yet. Check the setting, then press Enter to try again."
        done
        has_https && echo "Tailscale HTTPS is on."
    fi
fi

# --- Screen-sharing permission ----------------------------------------------
step "Screen sharing and remote control permission"
tr_status=$(tailremote status 2>/dev/null || true)
if [[ "$tr_status" == *approval=needed* ]]; then
    echo "A KDE dialog will pop up. Choose your screen(s), allow remote control,"
    echo "and tick 'Allow restoring on future sessions' so it never asks again."
fi
tailremote portal-setup || warn "Permission was not granted. Run 'tailremote portal-setup' later to try again."

# --- Service -----------------------------------------------------------------
step "Starting TailRemote now and at every login"
systemctl --user daemon-reload
systemctl --user enable tailremote-host.service >/dev/null 2>&1
systemctl --user restart tailremote-host.service
sleep 2
systemctl --user is-active --quiet tailremote-host.service ||
    warn "The service did not start. See: journalctl --user -u tailremote-host.service -n 50"

# A running Plasma shell keeps an icon list from before the install, so the
# taskbar shows a blank icon for TailRemote until the shell restarts.
if [[ $first_install -eq 1 ]] && systemctl --user is-active --quiet plasma-plasmashell.service; then
    if ask_yes "Restart the Plasma panel so TailRemote's taskbar icon shows (windows stay open)?"; then
        systemctl --user restart plasma-plasmashell.service || true
    fi
fi

# --- Done --------------------------------------------------------------------
step "Done"
for _ in $(seq 1 15); do
    tr_status=$(tailremote status 2>/dev/null || true)
    grep -q '^URL: *https://' <<<"$tr_status" && break
    sleep 1
done
grep -E '^(TailRemote |Status:|URL:|Capture:)' <<<"$tr_status" || true
if ! grep -q '^URL: *https://' <<<"$tr_status"; then
    warn "No Tailscale HTTPS address yet. Turn on 'HTTPS Certificates' at"
    warn "https://login.tailscale.com/admin/dns, then run: systemctl --user restart tailremote-host.service"
fi
cat <<EOF

${bold}Connect from your phone, tablet or another computer:${reset}
  1. Install Tailscale on it and sign in to the same account.
  2. Scan the QR code in the TailRemote window, or open the address it shows.

Open the TailRemote window any time with:  tailremote
Health check:                              tailremote status
Update later by running this installer again.
EOF
if [[ -n "${WAYLAND_DISPLAY:-}" ]]; then
    setsid -f tailremote panel >/dev/null 2>&1 </dev/null || true
fi
