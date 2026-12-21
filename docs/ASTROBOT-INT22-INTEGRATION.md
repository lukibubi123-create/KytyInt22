# AstroBot integration on the KytyInt22 branch

Status: **direct-source integration; feature freeze while the first full Windows build is validated.**

This document records the current AstroBot/Kyty build arrangement. It supersedes the earlier plan to reconstruct the working DLL by replaying the AstroHybrid patch series onto an int21 checkout.

## Repositories and roles

Keep the repositories separate:

- **Target game integration:** [pcportastrobot](https://github.com/lukibubi123-create/pcportastrobot), branch `kyty-int22-port`. This contains AstroBot's hybrid/runtime side and the porting notes.
- **Kyty implementation and build source:** [KytyInt22](https://github.com/lukibubi123-create/KytyInt22), branch `ci/linux-release/u59-windows-20261118-int22`. This is the active source of truth for the emulator changes and the `kyty_gpu.dll` build.
- **Upstream reference:** [Jetsku/KytyPS5](https://github.com/Jetsku/KytyPS5). The original AstroHybrid documentation names `u59-windows-20261024-int21` as its historical base; that is not the checkout to use for the current int22 build.

The current KytyInt22 branch includes the AstroBot-facing bridge and the required source-side adaptations directly in the Kyty tree. The DLL is linked from the current Kyty build objects plus the bridge; it is not assembled by replaying a patch stack at build time.

## Runtime components and when patches are applied

AstroBot's hybrid runtime is made from **two independently built sides**. Do not treat the
Kyty GPU DLL and the AnyPS5 host/runtime files as one patch or installation step.

- **Kyty side — `kyty_gpu.dll`:** build directly from this KytyInt22 branch using
  `tools/hybrid/build_kyty_gpu.py` (see below). The old numbered
  `Source/kyty-hybrid/*.patch` series in pcportastrobot is historical provenance; it is
  not replayed to create the current DLL.
- **AnyPS5 side — host/runtime files:** the AstroBot repository's
  `Source/anyps5/*.patch` series is applied to the AnyPS5 source when that runtime is
  built. Those changes are compiled into the resulting AnyPS5 binaries/libraries and
  shipped in the AstroHybrid runtime package. In particular,
  `Source/anyps5/0021-feat-libkernel-hand-guest-memory-to-Kyty-s-GPU-stack.patch`
  adds the `APS5_GPU_ENGINE=kyty` forwarding path for direct/flexible memory operations
  and donated guest ranges. It changes the AnyPS5 side; it does **not** patch
  `kyty_gpu.dll`.
- **Game setup / installation:** the AstroBot setup processes the user's game dump and
  creates the game-specific files. It does not apply the AnyPS5 source patches and does
  not retrofit either runtime binary. A release installation uses the runtime files
  already bundled with that release. Updating only `kyty_gpu.dll` therefore does not
  update the AnyPS5 forwarding implementation.

The lifecycle is consequently:

1. Apply the AnyPS5 patch series and build the AnyPS5 runtime/package.
2. Build `kyty_gpu.dll` separately from the KytyInt22 branch.
3. Assemble/distribute the AstroHybrid release with both sets of runtime files.
4. Install/setup the game; this step does not rebuild or patch the runtime.

For the authoritative AnyPS5 patch list and package file provenance, see
[pcportastrobot's source manifest](https://github.com/lukibubi123-create/pcportastrobot/blob/kyty-int22-port/Source/README.md)
and [build instructions](https://github.com/lukibubi123-create/pcportastrobot/blob/kyty-int22-port/Docs/BUILD_INSTRUCTIONS.md).

## Patch-series decision

The numbered `Source/kyty-hybrid/*.patch` files in pcportastrobot are now **historical migration material and provenance**, not the operational build input.

- Do not clone the old int21 base and apply 0001–0100 to produce the current DLL.
- Do not run the old 76-candidate int22 patch replay as a prerequisite to this build.
- Do not import more patches or add features during the current build/validation pass.
- Existing patch-derived changes that were selected for int22 have already been implemented or adapted as ordinary commits/source changes in the KytyInt22 fork.
- Keep the original patch files and their historical analysis in pcportastrobot for traceability. They can still be consulted to understand origin and intent, but they are not required to compile the current fork.

This does **not** claim that every one of the 100 historical patch files is present in the current int22 tree. Earlier source review identified changes that are already present, incompatible with int22's PSSR/batched-worker architecture, Linux-specific, or optional nice-to-haves. The decision for this build is to validate the current source state as-is rather than continue patch reconciliation. In particular, previously identified optional controller/input/physics changes are not a blocker and are not being imported now.

## Current source state

The build branch's last recorded source/build-infrastructure commit at the time this note was prepared is:

- `545293eb24a5cc52c10113c9d843bf298b0225fa` — add the Windows GitHub Actions workflow for the Kyty emulator and AstroBot GPU DLL.
- Parent: `a2b4eca425d0c4dd539df60a8431286bf2f83f2` — add the hybrid build helper.
- Earlier helper commits: `2a62dc64eb43174cd1afd6044cab1e387735d8db` and `a2b4eca425d0c4dd539df60a8431286bf2f83f2`.

The branch already contains the int22-specific work and AstroBot-oriented changes accumulated before the feature freeze, including pipeline prefetch, compute-pipeline prewarm, and re-entrant/bounded VRAM pressure eviction (commits `4cf729e7b5`, `d99dad9212`, and `3ba48ce600`, respectively). This list is representative, not a claim that those are the only relevant changes.

No new rendering feature or patch import is part of the current task. The immediate objective is a reproducible Windows build and then validation of its output.

## Windows build path

The dedicated workflow is [Build Kyty emulator and AstroBot GPU DLL](../.github/workflows/build-kyty-gpu.yml). It is designed to:

1. Check out the KytyInt22 branch including submodules.
2. Set up the MSVC x64 environment, Python, LLVM/clang-cl, Ninja, glslang and Qt.
3. Configure a Release/Ninja build with IPO enabled and `clang-cl`.
4. Build the `kyty_emulator` target.
5. Run `tools/hybrid/build_kyty_gpu.py _Build/windows _Build/hybrid`.
6. Upload `kyty_gpu.dll`, its PDB/import library, the emulator executable and `libwinpthread-1.dll` (when present) as the `KytyInt22-AstroBot-Windows-x64` artifact.

The helper reads the compile and link metadata from the configured Ninja build. It compiles `src/hybrid/kytyGpuBridge.cpp` and the hybrid-specific `src/kernel/memory.cpp` object using the same build flags, replaces the emulator's corresponding memory object in the link set, and links the remaining emulator objects into `kyty_gpu.dll` using `src/hybrid/kyty_gpu.def`. It does not modify the emulator build directory.

The helper and workflow are **build infrastructure, not proof of a successful build**. A workflow run must finish successfully and the uploaded artifact must be checked before calling the DLL build complete.

For local Windows builds, capture each command's complete output and upload it as a new timestamped file under `\_build_logs/` on this same branch. Follow [Local build log handoff](BUILD-LOGGING.md); do not create a separate log branch. The assistant should read the pushed log directly from GitHub before asking for pasted output.

## Toolchain notes

The local Windows toolchain was individually verified:

- CMake 4.5.2
- Ninja 1.13.2
- LLVM/clang-cl and lld-link 23.1.7
- Visual Studio 18 Build Tools, MSVC 14.52.37025 x64 and Windows SDK 10.0.26100.0
- Vulkan SDK and Python

A small standalone clang-cl/MSVC C++20 test compiled and ran successfully. This confirms the compiler environment only; it is **not** a full Kyty or DLL build result.

The helper detects `vcvars64.bat` and LLVM automatically, with `KYTY_VCVARS64` and `KYTY_LLVM_BIN` overrides. Its end-to-end behavior, including the Visual Studio environment capture and final link, still needs confirmation from the workflow.

## Tests and validation

Kyty has CMake/CTest regression targets. The normal project test workflow builds test targets and runs CTest. The dedicated AstroBot DLL workflow currently focuses on producing the emulator and DLL artifacts; it does not by itself establish that the full regression suite passed.

After a successful build:

1. Verify the workflow's build and link steps completed without errors.
2. Download and inspect the `KytyInt22-AstroBot-Windows-x64` artifact; confirm that `kyty_gpu.dll` and its expected companion files exist.
3. Run the existing Kyty regression suite with `cmake --build _Build/windows --target kyty_tests` followed by `ctest --test-dir _Build/windows --output-on-failure`, if the configured build includes the test target.
4. Perform an AstroBot launch/smoke test with the resulting DLL and retain the complete emulator/game logs.
5. Compare native/game FPS and frame-time lows separately from any generated-frame counter. A successful compile or unit-test run is not evidence of stable 60 FPS.

## Current working rule

**Feature freeze. Build first.** Do not change the renderer, import optional patches, or broaden the port until the current KytyInt22 state has produced a DLL and its build/test results have been reviewed.
