#!/bin/sh
set -eu

repository=isyuah/lyra
tag=
install_dir=
archive_path=
download_proxy=
expected_sha256=
expected_version=
no_path=false
release_page=
release_output=

usage() {
    printf '%s\n' 'Usage: install.sh [--install-dir <directory>] [--tag vX.Y.Z] [--download-proxy <https://host>]' \
        '       install.sh --install-dir <directory> --tag vX.Y.Z --archive <tar.gz> --sha256 <hash>'
}

fail() {
    printf 'Lyra installer: %s\n' "$1" >&2
    exit 1
}

phase() {
    printf '==> %s\n' "$1" >&2
}

curl_common() {
    curl -q --fail --show-error --location --proto '=https' --proto-redir '=https' \
        --user-agent Lyra-SDK-Installer --connect-timeout 15 "$@"
}

download() {
    curl_common --silent "$@"
}

download_with_progress() {
    if [ -t 2 ]; then
        curl_common --progress-bar "$@"
    else
        curl_common --silent "$@"
    fi
}

verify_archive() {
    phase 'Verifying the SDK archive SHA-256...'
    printf '%s  %s\n' "$expected_sha256" "$archive_path" | sha256sum -c --status
}

download_sdk_archive() (
    official_uri=$1
    if [ -n "$download_proxy" ]; then
        set -- "$download_proxy"
    elif [ "$repository" = isyuah/lyra ]; then
        set -- '' https://ghfast.top https://gh-proxy.com https://ghfile.geekertao.top
    else
        set -- ''
    fi
    for proxy do
        if [ -n "$proxy" ]; then
            phase "Downloading $asset_name via $proxy..."
            uri="$proxy/$official_uri"
        else
            phase "Downloading $asset_name from GitHub..."
            uri=$official_uri
        fi
        if download_with_progress --max-time 1200 --max-filesize 1073741824 --speed-limit 1024 --speed-time 30 "$uri" -o "$archive_path"; then
            if verify_archive; then exit 0; fi
            phase 'The downloaded SDK archive failed its SHA-256 check.'
        fi
    done
    exit 1
)

while [ "$#" -gt 0 ]; do
    case "$1" in
        --install-dir)
            [ "$#" -ge 2 ] || fail 'missing value for --install-dir'
            install_dir=$2
            shift 2
            ;;
        --tag)
            [ "$#" -ge 2 ] || fail 'missing value for --tag'
            tag=$2
            shift 2
            ;;
        --archive)
            [ "$#" -ge 2 ] || fail 'missing value for --archive'
            archive_path=$2
            shift 2
            ;;
        --download-proxy)
            [ "$#" -ge 2 ] || fail 'missing value for --download-proxy'
            download_proxy=${2%/}
            shift 2
            ;;
        --sha256)
            [ "$#" -ge 2 ] || fail 'missing value for --sha256'
            expected_sha256=$2
            shift 2
            ;;
        --repository)
            [ "$#" -ge 2 ] || fail 'missing value for --repository'
            repository=$2
            shift 2
            ;;
        --expected-version)
            [ "$#" -ge 2 ] || fail 'missing value for --expected-version'
            expected_version=$2
            shift 2
            ;;
        --no-path)
            no_path=true
            shift
            ;;
        --release-page)
            [ "$#" -ge 2 ] || fail 'missing value for --release-page'
            release_page=$2
            shift 2
            ;;
        --release-output)
            [ "$#" -ge 2 ] || fail 'missing value for --release-output'
            release_output=$2
            shift 2
            ;;
        -h|--help)
            usage
            exit 0
            ;;
        *) fail "unknown option: $1" ;;
    esac
done

case "$(uname -s)" in Linux) ;; *) fail 'the Linux SDK installer only supports Linux.' ;; esac
case "$(uname -m)" in
    x86_64|amd64) sdk_arch=x86_64 ;;
    aarch64|arm64) sdk_arch=aarch64 ;;
    *) fail 'the Linux SDK installer requires x86-64 or AArch64.' ;;
esac
printf '%s\n' "$repository" | grep -Eq '^[A-Za-z0-9_.-]+/[A-Za-z0-9_.-]+$' || fail "invalid GitHub repository: $repository"
releases_uri="https://github.com/$repository/releases"
if [ -n "$download_proxy" ]; then
    [ -z "$archive_path" ] || fail '--download-proxy requires a remote archive.'
    proxy_host=${download_proxy#https://}
    [ "$proxy_host" != "$download_proxy" ] || fail '--download-proxy requires an HTTPS origin.'
    case "$proxy_host" in ''|*[!A-Za-z0-9.-]*) fail '--download-proxy requires an HTTPS origin.' ;; esac
