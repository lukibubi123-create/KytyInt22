"""Build kyty_gpu.dll from an existing kyty_emulator build without rebuilding it.

Reads the kyty_emulator compile flags, object list and link libraries from <kyty build>/build.ninja,
compiles only src/hybrid/kytyGpuBridge.cpp with those flags, and links the emulator's objects
(minus main.cpp.obj) with it into <out>/kyty_gpu.dll using src/hybrid/kyty_gpu.def. The emulator
build directory is only read. Runs inside the Visual Studio x64 environment (vcvars64.bat).

Usage: python tools/hybrid/build_kyty_gpu.py <kyty build dir> <out dir>
"""

import os
import pathlib
import re
import shutil
import subprocess
import sys

ROOT = pathlib.Path(__file__).resolve().parents[2]
# Kyty core sources the hybrid branch changes: compiled here with kyty_emulator's flags, their
# objects replace the emulator's in the link (the emulator build directory stays as it is).
HYBRID_SOURCES = ("src/kernel/memory.cpp",)



def cache_value(build, name):
    for line in (build / "CMakeCache.txt").read_text(encoding="utf-8", errors="replace").splitlines():
        if line.startswith(name + ":"):
            return line.split("=", 1)[1]
    return None


def find_vcvars64():
    candidates = []
    override = os.environ.get("KYTY_VCVARS64")
    if override:
        candidates.append(pathlib.Path(override))

    vs_install = os.environ.get("VSINSTALLDIR")
    if vs_install:
        candidates.append(pathlib.Path(vs_install) / "VC/Auxiliary/Build/vcvars64.bat")

    program_files_x86 = pathlib.Path(os.environ.get("ProgramFiles(x86)", r"C:\Program Files (x86)"))
    vswhere = program_files_x86 / "Microsoft Visual Studio/Installer/vswhere.exe"
    if vswhere.is_file():
        result = subprocess.run(
            [str(vswhere), "-latest", "-products", "*",
             "-requires", "Microsoft.VisualStudio.Component.VC.Tools.x86.x64",
             "-property", "installationPath"],
            capture_output=True, text=True, check=False,
        )
        if result.returncode == 0 and result.stdout.strip():
            candidates.append(pathlib.Path(result.stdout.strip()) / "VC/Auxiliary/Build/vcvars64.bat")

    # Explicit fallbacks for machines without vswhere; VS 18 is the current local toolchain.
    candidates.extend([
        program_files_x86 / "Microsoft Visual Studio/18/BuildTools/VC/Auxiliary/Build/vcvars64.bat",
        program_files_x86 / "Microsoft Visual Studio/2022/BuildTools/VC/Auxiliary/Build/vcvars64.bat",
    ])
    for candidate in candidates:
        if candidate.is_file():
            return candidate
    sys.exit("Could not find vcvars64.bat. Set KYTY_VCVARS64 to its full path.")


def find_llvm_bin(build):
    compiler = cache_value(build, "CMAKE_CXX_COMPILER")
    candidates = []
    if compiler:
        candidates.append(pathlib.Path(compiler).parent)
    override = os.environ.get("KYTY_LLVM_BIN")
    if override:
        candidates.append(pathlib.Path(override))
    found = shutil.which("clang-cl.exe") or shutil.which("clang-cl")
    if found:
        candidates.append(pathlib.Path(found).parent)
    candidates.append(pathlib.Path(r"C:\Program Files\LLVM\bin"))
    for candidate in candidates:
        if (candidate / "clang-cl.exe").is_file() and (candidate / "lld-link.exe").is_file():
            return candidate
    sys.exit("Could not find clang-cl.exe and lld-link.exe. Set KYTY_LLVM_BIN to their directory.")


def vs_environment():
    # CI initializes the VS developer environment in an earlier workflow step.
    # Reuse it instead of invoking vcvars64.bat a second time in a child shell.
    inherited = dict(os.environ)
    if inherited.get("INCLUDE") and inherited.get("LIB"):
        return inherited

    vcvars = find_vcvars64()
    # Use a temporary batch file so cmd.exe quoting rules do not have to carry
    # the vcvars path, CALL, redirection and SET through a nested /c string.
    import tempfile
    with tempfile.NamedTemporaryFile("w", suffix=".bat", delete=False, encoding="utf-8") as script:
        script.write(f'@call "{vcvars}" >nul\r\n')
        script.write('@if errorlevel 1 exit /b %errorlevel%\r\n')
        script.write('@set\r\n')
        script_path = pathlib.Path(script.name)
    try:
        result = subprocess.run(
            ["cmd.exe", "/d", "/c", str(script_path)],
            capture_output=True, text=True, check=False,
        )
    finally:
        script_path.unlink(missing_ok=True)
    if result.returncode != 0:
        sys.exit(
            f"vcvars64.bat failed with exit code {result.returncode}: {vcvars}\n"
            f"{result.stderr.strip() or result.stdout.strip()}"
        )
    env = dict(line.split("=", 1) for line in result.stdout.splitlines() if "=" in line)
    if "INCLUDE" not in env or "LIB" not in env:
        sys.exit(f"vcvars64.bat did not provide INCLUDE and LIB: {vcvars}")
    return env


