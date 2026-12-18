#!/bin/bash
# Release pipeline: bumps the version, has GitHub build both packages from a clean checkout (.github/workflows/build.yml),
# tests exactly those packages, and only then publishes them. Nothing reaches main or a release until all of it passes.
#
# Usage: tools/release.sh <version> <path-to-release-notes.md>     (Git Bash on Windows, gh signed in)
#
#   1. Bump runtime/version.h and runtime/platform/windows.rc; commit locally.
#   2. Push that commit to ci/release-<version> (not main): GitHub builds the Windows zip and the Linux AppImage on
#      clean machines. Download both. The catalog probe (step 5) starts on the AppImage right away, beside step 3.
#   3. Windows: run the downloaded zip's exe on a copied save until it is playing in Cap Kingdom (a first run after a
#      change to the game code's sources rebuilds that code first, as players' setups do) and take a screenshot.
#      3b/3c. The zip's setup shader passes on a fresh cache: the pipeline seed must still build, and a new player's
#      play from that cache must translate (almost) no shaders itself. Only when what they guard changed since the
#      last release (the shader translator, the seed, the shader lists) or with FULL=1.
#   3d. Regression checks against the last release (tools/regression.py): no failed shaders, the kingdoms' pictures,
#      a ride on 8 threads, Continue on a set of saves, the AMD dust. Only with FULL=1 (~45 min).
#   4. Linux on the Steam Deck (DECK): the AppImage with no Vulkan driver and normally, then 2 minutes of play. Only
#      with WITH_DECK=1 (a change that is the Deck's own).
#   5. The AppImage catalog's own test (the private probe repository) on the downloaded AppImage, before publishing.
#   6. Only if all passed: push the commit to main and create the GitHub release with both packages.
#   7. The probe again on the published file; the ci/ branch and the staging build are removed.
#
# The owner, 2026-11-29: a release takes ~20 minutes at most - the regression checks and the Deck took it to ~3 hours.
# By default: the build (~8 min), the Windows play (~3 min), the probe beside it, publishing, the last probe (~2 min).
# FULL=1 tools/release.sh ...: every check as before.
#
# Look at the screenshots it names before telling anyone: it checks "runs and shows a window", not "looks right".
#
# This machine's own places: tools/release.local.sh (git-ignored) sets
#   TESTDATA=X:/path    a game data root (ODYSSEY_DATA_ROOT) with extracted game files and a Cap Kingdom save in save-cap/
#   SEEDDATA=X:/path    optional: the game files for steps 3b/3c (default TESTDATA), as setup makes them - with
#                       extracted/romfs.bin, which setup's shader pass scans (an old manual extraction has only romfs/)
#   DECK=user@host      optional: the Steam Deck over SSH (with ~/sopr/ai-case.sh and ~/sopr/deck-boot-ov.sh there)
set -euo pipefail
cd "$(dirname "$0")/.."

VERSION=${1:?usage: tools/release.sh <version> <release-notes.md>}
NOTES=${2:?usage: tools/release.sh <version> <release-notes.md>}
[ -f "$NOTES" ] || { echo "no such file: $NOTES"; exit 1; }
[ -f tools/release.local.sh ] && . tools/release.local.sh
: "${TESTDATA:?set TESTDATA in tools/release.local.sh}"
SEEDDATA=${SEEDDATA:-$TESTDATA}
[ -f "$SEEDDATA/extracted/romfs.bin" ] || { echo "no $SEEDDATA/extracted/romfs.bin: set SEEDDATA (tools/release.local.sh) to game files set up by the setup"; exit 1; }
DECK=${DECK:-}
FULL=${FULL:-0}
WITH_DECK=${WITH_DECK:-$FULL}
REPO=Simon3Sarkis/super-odyssey-pc-recomp
PROBE=Simon3Sarkis/sopr-catalog-probe
BRANCH=ci/release-$VERSION
WORK=$(cygpath -m "$(mktemp -d)")  # (C:/... form: gh and the other Windows programs get it as is)
SSH="/c/Windows/System32/OpenSSH/ssh.exe -o BatchMode=yes -o ConnectTimeout=10"
SCP="/c/Windows/System32/OpenSSH/scp.exe -q -o BatchMode=yes"
export MSYS_NO_PATHCONV=1  # (Git Bash would rewrite /tmp/... and /retest-style arguments)
say() { echo; echo "== $*"; }
# (the seed check's link to TESTDATA's game files - step 3b - is removed whatever happens: deleting the work folder
# through it would delete those files)
trap '[ -e "$WORK/seedcheck/extracted" ] && cmd /c rmdir "$(cygpath -w "$WORK/seedcheck/extracted")" > /dev/null 2>&1; echo "(work folder kept: $WORK)"' EXIT

