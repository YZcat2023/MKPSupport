///|/ Copyright (c) Prusa Research 2023 Enrico Turri @enricoturri1966, Pavel Mikuš @Godrak
///|/
///|/ libvgcode is released under the terms of the AGPLv3 or higher
///|/
#ifndef VGCODE_SHADERS_BOX_HPP
#define VGCODE_SHADERS_BOX_HPP

namespace libvgcode {

// ORCA: MKPSupport - the inner and the outer walls are drawn as the bar the filament really is: the
// rounded rectangle of the extrusion cross-section, laid along the path, mitred where the path turns
// and closed by a rounded nose where it stops. Every other feature keeps the ribbon the preview has
// always drawn, in Segments_Vertex_Shader, which stays untouched.
//
// The geometry comes from the 26 vertices of SegmentTemplate's box layout:
//   0..3   the four corners of the section at the start of the segment
//   4..7   the same four at its end
//   8..16  two rings and a tip that close the start
//   17..25 the same for the end
static const char* Segments_Box_Vertex_Shader = R"GLSL(
#version 150
uniform vec3 light_top_dir;
uniform float gloss_strength;
uniform mat4 view_matrix;
uniform mat4 projection_matrix;
uniform vec3 camera_position;
uniform samplerBuffer position_tex;
uniform samplerBuffer height_width_angle_tex;
uniform samplerBuffer color_tex;
uniform usamplerBuffer segment_index_tex;
uniform bool reverse_order;
uniform int instances_count;
uniform int first_instance;
uniform vec4 clipping_plane;
uniform ivec2 lit_layers;
uniform int grey_below_layer;
uniform float dim_brightness;
uniform int kept_vertex;
in int vertex_id;
out vec3 world_position;
out vec3 color;
out vec3 color_base_out;
out vec2 segment_uv;
out vec3 segment_right_dir;
out vec3 segment_up_dir;
out float segment_cap;
out float segment_cap_s;
out float segment_turn_a;
out float segment_turn_b;
out float segment_t;
out float segment_len;
out float segment_half_w;
out vec3 cut_color_direct;
flat out int segment_id;
flat out float alpha;
const float light_top_diffuse = 0.6 * 0.8;
const float light_top_specular = 0.6 * 0.25;
const float light_top_shininess = 20.0;
const vec3  light_front_dir = vec3(0.6985074, 0.1397015, 0.6985074);
const float light_front_diffuse = 0.6 * 0.2;
const float ambient = 0.2;
const float emission = 0.15;
const vec3 UP = vec3(0, 0, 1);
vec3 decode_color(vec3 color, int id, int layer) {
  vec3 rgb = round(255.0 * color);
  if (id != kept_vertex && layer != lit_layers.x && layer != lit_layers.y) {
    if (dim_brightness >= 0.0)
      rgb = floor(rgb * dim_brightness);
    else if (layer < grey_below_layer)
      rgb = vec3(64.0);
  }
  float f = 1.0 / 255.0f;
  return f * rgb;
}
float direct_lighting(vec3 eye_position, vec3 eye_normal) {
  float top_diffuse = light_top_diffuse * max(dot(eye_normal, light_top_dir), 0.0);
  float front_diffuse = light_front_diffuse * max(dot(eye_normal, light_front_dir), 0.0);
  float top_specular = light_top_specular * pow(max(dot(-normalize(eye_position), reflect(-light_top_dir, eye_normal)), 0.0), light_top_shininess);
  return top_diffuse + front_diffuse + top_specular;
}
float diffuse_lighting(vec3 eye_normal) {
  return light_top_diffuse * max(dot(eye_normal, light_top_dir), 0.0) + light_front_diffuse * max(dot(eye_normal, light_front_dir), 0.0);
}
void main() {
  int instance = first_instance + (reverse_order ? instances_count - 1 - gl_InstanceID : gl_InstanceID);
  int id_a = int(texelFetch(segment_index_tex, instance).r);
  alpha = texelFetch(color_tex, id_a).a;
  int id_b = id_a + 1;
  vec3 pos_a = texelFetch(position_tex, id_a).xyz;
  vec3 pos_b = texelFetch(position_tex, id_b).xyz;
  vec3 line = pos_b - pos_a;
  float line_len = length(line);
  vec3 line_dir = line_len < 1e-4 ? vec3(1.0, 0.0, 0.0) : line / line_len;
  vec3 line_right_dir = abs(dot(line_dir, UP)) > 0.9 ? normalize(cross(vec3(1, 0, 0), line_dir)) : normalize(cross(line_dir, UP));
  vec3 line_up_dir = normalize(cross(line_right_dir, line_dir));
  // ORCA: the half the w of a position carries marks a joint, see extract_pos_and_or_hwa().
  int pos_count = textureSize(position_tex);
  bool has_prev = id_a > 0 && fract(texelFetch(position_tex, id_a).w) > 0.25;
  vec3 prev_dir = vec3(0.0);
  if (has_prev) {
    prev_dir = pos_a - texelFetch(position_tex, id_a - 1).xyz;
    // past the vertex repeated in place that starts a split path
    if (dot(prev_dir, prev_dir) < 1e-4 && id_a > 1)
      prev_dir = pos_a - texelFetch(position_tex, id_a - 2).xyz;
    has_prev = dot(prev_dir, prev_dir) > 1e-8;
  }
  bool has_next = id_b + 1 < pos_count && fract(texelFetch(position_tex, id_b).w) > 0.25;
  vec3 next_dir = vec3(0.0);
  if (has_next) {
    next_dir = texelFetch(position_tex, id_b + 1).xyz - pos_b;
    if (dot(next_dir, next_dir) < 1e-4 && id_b + 2 < pos_count)
      next_dir = texelFetch(position_tex, id_b + 2).xyz - pos_b;
    has_next = dot(next_dir, next_dir) > 1e-8;
  }
  bool is_cap = vertex_id >= 8;
  bool at_start = vertex_id < 4 || (is_cap && vertex_id <= 16);
  int cap_index = is_cap ? vertex_id - (at_start ? 8 : 17) : 0;
  int corner = is_cap ? (cap_index & 3) : (vertex_id & 3);
  int cap_ring = is_cap ? (cap_index / 4) : 0;
  float corner_right = (corner == 1 || corner == 2) ? 1.0 : -1.0;
  float corner_up = (corner >= 2) ? 1.0 : -1.0;
  // ORCA: the nose is a quarter turn of two rings and a tip, so it reads round and not cut off.
  float radial = 1.0;
  float axial = 0.0;
  if (is_cap) {
    if (cap_ring == 0) {
      radial = 0.8660254;
      axial = 0.5;
    }
    else if (cap_ring == 1) {
      radial = 0.5;
      axial = 0.8660254;
    }
    else {
      radial = 0.0;
      axial = 1.0;
    }
  }
  int end_id = at_start ? id_a : id_b;
  vec4 hwa = texelFetch(height_width_angle_tex, end_id);
  float half_height = 0.5 * hwa.x;
  float half_width = 0.5 * hwa.y;
  bool joint_here = at_start ? has_prev : has_next;
  // ORCA: at a joint the end is cut on the bisector plane of the turn, so the nose collapses onto
  // the section and the mitre below places it.
  if (is_cap && joint_here) {
    radial = 1.0;
    axial = 0.0;
  }
  float nose_len = 0.85 * half_width;
  vec3 endpoint = at_start ? pos_a : pos_b;
  float axial_sign = at_start ? -1.0 : 1.0;
  vec3 section = corner_right * half_width * line_right_dir + corner_up * half_height * line_up_dir;
  vec3 pos = endpoint + radial * section + axial_sign * (axial * nose_len) * line_dir;
  // ORCA: MKPSupport - two beads of one wall meet on the bisector plane of the turn: each corner of
  // the end face slides along the bead until it reaches that plane. That is the mitre of a picture
  // frame, and it neither leaves a notch nor adds material.
  if (joint_here) {
    vec3 neighbour = normalize(at_start ? prev_dir : next_dir);
    vec3 bisector = at_start ? neighbour + line_dir : line_dir + neighbour;
    float bisector_len = length(bisector);
    if (bisector_len > 1e-4) {
      vec3 bisector_dir = bisector / bisector_len;
      float along = dot(line_dir, bisector_dir);
      if (along > 0.2) {
        float slide = clamp(dot(section, bisector_dir) / along, -4.0 * half_width, 4.0 * half_width);
        pos -= line_dir * slide;
      }
    }
  }
  float turn_a = 0.0;
  if (has_prev) {
    vec3 d = normalize(prev_dir);
    turn_a = atan(dot(cross(line_dir, d), UP), dot(line_dir, d));
  }
  float turn_b = 0.0;
  if (has_next) {
    vec3 d = normalize(next_dir);
    turn_b = atan(dot(cross(line_dir, d), UP), dot(line_dir, d));
  }
  vec3 eye_position = (view_matrix * vec4(pos, 1.0)).xyz;
  eye_position.z += hwa.w;
  world_position = pos;
  segment_id = id_a;
  segment_uv = vec2(corner_right, corner_up);
  segment_cap = (at_start ? -1.0 : 1.0) * axial;
  segment_cap_s = radial;
  segment_right_dir = line_right_dir;
  segment_up_dir = line_up_dir;
  segment_turn_a = turn_a;
  segment_turn_b = turn_b;
  segment_t = at_start ? 0.0 : 1.0;
  segment_len = line_len;
  segment_half_w = half_width;
  vec3 color_base = decode_color(texelFetch(color_tex, end_id).rgb, end_id, int(texelFetch(position_tex, end_id).w));
  color = color_base * (ambient + emission);
  color_base_out = color_base;
  vec3 cut_normal = mat3(view_matrix) * -clipping_plane.xyz;
  cut_color_direct = clipping_plane.xyz == vec3(0.0) ? vec3(0.0) :
    color_base * ((alpha < 1.0 || gloss_strength > 0.0) ? diffuse_lighting(cut_normal) : direct_lighting(eye_position, cut_normal));
  gl_Position = projection_matrix * vec4(eye_position, 1.0);
}
)GLSL";

