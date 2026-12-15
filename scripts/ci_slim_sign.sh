#!/usr/bin/env bash
# BOTW-only slim + sign for Valhall Ramlan CI.
# Usage: ci_slim_sign.sh <input.apk> <output.apk>
# Env: KEYSTORE_FILE, KEYSTORE_PASS, KEY_ALIAS (optional; unsigned copy if unset)
set -euo pipefail
IN="$1"; OUT="$2"
BOTW="01007EF00011E000"
WORK="$(mktemp -d)"
trap 'rm -rf "$WORK"' EXIT
cd "$WORK"
unzip -q "$IN" assets/pack/tools.zip
mkdir tools && cd tools && unzip -q ../assets/pack/tools.zip
# Remove per-game data for non-BOTW titles; keep shared modules game.py/profile_guess.py
find dm/games -mindepth 1 -maxdepth 1 -type d ! -name "$BOTW" -exec rm -rf {} +
test -f dm/games/game.py
test -f dm/games/profile_guess.py
test -d "dm/games/$BOTW"
zip -qr ../tools-slim.zip .
cd ..
cp "$IN" unsigned.apk
zip -q unsigned.apk assets/pack/tools.zip -d >/dev/null || true
mkdir -p assets/pack && cp tools-slim.zip assets/pack/tools.zip
zip -q unsigned.apk assets/pack/tools.zip
BT="$(ls -d "$ANDROID_HOME"/build-tools/* | sort -V | tail -1)"
"$BT/zipalign" -f -p 16 unsigned.apk aligned.apk
if [ -n "${KEYSTORE_FILE:-}" ]; then
  "$BT/apksigner" sign --ks "$KEYSTORE_FILE" --ks-pass "pass:$KEYSTORE_PASS" \
    --key-pass "pass:$KEYSTORE_PASS" --ks-key-alias "${KEY_ALIAS:-ramlan}" \
    --out "$OUT" aligned.apk
  "$BT/apksigner" verify --print-certs "$OUT" | head -3
else
  echo "::warning::KEYSTORE secret missing - artifact is UNSIGNED and will not install over signed builds"
  cp aligned.apk "$OUT"
fi
ls -lh "$OUT"
