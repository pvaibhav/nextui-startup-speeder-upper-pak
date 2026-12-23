#!/bin/sh
# Build dist/Startup.Speeder.Upper.pakz: unzip it onto the SD card's root, or
# let NextUI or Pak Store do that. Also builds dist/web, the web installer.
set -eu
cd "$(dirname "$0")/.."

PRESENTER_VERSION=0.14.0
PRESENTER_SHA=264785d9aa3e5f9ac2074c539e480ea1fd6dbe220ee3a52734511aa9ec759830
NAME="Startup Speeder Upper"
PAK="dist/Tools/tg5040/$NAME.pak"

mkdir -p build
presenter=build/minui-presenter-$PRESENTER_VERSION
if [ ! -f "$presenter" ]; then
	curl -fsSL -o "$presenter.part" \
		"https://github.com/josegonzalez/minui-presenter/releases/download/$PRESENTER_VERSION/minui-presenter-tg5040-nextui"
	mv "$presenter.part" "$presenter"
fi
echo "$PRESENTER_SHA  $presenter" | shasum -a 256 -c - > /dev/null

# Static arm64 helpers: CC can name an arm64 compiler (the release workflow runs
# on an arm64 runner); otherwise Docker builds them.
build_arm64_bin() {
	local out="$1" src="$2"
	if [ ! -f "$out" ] || [ "$src" -nt "$out" ]; then
		if [ -n "${CC:-}" ]; then
			"$CC" -static -Os -s -Wall -Wextra -Werror -o "$out" "$src"
		else
			docker run --rm --platform linux/arm64 -v "$PWD":/w -w /w alpine:3.20 \
				sh -c "apk add -q gcc musl-dev >/dev/null && gcc -static -Os -s -Wall -Wextra -Werror -o '$out' '$src'"
		fi
	fi
}

build_arm64_bin build/bootclock src/bootclock.c
build_arm64_bin build/repack_pkg src/repack_pkg.c

rm -rf dist
mkdir -p "$PAK/bin"
cp launch.sh speeder.sh ui.sh pak.json LICENSE THIRD-PARTY.md "$PAK/"
cp -R data "$PAK/data"
cp "$presenter" "$PAK/bin/minui-presenter"
cp build/bootclock build/repack_pkg "$PAK/bin/"
chmod 0755 "$PAK/launch.sh" "$PAK/speeder.sh" "$PAK/bin/"*

for model in TG3040 TG4040 TG5040; do
	grep -q '^tweaked_pkg_sha256 ' "$PAK/data/$model/pkg.meta"
	grep -q '^p8_sha256 ' "$PAK/data/$model/p8.meta"
	[ -s "$PAK/data/$model/prod_fast.bin" ]
	[ -s "$PAK/data/$model/p8-baseos.sqfs" ]
done

(cd dist && zip -qrX "Startup.Speeder.Upper.pakz" Tools)
echo "dist/Startup.Speeder.Upper.pakz ($(du -h "dist/Startup.Speeder.Upper.pakz" | cut -f1))"

# The web installer: the page, and the files it sends to a handheld over USB.
# manifest.json lists them with their hashes; the page checks each on arrival.
WEB=dist/web
KIT=$WEB/kit
mkdir -p "$KIT/bin"
cp web/index.html web/app.js web/adb.js web/installer.js "$WEB/"
cp speeder.sh "$KIT/"
cp build/bootclock build/repack_pkg "$KIT/bin/"
cp -R data "$KIT/data"
sum() { shasum -a 256 "$1" | cut -d' ' -f1; }
{
	printf '{\n  "version": "%s",\n  "files": [\n' "$(sed -n 's/.*"version": *"\(.*\)".*/\1/p' pak.json)"
	sep=""
	(cd "$KIT" && find . -type f ! -name manifest.json | sed 's|^\./||' | LC_ALL=C sort) | while read -r f; do
		mode=420
		case "$f" in speeder.sh | bin/*) mode=493 ;; esac
		model=""
		case "$f" in data/*) model=$(echo "$f" | cut -d/ -f2) ;; esac
		printf '%s    {"path": "%s", "mode": %s, "sha256": "%s"' "$sep" "$f" "$mode" "$(sum "$KIT/$f")"
		[ -n "$model" ] && printf ', "model": "%s"' "$model"
		printf '}'
		sep=",
"
	done
	printf '\n  ]\n}\n'
} > "$KIT/manifest.json"
echo "$WEB ($(du -sh "$WEB" | cut -f1))"