fi
if [ -z "$archive_path" ]; then command -v curl >/dev/null 2>&1 || fail 'curl is required.'; fi
if [ -n "$release_page" ] || [ -n "$release_output" ]; then
    case "$release_page" in ''|0|*[!0-9]*) fail 'invalid release page';; esac
    [ -n "$release_output" ] || fail 'missing release output path'
    download --max-time 30 --max-filesize 16777216 -H 'Accept: application/vnd.github+json' \
        "https://api.github.com/repos/$repository/releases?per_page=100&page=$release_page" -o "$release_output" \
        || fail 'could not query GitHub releases.'
    exit 0
fi
command -v sha256sum >/dev/null 2>&1 || fail 'sha256sum is required.'
command -v tar >/dev/null 2>&1 || fail 'tar is required.'
command -v flock >/dev/null 2>&1 || fail 'flock is required.'

if [ -n "$archive_path" ]; then
    [ -n "$tag" ] && [ -n "$expected_sha256" ] || fail 'local archives require --tag and --sha256.'
    [ -f "$archive_path" ] || fail "SDK archive not found: $archive_path"
    case "$expected_sha256" in *[!0-9A-Fa-f]*|'') fail 'expected a 64-character SHA-256 hash.' ;; esac
    [ "${#expected_sha256}" -eq 64 ] || fail 'expected a 64-character SHA-256 hash.'
    archive_path=$(cd "$(dirname "$archive_path")" && pwd -P)/$(basename "$archive_path")
    phase "Using local archive: $archive_path"
