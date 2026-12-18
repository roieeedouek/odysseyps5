#!/bin/sh
# Two SMOO-Plus SR-1.0.0 clients on a local server: B idles, A is placed on Cap Kingdom's "Top-Hat Tower" checkpoint
# flag (CapWorldHomeStage obj381) with ODYSSEY_TEST_PLACE. Pass: A's mod log says "Sending packet: Checkpoint Get",
# B's says "Received packet ... Checkpoint Get", and B's screenshots show "SrA got the checkpoint Top-Hat Tower" in the
# mod's event log (docs/smoo-plus.md).
#
# Usage (from the checkout): sh tools/smoo/sync_test.sh <outdir>
#   SR_A / SR_B   the two clients' data roots (required): each with mods/<SR-1.0.0>, extracted and a
#                 1.0.0 save in save/ (copied per run into <root>/runs/<name>/save, so the save itself is never changed)
#   SERVER        host;port of the local server (default 127.0.0.1;1031)
#   SR_APP        the app (default build/sr/SuperOdysseyRecomp); SR_LIB the modded library's vanilla name
#                 (default build/sr/odyssey_game.so)
#   EXTRA_A / EXTRA_B   more environment for each client (e.g. EXTRA_A='ODYSSEY_WARP=CapWorldHomeStage::2@700')
#   PLACE_A       ODYSSEY_TEST_PLACE for A (default: the flag at frame 1200)
#   ASK_SERVER=1  drop the mod's saved server (save/sdcard/SMOO-Plus/settings.byml) from the run copies, so the mod asks
#                 and gets SERVER (e.g. SERVER='piplup.smoo.it;1028' for a public smoo.it server)
set -u
OUT=$1
CK=$(pwd)
SR_A=${SR_A:?set SR_A to client A's data root}; SR_B=${SR_B:?set SR_B to client B's data root}
SERVER=${SERVER:-127.0.0.1;1031}
SR_APP=${SR_APP:-build/sr/SuperOdysseyRecomp}; SR_LIB=${SR_LIB:-$CK/build/sr/odyssey_game.so}
PLACE_A=${PLACE_A:-1200:5711:5160:-2510}
RUN=$(basename "$OUT")
mkdir -p "$OUT"
for R in "$SR_A" "$SR_B"; do
  rm -rf "$R/runs/$RUN" "$R/build/frames"; mkdir -p "$R/runs/$RUN/save" "$R/build/frames"
  cp -r "$R/save/." "$R/runs/$RUN/save/"
  [ "${ASK_SERVER:-0}" = 1 ] && rm -f "$R/runs/$RUN/save/sdcard/SMOO-Plus/settings.byml"
done
python3 -I tools/smoo/modlog.py "$OUT/modlog" & LP=$!
sleep 1
common="ODYSSEY_NO_CONFIG=1 ODYSSEY_NO_UPDATE_CHECK=1 ODYSSEY_ONLINE=1 ODYSSEY_GAME_LIB=$SR_LIB ODYSSEY_LOG_STAGES=1 ODYSSEY_WINDOW=960x540"
env $common ODYSSEY_DATA_ROOT="$SR_B" ODYSSEY_SAVE_DIR="$SR_B/runs/$RUN/save" ODYSSEY_PLAYER_NAME=SrB \
  ODYSSEY_SWKBD_TEXT="$SERVER" ODYSSEY_SHOT_AT=1100,1400,1700,2000,2600 ${EXTRA_B:-} \
  timeout -s TERM 80 "$SR_APP" > "$SR_B/runs/$RUN/out" 2>&1 & PB=$!
sleep 3
env $common ODYSSEY_DATA_ROOT="$SR_A" ODYSSEY_SAVE_DIR="$SR_A/runs/$RUN/save" ODYSSEY_PLAYER_NAME=SrA \
  ODYSSEY_SWKBD_TEXT="$SERVER" ODYSSEY_SHOT_AT=1150,1300,1700,2000 ODYSSEY_TEST_PLACE="$PLACE_A" ${EXTRA_A:-} \
  timeout -s TERM 75 "$SR_APP" > "$SR_A/runs/$RUN/out" 2>&1 & PA=$!
wait $PA; wait $PB
sleep 1; kill $LP 2>/dev/null
for R in "$SR_A" "$SR_B"; do
  c=$(basename "$R"); cp "$R/SuperOdysseyRecomp.log" "$OUT/$c.log"; mkdir -p "$OUT/$c-frames"; cp "$R"/build/frames/*.png "$OUT/$c-frames/" 2>/dev/null
done
echo "A sent:     $(cat "$OUT"/modlog/*.log | tr -d '\r' | grep -c 'Sending packet: Checkpoint Get')"
echo "B received: $(cat "$OUT"/modlog/*.log | tr -d '\r' | grep -c 'Type String: Checkpoint Get')"
echo "screenshots: $OUT/*-frames"
