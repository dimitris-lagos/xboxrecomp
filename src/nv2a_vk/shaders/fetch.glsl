// The vertex arrays and constants as program.vert and fixed.vert read them:
// the batch's header at push.vertex (nv2a_vk_vtx.h). OWN_STATE: what the header says of
// an array is known: arrays(), format_of() and whole_words() are there before this.
#ifdef OWN_STATE
#define ARRAYS arrays()
#define FORMAT_OF(a) format_of(a)
#define WORD_AT(at) (whole_words(a) ? words[(at) >> 2] : word_at(at))
#else
#define ARRAYS words[push.vertex + 3u]
#define FORMAT_OF(a) words[h + 2u]
#define WORD_AT(at) word_at(at)
#endif

// A word at any byte address.
uint word_at(uint at)
{
    uint w = words[at >> 2], s = (at & 3u) * 8u;

    return s == 0u ? w : (w >> s) | (words[(at >> 2) + 1u] << (32u - s));
}

// Vertex attribute a: four words of the header. An array: its address, stride,
// type | size << 8. Otherwise the value itself.
vec4 fetch(uint a)
{
    uint h = push.vertex + 8u + 4u * a, at, kind, n, w;
    vec4 v = vec4(0.0, 0.0, 0.0, 1.0);

    if ((ARRAYS >> a & 1u) == 0u)
        return vec4(uintBitsToFloat(words[h]), uintBitsToFloat(words[h + 1u]),
                    uintBitsToFloat(words[h + 2u]), uintBitsToFloat(words[h + 3u]));
    at = words[h] + uint(gl_VertexIndex) * words[h + 1u];
    kind = FORMAT_OF(a) & 0xFFu;
    n = FORMAT_OF(a) >> 8;
    w = WORD_AT(at);
    switch (kind) {
    case 0u:                                    // D3DCOLOR
        return unpackUnorm4x8(w).zyxw;
    case 6u:                                    // packed 11:11:10
        v.x = float(bitfieldExtract(int(w), 0, 11)) / 1023.0;
        v.y = float(bitfieldExtract(int(w), 11, 11)) / 1023.0;
        v.z = float(bitfieldExtract(int(w), 22, 10)) / 511.0;
        return v;
    case 4u: {                                  // unsigned bytes
        vec4 u = unpackUnorm4x8(w);
        return vec4(u.x, n > 1u ? u.y : 0.0, n > 2u ? u.z : 0.0, n > 3u ? u.w : 1.0);
    }
    case 1u: case 5u: {                         // signed shorts
        float d = kind == 1u ? 32767.0 : 1.0;
        v.x = float(bitfieldExtract(int(w), 0, 16)) / d;
        if (n > 1u)
            v.y = float(bitfieldExtract(int(w), 16, 16)) / d;
        if (n > 2u) {
            w = WORD_AT(at + 4u);
            v.z = float(bitfieldExtract(int(w), 0, 16)) / d;
            if (n > 3u)
                v.w = float(bitfieldExtract(int(w), 16, 16)) / d;
        }
        return v;
    }
    default:                                    // floats
        v.x = uintBitsToFloat(w);
        if (n > 1u) v.y = uintBitsToFloat(WORD_AT(at + 4u));
        if (n > 2u) v.z = uintBitsToFloat(WORD_AT(at + 8u));
        if (n > 3u) v.w = uintBitsToFloat(WORD_AT(at + 12u));
        return v;
    }
}

vec4 constant(int c)
{
    uint at;

    if (c < 0 || c >= 192)
        c = 0;
    at = words[push.vertex + 2u] + 4u * uint(c);
    return vec4(uintBitsToFloat(words[at]), uintBitsToFloat(words[at + 1u]),
                uintBitsToFloat(words[at + 2u]), uintBitsToFloat(words[at + 3u]));
}
