#!/bin/sh
# Keeps a copy of the hybridlink web UI up to date with the latest GitHub
# release: when the release carries a newer hybridlink-web-<version>.tar.gz
# than the site serves, it is unpacked and swapped in. Meant for cron on
# the web server; needs curl, tar and python3, no credentials.
#
#   update-web.sh /path/to/public_html/hybridlink
#
# SPDX-License-Identifier: MIT
set -eu
site=${1:?usage: update-web.sh SITE_DIR}
site=${site%/}
repo=STM32World/hybridlink

rel=$(curl -fsSL "https://api.github.com/repos/$repo/releases/latest")
set -- $(printf '%s' "$rel" | python3 -c '
import json, sys
r = json.load(sys.stdin)
url = next((a["browser_download_url"] for a in r.get("assets", [])
            if a["name"].startswith("hybridlink-web-") and a["name"].endswith(".tar.gz")), "")
print(r.get("tag_name", "").lstrip("v"), url)')
latest=${1:-}
url=${2:-}
[ -n "$latest" ] || { echo "no release found" >&2; exit 1; }

have=$(python3 -c 'import json, sys
try: print(json.load(open(sys.argv[1])).get("version") or "")
except Exception: print("")' "$site/fw/manifest.json")
[ "$have" = "$latest" ] && exit 0
if [ -z "$url" ]; then
    echo "release $latest has no web archive, keeping $have"
    exit 0
fi

tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT
curl -fsSL -o "$tmp/web.tar.gz" "$url"
tar -C "$tmp" -xzf "$tmp/web.tar.gz"
[ -f "$tmp/hybridlink/index.html" ] && [ -f "$tmp/hybridlink/fw/manifest.json" ] || {
    echo "unexpected archive layout" >&2; exit 1; }
chmod -R u=rwX,go=rX "$tmp/hybridlink"
rm -rf "$site.new" "$site.old"
mv "$tmp/hybridlink" "$site.new"
[ -d "$site" ] && mv "$site" "$site.old"
mv "$site.new" "$site"
rm -rf "$site.old"
echo "web UI updated from ${have:-nothing} to $latest"
