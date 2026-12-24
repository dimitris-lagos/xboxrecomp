// SMAA's own file, for a compute pass: its pixel shaders return no edge where they
// would discard.
#define SMAA_GLSL_4
#define SMAA_PRESET_HIGH
#define SMAA_RT_METRICS size
#define discard return vec2(0.0)
#include "../smaa/SMAA.hlsl"
