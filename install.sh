#!/usr/bin/env bash
# Install Seaside on Arch Linux or CachyOS from the signed [seaside] pacman repository:
#   curl -L zelmari.github.io/seaside/i | bash
# (the same file as https://raw.githubusercontent.com/Zelmari/seaside/main/install.sh)
# It trusts the Seaside signing key, adds the [seaside] repository to pacman, then
# installs Seaside with a full system upgrade. Later updates arrive with `pacman -Syu`.
# Running it again is safe.
set -euo pipefail

key_fingerprint="B90D41005E2135818C77D98AE587B0926ADC2DA8"
key_url="https://raw.githubusercontent.com/Zelmari/seaside/main/packaging/repo/seaside-repo.asc"
repo_url="https://github.com/Zelmari/seaside/releases/download/repo"
pacman_conf=/etc/pacman.conf

say() { printf '\033[1m==> %s\033[0m\n' "$*"; }
fail() { printf 'seaside install: %s\n' "$*" >&2; exit 1; }

[[ -x /usr/bin/pacman && -f $pacman_conf ]] || fail "this installer needs Arch Linux or an Arch-based system such as CachyOS"
[[ $(uname -m) == x86_64 ]] || fail "Seaside packages are built for x86-64 only"
if [[ $EUID == 0 ]]; then sudo() { "$@"; }; else command -v sudo >/dev/null || fail "sudo is required"; fi
# When piped into bash, stdin is the script, so prompts read from the terminal instead.
# Without a terminal (CI, containers), pacman runs unattended.
if { : < /dev/tty; } 2>/dev/null; then prompt_input=/dev/tty; confirm=(); else prompt_input=/dev/null; confirm=(--noconfirm); fi

say "Trusting the Seaside signing key ${key_fingerprint: -16}"
key_file=$(mktemp)
trap 'rm -f -- "$key_file"' EXIT
curl -fsSL "$key_url" -o "$key_file"
downloaded=$(gpg --batch --with-colons --import-options show-only --import "$key_file" 2>/dev/null |
    awk -F: '/^fpr/{print $10; exit}')
[[ $downloaded == "$key_fingerprint" ]] || fail "the downloaded key does not match fingerprint $key_fingerprint"
trust_key() {
    sudo pacman-key --add "$key_file" >/dev/null 2>&1 &&
        sudo pacman-key --lsign-key "$key_fingerprint" >/dev/null 2>&1
}
if ! trust_key; then
    # Fresh images (containers, bootstrap tarballs) ship without an initialized keyring.
    sudo pacman-key --init >/dev/null 2>&1
    sudo pacman-key --populate >/dev/null 2>&1
    trust_key || { sudo pacman-key --lsign-key "$key_fingerprint"; fail "pacman could not trust the Seaside signing key"; }
fi

if grep -q '^\[seaside\]' "$pacman_conf"; then
    say "The [seaside] repository is already in $pacman_conf"
else
    say "Adding the [seaside] repository to $pacman_conf"
    printf '\n[seaside]\nSigLevel = Required DatabaseRequired\nServer = %s\n' "$repo_url" |
        sudo tee -a "$pacman_conf" >/dev/null
fi

say "Installing Seaside (this also upgrades the system, as pacman requires)"
sudo pacman -Syu --needed "${confirm[@]}" seaside < "$prompt_input"

# The user's service manager started at login, before PipeWire's user units were
# installed, so it would not start them until the next login. Start them now, or
# Seaside's screen sharing, screenshots portal and audio stay unavailable.
services_ready=false
if [[ $EUID != 0 ]] && systemctl --user daemon-reload 2>/dev/null; then
    systemctl --user start pipewire.socket pipewire-pulse.socket 2>/dev/null && services_ready=true
fi

say "Seaside $(pacman -Q seaside | cut -d' ' -f2) is installed"
if ! $services_ready; then
    printf 'Log out and back in (or reboot) before the first start, so audio and screen sharing work.\n'
fi
printf 'Start it from a text console (TTY) with: seaside\n'
printf 'Future updates arrive with: sudo pacman -Syu\n'
