#!/usr/bin/env bash
set -euo pipefail

REPO="YangQi0408/gale"
PREFIX="/usr/local"
VERSION="latest"
FROM=""
INSTALL_SERVICE=0
INSTALL_DESKTOP=1
UNINSTALL=0
ASSUME_YES=0

usage() {
    cat <<'EOF'
Install gale on Linux x86_64 or macOS arm64.

Linux installs the desktop app and the CLI together: the desktop app is the
form most people want, and the CLI alone has no window. The app goes into
PREFIX/lib/gale and a menu entry is written for the invoking user.

Options:
  --prefix DIR     Install into DIR (default /usr/local)
  --version TAG    Install a release tag (default: latest)
  --from PATH      Install this local binary instead of downloading one
  --cli-only       Skip the desktop app; install the bare CLI binary
  --service        Install and enable the systemd unit (implies --cli-only)
  --uninstall      Remove the installed files and systemd unit
  -y, --yes        Do not ask before installing the service
  -h, --help       Show this message
EOF
}

while [ $# -gt 0 ]; do
    case "$1" in
        --prefix) PREFIX="${2:?--prefix needs a directory}"; shift 2 ;;
        --version) VERSION="${2:?--version needs a tag}"; shift 2 ;;
        --from) FROM="${2:?--from needs a path}"; shift 2 ;;
        --cli-only) INSTALL_DESKTOP=0; shift ;;
        --service) INSTALL_SERVICE=1; INSTALL_DESKTOP=0; shift ;;
        --uninstall) UNINSTALL=1; shift ;;
        -y|--yes) ASSUME_YES=1; shift ;;
        -h|--help) usage; exit 0 ;;
        *) echo "unknown option: $1" >&2; usage >&2; exit 2 ;;
    esac
done

die() { echo "error: $*" >&2; exit 1; }
note() { printf '  %s\n' "$*"; }
need_root() {
    [ "$(id -u)" -eq 0 ] || die "$1 needs root; use sudo or choose --prefix ~/.local"
}

BIN_DIR="${PREFIX}/bin"
TARGET="${BIN_DIR}/gale"
APP_DIR="${PREFIX}/lib/gale"
MENU_DIR="${XDG_DATA_HOME:-$HOME/.local/share}/applications"
MENU_ENTRY="$MENU_DIR/gale.desktop"
UNIT_PATH="/etc/systemd/system/gale.service"
STATE_DIR="/var/lib/gale"
CONFIG_DIR="/etc/gale"
OS="$(uname -s)"
VERSION_REF="main"
if [ "$VERSION" != "latest" ]; then
    VERSION_REF="v${VERSION#v}"
fi

sha256_of() {
    if command -v sha256sum >/dev/null 2>&1; then
        sha256sum "$1" | awk '{print $1}'
    else
        shasum -a 256 "$1" | awk '{print $1}'
    fi
}

if [ "$UNINSTALL" -eq 1 ]; then
    # Same writability test the install path uses: a --prefix under $HOME needs
    # no root to remove, and asking for sudo anyway is the friction this avoids.
    parent="$PREFIX"
    while [ ! -d "$parent" ] && [ "$parent" != "/" ]; do
        parent="$(dirname "$parent")"
    done
    if [ ! -w "$PREFIX" ] 2>/dev/null && [ ! -w "$parent" ] 2>/dev/null; then
        need_root "--uninstall"
    fi
    if [ "$(id -u)" -eq 0 ] && command -v systemctl >/dev/null 2>&1; then
        systemctl disable --now gale 2>/dev/null || true
        systemctl daemon-reload 2>/dev/null || true
    fi
    rm -f "$UNIT_PATH" "$TARGET" "$MENU_ENTRY"
    rm -rf "$APP_DIR"
    note "files removed; configuration and state are kept"
    exit 0
fi

TMP_DIR="$(mktemp -d)"
cleanup() { rm -rf "$TMP_DIR"; }
trap cleanup EXIT

