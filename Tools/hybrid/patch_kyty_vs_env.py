#!/usr/bin/env python3
"""Make Kyty's Windows DLL linker reuse the MSVC environment prepared by CI."""

from pathlib import Path
import sys


def main() -> int:
    if len(sys.argv) != 2:
        raise SystemExit("usage: patch_kyty_vs_env.py <kyty-source-dir>")

    source = Path(sys.argv[1]) / "tools" / "hybrid" / "build_kyty_gpu.py"
    if not source.is_file():
        raise SystemExit(f"Kyty linker script not found: {source}")

    text = source.read_text(encoding="utf-8")
    marker = "def vs_environment():"
    guard = (
        "def vs_environment():\n"
        "    # Reuse the x64 MSVC environment initialized by the GitHub Actions runner.\n"
        "    _msvc_env = __import__(\"os\").environ\n"
        "    if (\n"
        "        _msvc_env.get(\"VCToolsInstallDir\")\n"
        "        and _msvc_env.get(\"WindowsSdkDir\")\n"
        "        and _msvc_env.get(\"VSCMD_ARG_TGT_ARCH\") == \"x64\"\n"
        "    ):\n"
        "        return dict(_msvc_env)\n"
    )

    if "_msvc_env.get(\"VCToolsInstallDir\")" in text:
        print(f"MSVC environment reuse already present in {source}")
        return 0

    count = text.count(marker)
    if count != 1:
        raise SystemExit(
            f"Expected exactly one {marker!r} in {source}, found {count}; refusing to patch"
        )

    source.write_text(text.replace(marker, guard, 1), encoding="utf-8", newline="\n")
    print(f"Patched {source} to reuse the existing x64 MSVC environment")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
