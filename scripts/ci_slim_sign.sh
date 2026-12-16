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
# ramlan.25: bundled driver default = MaliSX2 0.7.1 stock (ramlan.21's driver;
# 0.7.0 Valhall Fix in ramlan.24 coincided with GPU busy 51->59ms).
# Swap the driver asset inside the APK; SocAutoTune extracts it as MaliSX2_0.7.1.
curl -fsSL -o malisx2-0.7.1.zip https://github.com/bmdhacks/malisx2/releases/download/v0.7.1/malisx2-0.7.1-11f03ca291.zip
echo "0bbaebb4cad149abd194b0d285d9f9c5f938294a08121544124bda1ef172162f  malisx2-0.7.1.zip" | sha256sum -c -
unzip -l malisx2-0.7.1.zip | grep -q libvulkan_malisx2.so
mkdir -p assets/drivers && cp malisx2-0.7.1.zip assets/drivers/malisx2-0.7.0-valhall-fix.zip
zip -q unsigned.apk assets/drivers/malisx2-0.7.0-valhall-fix.zip -d >/dev/null || true
zip -q unsigned.apk assets/drivers/malisx2-0.7.0-valhall-fix.zip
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
