#!/usr/bin/env python3
"""Apply ASTROHYBRID_OPT_98 to the post-0001..0097 int21 tree."""
from pathlib import Path
import re
import sys

root = Path(sys.argv[1])
base = root / "src/graphics"
header = base / "guest_gpu/hardwareContext.h"
run_cpp = base / "host_gpu/renderer/drawPrep/drawRun.cpp"
run_h = base / "host_gpu/renderer/drawPrep/drawRun.h"
prep_cpp = base / "host_gpu/renderer/drawPrep/drawPrep.cpp"

def read(path):
    return path.read_text(encoding="utf-8")

def write(path, data):
    path.write_text(data, encoding="utf-8", newline="\n")

# hardwareContext.h: cache the hash of the stable Context prefix. Every setter
# invalidates it; default copy semantics carry a valid cache into draw snapshots.
s = read(header)
if "GetOrComputeStructureHash" not in s:
    anchor = "\tKYTY_CLASS_DEFAULT_COPY(Context);"
    if s.count(anchor) != 1:
        raise RuntimeError("Could not uniquely locate Context copy declaration")
    method = """
	template <typename F>
	[[nodiscard]] uint64_t GetOrComputeStructureHash(F&& compute) const {
		if (!m_structure_hash_valid) {
			const auto* begin = reinterpret_cast<const char*>(this);
			const auto* end = reinterpret_cast<const char*>(&m_structure_hash);
			m_structure_hash = compute(begin, static_cast<std::size_t>(end - begin));
			m_structure_hash_valid = true;
		}
		return m_structure_hash;
	}
"""
    s = s.replace(anchor, anchor + "\n" + method, 1)

if "#include <cstddef>" not in s:
    m = re.search(r"((?:#include[^\n]*\n)+)", s)
    if not m:
        raise RuntimeError("Could not locate include block in hardwareContext.h")
    s = s[:m.end()] + "#include <cstddef>\n" + s[m.end():]

class_start = s.find("class Context {")
class_end = s.find("\n};\n\nstruct FsrView", class_start)
if class_start < 0 or class_end < 0:
    raise RuntimeError("Could not locate end of HW::Context class")
part = s[class_start:class_end]

# Invalidate on every void Set* mutator in Context. This also covers setters
# introduced or reformatted by the preceding hybrid patches.
pattern = re.compile(r"(\bvoid\s+Set\w+\s*\([^;{}]*?\)\s*\{)")
matches = list(pattern.finditer(part))
if not matches:
    raise RuntimeError("No Context setters found")
for match in reversed(matches):
    tail = part[match.end():]
    if re.match(r"\s*InvalidateStructureHash\s*\(", tail):
        continue
    part = part[:match.end()] + "\n\t\tInvalidateStructureHash();" + part[match.end():]

if "mutable bool m_structure_hash_valid" not in part:
    marker = "\tShaderRegisters m_sh_regs;"
    if part.count(marker) != 1:
        raise RuntimeError("Could not uniquely locate Context shader-register member")
    fields = """
	// Keep cache members last: the hash covers the original Context prefix only.
	mutable uint64_t m_structure_hash = 0;
	mutable bool m_structure_hash_valid = false;

	void InvalidateStructureHash() noexcept { m_structure_hash_valid = false; }
"""
    part = part.replace(marker, marker + "\n" + fields, 1)

s = s[:class_start] + part + s[class_end:]
write(header, s)

# drawRun.cpp: reuse cached context hash while leaving all other key parts intact.
s = read(run_cpp)
if "void CacheContextHash(const HW::Context& context)" not in s:
    anchor = "uint64_t StructureKey(const HW::Context& context"
    pos = s.find(anchor)
    if pos < 0:
        raise RuntimeError("Could not locate StructureKey definition in drawRun.cpp")
    fn = """void CacheContextHash(const HW::Context& context) {
	(void)context.GetOrComputeStructureHash([](const void* data, std::size_t size) {
		return HashBytes(0x9e3779b97f4a7c15ull, data, size);
	});
}

"""
    s = s[:pos] + fn + s[pos:]

old = "uint64_t hash = HashBytes(0x9e3779b97f4a7c15ull, &context, sizeof(context));"
new = """uint64_t hash = context.GetOrComputeStructureHash([](const void* data, std::size_t size) {
		return HashBytes(0x9e3779b97f4a7c15ull, data, size);
	});"""
if old in s:
    s = s.replace(old, new, 1)
elif "context.GetOrComputeStructureHash" not in s:
    raise RuntimeError("Could not locate context hash expression in StructureKey")
write(run_cpp, s)

# drawRun.h declaration.
s = read(run_h)
if "void CacheContextHash(const HW::Context& context);" not in s:
    anchor = "[[nodiscard]] uint64_t StructureKey(const HW::Context& context"
    pos = s.find(anchor)
    if pos < 0:
        raise RuntimeError("Could not locate StructureKey declaration in drawRun.h")
    s = s[:pos] + "void CacheContextHash(const HW::Context& context);\n\n" + s[pos:]
write(run_h, s)

# Cache the live context immediately before it is copied into the draw snapshot.
s = read(prep_cpp)
call = "\t\tDrawRun::CacheContextHash(context);\n"
if call.strip() not in s:
    anchor = "\tslot.registers.context     = context;"
    pos = s.find(anchor)
    if pos < 0:
        raise RuntimeError("Could not locate draw snapshot context copy in drawPrep.cpp")
    s = s[:pos] + "\tif (DrawRun::Enabled()) {\n" + call + "\t}\n" + s[pos:]
write(prep_cpp, s)

print("Applied ASTROHYBRID_OPT_98 with verified anchors.")
print(f"Context setters instrumented: {len(matches)}")
