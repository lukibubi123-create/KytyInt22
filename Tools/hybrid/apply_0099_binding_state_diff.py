#!/usr/bin/env python3
"""Apply ASTROHYBRID_OPT_99: command-buffer-local vertex/index binding diffing."""
from pathlib import Path
import sys

root = Path(sys.argv[1])
header = root / "src/graphics/host_gpu/renderer/render.h"
context_cpp = root / "src/graphics/host_gpu/renderer/context.cpp"

s = header.read_text(encoding="utf-8")

field_anchor = "\tstd::array<DescriptorState, 2> m_descriptor_states;"
if "m_vertex_binding_shadow_valid" not in s:
    if s.count(field_anchor) != 1:
        raise RuntimeError("Could not uniquely locate CommandBuffer descriptor state")
    fields = """
	// Command-buffer-local binding shadow. It is shared by encoded and direct-window
	// recording, so both CommandSink routes observe the same ordered Vulkan state.
	mutable bool m_vertex_binding_shadow_valid = false;
	mutable uint32_t m_vertex_binding_first = 0;
	mutable bool m_vertex_binding_sizes_null = false;
	mutable bool m_vertex_binding_strides_null = false;
	mutable std::vector<vk::Buffer> m_vertex_binding_buffers;
	mutable std::vector<vk::DeviceSize> m_vertex_binding_offsets;
	mutable std::vector<vk::DeviceSize> m_vertex_binding_sizes;
	mutable std::vector<vk::DeviceSize> m_vertex_binding_strides;
	mutable bool m_index_binding_shadow_valid = false;
	mutable vk::Buffer m_index_binding_buffer = nullptr;
	mutable vk::DeviceSize m_index_binding_offset = 0;
	mutable vk::IndexType m_index_binding_type = vk::IndexType::eUint16;
"""
    s = s.replace(field_anchor, field_anchor + "\n" + fields, 1)

context = context_cpp.read_text(encoding="utf-8")
begin_reset_anchor = "\tm_bound_pipelines = {};"
begin_start = context.find("void CommandBuffer::Begin()")
begin_end = context.find("void CommandBuffer::End()", begin_start)
if begin_start < 0 or begin_end < 0:
    raise RuntimeError("Could not locate CommandBuffer Begin/End definitions")
begin_body = context[begin_start:begin_end]
if "m_vertex_binding_shadow_valid = false;" not in begin_body:
    if context.count(begin_reset_anchor) != 1:
        raise RuntimeError("Could not uniquely locate CommandBuffer::Begin reset")
    context = context.replace(begin_reset_anchor, begin_reset_anchor + """
	// Native vertex/index binding state is undefined for each newly begun command buffer.
	m_vertex_binding_shadow_valid = false;
	m_index_binding_shadow_valid = false;""", 1)

method_anchor = "\tvoid bindVertexBuffers2(uint32_t first, uint32_t count, const vk::Buffer* buffers,"
if "void BindVertexBuffers2Shadowed" not in s:
    if s.count(method_anchor) != 1:
        raise RuntimeError("Could not uniquely locate CommandSink vertex binding method")
    method = """	void BindVertexBuffers2Shadowed(uint32_t first, uint32_t count, const vk::Buffer* buffers,
	                                 const vk::DeviceSize* offsets, const vk::DeviceSize* sizes,
	                                 const vk::DeviceSize* strides) const {
		if (count == 0) {
			return;
		}
		bool same = m_vertex_binding_shadow_valid && m_vertex_binding_first == first &&
		            m_vertex_binding_buffers.size() == count &&
		            m_vertex_binding_sizes_null == (sizes == nullptr) &&
		            m_vertex_binding_strides_null == (strides == nullptr);
		for (uint32_t i = 0; same && i < count; i++) {
			same = m_vertex_binding_buffers[i] == buffers[i] &&
			       m_vertex_binding_offsets[i] == offsets[i] &&
			       (sizes == nullptr || m_vertex_binding_sizes[i] == sizes[i]) &&
			       (strides == nullptr || m_vertex_binding_strides[i] == strides[i]);
		}
		if (same) {
			return;
		}
		m_vertex_binding_shadow_valid = false;
		if (Encoding()) {
			m_encoder->bindVertexBuffers2(first, count, buffers, offsets, sizes, strides);
		} else {
			m_buffer.bindVertexBuffers2(first, count, buffers, offsets, sizes, strides);
		}
		m_vertex_binding_first = first;
		m_vertex_binding_sizes_null = sizes == nullptr;
		m_vertex_binding_strides_null = strides == nullptr;
		m_vertex_binding_buffers.assign(buffers, buffers + count);
		m_vertex_binding_offsets.assign(offsets, offsets + count);
		if (sizes != nullptr) {
			m_vertex_binding_sizes.assign(sizes, sizes + count);
		} else {
			m_vertex_binding_sizes.clear();
		}
		if (strides != nullptr) {
			m_vertex_binding_strides.assign(strides, strides + count);
		} else {
			m_vertex_binding_strides.clear();
		}
		m_vertex_binding_shadow_valid = true;
	}

	void BindIndexBufferShadowed(vk::Buffer buffer, vk::DeviceSize offset, vk::IndexType type) const {
		if (m_index_binding_shadow_valid && m_index_binding_buffer == buffer &&
		    m_index_binding_offset == offset && m_index_binding_type == type) {
			return;
		}
		m_index_binding_shadow_valid = false;
		if (Encoding()) {
			m_encoder->bindIndexBuffer(buffer, offset, type);
		} else {
			m_buffer.bindIndexBuffer(buffer, offset, type);
		}
		m_index_binding_buffer = buffer;
		m_index_binding_offset = offset;
		m_index_binding_type = type;
		m_index_binding_shadow_valid = true;
	}

"""
    # Insert methods into CommandBuffer immediately before its data members.
    anchor = "\tRenderContext&      m_context;"
    if s.count(anchor) != 1:
        raise RuntimeError("Could not locate CommandBuffer member block")
    s = s.replace(anchor, method + anchor, 1)

old_vertex = """		if (m_owner->Encoding()) {
			m_owner->m_encoder->bindVertexBuffers2(first, count, buffers, offsets, sizes, strides);
		} else {
			m_owner->m_buffer.bindVertexBuffers2(first, count, buffers, offsets, sizes, strides);
		}"""
new_vertex = """		m_owner->BindVertexBuffers2Shadowed(first, count, buffers, offsets, sizes, strides);"""
if old_vertex in s:
    s = s.replace(old_vertex, new_vertex, 1)
elif "m_owner->BindVertexBuffers2Shadowed(first, count, buffers, offsets, sizes, strides);" not in s:
    raise RuntimeError("Could not locate CommandSink vertex binding route")

old_index = """		if (m_owner->Encoding()) {
			m_owner->m_encoder->bindIndexBuffer(buffer, offset, type);
		} else {
			m_owner->m_buffer.bindIndexBuffer(buffer, offset, type);
		}"""
new_index = """		m_owner->BindIndexBufferShadowed(buffer, offset, type);"""
if old_index in s:
    s = s.replace(old_index, new_index, 1)
elif "m_owner->BindIndexBufferShadowed(buffer, offset, type);" not in s:
    raise RuntimeError("Could not locate CommandSink index binding route")

header.write_text(s, encoding="utf-8", newline="\n")
context_cpp.write_text(context, encoding="utf-8", newline="\n")
print("Applied ASTROHYBRID_OPT_99 binding-state diffing.")
