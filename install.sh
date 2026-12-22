#!/usr/bin/env bash
# Install or update Seaside. Type this on a text console (TTY) as your normal user:
#   curl -L zelmari.github.io/seaside/i | bash
# (the same file as https://raw.githubusercontent.com/Zelmari/seaside/main/install.sh)
#
# Arch Linux and CachyOS: trusts the Seaside signing key, adds the signed [seaside]
#   pacman repository, and installs Seaside. Later updates arrive with `pacman -Syu`.
# Ubuntu 26.04 LTS and Fedora 45: downloads the latest release's packages, checks
#   them against its SHA256SUMS, and installs them with apt or dnf. Run the same
#   command again to update.
# Running it again is always safe.
set -euo pipefail

github_repo="Zelmari/seaside"
key_fingerprint="B90D41005E2135818C77D98AE587B0926ADC2DA8"
key_url="https://raw.githubusercontent.com/$github_repo/main/packaging/repo/seaside-repo.asc"
repo_url="https://github.com/$github_repo/releases/download/repo"
pacman_conf=/etc/pacman.conf

say() { printf '\033[1m==> %s\033[0m\n' "$*"; }
fail() { printf 'seaside install: %s\n' "$*" >&2; exit 1; }

# fetch URL [FILE]: download with curl, or wget where curl is missing.
fetch() {
    if command -v curl >/dev/null; then
        if [[ $# == 2 ]]; then curl -fsSL "$1" -o "$2"; else curl -fsSL "$1"; fi
    elif command -v wget >/dev/null; then
        if [[ $# == 2 ]]; then wget -qO "$2" "$1"; else wget -qO- "$1"; fi
    else
        fail "curl or wget is required"
    fi
}

install_arch() {
    say "Trusting the Seaside signing key ${key_fingerprint: -16}"
    fetch "$key_url" "$work/seaside-repo.asc"
    local downloaded
    downloaded=$(gpg --batch --with-colons --import-options show-only --import "$work/seaside-repo.asc" 2>/dev/null |
        awk -F: '/^fpr/{print $10; exit}')
    [[ $downloaded == "$key_fingerprint" ]] || fail "the downloaded key does not match fingerprint $key_fingerprint"
    trust_key() {
        sudo pacman-key --add "$work/seaside-repo.asc" >/dev/null 2>&1 &&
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
    local confirm=()
    $interactive || confirm=(--noconfirm)
    sudo pacman -Syu --needed "${confirm[@]}" seaside < "$prompt_input"
    installed_version=$(pacman -Q seaside | cut -d' ' -f2)
    update_hint="sudo pacman -Syu"
}

# download_release PATTERN...: download the latest release's files whose names match
# the extended regular expressions, plus SHA256SUMS, and verify every one of them.
download_release() {
    say "Finding the latest Seaside release"
    local urls name pattern
    urls=$(fetch "https://api.github.com/repos/$github_repo/releases/latest" |
        grep -o '"browser_download_url": *"[^"]*"' | sed 's/.*"\(https[^"]*\)"$/\1/')
    [[ -n $urls ]] || fail "could not read the latest release from GitHub"
    url_for() { awk -v n="$1" '{ f = $0; sub(/.*\//, "", f) } f == n { print; exit }' <<< "$urls"; }
    fetch "$(url_for SHA256SUMS)" "$work/SHA256SUMS"
    for pattern in "$@"; do
        name=$(sed 's|.*/||' <<< "$urls" | grep -E "^$pattern\$" | head -n 1)
        [[ -n $name ]] || fail "the latest release has no file matching $pattern"
        awk -v n="$name" '$2 == n { found = 1 } END { exit !found }' "$work/SHA256SUMS" ||
            fail "$name is missing from SHA256SUMS"
        say "Downloading $name"
        fetch "$(url_for "$name")" "$work/$name"
    done
    (cd "$work" && sha256sum --check --strict --ignore-missing --quiet SHA256SUMS) ||
        fail "a downloaded file does not match SHA256SUMS"
    say "Checked the downloads against SHA256SUMS"
}

install_ubuntu() {
    # The second name in each pattern is the one releases up to 2.1.0 used.
    download_release '(seaside-.*-ubuntu26\.04-x86_64|seaside_.*ubuntu26\.04_amd64)\.deb' \
        '(grim-.*-ubuntu26\.04-x86_64|grim_.*_amd64)\.deb' \
        '(xdg-desktop-portal-wlr-.*-ubuntu26\.04-x86_64|xdg-desktop-portal-wlr_.*_amd64)\.deb'
    say "Installing Seaside and its runtime backports with apt"
    local confirm=()
    $interactive || confirm=(-y)
    # apt runs as the _apt user, which must be able to read the downloads.
    chmod 755 "$work"; chmod 644 "$work"/*.deb
    sudo apt-get install "${confirm[@]}" "$work"/*.deb < "$prompt_input"
    installed_version=$(dpkg-query -W -f '${Version}' seaside)
    update_hint="run this installer again"
}

install_fedora() {
    # The second name in the pattern is the one releases up to 2.1.0 used.
    download_release 'seaside-.*(-fedora45-x86_64|\.fc45\.x86_64)\.rpm'
    say "Installing Seaside with dnf"
    local confirm=()
    $interactive || confirm=(-y)
    sudo dnf install "${confirm[@]}" "$work"/*.rpm < "$prompt_input"
    installed_version=$(rpm -q --qf '%{VERSION}-%{RELEASE}' seaside)
    update_hint="run this installer again"
    start_hint="kmscon-launch-gui seaside (on Fedora's KMS console), or seaside"
}

main() {
    [[ $(uname -m) == x86_64 ]] || fail "Seaside packages are built for x86-64 only"
    local id="" version=""
    if [[ -r /etc/os-release ]]; then
        id=$(. /etc/os-release && printf '%s' "${ID:-}")
        version=$(. /etc/os-release && printf '%s' "${VERSION_ID:-}")
    fi
    local distro
    if [[ -x /usr/bin/pacman && -f $pacman_conf ]]; then
        distro=arch
    elif [[ $id == ubuntu && $version == 26.04 ]]; then
        distro=ubuntu
    elif [[ $id == fedora && $version == 45 ]]; then
        distro=fedora
    else
        fail "Seaside packages are for Arch Linux, CachyOS, Ubuntu 26.04 LTS and Fedora 45; this system is ${id:-unknown} ${version}. See https://github.com/$github_repo#build-from-source"
    fi

    if [[ $EUID == 0 ]]; then sudo() { "$@"; }; else command -v sudo >/dev/null || fail "sudo is required"; fi
    # When piped into bash, stdin is the script, so questions are read from the terminal.
    # Without a terminal (CI, containers), the package manager runs unattended.
    if { : < /dev/tty; } 2>/dev/null; then interactive=true; prompt_input=/dev/tty; else interactive=false; prompt_input=/dev/null; fi

    work=$(mktemp -d)
    trap 'rm -rf -- "$work"' EXIT
    start_hint="seaside"
    "install_$distro"

    # The user's service manager started at login, before PipeWire's user units were
    # installed, so it would not start them until the next login. Start them now, or
    # Seaside's screen sharing, screenshot portal and audio stay unavailable.
    local services_ready=false
    if [[ $EUID != 0 ]] && systemctl --user daemon-reload 2>/dev/null; then
        systemctl --user start pipewire.socket pipewire-pulse.socket 2>/dev/null && services_ready=true
    fi

    say "Seaside $installed_version is installed"
    if ! $services_ready; then
        printf 'Log out and back in (or reboot) before the first start, so audio and screen sharing work.\n'
    fi
    printf 'Start it from a text console (TTY) with: %s\n' "$start_hint"
    printf 'To update later: %s\n' "$update_hint"
}

# Everything above only defines functions, so a download cut off part-way runs nothing.
main "$@"
