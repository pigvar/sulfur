#version 450

#if defined(SULFUR_CUSTOM_DRAW) || defined(SULFUR_CUSTOM_POST)
#ifndef SULFUR_CUSTOM_POST
layout(location = 0) in vec3 position;
layout(location = 1) in vec4 vertex_color;
layout(location = 2) in vec2 vertex_uv;
layout(location = 0) out vec4 color;
layout(location = 1) out vec2 uv;
#endif
layout(push_constant) uniform Parameters {
    mat4 transform;
    vec4 tint;
    vec4 viewport;
    vec4 parameters;
    uvec4 metadata;
} draw;

void main()
{
#ifdef SULFUR_CUSTOM_POST
    const vec2 positions[3] = vec2[3](vec2(-1.0, -1.0), vec2(3.0, -1.0), vec2(-1.0, 3.0));
    gl_Position = draw.transform * vec4(positions[gl_VertexIndex], 0.0, 1.0);
#else
    gl_Position = draw.transform * vec4(position, 1.0);
    gl_PointSize = 1.0;
    color = vertex_color * draw.tint;
    uv = vertex_uv;
#endif
}
#elif defined(SULFUR_SHADOW_OPAQUE)
layout(location = 0) in vec3 position;
layout(push_constant) uniform ShadowParameters {
    mat4 transform;
    vec4 clip;
    uint base;
    uint srgb_attachment;
    float point_size;
} parameters;

void main()
{
    gl_Position = parameters.transform * vec4(position, 1.0);
    gl_PointSize = parameters.point_size;
}
#elif defined(SULFUR_MATERIAL)
layout(location = 0) in vec3 position;
layout(location = 1) in vec4 vertex_color;
layout(location = 2) in vec2 vertex_texcoord;
layout(location = 0) out vec4 surface_color;
layout(location = 1) out vec2 surface_uv;
#if defined(SULFUR_OPTICAL_COMPACT)
#define MATERIAL_UV_COUNT 13
#elif defined(SULFUR_OPTICAL_MAPS)
#define MATERIAL_UV_COUNT 21
#elif defined(SULFUR_PBR_LAYER_MAPS)
#define MATERIAL_UV_COUNT 17
#else
#define MATERIAL_UV_COUNT 9
#endif
#ifdef SULFUR_PACKED_MAPS
#define MATERIAL_UV_LOCATIONS 8
#else
#define MATERIAL_UV_LOCATIONS ((MATERIAL_UV_COUNT + 1) / 2)
#endif
#define MATERIAL_TANGENT_LOCATION (5 + MATERIAL_UV_LOCATIONS)
layout(location = 5) out vec4 binding_uv[MATERIAL_UV_LOCATIONS];
layout(std430, set = 0, binding = 12) readonly buffer MaterialAttributes {
    vec4 attributes[];
};
layout(std430, set = 0, binding = 0) readonly buffer MaterialData {
    vec4 material[];
};
#ifndef SULFUR_SHADOW
layout(location = 4) in float vertex_fog_depth;
layout(location = 2) out vec3 world_position;
layout(location = 4) out vec3 fog_and_transform;
#endif
#ifdef SULFUR_MATERIAL_TRADITIONAL
layout(location = 3) in vec3 vertex_normal;
layout(location = 3) out vec3 world_normal;
layout(location = MATERIAL_TANGENT_LOCATION) out vec4 world_tangent;
#endif
layout(push_constant) uniform MaterialParameters {
    mat4 transform;
    vec4 clip;
    uint base;
    uint srgb_attachment;
    float point_size;
    uint instance_data_offset;
} parameters;

void main()
{
    vec4 point = vec4(position, 1.0);
    vec3 low = vertex_color.rgb / 12.92;
    vec3 high = pow((vertex_color.rgb + 0.055) / 1.055, vec3(2.4));
    uint base = parameters.base;
    uint flags = uint(material[base + 6u].w);
    bool instanced = parameters.instance_data_offset != 0u;
    uint stride = (flags & (1u << 19u)) != 0u ? 8u : 6u;
    uint transform = base + (instanced ? parameters.instance_data_offset + stride * uint(gl_InstanceIndex) : 7u);
    vec3 world = vec3(dot(material[transform], point), dot(material[transform + 1u], point),
                      dot(material[transform + 2u], point));
    gl_Position = parameters.transform * (instanced ? vec4(world, 1.0) : point);
    gl_PointSize = parameters.point_size;
    uint extra_offset = uint(material[base + 11u].w);
    uint extra = base + extra_offset;
    surface_color = (flags & (1u << 18u)) != 0u ? vertex_color :
        vec4(mix(low, high, step(vec3(0.04045), vertex_color.rgb)), vertex_color.a);
    surface_uv = vertex_texcoord;
#ifdef SULFUR_PACKED_MAPS
    uint coordinate_sets = base + uint(material[base + 27u].z);
    uint coordinate_count = uint(material[base + 27u].w);
    for (uint pair = 0u; pair * 2u < coordinate_count; ++pair) {
        uint first = 2u * pair;
        uint first_vertex = uint(material[coordinate_sets + first / 4u][first % 4u]) + uint(gl_VertexIndex);
        uint second_vertex = uint(material[coordinate_sets + first / 4u][first % 4u + 1u]) + uint(gl_VertexIndex);
        binding_uv[pair] = vec4(attributes[first_vertex].xy, attributes[second_vertex].xy);
    }
#endif
#ifndef SULFUR_PACKED_MAPS
    if (extra_offset != 0u) {
        for (uint slot = 0u; slot < MATERIAL_UV_COUNT; ++slot) {
            uint source = slot;
#ifdef SULFUR_OPTICAL_COMPACT
            if (source >= 9u) source += 8u;
#endif
            uint offset = uint(material[extra + 3u + 3u * source].z);
            if (offset != 0u) {
                vec2 uv = attributes[offset + uint(gl_VertexIndex)].xy;
                if ((slot & 1u) == 0u) {
                    binding_uv[slot / 2u].xy = uv;
                } else {
                    binding_uv[slot / 2u].zw = uv;
                }
            }
        }
    }
#endif
#ifndef SULFUR_SHADOW
    world_position = world;
    fog_and_transform = vec3(vertex_fog_depth, float(transform & 0xffffu), float(transform >> 16u));
#endif
#ifdef SULFUR_MATERIAL_TRADITIONAL
    world_normal = vec3(dot(material[transform + 3u].xyz, vertex_normal),
                        dot(material[transform + 4u].xyz, vertex_normal),
                        dot(material[transform + 5u].xyz, vertex_normal));
    world_tangent = vec4(0);
    if (extra_offset != 0u) {
        float offset = material[extra + 27u].w;
        if (offset != 0.0) {
            vec4 tangent = attributes[uint(abs(offset)) + uint(gl_VertexIndex)];
            world_tangent = vec4(dot(material[transform].xyz, tangent.xyz),
                dot(material[transform + 1u].xyz, tangent.xyz), dot(material[transform + 2u].xyz, tangent.xyz),
                tangent.w * sign(offset));
        }
    }
#endif
}
#elif defined(SULFUR_NORMAL)
layout(location = 0) in vec3 position;
layout(location = 3) in vec3 normal;
layout(location = 0) out vec3 interpolated_normal;
layout(push_constant) uniform Parameters {
    mat4 transform;
    vec4 normal_rows[3];
    vec4 clip;
} parameters;

