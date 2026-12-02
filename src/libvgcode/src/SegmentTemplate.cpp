///|/ Copyright (c) Prusa Research 2023 Enrico Turri @enricoturri1966, Pavel Mikuš @Godrak
///|/
///|/ libvgcode is released under the terms of the AGPLv3 or higher
///|/
#include "SegmentTemplate.hpp"
#include "OpenGLUtils.hpp"

#include <cstddef>
#include <cstdint>
#include <array>

namespace libvgcode {

//|     /1-------6\     |
//|    / |       | \    |
//|   2--0-------5--7   |
//|    \ |       | /    |
//|      3-------4      | 
// The eight corners the vertex shader knows how to place. Each is sent once and
// referenced by INDEX_DATA below, so the post-transform cache can reuse it across
// the triangles that share it: the shader runs 8 times per segment instead of 24.
// ORCA: 32-bit, as Metal takes only vertex strides that are a multiple of 4 bytes, and
// the OpenGL driver Parallels Desktop builds on it draws no segment from packed uint8 ones.
static constexpr const std::array<uint32_t, 8> VERTEX_DATA = { 0, 1, 2, 3, 4, 5, 6, 7 };

// 16-bit indices: GCN 1/2 GPUs have no 8-bit index support, and some of their drivers
// emulate it wrongly in instanced draws.
static constexpr const std::array<uint16_t, 24> INDEX_DATA = {
    0, 1, 2, // front spike
    0, 2, 3, // front spike
    0, 3, 4, // right/bottom body 
    0, 4, 5, // right/bottom body 
    0, 5, 6, // left/top body 
    0, 6, 1, // left/top body 
    5, 4, 7, // back spike
    5, 7, 6, // back spike
};

// ORCA: MKPSupport - the walls' bar: 0..3 the four corners of the section at the start of the
// segment, 4..7 the same at its end, 8..16 two rings and a tip that close the start, 17..25 the
// same for the end. Drawn by its own program, Segments_Box_Vertex_Shader, over its own run of the
// enabled segments, so the ribbon every other feature uses stays exactly as it was.
//|   1--------2 5--------6
//|   |        | |        |
//|   |   A    | |   B    |   A = 0..3, B = 4..7, each the four corners
//|   |        | |        |   of the extrusion cross-section, in the
//|   0--------3 4--------7   same (right, up) order at both ends
static constexpr const std::array<uint32_t, 26> VERTEX_DATA_BOX = {
    0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, 16, 17, 18, 19, 20, 21, 22, 23, 24, 25
};

static constexpr const std::array<uint16_t, 144> INDEX_DATA_BOX = {
    0, 1, 5, 0, 5, 4, 1, 2, 6, 1, 6, 5,
    2, 3, 7, 2, 7, 6, 3, 0, 4, 3, 4, 7,
    0, 1, 9, 0, 9, 8, 1, 2, 10, 1, 10, 9,
    2, 3, 11, 2, 11, 10, 3, 0, 8, 3, 8, 11,
    8, 9, 13, 8, 13, 12, 9, 10, 14, 9, 14, 13,
    10, 11, 15, 10, 15, 14, 11, 8, 12, 11, 12, 15,
    12, 13, 16, 13, 14, 16, 14, 15, 16, 15, 12, 16,
    4, 5, 18, 4, 18, 17, 5, 6, 19, 5, 19, 18,
    6, 7, 20, 6, 20, 19, 7, 4, 17, 7, 17, 20,
    17, 18, 22, 17, 22, 21, 18, 19, 23, 18, 23, 22,
    19, 20, 24, 19, 24, 23, 20, 17, 21, 20, 21, 24,
    21, 22, 25, 22, 23, 25, 23, 24, 25, 24, 21, 25,
};

void SegmentTemplate::init()
{
    init_layout(VERTEX_DATA.data(), sizeof(uint32_t), VERTEX_DATA.size(),
                INDEX_DATA.data(), sizeof(uint16_t), INDEX_DATA.size());
}

void SegmentTemplate::init_box()
{
    init_layout(VERTEX_DATA_BOX.data(), sizeof(uint32_t), VERTEX_DATA_BOX.size(),
                INDEX_DATA_BOX.data(), sizeof(uint16_t), INDEX_DATA_BOX.size());
}

void SegmentTemplate::init_layout(const void* vertex_data, size_t vertex_size, size_t vertex_count,
                                  const void* index_data, size_t index_size, size_t index_count)
{
    if (m_vao_id != 0)
        return;

    m_indices_count = index_count;
    m_size_in_bytes_gpu += vertex_count * vertex_size + index_count * index_size;

    int curr_vertex_array;
    glsafe(glGetIntegerv(GL_VERTEX_ARRAY_BINDING, &curr_vertex_array));
    int curr_array_buffer;
    glsafe(glGetIntegerv(GL_ARRAY_BUFFER_BINDING, &curr_array_buffer));

    glsafe(glGenVertexArrays(1, &m_vao_id));
    glsafe(glBindVertexArray(m_vao_id));

    glsafe(glGenBuffers(1, &m_vbo_id));
    glsafe(glBindBuffer(GL_ARRAY_BUFFER, m_vbo_id));
    glsafe(glBufferData(GL_ARRAY_BUFFER, vertex_count * vertex_size, vertex_data, GL_STATIC_DRAW));
    glsafe(glEnableVertexAttribArray(0));
#ifdef ENABLE_OPENGL_ES
    glsafe(glVertexAttribPointer(0, 1, GL_UNSIGNED_INT, GL_FALSE, 0, (const void*)0));
#else
    glsafe(glVertexAttribIPointer(0, 1, GL_UNSIGNED_INT, 0, (const void*)0));
#endif // ENABLE_OPENGL_ES

    // The element buffer binding is part of the vao state, so it is left bound here
    // and restored together with the vao.
    glsafe(glGenBuffers(1, &m_ibo_id));
    glsafe(glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, m_ibo_id));
    glsafe(glBufferData(GL_ELEMENT_ARRAY_BUFFER, index_count * index_size, index_data, GL_STATIC_DRAW));

    glsafe(glBindBuffer(GL_ARRAY_BUFFER, curr_array_buffer));
    glsafe(glBindVertexArray(curr_vertex_array));
}

void SegmentTemplate::shutdown()
{
    if (m_ibo_id != 0) {
        glsafe(glDeleteBuffers(1, &m_ibo_id));
        m_ibo_id = 0;
    }
    if (m_vbo_id != 0) {
        glsafe(glDeleteBuffers(1, &m_vbo_id));
        m_vbo_id = 0;
    }
    if (m_vao_id != 0) {
        glsafe(glDeleteVertexArrays(1, &m_vao_id));
        m_vao_id = 0;
    }

    m_indices_count = 0;
    m_size_in_bytes_gpu = 0;
}

void SegmentTemplate::render(size_t count)
{
    if (m_vao_id == 0 || m_vbo_id == 0 || m_ibo_id == 0 || count == 0)
        return;

    int curr_vertex_array;
    glsafe(glGetIntegerv(GL_VERTEX_ARRAY_BINDING, &curr_vertex_array));

    glsafe(glBindVertexArray(m_vao_id));
    glsafe(glDrawElementsInstanced(GL_TRIANGLES, static_cast<GLsizei>(m_indices_count), GL_UNSIGNED_SHORT,
                                   nullptr, static_cast<GLsizei>(count)));
    glsafe(glBindVertexArray(curr_vertex_array));
}

} // namespace libvgcode