// ORCA: MKPSupport - the shading of the bars. The face of the extrusion stays flat, only the last
// BEVEL_WIDTH of it towards each edge rolls off to the diagonal where a chamfer would be, so the bar
// reads sharp while its edges still catch the light, and the nose rolls round.
static const char* Segments_Box_Fragment_Shader = R"GLSL(
#version 150
uniform vec3 light_top_dir;
uniform sampler2D shadow_map;
uniform mat4 shadow_light_vp;
uniform float shadow_intensity;
uniform float shadow_map_texel;
uniform float exposure;
uniform float saturation;
uniform vec4 clipping_plane;
uniform mat4 view_matrix;
uniform mat4 projection_matrix;
uniform vec3 camera_position;
uniform samplerBuffer position_tex;
uniform samplerBuffer height_width_angle_tex;
uniform float gloss_strength;
uniform int oit_pass;
uniform sampler2D opaque_depth;
uniform sampler2D front_depth;
uniform vec2 oit_depth_range;
const float GLOSS_SHININESS = 80.0;
const vec3 UP = vec3(0, 0, 1);
const vec3 LUMA = vec3(0.2126, 0.7152, 0.0722);
const float light_top_diffuse = 0.6 * 0.8;
const float light_top_specular = 0.6 * 0.25;
const float light_top_shininess = 20.0;
const vec3  light_front_dir = vec3(0.6985074, 0.1397015, 0.6985074);
const float light_front_diffuse = 0.6 * 0.2;
const float BEVEL_WIDTH = 0.6;
in vec3 color;
in vec3 color_base_out;
in vec2 segment_uv;
in vec3 segment_right_dir;
in vec3 segment_up_dir;
in float segment_cap;
in float segment_cap_s;
in float segment_turn_a;
in float segment_turn_b;
in float segment_t;
in float segment_len;
in float segment_half_w;
in vec3 world_position;
flat in int segment_id;
in vec3 cut_color_direct;
flat in float alpha;
out vec4 fragment_color;
out float oit_reveal;
out vec4 oit_front;
float direct_lighting(vec3 eye_position, vec3 eye_normal) {
  float top_diffuse = light_top_diffuse * max(dot(eye_normal, light_top_dir), 0.0);
  float front_diffuse = light_front_diffuse * max(dot(eye_normal, light_front_dir), 0.0);
  float top_specular = light_top_specular * pow(max(dot(-normalize(eye_position), reflect(-light_top_dir, eye_normal)), 0.0), light_top_shininess);
  return top_diffuse + front_diffuse + top_specular;
}
float diffuse_lighting(vec3 eye_normal) {
  return light_top_diffuse * max(dot(eye_normal, light_top_dir), 0.0) + light_front_diffuse * max(dot(eye_normal, light_front_dir), 0.0);
}
// ORCA: MKPSupport - the rounded rectangle the extrusion really is, as a normal. Bevel from the
// position across the section, never from a neighbour, so every layer of a wall shades alike.
vec3 extrusion_normal() {
  vec2 a = abs(segment_uv);
  vec2 q = clamp((a - (1.0 - BEVEL_WIDTH)) / BEVEL_WIDTH, 0.0, 1.0);
  q = q * q * (3.0 - 2.0 * q);
  vec2 n = vec2(q.x * sign(segment_uv.x), q.y * sign(segment_uv.y));
  float len = length(n);
  vec3 face = len > 1e-4 ? (segment_right_dir * n.x + segment_up_dir * n.y) / len : segment_up_dir;
  // ORCA: roll the normal about the vertical while a corner is approached, over a short stretch of
  // the path, so a turn shades as a rounded corner of the bead instead of a knife edge.
  float da = segment_t * segment_len;
  float db = (1.0 - segment_t) * segment_len;
  float corner_r = 1.5 * segment_half_w;
  float wa = abs(segment_turn_a) > 1e-4 ? 1.0 - smoothstep(0.0, corner_r, da) : 0.0;
  float wb = abs(segment_turn_b) > 1e-4 ? 1.0 - smoothstep(0.0, corner_r, db) : 0.0;
  float phi = 0.5 * (segment_turn_a * wa + segment_turn_b * wb);
  if (abs(phi) > 1e-5) {
    vec3 ax = normalize(segment_up_dir);
    float ct = cos(phi);
    float st = sin(phi);
    face = face * ct + cross(ax, face) * st + ax * dot(ax, face) * (1.0 - ct);
  }
  // ORCA: the nose turns its normal along the axis of the bead, which rounds the end off.
  float cap_tip = abs(segment_cap);
  if (cap_tip > 1e-4) {
    vec3 axis = cross(segment_up_dir, segment_right_dir) * sign(segment_cap);
    vec2 cap_cs = normalize(vec2(segment_cap_s, cap_tip));
    face = normalize(face * cap_cs.x + axis * cap_cs.y);
  }
  return face;
}
float shadow_shade(vec3 position, vec3 normal) {
  if (shadow_intensity <= 0.0)
    return 1.0;
  vec4 lp = shadow_light_vp * vec4(position, 1.0);
  vec3 proj = lp.xyz / lp.w;
  proj = proj * 0.5 + 0.5;
  if (proj.z > 1.0)
    return 1.0;
  float NdotL = dot(normalize(normal), light_top_dir);
  float bias = mix(0.0004, 0.004, clamp(1.0 - NdotL, 0.0, 1.0));
  float sum = 0.0;
  for (int x = -2; x <= 2; ++x) {
    for (int y = -2; y <= 2; ++y) {
      float closest = texture(shadow_map, proj.xy + vec2(float(x), float(y)) * shadow_map_texel).r;
      sum += (proj.z - bias > closest) ? 1.0 : 0.0;
    }
  }
  return 1.0 - shadow_intensity * (sum / 25.0);
}
// ORCA: section view - where the view ray meets the plane, if inside the rounded section of the bar
bool find_cut(out vec3 cut) {
  vec3 ray = projection_matrix[3][3] == 1.0 ? -vec3(view_matrix[0][2], view_matrix[1][2], view_matrix[2][2]) :
                                             normalize(world_position - camera_position);
  float approach = dot(clipping_plane.xyz, ray);
  if (approach <= 0.0)
    return false;
  cut = world_position - dot(vec4(world_position, 1.0), clipping_plane) / approach * ray;
  vec3 pos_a = texelFetch(position_tex, segment_id).xyz;
  vec3 line = texelFetch(position_tex, segment_id + 1).xyz - pos_a;
  float length_sq = dot(line, line);
  float along = length_sq < 1e-8 ? -1.0 : dot(cut - pos_a, line) / length_sq;
  if (along < 0.0 || along > 1.0)
    return false;
  vec3 line_dir = line * inversesqrt(length_sq);
  vec3 right_dir = abs(dot(line_dir, UP)) > 0.9 ? normalize(cross(vec3(1, 0, 0), line_dir)) : normalize(cross(line_dir, UP));
  vec3 offset = cut - pos_a - along * line;
  vec2 half_height_width = 0.5 * mix(texelFetch(height_width_angle_tex, segment_id).xy,
                                     texelFetch(height_width_angle_tex, segment_id + 1).xy, along);
  vec2 sec = vec2(dot(offset, right_dir) / half_height_width.y, dot(offset, cross(right_dir, line_dir)) / half_height_width.x);
  return max(abs(sec.x), abs(sec.y)) <= 1.0;
}
void main() {
  if (oit_pass != 0 && gl_FragCoord.z > texelFetch(opaque_depth, ivec2(gl_FragCoord.xy), 0).r)
    discard;
  if (oit_pass == 1) {
    vec3 cut;
    if (dot(vec4(world_position, 1.0), clipping_plane) < 0.0 && !find_cut(cut))
      discard;
    fragment_color = vec4(gl_FragCoord.z);
    return;
  }
  vec3 c;
  vec3 position = world_position;
  vec3 normal = extrusion_normal();
  bool cut_face = false;
  float shade;
  if (dot(vec4(world_position, 1.0), clipping_plane) >= 0.0) {
    shade = shadow_shade(position, normal);
    vec3 eye_normal = (view_matrix * vec4(normal, 0.0)).xyz;
    vec3 eye_position = (view_matrix * vec4(position, 1.0)).xyz;
    float direct = (alpha < 1.0 || gloss_strength > 0.0) ? diffuse_lighting(eye_normal) : direct_lighting(eye_position, eye_normal);
    c = color + color_base_out * (direct * shade);
  }
  else {
    if (!find_cut(position))
      discard;
    cut_face = true;
    normal = mat3(view_matrix) * -clipping_plane.xyz;
    shade = shadow_shade(position, normal);
    c = color + cut_color_direct * shade;
  }
  c *= exposure;
  c = mix(vec3(dot(c, LUMA)), c, saturation);
  // ORCA: the highlight takes the normal of the rounded section, smooth across a joint, and fades
  // out over the nose of a path end, whose normal runs along the bead.
  float gloss = 0.0;
  if (gloss_strength > 0.0) {
    vec3 across = normalize(normal);
    vec3 start = texelFetch(position_tex, segment_id).xyz;
    vec3 line = texelFetch(position_tex, segment_id + 1).xyz - start;
    float length_sq = dot(line, line);
    if (!cut_face && length_sq > 1e-8) {
      float t = clamp(dot(position - start, line) / length_sq, 0.0, 1.0);
      vec2 half_height_width = 0.5 * mix(texelFetch(height_width_angle_tex, segment_id).xy, texelFetch(height_width_angle_tex, segment_id + 1).xy, t);
      vec3 radial = position - start - t * line;
      vec3 n = vec3(radial.xy / (half_height_width.y * half_height_width.y), radial.z / (half_height_width.x * half_height_width.x));
      n = dot(n, n) > 1e-12 ? normalize(n) : UP;
      across = mat3(view_matrix) * (n - dot(n, line) / length_sq * line);
    }
    vec3 v = projection_matrix[3][3] == 1.0 ? vec3(0.0, 0.0, 1.0) : -normalize((view_matrix * vec4(position, 1.0)).xyz);
    gloss = dot(across, across) > 1e-8 ? gloss_strength * dot(across, across) * pow(max(dot(v, reflect(-light_top_dir, normalize(across))), 0.0), GLOSS_SHININESS) * shade : 0.0;
  }
  gloss *= 1.0 - 0.9 * abs(segment_cap);
  if (alpha == 1.0) {
    fragment_color = vec4(clamp(c + gloss, 0.0, 1.0), 1.0);
    return;
  }
  fragment_color = vec4(clamp(c, 0.0, 1.0) * alpha + gloss, alpha);
  if (oit_pass != 2)
    return;
  if (gl_FragCoord.z <= texelFetch(front_depth, ivec2(gl_FragCoord.xy), 0).r) {
    oit_front = fragment_color;
    fragment_color = vec4(0.0);
    oit_reveal = 0.0;
    return;
  }
  float z = clamp((-(view_matrix * vec4(position, 1.0)).z - oit_depth_range.x) / (oit_depth_range.y - oit_depth_range.x), 0.0, 1.0);
  fragment_color *= alpha * max(pow(1.0 - z, 3.0), 1e-2);
  oit_reveal = -log(1.0 - alpha);
  oit_front = vec4(0.0);
}
)GLSL";

} // namespace libvgcode

#endif // VGCODE_SHADERS_BOX_HPP