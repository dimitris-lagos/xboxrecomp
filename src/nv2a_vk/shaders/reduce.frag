// What motion.frag wrote of the title's scene, which has two samples to a pixel's width,
// brought to the picture's size: of the nearest of a pixel's samples.
#version 460

layout(set = 0, binding = 0) uniform sampler2D motion;
layout(set = 0, binding = 1) uniform sampler2D news;
layout(set = 0, binding = 2) uniform sampler2D depth;

layout(push_constant) uniform Push {
    ivec2 size;         // the picture's
    ivec2 large;        // and what the upscaler makes of it
};

layout(location = 0) out vec2 o_motion;
layout(location = 1) out float o_new;
layout(location = 2) out float o_depth;

void main()
{
    ivec2 per = max(textureSize(depth, 0) / size, ivec2(1)), at = ivec2(gl_FragCoord.xy) * per;

    o_motion = vec2(0.0);
    o_new = 0.0;
    o_depth = -1.0;
    for (int y = 0; y < per.y; y++)
        for (int x = 0; x < per.x; x++) {
            ivec2 p = at + ivec2(x, y);
            float d = texelFetch(depth, p, 0).x;

            o_new = max(o_new, texelFetch(news, p, 0).x);
            if (d > o_depth) {
                o_depth = d;
                o_motion = texelFetch(motion, p, 0).xy;
            }
        }

    // A pixel of the large picture that comes from outside has nothing of the frames before.
    // FSR sees that for each of them, but takes how much those frames count from the pixels
    // here; and where one of these comes from inside, its large ones at the picture's edge were
    // mixed with black: dashes along the edge. So these count as new, those next to them too,
    // as FSR reads between two. Not for less than reaches the outermost large pixel. The
    // motion is that of the nearest of the pixels around, as FSR takes it.
    ivec2 last = textureSize(depth, 0) - 1, q = ivec2(-1);
    float nearest = o_depth;

    for (int y = -per.y; y < 2 * per.y; y++)
        for (int x = -per.x; x < 2 * per.x; x++) {
            ivec2 p = clamp(at + ivec2(x, y), ivec2(0), last);
            float d = texelFetch(depth, p, 0).x;

            if (d > nearest) {
                nearest = d;
                q = p;
            }
        }

    vec2 by = (q.x < 0 ? o_motion : texelFetch(motion, q, 0).xy) * vec2(size);
    vec2 from = gl_FragCoord.xy + by, least = 0.5 * vec2(size) / vec2(large);

    if (any(lessThan(mix(vec2(1.0), from, lessThan(by, -least)), vec2(1.0)))
        || any(lessThan(mix(vec2(1.0), vec2(size) - from, greaterThan(by, least)), vec2(1.0))))
        o_new = 1.0;
}
