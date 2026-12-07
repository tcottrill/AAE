#!/bin/bash
# Fill <dest-dir>/roms, artwork and samples for a release or a testing build.
#
#   bash scripts/linux/export-game-data.sh release <dest-dir>
#   bash scripts/linux/export-game-data.sh testing <dest-dir>
#
# Used by build-flatpak.sh and stage-for-pi.sh.
#
#   release - exactly what the PUBLIC repo (github.com/tcottrill/AAE) ships in
#             those three folders. Anything handed to other people must be
#             this: the local x64/Release holds the developer's full rom
#             collection, which is not redistributable.
#   testing - everything in this working tree's x64/Release, for the
#             developer's own machines. Also copies all of frontend/
#             (preview videos and snapshots); a release ships the snapshots
#             only. history/ (history.xml) goes into both.
#
# Either way each <dest>/<dir> is mirrored with --delete, so it ends up
# identical to its source and a switch between modes leaves nothing behind.
#
# Release uses a shallow, sparse, blob-filtered clone that fetches just those
# folders (a few tens of MB, not the whole repo). It lives in $HOME, off
# /mnt/c (drvfs is slow for git's many small writes), and is refreshed every
# run so a release always tracks the public repo's current main.
set -e

MODE="$1"
DEST="$2"
if [ "$MODE" != release ] && [ "$MODE" != testing ] || [ -z "$DEST" ]; then
    echo "usage: $0 <release|testing> <dest-dir>" >&2
    exit 1
fi

REPO_DIR="$(cd "$(dirname "$0")/../.." && pwd)"

if [ "$MODE" = release ]; then
    PUBLIC_URL="https://github.com/tcottrill/AAE.git"
    PUBLIC_SRC="$HOME/aae-public"
    echo "=== game data: RELEASE (public repo $PUBLIC_URL) ==="
    if [ -d "$PUBLIC_SRC/.git" ]; then
        git -C "$PUBLIC_SRC" fetch --depth 1 origin main
        git -C "$PUBLIC_SRC" reset --hard FETCH_HEAD
    else
        rm -rf "$PUBLIC_SRC"
        git clone --depth 1 --filter=blob:none --sparse --branch main "$PUBLIC_URL" "$PUBLIC_SRC"
    fi
    git -C "$PUBLIC_SRC" sparse-checkout set \
        x64/Release/roms x64/Release/artwork x64/Release/samples \
        x64/Release/frontend/snaps
    echo "    public repo at $(git -C "$PUBLIC_SRC" rev-parse --short HEAD)"
    SRC_DATA="$PUBLIC_SRC/x64/Release"
else
    echo "=== game data: TESTING (local $REPO_DIR/x64/Release - NOT redistributable) ==="
    SRC_DATA="$REPO_DIR/x64/Release"
fi

mkdir -p "$DEST"
for d in roms artwork samples; do
    rsync -a --delete "$SRC_DATA/$d/" "$DEST/$d/"
done

# Custom AAE artwork (*_aae.zip) that is new or changed for this release but
# not in the public repo yet, taken from the local x64/Release/artwork.
# Release 2.10 list, approved by the user 2026-11-07. Clear it once these are
# synced to the public repo.
RELEASE_EXTRA_ARTWORK="demon_aae.zip ripoff_aae.zip starcas_aae.zip wotw_aae.zip tailg_aae.zip solarq_aae.zip"
if [ "$MODE" = release ]; then
    for f in $RELEASE_EXTRA_ARTWORK; do
        cp "$REPO_DIR/x64/Release/artwork/$f" "$DEST/artwork/"
    done
fi
for d in roms artwork samples; do
    echo "    $d: $(ls "$DEST/$d" | wc -l) files, $(du -sh "$DEST/$d" | cut -f1)"
done

# Frontend extras: frontend/ (preview snapshots and videos for the WHEEL and
# DECK styles) and history/ (MAME history.xml).
#   testing - all of both, from the local tree.
#   release - frontend/snaps only, from the public repo, plus an EMPTY
#             frontend/videos: the videos are a separate, optional download
#             since release 2.5 (about 145 MB). history/ comes from the local
#             tree (it is not in the public repo); the owner decided to ship
#             it in every package, 2026-12-01. Anything else a previous
#             testing run left in <dest> is removed.
for d in frontend history; do
    if [ "$MODE" = testing ] && [ -d "$SRC_DATA/$d" ]; then
        rsync -a --delete "$SRC_DATA/$d/" "$DEST/$d/"
        echo "    $d: $(find "$DEST/$d" -type f | wc -l) files, $(du -sh "$DEST/$d" | cut -f1)"
    elif [ "$MODE" = release ] && [ "$d" = frontend ] && [ -d "$SRC_DATA/frontend/snaps" ]; then
        mkdir -p "$DEST/frontend/snaps"
        rsync -a --delete "$SRC_DATA/frontend/snaps/" "$DEST/frontend/snaps/"
        rm -rf "$DEST/frontend/videos"
        mkdir -p "$DEST/frontend/videos"
        echo "    frontend/snaps: $(find "$DEST/frontend/snaps" -type f | wc -l) files, $(du -sh "$DEST/frontend/snaps" | cut -f1) (videos: optional download, not bundled)"
    elif [ "$MODE" = release ] && [ "$d" = history ]; then
        # Fail loudly: a release without it shows no game text in the frontend.
        test -f "$REPO_DIR/x64/Release/history/history.xml" || { echo "error: x64/Release/history/history.xml is missing" >&2; exit 1; }
        rsync -a --delete "$REPO_DIR/x64/Release/history/" "$DEST/history/"
        echo "    history: $(du -sh "$DEST/history" | cut -f1) (from the local tree)"
    else
        rm -rf "$DEST/$d"
    fi
done

# The settings file a release seeds: the PUBLIC repo's aae.ini, not the build
# machine's own x64/Release/aae.ini, which carries the developer's personal
# settings and paths. Written under a different name so it can never be
# mistaken for (or overwrite) a tuned aae.ini already in <dest>; each
# packaging script moves it into place. Removed again in testing mode.
if [ "$MODE" = release ] && [ -f "$SRC_DATA/aae.ini" ]; then
    cp "$SRC_DATA/aae.ini" "$DEST/aae.release.ini"
    echo "    aae.release.ini: the public repo's aae.ini"
else
    rm -f "$DEST/aae.release.ini"
fi