def ninja_block(text, header):
    start = text.find(header)
    if start < 0:
        sys.exit(f"build.ninja has no '{header}'")
    end = text.find("\n\n", start)
    return text[start:end]


def variables(block):
    values = {}
    for line in block.splitlines()[1:]:
        match = re.match(r"\s+(\w+) = (.*)", line)
        if match:
            values[match.group(1)] = match.group(2)
    return values


def ninja_paths(text):
    return [part.replace("$:", ":").replace("$ ", " ") for part in re.split(r"(?<!\$) ", text) if part]


def main():
    if len(sys.argv) != 3:
        sys.exit(__doc__)
    build = pathlib.Path(sys.argv[1]).resolve()
    out = pathlib.Path(sys.argv[2]).resolve()
    out.mkdir(parents=True, exist_ok=True)
    ninja = (build / "build.ninja").read_text(encoding="utf-8", errors="replace")

    compile_block = variables(ninja_block(ninja, "build CMakeFiles\\kyty_emulator.dir\\src\\libs\\agc.cpp.obj:"))
    link_header = ninja_block(ninja, "build kyty_emulator.exe:")
    link_vars = variables(link_header)
    inputs = link_header.splitlines()[0].split(":", 1)[1].split("|")[0]
    objects = [p for p in ninja_paths(inputs)[1:] if p.endswith(".obj") and not p.endswith("main.cpp.obj")]
    libraries = ninja_paths(link_vars["LINK_LIBRARIES"])

    llvm = find_llvm_bin(build)
    source_root = pathlib.Path(cache_value(build, "CMAKE_HOME_DIRECTORY") or ROOT)
    print(f"toolchain {llvm}, sources {source_root}", flush=True)
    env = vs_environment()
    bridge_obj = out / "kytyGpuBridge.obj"
    compile_cmd = [str(llvm / "clang-cl.exe"), "/nologo", "/c"] + compile_block["DEFINES"].split() + compile_block["FLAGS"].split()
    compile_cmd += [f"/DKYTY_GPU_BUILD_ID={compile_block.get('CONFIG', 'Release')}"]
    for quoted, plain, system in re.findall(r'-I"([^"]+)"|-I(\S+)|-imsvc(\S+)', compile_block["INCLUDES"]):
        if system:
            compile_cmd.append("/imsvc" + system.replace("$:", ":"))
        else:
            compile_cmd.append("/I" + (quoted or plain).replace("$:", ":"))
    print("compile: src/hybrid/kytyGpuBridge.cpp", flush=True)
    subprocess.run(compile_cmd + [f"/Fo{bridge_obj}", str(source_root / "src/hybrid/kytyGpuBridge.cpp")], cwd=build, env=env, check=True)
    for source in HYBRID_SOURCES:
        replaced = "CMakeFiles\\kyty_emulator.dir\\" + source.replace("/", "\\") + ".obj"
        if replaced not in objects:
            sys.exit(f"{source}: no kyty_emulator object to replace")
        own = out / (pathlib.Path(source).name + ".hybrid.obj")
        print(f"compile: {source} (hybrid change, replaces {replaced})", flush=True)
        subprocess.run(compile_cmd + [f"/Fo{own}", str(source_root / source)], cwd=build, env=env, check=True)
        objects[objects.index(replaced)] = str(own)

    response = out / "kyty_gpu.link.rsp"
    lines = ["/NOLOGO", "/DLL", "/MACHINE:X64", "/INCREMENTAL:NO", "/DEBUG:FULL", "/OPT:REF", "/OPT:ICF",
             f"/OUT:{out / 'kyty_gpu.dll'}", f"/IMPLIB:{out / 'kyty_gpu.lib'}", f"/PDB:{out / 'kyty_gpu.pdb'}",
             f"/DEF:{ROOT / 'src/hybrid/kyty_gpu.def'}", f'"{bridge_obj}"']
    lines += [f'"{build / o}"' for o in objects]
    for library in libraries:
        path = pathlib.Path(library)
        lines.append(f'"{path if path.is_absolute() or len(path.parts) == 1 else build / path}"')
    response.write_text("\n".join(lines) + "\n", encoding="utf-8")
    print(f"link: {len(objects)} emulator objects + bridge, {len(libraries)} libraries", flush=True)
    subprocess.run([str(llvm / "lld-link.exe"), f"@{response}"], cwd=build, env=env, check=True)
    winpthread = ROOT / "3rdparty/winpthread/bin/libwinpthread-1.dll"
    target = out / "libwinpthread-1.dll"
    if winpthread.exists() and not target.exists():
        target.write_bytes(winpthread.read_bytes())
    print(f"built {out / 'kyty_gpu.dll'}")


if __name__ == "__main__":
    main()
