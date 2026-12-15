# Valhall Ramlan — overlay

This repository is an overlay for the **Valhall Ramlan** build (BOTW-only,
Lemon FG), not a full copy of the upstream source tree. It contains only the
files that differ from, or are added on top of, the upstream project.

- Upstream: https://github.com/NeeKinG-bot/valhall-native
- Pinned upstream commit: `db974fa5dfae2a427a5d65c61653f3614fb73ab4`

## How the build works

The GitHub Actions workflow (`.github/workflows/build.yml`) checks out this
overlay, clones the upstream repository, checks out the pinned commit above,
copies the overlay files over the upstream tree (except `.github/` and this
README, so `scripts/ci_slim_sign.sh` is copied into the upstream tree too),
and then runs the Gradle `assembleRelease` build, the BOTW-only slim/sign
script, and uploads `ValhallNative-ramlan.zip` / `ValhallNative-ramlan.apk`
as a workflow artifact.

The workflow runs on pushes to `main` (ignoring `**.md` changes) and can also
be started manually with `version` / `version_code` inputs.

## Shader binaries

The compiled shader binaries (`*.spv`) are intentionally not included in
this overlay. They are not needed for the build: the SPIR-V is already
compiled into `dm/gfx/vk_android/lemon_fg_spv.h`, which
`dm/gfx/vk_android/vka_lemonfg.c` includes directly. The shader sources
(`*.comp`) are included for reference.

## Signing secrets

No keystore or secret is stored in this repository. To produce a signed APK,
the repository owner must add these Actions secrets themselves under
**Settings > Secrets and variables > Actions**:

- `RAMLAN_KEYSTORE_B64` — base64-encoded keystore file
- `RAMLAN_KEYSTORE_PASS` — keystore/key password
- `RAMLAN_KEY_ALIAS` — key alias

Without these secrets the workflow still builds, but the artifact is
**unsigned** (the workflow prints a warning), and an unsigned APK cannot be
installed over an existing signed build.
