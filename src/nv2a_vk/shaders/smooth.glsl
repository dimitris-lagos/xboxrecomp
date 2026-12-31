// What the passes of nv2a_vk_smooth.c share.
layout(local_size_x = 8, local_size_y = 8) in;
layout(set = 0, binding = 3, rgba8) uniform writeonly image2D result;
layout(push_constant) uniform Size {
    vec4 size;                  // 1 / width, 1 / height, width, height
};
