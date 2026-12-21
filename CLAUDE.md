# The Darkness Recomp (fork)

## What it is
Fork of portingpete/The-Darkness-Recomp adding a native Android arm64 port. Upstream
targets Windows x64 (D3D11) and macOS Apple Silicon (Metal). Branch `android` holds the
port; `main` tracks upstream. Plan and status: docs/android/PLAN.md.

## Stack
C++20 game runtime, statically recompiled PowerPC via a pinned, patched XenonRecomp
(tools/setup_generator.py), Python 3.11 build tools, small Rust crate for movement,
CMake 3.24+, Ninja. Android: NDK r27, arm64-v8a only, Vulkan renderer (planned).

## Build (Android host side, Linux)
1. `python3 tools/setup_generator.py`, then build `refs/UnleashedRecomp/tools/XenonRecomp`
   with the host clang (see tools/build_macos.sh for the sequence).
2. Put a supported dump in `Darkness/` (default.xex, Content, System). Hashes in
   config/game_revisions.toml. Never commit it.
3. `DARK_HOST_PROFILE=android python3 tools/recompile.py --output build_android/generated
   --generator <XenonRecomp binary>`.
4. Cross-compile with the NDK toolchain file; see cmake/Android.cmake once it exists.

## Gotchas
- `tools/recompile.py` verifies a manifest; outputs from a different host profile are
  rejected. Regenerate after changing config/darkness.toml.
- The generator instruction tests fail 3 rounding checks on x86-64 Linux hosts; they pass
  on arm64. Treat arm64 as the reference.
- XEX decryption needs a host AES: CommonCrypto on macOS, CNG on Windows, OpenSSL
  libcrypto on Linux (tools/xex_image.py).
- XGDTool (Linux CLI) can extract a Games on Demand container; it needs `<cstdint>` added
  to several headers and the `liblz4` pkg-config name.
- Never commit anything from `Darkness/` other than darkness_switch_tables.toml.