void main()
{
    gl_Position = parameters.transform * vec4(position, 1.0);
    gl_PointSize = 1.0;
    vec3 direction = vec3(dot(parameters.normal_rows[0].xyz, normal),
                          dot(parameters.normal_rows[1].xyz, normal),
                          dot(parameters.normal_rows[2].xyz, normal));
    float magnitude = max(abs(direction.x), max(abs(direction.y), abs(direction.z)));
    interpolated_normal = magnitude > 0.0 ? normalize(direction / magnitude) : vec3(0.0);
}
#elif defined(SULFUR_GEOMETRY)
layout(location = 0) in vec3 position;
layout(location = 1) in vec4 vertex_color;
layout(location = 0) out vec4 interpolated_color;
#ifdef SULFUR_TEXTURE
layout(location = 2) in vec2 vertex_texcoord;
layout(location = 1) out vec2 interpolated_texcoord;
#endif
layout(push_constant) uniform Parameters {
    vec4 uniform_color;
    vec4 clip;
    mat4 transform;
    uint srgb_attachment;
#ifdef SULFUR_TEXTURE
    vec4 region;
#endif
} parameters;

void main()
{
    gl_Position = parameters.transform * vec4(position, 1.0);
    gl_PointSize = 1.0;
    interpolated_color = vertex_color * parameters.uniform_color;
#ifdef SULFUR_TEXTURE
    interpolated_texcoord = vertex_texcoord;
#endif
}
#elif defined(SULFUR_PRIMITIVE)
struct Primitive {
    vec4 bounds;
    vec4 color;
    vec4 detail;
    vec4 extra;
    vec4 clip;
};
layout(std430, set = 0, binding = 0) readonly buffer Primitives {
    Primitive primitives[];
};
layout(location = 0) flat out uint primitive_index;
layout(push_constant) uniform Parameters {
    uint srgb_attachment;
    uint capture_x;
    uint capture_y;
    float capture_scale;
    float capture_center_x;
    float capture_center_y;
} parameters;

void main()
{
    const vec2 corners[6] = vec2[6](vec2(0.0, 0.0), vec2(1.0, 0.0), vec2(0.0, 1.0),
                                    vec2(0.0, 1.0), vec2(1.0, 0.0), vec2(1.0, 1.0));
    primitive_index = uint(gl_VertexIndex) / 6u;
    vec4 bounds = primitives[primitive_index].bounds;
    vec4 clip = primitives[primitive_index].clip;
    uint kind = uint(primitives[primitive_index].extra.x + 0.5);
    vec2 low = bounds.xy;
    vec2 high = bounds.xy + bounds.zw;
    vec2 margin = vec2(0.5);
    if (kind == 2u) {
        low = min(bounds.xy, bounds.zw);
        high = max(bounds.xy, bounds.zw);
        margin = vec2(primitives[primitive_index].detail.x * 0.5 + 0.5);
    } else if (kind == 3u) {
        high = bounds.zw;
        margin = vec2(1.0);
    } else if (kind == 4u) {
        vec2 radius = max(bounds.zw * 0.5, vec2(0.0001));
        high = bounds.xy + 2.0 * radius;
        margin = 0.5 * radius / min(radius.x, radius.y);
    }
    low = max(low - margin, clip.xy);
    high = max(min(high + margin, clip.zw), low);
    vec2 center = vec2(parameters.capture_center_x, parameters.capture_center_y);
    vec2 origin = center + vec2(parameters.capture_x, parameters.capture_y);
    low = floor((low - center) * parameters.capture_scale + origin);
    high = ceil((high - center) * parameters.capture_scale + origin);
    vec2 pixel = clamp(mix(low, high, corners[gl_VertexIndex % 6]), vec2(0.0), 2.0 * origin);
    gl_Position = vec4(pixel / origin - 1.0, 0.0, 1.0);
}
#else
void main()
{
    vec2 positions[3] = vec2[3](vec2(-1.0, -1.0), vec2(3.0, -1.0),
                                vec2(-1.0, 3.0));
    gl_Position = vec4(positions[gl_VertexIndex], 0.0, 1.0);
}
#endif
