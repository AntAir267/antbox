// The FSR passes' parameters (BO-136 films, BO-245 textures: both run
// these passes). Own code, MIT.
#version 450
layout(push_constant) uniform UpParams {
    ivec2 origin;   // the chunk's first thread in the dispatch's domain (films: 0)
    ivec2 size;     // the input image's size
    ivec2 wrap;     // per axis: 1 wrap (repeat), 0 clamp to the edge (films: 0)
    int   mode;
    int   pad0;
} pc;

layout(local_size_x = 16, local_size_y = 16) in;

// A texel outside the image: the texture's own edge rule, per axis.
ivec2 edge(ivec2 p, ivec2 s)
{
    ivec2 c = clamp(p, ivec2(0), s - ivec2(1));
    ivec2 w = ((p % s) + s) % s;
    return ivec2(pc.wrap.x != 0 ? w.x : c.x, pc.wrap.y != 0 ? w.y : c.y);
}
