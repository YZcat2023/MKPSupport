///|/ Copyright (c) Prusa Research 2023 Enrico Turri @enricoturri1966, Pavel Mikuš @Godrak
///|/
///|/ libvgcode is released under the terms of the AGPLv3 or higher
///|/
#ifndef VGCODE_SEGMENTTEMPLATE_HPP
#define VGCODE_SEGMENTTEMPLATE_HPP

#include <cstddef>

namespace libvgcode {

class SegmentTemplate
{
public:
    SegmentTemplate() = default;
    ~SegmentTemplate() { shutdown(); }
    SegmentTemplate(const SegmentTemplate& other) = delete;
    SegmentTemplate(SegmentTemplate&& other) = delete;
    SegmentTemplate& operator = (const SegmentTemplate& other) = delete;
    SegmentTemplate& operator = (SegmentTemplate&& other) = delete;

    //
    // Initialize gpu buffers.
    // The default template is the eight corners the preview's ribbon shader knows how to place.
    // ORCA: MKPSupport - the walls take the box template, the twenty-six vertices of a bar with a
    // rounded nose at each end, see Segments_Box_Vertex_Shader.
    //
    void init();
    void init_box();
    //
    // Release gpu buffers.
    //
    void shutdown();
    void render(size_t count);

    //
    // Return the size of the data sent to gpu, in bytes.
    //
    size_t size_in_bytes_gpu() const { return m_size_in_bytes_gpu; }

private:
    void init_layout(const void* vertex_data, size_t vertex_size, size_t vertex_count,
                     const void* index_data, size_t index_size, size_t index_count);

    //
    // gpu buffers ids.
    //
    unsigned int m_vao_id{ 0 };
    unsigned int m_vbo_id{ 0 };
    unsigned int m_ibo_id{ 0 };
    // ORCA: MKPSupport - the count of the indices of the layout in use.
    size_t m_indices_count{ 0 };
    //
    // Size of the data sent to gpu, in bytes.
    //
    size_t m_size_in_bytes_gpu{ 0 };
};

} // namespace libvgcode

#endif // VGCODE_SEGMENTTEMPLATE_HPP