# The Linux archive is the unit of distribution: it carries the CLI, the
# desktop app, its private loader/libc closure and the menu-entry template.
# Installing only the CLI binary is the --cli-only path, and it is the one that
# leaves the user without a window.
case "${OS}:$(uname -m)" in
    Linux:x86_64|Linux:amd64) PLATFORM="linux-x86_64" ;;
    Linux:aarch64|Linux:arm64) die "no linux-arm64 release is published; build from source with mcpp" ;;
    Darwin:arm64|Darwin:aarch64) PLATFORM="macos-arm64" ;;
    Darwin:x86_64|Darwin:amd64) die "no macOS x86_64 release is published; use Rosetta on Apple Silicon or build from source" ;;
    *) die "unsupported platform: ${OS} $(uname -m)" ;;
esac

fetch() {
    # A local mirror is a plain directory, not an HTTP origin.
    case "$1" in
        *://*) curl -fL --retry 3 --connect-timeout 15 -o "$2" "$1" ;;
        *) cp "$1" "$2" ;;
    esac
}

verify() {
    # $1 asset path, $2 checksum path. Missing checksum is a warning, not a
    # pass: a release without one is worth noticing, not worth refusing.
    if [ -f "$2" ]; then
        expected="$(awk '{print $1}' "$2")"
        actual="$(sha256_of "$1")"
        [ -n "$expected" ] && [ "$expected" = "$actual" ] || die "checksum mismatch for $1"
        note "checksum verified"
    else
        echo "warning: no checksum was published for $1" >&2
    fi
}

SOURCE_BINARY="$FROM"
ARCHIVE=""
if [ -n "$SOURCE_BINARY" ]; then
    [ -f "$SOURCE_BINARY" ] || die "--from $SOURCE_BINARY is not a file"
    INSTALL_DESKTOP=0
else
    command -v curl >/dev/null 2>&1 || die "curl is required to download a release"
    if [ -n "${GALE_RELEASE_BASE:-}" ]; then
        # A mirror, or a local directory during packaging tests.
        BASE="${GALE_RELEASE_BASE%/}"
    elif [ "$VERSION" = "latest" ]; then
        BASE="https://github.com/${REPO}/releases/latest/download"
    else
        VERSION="${VERSION#v}"
        BASE="https://github.com/${REPO}/releases/download/${VERSION_REF}"
    fi
    if [ "$INSTALL_DESKTOP" -eq 1 ] && [ "$OS" = "Linux" ]; then
        ARCHIVE="$TMP_DIR/package.tar.gz"
        URL="${BASE}/gale-${PLATFORM}.tar.gz"
        echo "Downloading $URL"
        fetch "$URL" "$ARCHIVE" || die "download failed"
        fetch "$URL.sha256" "$ARCHIVE.sha256" 2>/dev/null || true
        verify "$ARCHIVE" "$ARCHIVE.sha256"
        tar -xzf "$ARCHIVE" -C "$TMP_DIR" || die "the archive is not readable"
        SOURCE_BINARY="$(find "$TMP_DIR" -maxdepth 2 -type f -name gale -perm -u+x | head -n 1)"
        [ -n "$SOURCE_BINARY" ] || die "the archive has no gale binary"
        PACKAGE_ROOT="$(dirname "$SOURCE_BINARY")"
    else
        SOURCE_BINARY="$TMP_DIR/gale"
        URL="${BASE}/gale-${PLATFORM}"
        echo "Downloading $URL"
        fetch "$URL" "$SOURCE_BINARY" || die "download failed"
        fetch "$URL.sha256" "$SOURCE_BINARY.sha256" 2>/dev/null || true
        verify "$SOURCE_BINARY" "$SOURCE_BINARY.sha256"
    fi
fi

[ -x "$SOURCE_BINARY" ] || chmod +x "$SOURCE_BINARY"
"$SOURCE_BINARY" --version >/dev/null 2>&1 || die "$SOURCE_BINARY does not run"

parent="$PREFIX"
while [ ! -d "$parent" ] && [ "$parent" != "/" ]; do
    parent="$(dirname "$parent")"
done
if [ ! -w "$PREFIX" ] 2>/dev/null && [ ! -w "$parent" ] 2>/dev/null; then
    need_root "installing into $PREFIX"
fi
mkdir -p "$BIN_DIR"
install -m 0755 "$SOURCE_BINARY" "$TARGET"
echo "Installed $TARGET"

