// vulkan port of gl/shaders/header.frag

#include "header_ubo.glsl"

layout(set = 1, binding = 0) uniform sampler2D tex0;
layout(set = 1, binding = 1) uniform sampler2D tex1;

layout(location = 0) out vec4 fragColor;

void DoAlphaTest(float a)
{
#ifndef NO_ALPHATEST
	if(a < u_alphaRef.x || a >= u_alphaRef.y)
		discard;
#endif
}

// same as gl3: rasters are uploaded with row 0 at v = 0 and sampled with v flipped
#define TEXCOORD(uv) vec2((uv).x, 1.0-(uv).y)