probe() {  # url -> runs the catalog probe on it, fails unless both of its checks find the window
    probe_start "$1" && probe_wait
}
PROBE_RUN=
probe_start() {  # url -> starts the probe (PROBE_RUN: its run)
    local before; before=$(gh run list --repo "$PROBE" --workflow probe.yml --limit 1 --json databaseId -q '.[0].databaseId')
    gh workflow run probe.yml --repo "$PROBE" -f "url=$1" >/dev/null
    PROBE_RUN=
    for i in $(seq 1 24); do
        sleep 5
        PROBE_RUN=$(gh run list --repo "$PROBE" --workflow probe.yml --limit 1 --json databaseId -q '.[0].databaseId')
        [ -n "$PROBE_RUN" ] && [ "$PROBE_RUN" != "$before" ] && return 0
    done
    return 1
}
probe_wait() { gh run watch "$PROBE_RUN" --repo "$PROBE" --exit-status >/dev/null; }
# whether files changed since the last release (the tag before this version): what 3b / 3c guard
changed_since_last() {
    local last; last=$(git describe --tags --abbrev=0 --match 'v*' HEAD~1 2>/dev/null) || return 0
    ! git diff --quiet "$last" HEAD -- "$@"
}

say "1/7  version $VERSION"
git diff --quiet HEAD -- . ':!runtime/version.h' ':!runtime/platform/windows.rc' ':!runtime/platform/configure.rc' || { echo "commit or stash your changes first"; exit 1; }
sed -i "s/#define APP_VERSION \".*\"/#define APP_VERSION \"$VERSION\"/" runtime/version.h
sed -i "s/VALUE \"FileVersion\", \".*\"/VALUE \"FileVersion\", \"$VERSION\"/;
        s/VALUE \"ProductVersion\", \".*\"/VALUE \"ProductVersion\", \"$VERSION\"/" runtime/platform/windows.rc runtime/platform/configure.rc
# (recomplauncher.json has no version of its own: RecompLauncher ignores prepare.version - "every new release of your
# game builds again by itself", its Developer tab - so nothing there is bumped)
git diff --quiet || git commit -qam "Super Odyssey PC Recomp $VERSION"  # (a rerun: already bumped)
SHA=$(git rev-parse HEAD)

say "2/7  GitHub builds both packages ($BRANCH)"
git push -q origin "HEAD:refs/heads/$BRANCH"
RUN=
for i in $(seq 1 30); do
    RUN=$(gh run list --repo "$REPO" --workflow build.yml --commit "$SHA" --limit 1 --json databaseId -q '.[0].databaseId')
    [ -n "$RUN" ] && break; sleep 5