if [ "$INSTALL_DESKTOP" -eq 1 ] && [ "$OS" = "Linux" ]; then
    # The whole package moves: the launcher finds its private loader, libc and
    # resources relative to itself, so the desktop binary alone would not run.
    # An existing install is replaced in place rather than merged, so a file
    # this version dropped does not survive into the next one.
    [ -n "$PACKAGE_ROOT" ] || die "internal: no package root to install from"
    rm -rf "$APP_DIR"
    mkdir -p "$(dirname "$APP_DIR")"
    cp -a "$PACKAGE_ROOT" "$APP_DIR"
    echo "Installed desktop app in $APP_DIR"

    if [ -f "$PACKAGE_ROOT/gale.desktop.in" ] && mkdir -p "$MENU_DIR" 2>/dev/null; then
        # Paths are filled in here, not baked into the archive: the tarball is
        # extracted wherever the user put it.
        sed -e "s|@EXEC@|$APP_DIR/gale-desktop|" \
            -e "s|@ICON@|$APP_DIR/assets/gale.png|" \
            "$PACKAGE_ROOT/gale.desktop.in" > "$MENU_ENTRY"
        chmod 0644 "$MENU_ENTRY"
        command -v update-desktop-database >/dev/null 2>&1 && \
            update-desktop-database "$MENU_DIR" 2>/dev/null || true
        echo "Installed the menu entry $MENU_ENTRY"
    else
        echo "warning: no menu entry was written; start $APP_DIR/gale-desktop yourself" >&2
    fi
fi

if [ "$INSTALL_SERVICE" -eq 0 ]; then
    if [ "$INSTALL_DESKTOP" -eq 1 ] && [ "$OS" = "Linux" ]; then
        note "open gale from your application menu, or run: $APP_DIR/gale-desktop"
    fi
    note "start the headless gateway with: $TARGET serve"
    exit 0
fi

need_root "--service"
[ "$OS" = "Linux" ] || die "--service is only supported on Linux with systemd"
command -v systemctl >/dev/null 2>&1 || die "systemctl is not available"
if [ "$ASSUME_YES" -eq 0 ] && [ -t 0 ]; then
    printf 'Install and enable the gale systemd service? [y/N] '
    read -r answer
    case "$answer" in
        y|Y|yes|YES) ;;
        *) exit 0 ;;
    esac
fi

UNIT_SOURCE=""
SCRIPT_SOURCE="${BASH_SOURCE[0]:-}"
if [ -n "$SCRIPT_SOURCE" ] && [ -f "$SCRIPT_SOURCE" ]; then
    UNIT_SOURCE="$(cd "$(dirname "$SCRIPT_SOURCE")/.." && pwd)/deploy/gale.service"
fi
if [ ! -f "$UNIT_SOURCE" ]; then
    UNIT_SOURCE="$TMP_DIR/gale.service"
    UNIT_URL="https://raw.githubusercontent.com/${REPO}/${VERSION_REF}/deploy/gale.service"
    curl -fsSL --retry 3 --connect-timeout 15 -o "$UNIT_SOURCE" "$UNIT_URL" || \
        die "cannot download deploy/gale.service from $UNIT_URL"
fi
if ! id gale >/dev/null 2>&1; then
    useradd --system --no-create-home --home-dir "$STATE_DIR" --shell /usr/sbin/nologin gale
fi
install -d -o gale -g gale -m 0750 "$STATE_DIR"
# 0770, not 0750: the service saves the config by writing a temp file next to it
# and renaming it, so it needs write access to the directory to allow the Web
# console to save configuration. root stays the owner; only the group can write.
install -d -o root -g gale -m 0770 "$CONFIG_DIR"
if [ ! -f "$CONFIG_DIR/config.json" ]; then
    GALE_CONFIG="$CONFIG_DIR/config.json" "$TARGET" config init --force >/dev/null
    chown gale:gale "$CONFIG_DIR/config.json"
    chmod 0640 "$CONFIG_DIR/config.json"
fi
install -m 0644 "$UNIT_SOURCE" "$UNIT_PATH"
systemctl daemon-reload
systemctl enable --now gale