else
    [ -z "$expected_sha256" ] || fail '--sha256 is only used with --archive.'
    if [ -z "$tag" ]; then
        phase 'Fetching the latest Lyra release...'
        release_data=$(mktemp "${TMPDIR:-/tmp}/lyra-release.XXXXXX") || fail 'could not create a temporary file.'
        if download --max-time 30 --max-filesize 16777216 -H 'Accept: application/vnd.github+json' \
            "https://api.github.com/repos/$repository/releases?per_page=1" -o "$release_data"; then
            tag=$(sed -n 's/^[[:space:]]*"tag_name":[[:space:]]*"\([^"]*\)".*/\1/p' "$release_data" | sed -n '1p')
        fi
        if [ -z "$tag" ]; then
            phase 'Trying the GitHub Releases feed...'
            if download --max-time 30 --max-filesize 16777216 "$releases_uri.atom" -o "$release_data"; then
                tag=$(awk -v prefix="href=\"$releases_uri/tag/" '
                    /^[[:space:]]*<link[[:space:]]/ && (start = index($0, prefix)) {
                        split(substr($0, start + length(prefix)), fields, "\"")
                        print fields[1]
                        exit
                    }
                ' "$release_data")
            fi
        fi
        rm -f -- "$release_data"
        [ -n "$tag" ] || fail 'could not query GitHub releases. Use --tag <version-tag> to install a known release directly.'
    fi
fi

printf '%s\n' "$tag" | grep -Eq '^v[0-9]+\.[0-9]+\.[0-9]+(-[0-9A-Za-z-]+(\.[0-9A-Za-z-]+)*)?$' || fail "invalid release tag: $tag"
version=${tag#v}
case "$version" in *[!0-9A-Za-z.-]*|'') fail "invalid release version: $version" ;; esac

asset_name="lyra-$version-ubuntu22.04-$sdk_arch.tar.gz"
if [ -z "$install_dir" ]; then
    existing=$(command -v lyra 2>/dev/null || true)
    if [ -n "$existing" ]; then
        existing=$(readlink -f -- "$existing" 2>/dev/null || printf '%s' "$existing")
        candidate=$(dirname "$(dirname "$existing")")
        if [ -f "$candidate/share/lyra/sdk-sha256.txt" ]; then install_dir=$candidate; fi
    fi
fi
if [ -z "$install_dir" ]; then install_dir=${HOME:?HOME is not set}/.local/opt/lyra; fi
case "$install_dir" in /*) ;; *) install_dir=$PWD/$install_dir ;; esac
install_parent=$(dirname "$install_dir")
install_name=$(basename "$install_dir")
[ "$install_name" != . ] && [ "$install_name" != .. ] || fail "unsafe SDK install directory: $install_dir"
mkdir -p -- "$install_parent"
install_parent=$(cd "$install_parent" && pwd -P)
install_dir=$install_parent/$install_name
home_dir=$(cd "${HOME:?HOME is not set}" && pwd -P)
case "$install_dir" in /|/usr|/usr/bin|/usr/local|/bin|/sbin|/etc|/opt|/var|/home|"$home_dir") \
    fail "refusing to replace a system or home directory: $install_dir" ;; esac
assert_install_target() {
    [ ! -L "$install_dir" ] || fail "the SDK install directory is a symbolic link: $install_dir"
    [ ! -e "$install_dir" ] || [ -d "$install_dir" ] || fail "the SDK install path is a file: $install_dir"
    if [ -d "$install_dir" ] && { [ ! -f "$install_dir/bin/lyra" ] || [ ! -f "$install_dir/share/lyra/sdk-sha256.txt" ]; }; then
        fail "the existing install directory is not a Lyra SDK: $install_dir"
    fi
}
assert_install_target
phase "Install directory: $install_dir"

work=$(mktemp -d "$install_parent/.lyra-install.XXXXXX") || fail 'could not create a staging directory beside the install path.'
stage=$work/extracted
mkdir "$stage"
backup=
backup_active=false
installed_ok=false
cleanup() {
    if [ "$installed_ok" != true ] && [ "$backup_active" = true ] && [ -d "$backup" ]; then
        if [ -e "$install_dir" ]; then mv -T -- "$install_dir" "$work/failed-install" || printf 'The new SDK could not be moved aside; previous SDK remains at %s\n' "$backup" >&2; fi
        if [ ! -e "$install_dir" ]; then
            if mv -T -- "$backup" "$install_dir"; then backup_active=false; else printf 'Previous SDK remains at %s\n' "$backup" >&2; fi
        fi
    fi
    case "$work" in "$install_parent"/.lyra-install.*) rm -rf -- "$work" ;; esac
}
trap cleanup EXIT
trap 'exit 1' HUP INT TERM

if [ -z "$archive_path" ]; then
    base_uri="$releases_uri/download/$tag"
    archive_path=$work/$asset_name
    sums=$work/SHA256SUMS
    phase "Downloading Lyra $version..."
    download --max-time 30 --max-filesize 1048576 "$base_uri/SHA256SUMS" -o "$sums" || fail 'could not download SHA256SUMS.'
    expected_sha256=$(awk -v name="$asset_name" '$2 == name || $2 == "*" name { hash = $1; ++count } END { if (count != 1) exit 1; print hash }' "$sums") \
        || fail "SHA256SUMS must contain exactly one entry for $asset_name."
    case "$expected_sha256" in *[!0-9A-Fa-f]*|'') fail 'invalid SHA-256 hash.' ;; esac
    [ "${#expected_sha256}" -eq 64 ] || fail 'invalid SHA-256 hash.'
    download_sdk_archive "$base_uri/$asset_name" || fail "could not download and verify $asset_name."
else
    verify_archive || fail 'the SDK archive failed its SHA-256 check.'
fi

expected_root=${asset_name%.tar.gz}
phase 'Extracting the SDK archive...'
tar -tzf "$archive_path" > "$work/archive-files" || fail 'the SDK archive is invalid.'
awk -v root="$expected_root/" '
    index($0, root) != 1 || /(^|\/)\.\.?(\/|$)|[\\[:cntrl:]]/ || seen[$0]++ { exit 1 }
' "$work/archive-files" || fail 'the SDK archive contains an unsafe path.'
tar -tvzf "$archive_path" > "$work/archive-types" || fail 'the SDK archive is invalid.'
awk '$0 !~ /^[-d]/ { exit 1 }' "$work/archive-types" || fail 'the SDK archive contains a link or special file.'
tar -xzf "$archive_path" -C "$stage" --no-same-owner --no-same-permissions || fail 'could not extract the SDK archive.'
set -- "$stage"/*
[ "$#" -eq 1 ] && [ -d "$1" ] || fail 'the SDK archive must contain exactly one top-level directory.'
payload=$1
[ "$(basename "$payload")" = "$expected_root" ] || fail "unexpected SDK directory: $(basename "$payload")"

sdk_files_match() (
    cd -- "$1" || return 1
    manifest=share/lyra/sdk-sha256.txt
    [ -f "$manifest" ] || return 1
    find . -mindepth 1 ! -type f ! -type d -print -quit > "$work/special" || return 1
    [ ! -s "$work/special" ] || return 1
    awk '
        length($1) != 64 || $1 !~ /^[0-9A-Fa-f]+$/ || substr($0, 65, 2) != "  " { exit 1 }
        { path = substr($0, 67) }
        path == "" || path ~ /^\/|(^|\/)\.\.?(\/|$)|[\\[:cntrl:]]/ || seen[path]++ { exit 1 }
        { print path }
        END { if (!seen["bin/lyra"]) exit 1 }
    ' "$manifest" > "$work/expected" || return 1
    printf '%s\n' "$manifest" >> "$work/expected" || return 1
    find . -type f -printf '%P\n' > "$work/current" || return 1
    LC_ALL=C sort "$work/expected" > "$work/expected-sorted" || return 1
    LC_ALL=C sort "$work/current" > "$work/current-sorted" || return 1
    cmp -s "$work/expected-sorted" "$work/current-sorted" && sha256sum --check --strict --quiet "$manifest"
)

binary=$payload/bin/lyra
phase 'Verifying the SDK file manifest...'
sdk_files_match "$payload" || fail 'the SDK files failed manifest verification.'

phase 'Checking the SDK executable version...'
actual_version=$("$binary" --version) || fail 'the SDK executable could not run.'
[ "$actual_version" = "lyra $version" ] || fail "expected 'lyra $version', got '$actual_version'."

lock=$install_parent/.$install_name.lyra-install.lock
[ ! -L "$lock" ] && { [ ! -e "$lock" ] || [ -f "$lock" ]; } || fail "unsafe SDK install lock: $lock"
exec 9>> "$lock"
flock -n 9 || fail "another Lyra installation is using $install_dir"
assert_install_target
if [ -n "$expected_version" ]; then
    actual_version=$("$install_dir/bin/lyra" --version) || fail 'could not check the installed SDK version; retry the update.'
    [ "$actual_version" = "lyra $expected_version" ] || fail 'the installed SDK changed while preparing the update; retry the update.'
fi

phase "Installing Lyra $version to $install_dir..."
if [ -e "$install_dir" ]; then
    backup=$install_parent/.lyra-backup-$install_name-$$
    [ ! -e "$backup" ] || fail "backup path already exists: $backup"
    mv -T -- "$install_dir" "$backup" || fail "could not move the existing SDK: $install_dir"
    backup_active=true
fi
if ! mv -T -- "$payload" "$install_dir"; then
    if [ "$backup_active" = true ] && [ -d "$backup" ]; then mv -T -- "$backup" "$install_dir" || fail "installation failed and the previous SDK remains at $backup"; backup_active=false; fi
    fail 'could not move the new SDK into place.'
fi
if ! installed_version=$("$install_dir/bin/lyra" --version) || [ "$installed_version" != "lyra $version" ]; then
    mv -T -- "$install_dir" "$work/failed-install" || fail "installation check failed; remove $install_dir and restore $backup manually."
    if [ "$backup_active" = true ] && [ -d "$backup" ]; then mv -T -- "$backup" "$install_dir" || fail "installation check failed; previous SDK remains at $backup"; backup_active=false; fi
    fail 'the installed compiler did not pass its version check.'
fi
installed_ok=true
if [ "$backup_active" = true ] && [ -d "$backup" ]; then
    case "$backup" in
        "$install_parent"/.lyra-backup-"$install_name"-*)
            if sdk_files_match "$backup"; then
                if rm -rf -- "$backup"; then backup_active=false; else printf 'Lyra installed; the previous SDK remains at %s\n' "$backup" >&2; fi
            else
                printf 'The previous directory contained modified or unmanaged files; it was preserved at %s.\n' "$backup" >&2
            fi
            ;;
    esac
fi

if [ "$no_path" = true ]; then
    printf 'Installed Lyra %s to %s\n' "$version" "$install_dir"
    exit 0
fi

user_bin=${HOME:?HOME is not set}/.local/bin
if mkdir -p -- "$user_bin"; then
    link=$user_bin/lyra
    if [ -e "$link" ] && [ ! -L "$link" ]; then
        printf 'Lyra installed to %s, but %s is an existing non-symlink; PATH was not changed.\n' "$install_dir" "$link" >&2
    else
        link_stage=$user_bin/.lyra-install-$$
        if ln -s -- "$install_dir/bin/lyra" "$link_stage" && mv -f -- "$link_stage" "$link"; then
            :
        else
            rm -f -- "$link_stage"
            printf 'Lyra installed to %s, but the command link could not be updated.\n' "$install_dir" >&2
        fi
    fi
else
    printf 'Lyra installed to %s, but %s could not be created.\n' "$install_dir" "$user_bin" >&2
fi

printf 'Installed Lyra %s to %s\n' "$version" "$install_dir"
case ":${PATH:-}:" in *":$user_bin:"*) ;; *) printf 'Add Lyra to PATH with: export PATH="%s:$PATH"\n' "$user_bin" ;; esac