done
[ -n "$RUN" ] || { echo "no build run for $SHA"; exit 1; }
gh run watch "$RUN" --repo "$REPO" --exit-status >/dev/null || { echo "the CI build failed: gh run view $RUN --repo $REPO --log-failed"; exit 1; }
gh run download "$RUN" --repo "$REPO" -D "$WORK"
ZIP=$(ls "$WORK"/windows-zip/*-"$VERSION"-windows.zip)
APP=$(ls "$WORK"/linux-appimage/*-"$VERSION"-linux-x86_64.AppImage)
echo "built: $(basename "$ZIP"), $(basename "$APP")"
# (the catalog probe of step 5 runs on GitHub meanwhile: its result is waited for there)
gh release delete staging --repo "$PROBE" -y --cleanup-tag 2>/dev/null || true
gh release create staging --repo "$PROBE" --prerelease --title staging --notes "release.sh staging build, not a release" "$APP" >/dev/null
probe_start "https://github.com/$PROBE/releases/download/staging/$(basename "$APP" | tr ' ' '.')" ||
    { echo "the catalog probe didn't start - not releasing"; exit 1; }

say "3/7  Windows: the zip's exe, playing in Cap Kingdom"
mkdir -p "$WORK/win" && /c/Windows/System32/tar.exe -xf "$ZIP" -C "$WORK/win"
( cd "$WORK/win/Super Odyssey PC Recomp" &&
  ODYSSEY_DATA_ROOT="$TESTDATA" ODYSSEY_SAVE_DIR="$TESTDATA/save-cap" ODYSSEY_PREPARE=0 ODYSSEY_NO_UPDATE_CHECK=1 \
  ODYSSEY_WINDOW=1280x720 ODYSSEY_INPUT='1500:A:8,1650:A:8,1800:A:8,1950:A:8,2100:A:8' ODYSSEY_WINDOW_SHOT=2700 \
  ODYSSEY_WINDOW_SHOT_PATH="$(cygpath -m "$WORK/windows-play.png")" ODYSSEY_EXIT_AFTER_SHOT=1 \
  timeout 2400 ./SuperOdysseyRecomp.exe > "$WORK/windows.log" 2>&1 ) || true
grep -aE "FATAL|\*\*\* " "$WORK/windows.log" && { echo "the Windows run hit an error ($WORK/windows.log)"; exit 1; }
[ -f "$WORK/windows-play.png" ] || { echo "the Windows run never reached gameplay ($WORK/windows.log)"; exit 1; }
echo "ok: $(grep -a fps "$WORK/windows.log" | tail -1 | cut -c1-50); look at $WORK/windows-play.png"

SHADER_SRCS=(runtime/nvn/maxwell runtime/nvn/vulkan/shaders.c runtime/nvn/vulkan/known_programs.txt data/pipeline-seed.bin.zst
             data/shader-variants.bin data/shader-fills.bin data/prep-index.bin)
if [ "$FULL" = 1 ] || changed_since_last "${SHADER_SRCS[@]}"; then
say "3b/7  Windows: the shipped pipeline seed against this build's shaders"
# The setup compiles the pipelines in pipeline-seed.bin ahead. Its recipes name translated shaders by key, so a change
# to the shader translator can leave them pointing at nothing: 0.5.0 shipped a seed whose recipes were 63% unusable
# (4,318 of 6,905), and a new player's opening stuttered on what should have been ready. The zip's own setup passes are
# run here on a fresh cache (the game files linked from SEEDDATA) and the release stops if more than 5% are left out.
# Regenerate the seed with tools/make_pipeline_seed.py (see its docstring).
SEEDROOT="$WORK/seedcheck"
mkdir -p "$SEEDROOT/cache"
cmd /c mklink /J "$(cygpath -w "$SEEDROOT/extracted")" "$(cygpath -w "$SEEDDATA/extracted")" > /dev/null
( cd "$WORK/win/Super Odyssey PC Recomp" &&
  ./SuperOdysseyRecomp.exe --unpack-seed "$(cygpath -w "$SEEDROOT/cache/graphics-pipelines.bin")" > "$WORK/seed-unpack.log" 2>&1
  for pass in all recorded; do
      ODYSSEY_PRECOMPILE_MEM_MB=0 timeout 1800 ./SuperOdysseyRecomp.exe --prepare-shaders $pass --data-root "$(cygpath -w "$SEEDROOT")" \
          > "$WORK/seed-$pass.log" 2>&1
  done ) || true
SEEDLINE=$(grep -a "\[prep\] recorded " "$WORK/seed-recorded.log" | tail -1)
[ -n "$SEEDLINE" ] || { echo "the seed check's pipeline pass didn't run ($WORK/seed-recorded.log)"; exit 1; }
read -r SG SC SU <<< "$(echo "$SEEDLINE" | sed -E 's/.*recorded ([0-9]+) graphics and ([0-9]+) compute pipelines[^,]*, ([0-9]+) unavailable.*/\1 \2 \3/')"  # (1.3.0+: "... pipelines on N threads, ...")
echo "$SEEDLINE"
if [ $((SU * 100)) -gt $(((SG + SC + SU) * 5)) ]; then
    echo "the pipeline seed is out of date: $SU of $((SG + SC + SU)) recipes can't be built by this build's setup."
    echo "Regenerate data/pipeline-seed.bin.zst (tools/make_pipeline_seed.py) - not releasing."
    exit 1
fi
echo "ok: $SU of $((SG + SC + SU)) left out"

say "3c/7  Windows: a new player's play translates no shaders"
# The setup above translates every program in the game files (~31,500) and saves them; the game must then take each
# from there. Played here from that fresh setup's cache: TESTDATA's Cap Kingdom save, or RIDE (a recorded ride,
# tools/release.local.sh: RIDE=file.bin RIDESAVE=its save-at-start folder) for a longer route. The game's census at the
# quit counts the programs it had to translate itself; the release stops above 50 (2026-11-19: 10 on a 3-minute ride,
# was 12,646 - each ~4.6 ms of a worker's time with its draws skipped meanwhile).
cp -r "${RIDESAVE:-$TESTDATA/save-cap}" "$WORK/save-play"
( cd "$WORK/win/Super Odyssey PC Recomp" &&
  if [ -n "${RIDE:-}" ]; then export ODYSSEY_INPUT_REPLAY="$(cygpath -w "$RIDE")"; fi &&
  ODYSSEY_DATA_ROOT="$(cygpath -w "$SEEDROOT")" ODYSSEY_SAVE_DIR="$(cygpath -w "$WORK/save-play")" ODYSSEY_PREPARE=0 \
  ODYSSEY_NO_CONFIG=1 ODYSSEY_NO_UPDATE_CHECK=1 ODYSSEY_DISCORD=0 ODYSSEY_WINDOW=1280x720 \
  ODYSSEY_INPUT='1500:A:8,1650:A:8,1800:A:8,1950:A:8,2100:A:8' ODYSSEY_HOST_INPUT="${PLAY_FRAMES:-9000}:quit:x" timeout 1800 ./SuperOdysseyRecomp.exe > "$WORK/play.log" 2>&1 ) || true
cmd /c rmdir "$(cygpath -w "$SEEDROOT/extracted")" > /dev/null 2>&1 || true
CENSUS=$(grep -a "\[census\] translated" "$WORK/play.log" | tail -1)
[ -n "$CENSUS" ] || { echo "the play run gave no census ($WORK/play.log)"; exit 1; }
echo "$CENSUS"; grep -a "\[census\] compiled" "$WORK/play.log" | tail -1
TN=$(echo "$CENSUS" | sed -E 's/.*not prepared ([0-9]+).*/\1/')
[ "$TN" -le 50 ] || { echo "the game translated $TN shaders a setup should have - not releasing ($WORK/play.log)"; exit 1; }
echo ok
else
say "3b-3c/7  skipped: no change to the shader translator, the seed or the shader lists since the last release (FULL=1 runs them)"
fi

# Discord activity: a stand-in for the Discord app's pipe answers the handshake with a plain and a long profile (up to
# 1.3.4 a long one - an avatar decoration, a nameplate - failed without a word). Seconds; skipped while Discord runs.
if [ -n "${GATE_141:-}" ] && [ -n "${GATE_SAVES:-}" ] && ! tasklist /FI "IMAGENAME eq Discord.exe" | grep -qi "discord.exe"; then
    say "3e/7  Discord activity (tools/test_discord.py)"
    python tools/test_discord.py --exe "$WORK/win/Super Odyssey PC Recomp/SuperOdysseyRecomp.exe" --data-root "$GATE_141" \
        --save "$GATE_SAVES/cap" --sizes 380,9000 || { echo "Discord activity test failed - not releasing"; exit 1; }
fi

# Shaders that fail (1.0.3 shipped 20 its own logs showed), every kingdom's picture against the last release's, a 90 s
# ride on 8 threads (#177's stutter), Continue on a set of saves, the AMD dust (#103). Test copies only: GATE_* in
# tools/release.local.sh. The results become the next release's baseline after publishing (step 6). FULL=1 only.
REGRESSION=0
if [ "$FULL" != 1 ]; then
    say "3d/7  regression checks skipped (FULL=1 runs them, ~45 min)"
elif [ -n "${GATE_141:-}" ]; then
    say "3d/7  regression checks against the last release (tools/regression.py)"
    REGRESSION=1
    python tools/regression.py check --exe "$WORK/win/Super Odyssey PC Recomp/SuperOdysseyRecomp.exe" --out "$WORK/regression"         --log "$WORK/windows.log" --log "$WORK/seed-all.log" --log "$WORK/seed-recorded.log" --log "$WORK/play.log" ||
        { echo "regression checks failed - not releasing ($WORK/regression: results.json, tour-*/report.html)"; exit 1; }
else
    echo "WARNING: no GATE_141 in tools/release.local.sh - regression checks skipped"
fi

if [ "$WITH_DECK" != 1 ]; then
say "4/7  Steam Deck skipped (WITH_DECK=1 runs it, for a change that is the Deck's own)"
elif [ -n "$DECK" ] && timeout 15 $SSH "$DECK" true 2>/dev/null; then
    say "4/7  Linux on the Steam Deck"
    # (one fixed name the Deck's scripts use: ~/sopr/ai-case.sh, ~/sopr/deck-boot-ov.sh - its test data folder, never
    # the real install; a game code rebuild there takes ~20 min before its 2 minutes of play)
    timeout 300 $SCP "$APP" "$DECK:sopr/build/release-check.AppImage"
    timeout 3400 $SSH "$DECK" "
        cd ~/sopr && chmod +x build/release-check.AppImage
        bash ai-case.sh nogpu 2>&1 | grep '=='; bash ai-case.sh normal 2>&1 | grep '=='
        systemctl --user reset-failed sopr-boot 2>/dev/null; rm -f build/boot-test.log
        systemd-run --user --collect --unit=sopr-boot /home/deck/sopr/deck-boot-ov.sh >/dev/null 2>&1
        for i in \$(seq 1 660); do grep -q DONE build/boot-test.log 2>/dev/null && break; sleep 5; done
        cat build/boot-test.log" | tee "$WORK/deck.log"
    grep -q "nogpu: window: *0x" "$WORK/deck.log" || { echo "no window on the Deck without a Vulkan driver"; exit 1; }
    grep -q "normal: window: *0x" "$WORK/deck.log" || { echo "no window on the Deck at a first start"; exit 1; }
    grep -q "still running after 120" "$WORK/deck.log" || { echo "the Deck's 2-minute run ended early"; exit 1; }
    grep -q "errors in the log: 0" "$WORK/deck.log" || { echo "the Deck's run logged an error"; exit 1; }
    timeout 60 $SCP "$DECK:/run/media/deck/SN01T/sopr-fonttest/build/window.png" "$(cygpath -m "$WORK/deck.png")" || true
    echo "ok; look at $WORK/deck.png"
else
    echo "WARNING: the Steam Deck isn't reachable - the Linux build is covered only by the catalog probe below"
fi

say "5/7  the AppImage catalog's test, before publishing (started after the build)"
probe_wait || { echo "the catalog probe failed on the build - not releasing"; exit 1; }
echo ok

say "6/7  publishing v$VERSION"
git push -q origin "$SHA:refs/heads/main"
# The ARM Linux AppImage (#158) goes with it when GitHub built one: untested by us (no ARM Linux device), so it is
# only attached, not checked - its name says aarch64, docs/linux.md says it is untested.
ARM_APP=$(ls "$WORK"/linux-arm64-appimage/*-"$VERSION"-linux-aarch64.AppImage 2>/dev/null || true)
gh release create "v$VERSION" "$ZIP" "$APP" ${ARM_APP:+"$ARM_APP"} --repo "$REPO" --target "$SHA" \
    --title "$VERSION" --notes-file "$NOTES"
# The published binaries kept (release-binaries/<version>/, git-ignored; KEEP_BINARIES in release.local.sh for another
# place): a crash report's "SuperOdysseyRecomp+offset" lines are named from exactly that release's file
# (tools/symbolize.py <report> <binary>). The work folder is in Temp, which Windows clears.
KEEP="${KEEP_BINARIES:-release-binaries}/$VERSION"
if mkdir -p "$KEEP" && cp "$WORK/win/Super Odyssey PC Recomp/SuperOdysseyRecomp.exe" "$KEEP/" &&
    python tools/symbolize.py --extract "$APP" "$KEEP/SuperOdysseyRecomp"; then
    echo "binaries kept in $KEEP"
else
    echo "WARNING: the binaries weren't kept in $KEEP - copy them from $WORK by hand"
fi
# The macOS DMG (Apple Silicon, ad-hoc signed - no Apple developer account, so not notarized) from the same commit:
# .github/workflows/macos-build.yml on GitHub's Mac builds it and adds it to this release (~1-2 h, in the background).
# Not tested before publishing: there's no Mac here, and the Mac build stays experimental.
gh workflow run macos-build.yml --repo "$REPO" --ref main -f version="$VERSION" &&
    echo "macOS DMG: building on GitHub, added to the release when done (Actions > macos-build)" ||
    echo "macOS DMG: the workflow didn't start - run it by hand: gh workflow run macos-build.yml --ref main -f version=$VERSION"

[ "$REGRESSION" = 1 ] && python tools/regression.py accept --out "$WORK/regression"  # (the next release's baseline)

say "7/7  the catalog's test on the published file"
if probe "https://github.com/$REPO/releases/download/v$VERSION/$(basename "$APP" | tr ' ' '.')"; then
    echo "RELEASED and confirmed: https://github.com/$REPO/releases/tag/v$VERSION"
else
    echo "RELEASED, but the probe failed on the published file - look into it before a catalog /retest"
fi
gh release delete staging --repo "$PROBE" -y --cleanup-tag 2>/dev/null || true
git push -q origin --delete "$BRANCH" 2>/dev/null || true
