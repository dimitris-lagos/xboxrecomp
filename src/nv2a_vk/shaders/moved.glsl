// What the scene's draws write for an upscaler, made again with own.vert's MOTION.
layout(location = 13) in vec3 now;      // own.vert's
layout(location = 14) in vec3 was;

layout(location = 0) out vec2 o_motion;     // where it was less where it is, in pictures
layout(location = 1) out float o_new;       // how little of the frames before counts
layout(location = 2) out float o_depth;     // 1 / w

// `near`: 1 / w of what is drawn here.
void moved(float near)
{
    bool known = push.before != ~0u && was.z > 0.0 && now.z > 0.0;
    vec2 by = known ? was.xy / was.z - now.xy / now.z : vec2(0.0);

    known = known && all(lessThan(abs(by), vec2(2.0)));
    o_motion = known ? by : vec2(0.0);
    o_new = known ? 0.0 : 1.0;        // less lets through what lay there before
    o_depth = near;
}
